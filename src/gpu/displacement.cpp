#include "hdclaude/gpu/displacement.h"

#include <algorithm>
#include <cstring>

namespace hdclaude {

namespace {

/// What the kernel's push constant block holds. Mirrors `DisplaceParams` in
/// shaders/displace.comp.glsl; the two are changed together.
struct DisplaceParams {
    VkDeviceAddress positions = 0;
    VkDeviceAddress normals = 0;
    VkDeviceAddress dpdu = 0;
    VkDeviceAddress dpdv = 0;
    VkDeviceAddress uvs = 0;
    VkDeviceAddress displaced = 0;
    VkDeviceAddress primvars = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t space = 0;
    float currentFrame = 0.0f;
    float currentTime = 0.0f;
    std::uint32_t primvarCount = 0;
    std::uint32_t reserved = 0;
};
static_assert(sizeof(DisplaceParams) == 80,
              "displace.comp.glsl mirrors this block member for member");

constexpr std::uint32_t kWorkgroupSize = 64;

/// A buffer the shader reads by address and the host fills directly.
///
/// Host-visible rather than staged through a copy. This runs once per
/// prototype at scene publication and never inside a frame, so the cost of
/// reading host memory over the bus is paid once against the two extra
/// allocations and the barrier a staging copy would need.
VulkanBuffer UploadBuffer(VulkanAllocator& allocator, const void* data,
                          VkDeviceSize bytes, const char* name)
{
    BufferDescription description;
    description.size = bytes;
    description.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    description.domain = BufferDomain::HostUpload;
    description.debugName = name;
    VulkanBuffer buffer(allocator, description);
    if (buffer.Valid() && data != nullptr) {
        buffer.Write(data, bytes);
    }
    return buffer;
}

}  // namespace

std::vector<BindingDescription> DisplacementBindings()
{
    BindingDescription textures;
    textures.binding = 16;
    textures.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    textures.count = kTextureCapacity;
    textures.partiallyBound = true;
    textures.debugName = "hdclaude_textures";
    // The flags table that goes with the array (PathTracer::TextureFlags).
    BindingDescription flags;
    flags.binding = 41;
    flags.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    flags.debugName = "hdclaude_texture_flags";
    return {textures, flags};
}

DisplacementPass::DisplacementPass(const VulkanContext& context,
                                   const std::vector<std::uint32_t>& spirv,
                                   DisplacementSpace space,
                                   std::string debugName)
    : _context(&context),
      _pipeline(context, spirv, DisplacementBindings(), sizeof(DisplaceParams),
                debugName),
      _space(space),
      _debugName(std::move(debugName))
{
    if (_pipeline.Valid()) {
        _set = _pipeline.AllocateSet();
    }
}

void DisplacementPass::SetTextures(
    const std::vector<VkDescriptorImageInfo>& textures, VulkanBuffer flags)
{
    if (_set == VK_NULL_HANDLE) {
        return;
    }
    _pipeline.WriteSampledImageArray(_set, 16, textures);
    _flags = std::move(flags);
    if (_flags.Valid()) {
        _pipeline.WriteBuffer(_set, 41, _flags);
    }
}

namespace {

/// `primvar` as one value a vertex, or unchanged where it is one value.
/// Empty for one a prototype has no value of.
std::vector<std::uint32_t> PerVertex(const MeshPrototype& prototype,
                                     const MeshPrimvar& primvar)
{
    const std::size_t width = primvar.kind.components;
    const std::vector<std::uint32_t>& values = primvar.values;
    const std::size_t vertices = prototype.VertexCount();
    switch (primvar.interpolation) {
        case PrimvarInterpolation::Constant:
            return values.size() >= width ? values : std::vector<std::uint32_t>{};
        case PrimvarInterpolation::Vertex:
            return values.size() == vertices * width ? values
                                                     : std::vector<std::uint32_t>{};
        case PrimvarInterpolation::Instance:
            return {};
        case PrimvarInterpolation::Primitive:
        case PrimvarInterpolation::Corner:
            break;
    }
    const bool corner = primvar.interpolation == PrimvarInterpolation::Corner;
    const std::size_t corners = prototype.indices.size();
    if (values.size() != (corner ? corners : corners / 3) * width) {
        return {};
    }
    std::vector<std::uint32_t> out(vertices * width, 0u);
    std::vector<bool> taken(vertices, false);
    for (std::size_t i = 0; i < corners; ++i) {
        const std::uint32_t vertex = prototype.indices[i];
        if (vertex >= vertices || taken[vertex]) {
            continue;
        }
        taken[vertex] = true;
        const std::size_t from = corner ? i : i / 3;
        for (std::size_t c = 0; c < width; ++c) {
            out[vertex * width + c] = values[from * width + c];
        }
    }
    return out;
}

}  // namespace

std::vector<float> DisplacementPass::Displace(
    VulkanAllocator& allocator, const MeshPrototype& prototype,
    const VertexFrames& frames, const std::vector<PrimvarRead>& reads) const
{
    const std::size_t vertexCount = prototype.VertexCount();
    if (!Valid() || _context == nullptr || prototype.IsCurve() ||
        vertexCount == 0 || frames.VertexCount() != vertexCount) {
        return {};
    }

    // The kernel reads a vec3 per vertex under `scalar` layout, which is
    // twelve tightly packed bytes, so the prototype's interleaved array is
    // already the buffer's contents.
    const VkDeviceSize vectorBytes =
        static_cast<VkDeviceSize>(vertexCount) * 3 * sizeof(float);
    const VkDeviceSize uvBytes =
        static_cast<VkDeviceSize>(vertexCount) * 2 * sizeof(float);

    VulkanBuffer positions = UploadBuffer(allocator, prototype.positions.data(),
                                          vectorBytes, "displace.positions");
    VulkanBuffer normals =
        UploadBuffer(allocator, frames.normals.data(), vectorBytes,
                     "displace.normals");
    VulkanBuffer dpdu =
        UploadBuffer(allocator, frames.dpdu.data(), vectorBytes, "displace.dpdu");
    VulkanBuffer dpdv =
        UploadBuffer(allocator, frames.dpdv.data(), vectorBytes, "displace.dpdv");
    VulkanBuffer uvs;
    if (frames.uvs.size() == vertexCount * 2) {
        uvs = UploadBuffer(allocator, frames.uvs.data(), uvBytes, "displace.uvs");
    }

    // The primvars, in the table and the layout the shading kernels read
    // (shaders/primvars.glsl), of the two interpolations a vertex can have.
    std::vector<VulkanBuffer> primvarValues;
    std::vector<PrimvarEntry> primvarTable;
    for (const PrimvarRead& read : reads) {
        for (const MeshPrimvar& primvar : prototype.primvars) {
            if (primvar.name != read.name || primvar.kind != read.kind) {
                continue;
            }
            const std::vector<std::uint32_t> values =
                PerVertex(prototype, primvar);
            if (values.empty()) {
                break;
            }
            VulkanBuffer buffer =
                UploadBuffer(allocator, values.data(),
                             values.size() * sizeof(std::uint32_t),
                             "displace.primvar");
            if (!buffer.Valid()) {
                return {};
            }
            PrimvarEntry entry;
            entry.values = buffer.DeviceAddress();
            entry.name = PrimvarNameHash(primvar.name);
            entry.format = PrimvarEntry::Format(
                primvar.kind,
                primvar.interpolation == PrimvarInterpolation::Constant
                    ? PrimvarInterpolation::Constant
                    : PrimvarInterpolation::Vertex);
            primvarTable.push_back(entry);
            primvarValues.push_back(std::move(buffer));
            break;
        }
    }
    VulkanBuffer primvars;
    // As the kernel goes through them.
    std::stable_sort(primvarTable.begin(), primvarTable.end(), [](const PrimvarEntry& a, const PrimvarEntry& b) {
        return a.Order() < b.Order();
    });
    if (!primvarTable.empty()) {
        primvars = UploadBuffer(allocator, primvarTable.data(),
                                primvarTable.size() * sizeof(PrimvarEntry),
                                "displace.primvars");
        if (!primvars.Valid()) {
            return {};
        }
    }

    BufferDescription resultDescription;
    resultDescription.size = vectorBytes;
    resultDescription.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    resultDescription.domain = BufferDomain::HostReadback;
    resultDescription.debugName = "displace.result";
    VulkanBuffer result(allocator, resultDescription);

    if (!positions.Valid() || !normals.Valid() || !dpdu.Valid() ||
        !dpdv.Valid() || !result.Valid()) {
        return {};
    }

    DisplaceParams params;
    params.positions = positions.DeviceAddress();
    params.normals = normals.DeviceAddress();
    params.dpdu = dpdu.DeviceAddress();
    params.dpdv = dpdv.DeviceAddress();
    params.uvs = uvs.Valid() ? uvs.DeviceAddress() : 0;
    params.displaced = result.DeviceAddress();
    params.primvars = primvars.Valid() ? primvars.DeviceAddress() : 0;
    params.primvarCount = static_cast<std::uint32_t>(primvarTable.size());
    params.vertexCount = static_cast<std::uint32_t>(vertexCount);
    params.space = static_cast<std::uint32_t>(_space);
    params.currentFrame = _frame;
    params.currentTime = _seconds;

    const std::uint32_t groups =
        (params.vertexCount + kWorkgroupSize - 1) / kWorkgroupSize;

    _context->SubmitImmediate([&](VkCommandBuffer command) {
        _pipeline.Dispatch(command, _set, groups, 1, 1, &params,
                           sizeof(params));
    });

    // SubmitImmediate waits, so the result is complete and the readback is
    // host-coherent by the time this returns.
    std::vector<float> displaced(vertexCount * 3, 0.0f);
    std::memcpy(displaced.data(), result.MappedData(),
                static_cast<std::size_t>(vectorBytes));
    return displaced;
}

}  // namespace hdclaude
