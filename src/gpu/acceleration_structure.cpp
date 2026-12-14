#include "hdclaude/gpu/acceleration_structure.h"

#include "hdclaude/core/environment.h"

#include <chrono>
#include <iterator>
#include <unordered_set>

#include <cstring>
#include <utility>

#include "hdclaude/core/hash.h"

namespace hdclaude {
namespace {

/// Upload a host vector into a device-local buffer through a staging copy.
template <typename T>
VulkanBuffer UploadDeviceLocal(const VulkanContext& context,
                               VulkanAllocator& allocator, const T* data,
                               std::size_t count, VkBufferUsageFlags usage,
                               const char* name)
{
    if (count == 0) {
        return VulkanBuffer{};
    }

    const VkDeviceSize size = count * sizeof(T);

    BufferDescription stagingDescription;
    stagingDescription.size = size;
    stagingDescription.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    stagingDescription.domain = BufferDomain::HostUpload;
    stagingDescription.debugName = std::string(name) + ".staging";
    VulkanBuffer staging(allocator, stagingDescription);
    staging.Write(data, size);

    BufferDescription deviceDescription;
    deviceDescription.size = size;
    deviceDescription.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    deviceDescription.domain = BufferDomain::DeviceLocal;
    deviceDescription.debugName = name;
    VulkanBuffer device(allocator, deviceDescription);

    context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = size;
        vkCmdCopyBuffer(command, staging.Handle(), device.Handle(), 1, &region);
    });

    return device;
}

template <typename T>
VulkanBuffer UploadDeviceLocal(const VulkanContext& context,
                               VulkanAllocator& allocator,
                               const std::vector<T>& data,
                               VkBufferUsageFlags usage, const char* name)
{
    return UploadDeviceLocal(context, allocator, data.data(), data.size(),
                             usage, name);
}

template <typename T>
VulkanBuffer UploadDeviceLocal(const VulkanContext& context,
                               VulkanAllocator& allocator,
                               const SharedVector<T>& data,
                               VkBufferUsageFlags usage, const char* name)
{
    return UploadDeviceLocal(context, allocator, data.Get(), usage, name);
}

/// Usage bits a buffer needs to be read by an acceleration-structure build.
constexpr VkBufferUsageFlags kBuildInputUsage =
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

VkDeviceAddress StructureAddress(const VulkanContext& context,
                                 VkAccelerationStructureKHR structure)
{
    VkAccelerationStructureDeviceAddressInfoKHR info{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    info.accelerationStructure = structure;
    return vkGetAccelerationStructureDeviceAddressKHR(context.Device(), &info);
}

}  // namespace

// ---------------------------------------------------------------------------
// MeshPrototype / Scene
// ---------------------------------------------------------------------------

/// A scratch buffer whose device address meets the build's alignment.
///
/// `minAccelerationStructureScratchOffsetAlignment` is a build requirement, not
/// a buffer requirement, so an allocator satisfying the buffer's own alignment
/// can still hand back an address the build rejects. Over-allocating by one
/// alignment and rounding the address up is what makes the requirement hold for
/// any allocator.
///
/// Getting this wrong is not a wrong picture. The driver reads and writes
/// scratch memory through the misaligned address and the device is lost, which
/// is how it presented: an intermittent VK_ERROR_DEVICE_LOST on whichever scene
/// happened to be allocated badly, with nothing in the scene to blame.
struct AlignedScratch {
    VulkanBuffer buffer;
    VkDeviceAddress address = 0;
};

AlignedScratch MakeScratch(const VulkanContext& context, VulkanAllocator& allocator,
                           VkDeviceSize size, const std::string& name)
{
    const VkDeviceSize alignment =
        std::max<VkDeviceSize>(1, context.Capabilities().scratchAlignment);

    BufferDescription description;
    description.size = size + alignment;
    description.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    description.debugName = name;

    AlignedScratch scratch;
    scratch.buffer = VulkanBuffer(allocator, description);
    scratch.address =
        (scratch.buffer.DeviceAddress() + alignment - 1) & ~(alignment - 1);
    return scratch;
}

namespace {

/// Everything a build wrote to an acceleration structure, finished before
/// anything reads it: a compacted-size query, or a compacting copy recorded
/// in a later submission.
///
/// The build stage on both sides, and not the copy stage: that one exists
/// only with rayTracingMaintenance1, which hdClaude does not enable, and
/// without it a compacting copy and a properties query both execute in the
/// build stage (VUID-VkMemoryBarrier2-srcStageMask-10752).
void RecordBuildBarrier(VkCommandBuffer command)
{
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    barrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    barrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(command, &dependency);
}

/// Build `buildInfo` into `structure`, and when `compact` is set, replace the
/// result with a copy exactly as large as the driver says it needs to be.
///
/// What a build is sized for is the driver's worst case for that many
/// primitives, and on an RTX 5060 Ti that is 179 bytes a top-level instance
/// whatever the preference flags say; a compacted copy is what the structure
/// actually came to. The two exist together only for the length of the copy,
/// and only for this one structure, so the peak a scene reaches is its
/// uncompacted size for the largest structure alone, not for all of them.
///
/// Never for a structure built to be updated: an update writes into the tree
/// as built, and the accelerator asks for that only of geometry that deforms.
///
/// `buildInfo` must already carry ALLOW_COMPACTION when `compact` is set, and
/// must have carried it when its sizes were queried: a structure built to be
/// compactable can need more than one that is not, and building into the
/// smaller size overruns it and loses the device.
void BuildAndCompact(const VulkanContext& context, VulkanAllocator& allocator,
                     VkAccelerationStructureBuildGeometryInfoKHR buildInfo,
                     const VkAccelerationStructureBuildRangeInfoKHR& range,
                     VkAccelerationStructureTypeKHR type, bool compact,
                     VkAccelerationStructureKHR& structure, VulkanBuffer& storage,
                     AlignedScratch& scratch)
{
    VkQueryPool pool = VK_NULL_HANDLE;
    if (compact) {
        if ((buildInfo.flags &
             VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR) == 0) {
            throw VulkanError(VK_ERROR_UNKNOWN,
                              "BuildAndCompact: compaction asked of a build "
                              "sized without ALLOW_COMPACTION");
        }
        VkQueryPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        poolInfo.queryType =
            VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
        poolInfo.queryCount = 1;
        context.Check(vkCreateQueryPool(context.Device(), &poolInfo, nullptr,
                                        &pool),
                      "vkCreateQueryPool(compacted size)");
    }

    buildInfo.dstAccelerationStructure = structure;
    buildInfo.scratchData.deviceAddress = scratch.address;
    const VkAccelerationStructureBuildRangeInfoKHR* ranges = &range;
    context.SubmitImmediate([&](VkCommandBuffer command) {
        if (pool != VK_NULL_HANDLE) {
            vkCmdResetQueryPool(command, pool, 0, 1);
        }
        vkCmdBuildAccelerationStructuresKHR(command, 1, &buildInfo, &ranges);
        if (pool != VK_NULL_HANDLE) {
            RecordBuildBarrier(command);
            vkCmdWriteAccelerationStructuresPropertiesKHR(
                command, 1, &structure,
                VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, pool, 0);
        }
    });
    // The build is done with its scratch; release it before the copy, so the
    // two are never held together.
    scratch = AlignedScratch{};
    if (pool == VK_NULL_HANDLE) {
        return;
    }

    VkDeviceSize compactedSize = 0;
    const VkResult queried = vkGetQueryPoolResults(
        context.Device(), pool, 0, 1, sizeof(compactedSize), &compactedSize,
        sizeof(compactedSize),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    vkDestroyQueryPool(context.Device(), pool, nullptr);
    context.Check(queried, "vkGetQueryPoolResults(compacted size)");
    if (compactedSize == 0 || compactedSize >= storage.Size()) {
        return;
    }

    BufferDescription description = storage.Description();
    description.size = compactedSize;
    VulkanBuffer compactedStorage(allocator, description);

    VkAccelerationStructureCreateInfoKHR createInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = compactedStorage.Handle();
    createInfo.size = compactedSize;
    createInfo.type = type;
    VkAccelerationStructureKHR compacted = VK_NULL_HANDLE;
    context.Check(vkCreateAccelerationStructureKHR(context.Device(), &createInfo,
                                                   nullptr, &compacted),
                  "vkCreateAccelerationStructureKHR(compacted " +
                      description.debugName + ")");

    VkCopyAccelerationStructureInfoKHR copy{
        VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
    copy.src = structure;
    copy.dst = compacted;
    copy.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
    context.SubmitImmediate([&](VkCommandBuffer command) {
        RecordBuildBarrier(command);
        vkCmdCopyAccelerationStructureKHR(command, &copy);
        RecordBuildBarrier(command);
    });

    vkDestroyAccelerationStructureKHR(context.Device(), structure, nullptr);
    structure = compacted;
    storage = std::move(compactedStorage);
}

}  // namespace

std::uint64_t MeshPrototype::Fingerprint() const
{
    // Hashed over the actual bytes rather than over counts or a name: two
    // prototypes with the same triangle count are not interchangeable, and a
    // renamed prototype with unchanged geometry is. Each array's hash is kept
    // with the array (SharedVector::ContentHash), so a prototype that did not
    // change is not hashed again at every publication.
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    if (!positions.empty()) {
        hash = HashCombine(hash, positions.ContentHash());
    }
    if (!indices.empty()) {
        hash = HashCombine(hash, indices.ContentHash());
    }
    // Normals, texture coordinates and per-triangle materials are part of the
    // identity too, even though the acceleration structure is built from the
    // positions alone. The structure *owns* those buffers and hands their
    // addresses to the shading kernel, so a prototype that reused one built
    // from different shading data would be shaded with that data: two quads
    // with the same corners and different UVs would share one set of texture
    // coordinates, and a mesh whose UVs were added would keep having none.
    // That is not a subtle difference in the image and it took a texture with
    // four distinguishable quadrants to see it.
    if (!normals.empty()) {
        hash = HashCombine(hash, normals.ContentHash());
        const auto perCorner = static_cast<std::uint8_t>(normalsPerCorner);
        hash = Fnv1a64(&perCorner, sizeof(perCorner), hash);
    }
    if (!uvs.empty()) {
        hash = HashCombine(hash, uvs.ContentHash());
        const auto perCorner = static_cast<std::uint8_t>(uvsPerCorner);
        hash = Fnv1a64(&perCorner, sizeof(perCorner), hash);
    }
    if (!segments.empty()) {
        hash = HashCombine(hash, segments.ContentHash());
    }
    if (!segmentMaterials.empty()) {
        hash = HashCombine(hash, segmentMaterials.ContentHash());
    }
    if (!triangleMaterials.empty()) {
        hash = HashCombine(hash, triangleMaterials.ContentHash());
    }
    // The opacity class changes the build flags, so a structure built for an
    // opaque mesh cannot be reused for a cut-out one.
    const auto opacityByte = static_cast<std::uint8_t>(opacity);
    hash = Fnv1a64(&opacityByte, sizeof(opacityByte), hash);
    return hash;
}

/// Overwrite a device-local buffer that already exists and is the right size.
///
/// The point of it is what it does *not* do: allocate. A refit re-uploads the
/// positions of a deforming mesh every frame, and allocating a second copy to
/// do it is how a groom that fits in device memory stops fitting.
template <typename T>
void OverwriteDeviceLocal(const VulkanContext& context,
                          VulkanAllocator& allocator, VulkanBuffer& destination,
                          const std::vector<T>& data, const char* name)
{
    if (data.empty() || !destination.Valid()) {
        return;
    }
    const VkDeviceSize size = data.size() * sizeof(T);

    BufferDescription stagingDescription;
    stagingDescription.size = size;
    stagingDescription.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    stagingDescription.domain = BufferDomain::HostUpload;
    stagingDescription.debugName = std::string(name) + ".staging";
    VulkanBuffer staging(allocator, stagingDescription);
    staging.Write(data.data(), size);

    context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = size;
        vkCmdCopyBuffer(command, staging.Handle(), destination.Handle(), 1,
                        &region);
    });
}

template <typename T>
void OverwriteDeviceLocal(const VulkanContext& context,
                          VulkanAllocator& allocator, VulkanBuffer& destination,
                          const SharedVector<T>& data, const char* name)
{
    OverwriteDeviceLocal(context, allocator, destination, data.Get(), name);
}

/// One axis-aligned box per curve segment, big enough for the round cone.
///
/// The cone's surface never leaves the union of the two end spheres and the
/// truncated cone between them, so the box of the two centres grown by the
/// larger radius contains it. Tighter boxes are possible -- the exact bound of
/// a round cone is a little smaller off-axis -- and are not worth the
/// arithmetic here: a hair segment's radius is a fraction of its length, so the
/// slack is a fraction of an already small box.
std::vector<VkAabbPositionsKHR> CurveBounds(const MeshPrototype& prototype)
{
    std::vector<VkAabbPositionsKHR> boxes;
    boxes.reserve(prototype.SegmentCount());
    for (std::size_t i = 0; i < prototype.SegmentCount(); ++i) {
        const float* segment = prototype.segments.data() + i * 10;
        const float radius = std::max(std::max(segment[3], segment[8]), 0.0f);
        VkAabbPositionsKHR box{};
        box.minX = std::min(segment[0], segment[5]) - radius;
        box.minY = std::min(segment[1], segment[6]) - radius;
        box.minZ = std::min(segment[2], segment[7]) - radius;
        box.maxX = std::max(segment[0], segment[5]) + radius;
        box.maxY = std::max(segment[1], segment[6]) + radius;
        box.maxZ = std::max(segment[2], segment[7]) + radius;
        boxes.push_back(box);
    }
    return boxes;
}

/// One box per particle, at the kernel's own support.
///
/// Named `Boxes` rather than `Bounds` so it cannot be confused with
/// `hdclaude::SplatBounds`, which it calls: the boxes the structure is
/// partitioned over and the bound a unit test asserts have to be the same
/// calculation, and the only way to guarantee that is for there to be one.
std::vector<VkAabbPositionsKHR> SplatBoxes(const SplatPrototype& prototype)
{
    std::vector<VkAabbPositionsKHR> boxes;
    boxes.reserve(prototype.ParticleCount());
    for (const Splat& splat : prototype.cloud.splats) {
        float minimum[3];
        float maximum[3];
        SplatBounds(splat, prototype.cloud.kernel, minimum, maximum);
        VkAabbPositionsKHR box{};
        box.minX = minimum[0];
        box.minY = minimum[1];
        box.minZ = minimum[2];
        box.maxX = maximum[0];
        box.maxY = maximum[1];
        box.maxZ = maximum[2];
        boxes.push_back(box);
    }
    return boxes;
}

std::uint64_t MeshPrototype::TopologyFingerprint() const
{
    std::uint64_t hash = 0x9e3779b97f4a7c15ULL;
    if (!indices.empty()) {
        hash = HashCombine(hash, indices.ContentHash());
    }
    // The vertex count, because `maxVertex` is part of what the structure was
    // built with; and the sizes of the shading arrays, because a refit reuses
    // their buffers and cannot resize them.
    const std::uint64_t counts[6] = {
        static_cast<std::uint64_t>(positions.size()),
        static_cast<std::uint64_t>(normals.size()),
        static_cast<std::uint64_t>(uvs.size()),
        static_cast<std::uint64_t>(triangleMaterials.size()),
        static_cast<std::uint64_t>(segments.size()),
        static_cast<std::uint64_t>(segmentMaterials.size()),
    };
    hash = Fnv1a64(counts, sizeof(counts), hash);

    const std::uint8_t flags[3] = {
        static_cast<std::uint8_t>(normalsPerCorner),
        static_cast<std::uint8_t>(uvsPerCorner),
        static_cast<std::uint8_t>(opacity),
    };
    hash = Fnv1a64(flags, sizeof(flags), hash);
    return hash;
}

std::uint64_t SplatPrototype::Fingerprint() const
{
    // The particles, their radiance, and the kernel that interprets both. The
    // kernel is part of the identity because it decides the boxes the structure
    // is partitioned over: the same particles read as ellipsoids and as
    // surflets are two different bodies.
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    if (!cloud.splats.empty()) {
        hash = Fnv1a64(cloud.splats.data(), cloud.splats.size() * sizeof(Splat),
                       hash);
    }
    if (!cloud.sphericalHarmonics.empty()) {
        hash = Fnv1a64(cloud.sphericalHarmonics.data(),
                       cloud.sphericalHarmonics.size() * sizeof(float), hash);
    }
    const auto kernel = static_cast<std::uint32_t>(cloud.kernel);
    hash = Fnv1a64(&kernel, sizeof(kernel), hash);
    const auto degree = static_cast<std::int32_t>(cloud.sphericalHarmonicsDegree);
    hash = Fnv1a64(&degree, sizeof(degree), hash);
    return hash;
}

std::size_t Scene::TotalSplats() const
{
    std::size_t total = 0;
    for (const SplatInstance& instance : splatInstances) {
        if (instance.prototype < splatPrototypes.size()) {
            total += splatPrototypes[instance.prototype].ParticleCount();
        }
    }
    return total;
}

std::size_t Scene::TotalTriangles() const
{
    std::size_t total = 0;
    for (const MeshInstance& instance : instances) {
        if (instance.prototype < prototypes.size()) {
            const MeshPrototype& prototype = prototypes[instance.prototype];
            // A curve prototype has no triangles at all now that its segments
            // are intersected directly, so it contributes none. The figure is
            // what a scene costs as triangles, and counting segments in it
            // would make the two representations look comparable when the whole
            // point is that they are not.
            total += prototype.IsCurve() ? 0 : prototype.TriangleCount();
        }
    }
    return total;
}

/// Remove the one entry of `topology` that names `fingerprint`.
///
/// A multimap because several structures can share a topology; by value because
/// the one being taken is a particular structure, not any structure that
/// happens to have the same shape.
void EraseTopology(std::unordered_multimap<std::uint64_t, std::uint64_t>& index,
                   std::uint64_t topology, std::uint64_t fingerprint)
{
    auto range = index.equal_range(topology);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == fingerprint) {
            index.erase(it);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// BottomLevelStructure
// ---------------------------------------------------------------------------

BottomLevelStructure::BottomLevelStructure(const VulkanContext& context,
                                           VulkanAllocator& allocator,
                                           const MeshPrototype& prototype,
                                           bool allowUpdate)
    : _context(&context)
{
    context.RequireLive("BottomLevelStructure");

    const bool curve = prototype.IsCurve();
    if (!curve && (prototype.indices.empty() || prototype.positions.empty())) {
        throw VulkanError(VK_ERROR_INITIALIZATION_FAILED,
                          "Empty prototype: " + prototype.debugName);
    }

    _fingerprint = prototype.Fingerprint();
    _topology = prototype.TopologyFingerprint();
    _updatable = allowUpdate;
    _opacity = prototype.opacity;
    _curve = curve;
    // The count the structure is built over, whichever kind it is. A curve
    // prototype has no triangles; the name is kept because everything that
    // reads it wants "how many primitives does this structure hold".
    _triangleCount = static_cast<std::uint32_t>(prototype.PrimitiveCount());
    _vertexCount = static_cast<std::uint32_t>(prototype.VertexCount());

    const std::string name =
        prototype.debugName.empty() ? std::string("prototype") : prototype.debugName;

    if (curve) {
        // The segments themselves, read by the traversal kernel to intersect
        // the cone, and the boxes the structure is partitioned over. Two
        // buffers rather than one because the acceleration structure requires a
        // particular layout for the boxes and the kernel wants the geometry.
        _segments = UploadDeviceLocal(context, allocator, prototype.segments,
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                      (name + ".segments").c_str());
        _aabbs = UploadDeviceLocal(context, allocator,
                                   CurveBounds(prototype), kBuildInputUsage,
                                   (name + ".aabbs").c_str());
        if (!prototype.segmentMaterials.empty()) {
            _segmentMaterials = UploadDeviceLocal(
                context, allocator, prototype.segmentMaterials,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                (name + ".segmentMaterials").c_str());
        }
    } else {
        _positions = UploadDeviceLocal(context, allocator, prototype.positions,
                                       kBuildInputUsage,
                                       (name + ".positions").c_str());
        // 16-bit where every index fits, which on a production stage is
        // nearly every prototype: the island's are mostly leaves, pebbles and
        // shells of a few hundred vertices. Padded to a whole 32-bit word,
        // because the shading kernel reads them as halves of one
        // (surface_point.glsl) rather than asking the device for 16-bit
        // storage access.
        _indices16 = prototype.VertexCount() <= 65536;
        if (_indices16) {
            std::vector<std::uint16_t> narrow(prototype.indices.begin(),
                                              prototype.indices.end());
            if (narrow.size() % 2 != 0) {
                narrow.push_back(0);
            }
            _indices = UploadDeviceLocal(context, allocator, narrow,
                                         kBuildInputUsage,
                                         (name + ".indices").c_str());
        } else {
            _indices = UploadDeviceLocal(context, allocator, prototype.indices,
                                         kBuildInputUsage,
                                         (name + ".indices").c_str());
        }
    }
    if (!curve && !prototype.normals.empty()) {
        _normals = UploadDeviceLocal(context, allocator, prototype.normals,
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                     (name + ".normals").c_str());
    }
    if (!curve && !prototype.uvs.empty()) {
        _uvs = UploadDeviceLocal(context, allocator, prototype.uvs,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                 (name + ".uvs").c_str());
    }

    // --- Describe the geometry ----------------------------------------------
    VkAccelerationStructureGeometryKHR geometry{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    // Opaque geometry lets the driver skip any-hit evaluation entirely, which
    // is the single largest traversal win available and costs nothing when the
    // mesh genuinely has no cutouts. It does not make a procedural box opaque:
    // an AABB is always a *candidate*, and the kernel that intersects the cone
    // inside it is what decides whether there is a hit at all.
    geometry.flags = prototype.opacity == OpacityClass::Opaque
                         ? VK_GEOMETRY_OPAQUE_BIT_KHR
                         : VkGeometryFlagsKHR{0};

    if (curve) {
        geometry.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
        VkAccelerationStructureGeometryAabbsDataKHR& boxes =
            geometry.geometry.aabbs;
        boxes.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
        boxes.data.deviceAddress = _aabbs.DeviceAddress();
        boxes.stride = sizeof(VkAabbPositionsKHR);
    } else {
        geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        VkAccelerationStructureGeometryTrianglesDataKHR& triangles =
            geometry.geometry.triangles;
        triangles.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        triangles.vertexData.deviceAddress = _positions.DeviceAddress();
        triangles.vertexStride = 3 * sizeof(float);
        triangles.maxVertex =
            static_cast<std::uint32_t>(prototype.VertexCount() - 1);
        triangles.indexType =
            _indices16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        triangles.indexData.deviceAddress = _indices.DeviceAddress();
        triangles.transformData.deviceAddress = 0;
    }

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    // Traversal speed over build speed: a prototype is built once and traversed
    // for the life of the scene, and reuse means even a deforming mesh rebuilds
    // rarely.
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    if (allowUpdate) {
        buildInfo.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    } else {
        // Before the size query, which must see the flags the build will use.
        buildInfo.flags |=
            VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    }
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(
        context.Device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &buildInfo, &_triangleCount, &sizes);

    // --- Allocate and build --------------------------------------------------
    BufferDescription storageDescription;
    storageDescription.size = sizes.accelerationStructureSize;
    storageDescription.usage =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    storageDescription.debugName = name + ".blas";
    _storage = VulkanBuffer(allocator, storageDescription);

    VkAccelerationStructureCreateInfoKHR createInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = _storage.Handle();
    createInfo.size = sizes.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    context.Check(vkCreateAccelerationStructureKHR(context.Device(), &createInfo,
                                                   nullptr, &_structure),
                  "vkCreateAccelerationStructureKHR(" + name + ")");

    AlignedScratch scratch =
        MakeScratch(context, allocator, sizes.buildScratchSize, name + ".scratch");

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = _triangleCount;
    BuildAndCompact(context, allocator, buildInfo, range,
                    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                    /*compact=*/!allowUpdate, _structure, _storage, scratch);
    // A curve set's boxes are a build input and nothing else: no kernel reads
    // them -- intersection uses the segments -- and a curve set is never
    // refitted (Refit). 24 bytes a segment, 0.45 GB on the Moana island.
    if (curve) {
        _aabbs.Reset();
    }

    _address = StructureAddress(context, _structure);
}

BottomLevelStructure::BottomLevelStructure(const VulkanContext& context,
                                           VulkanAllocator& allocator,
                                           const SplatPrototype& prototype)
    : _context(&context)
{
    context.RequireLive("BottomLevelStructure(splats)");

    _splat = true;
    _triangleCount = static_cast<std::uint32_t>(prototype.ParticleCount());
    _harmonicsDegree =
        static_cast<std::uint32_t>(std::max(0, prototype.cloud.sphericalHarmonicsDegree));
    _kernel = prototype.cloud.kernel;
    if (_triangleCount == 0) {
        return;
    }

    const std::string name = prototype.debugName.empty()
                                 ? std::string("splats")
                                 : prototype.debugName;

    // Three buffers. The particles and their radiance are what the traversal and
    // retiring kernels read; the boxes are what the structure is partitioned
    // over, and they have a layout the build requires rather than one a kernel
    // would choose. A curve set is split the same way and for the same reason.
    std::vector<float> packed(prototype.cloud.splats.size() * 13);
    for (std::size_t i = 0; i < prototype.cloud.splats.size(); ++i) {
        const Splat& splat = prototype.cloud.splats[i];
        float* out = packed.data() + i * 13;
        out[0] = splat.center[0];
        out[1] = splat.center[1];
        out[2] = splat.center[2];
        out[3] = splat.opacity;
        std::copy(std::begin(splat.inverseTransform),
                  std::end(splat.inverseTransform), out + 4);
    }
    _splats = UploadDeviceLocal(context, allocator, packed,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                               (name + ".splats").c_str());
    _harmonics = UploadDeviceLocal(context, allocator,
                                   prototype.cloud.sphericalHarmonics,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                   (name + ".harmonics").c_str());
    _aabbs = UploadDeviceLocal(context, allocator, SplatBoxes(prototype),
                               kBuildInputUsage, (name + ".aabbs").c_str());

    // The majorant grid, for the volumetric reading. Built here rather than on
    // demand because it is derived from exactly the particles this structure
    // was built over, so the fingerprint that decides whether to rebuild one
    // decides both -- and because building it when a render setting asked for
    // it would make that setting invalidate acceleration structures, which is a
    // rebuild of the whole scene for a change of transport model.
    {
        const SplatMajorantGrid grid = BuildSplatMajorantGrid(prototype.cloud);
        for (int axis = 0; axis < 3; ++axis) {
            _gridShape.origin[axis] = grid.origin[axis];
            _gridShape.cellSize[axis] = grid.cellSize[axis];
            _gridShape.resolution[axis] = grid.resolution[axis];
        }
        _gridShape.majorantBound = 0.0f;
        for (const float bound : grid.majorant) {
            _gridShape.majorantBound = std::max(_gridShape.majorantBound, bound);
        }
        _majorant = UploadDeviceLocal(context, allocator, grid.majorant,
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                      (name + ".majorant").c_str());
        _gridOffsets = UploadDeviceLocal(context, allocator, grid.offsets,
                                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                         (name + ".gridOffsets").c_str());
        _gridIndices = UploadDeviceLocal(context, allocator, grid.indices,
                                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                         (name + ".gridIndices").c_str());
    }

    VkAccelerationStructureGeometryKHR geometry{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    // Not marked opaque, and that is the whole design rather than an oversight.
    // A box is always a candidate, so the flag would change nothing about
    // whether the kernel is consulted -- but a particle's coverage is decided by
    // a coin flip in that kernel, and calling the geometry opaque would be
    // claiming an answer it does not have.
    geometry.flags = VkGeometryFlagsKHR{0};
    geometry.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
    VkAccelerationStructureGeometryAabbsDataKHR& boxes = geometry.geometry.aabbs;
    boxes.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
    boxes.data.deviceAddress = _aabbs.DeviceAddress();
    boxes.stride = sizeof(VkAabbPositionsKHR);

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                      VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(
        context.Device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &buildInfo, &_triangleCount, &sizes);

    BufferDescription storageDescription;
    storageDescription.size = sizes.accelerationStructureSize;
    storageDescription.usage =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    storageDescription.debugName = name + ".blas";
    _storage = VulkanBuffer(allocator, storageDescription);

    VkAccelerationStructureCreateInfoKHR createInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = _storage.Handle();
    createInfo.size = sizes.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    context.Check(vkCreateAccelerationStructureKHR(context.Device(), &createInfo,
                                                   nullptr, &_structure),
                  "vkCreateAccelerationStructureKHR(" + name + ")");

    AlignedScratch scratch =
        MakeScratch(context, allocator, sizes.buildScratchSize, name + ".scratch");

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = _triangleCount;
    BuildAndCompact(context, allocator, buildInfo, range,
                    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                    /*compact=*/true, _structure, _storage, scratch);
    // The boxes are a build input only, as a curve set's are: the traversal
    // kernel intersects the particles, and a cloud is never refitted.
    _aabbs.Reset();

    _address = StructureAddress(context, _structure);
}

void BottomLevelStructure::Reset()
{
    if (_context != nullptr && _structure != VK_NULL_HANDLE) {
        vkDestroyAccelerationStructureKHR(_context->Device(), _structure, nullptr);
    }
    _structure = VK_NULL_HANDLE;
    _address = 0;
    _storage.Reset();
    _positions.Reset();
    _indices.Reset();
    _normals.Reset();
    _uvs.Reset();
    _segments.Reset();
    _segmentMaterials.Reset();
    _aabbs.Reset();
    _splats.Reset();
    _harmonics.Reset();
    _majorant.Reset();
    _gridOffsets.Reset();
    _gridIndices.Reset();
    _gridShape = SplatGridShape{};
    _curve = false;
    _splat = false;
    _harmonicsDegree = 0;
    _context = nullptr;
    _triangleCount = 0;
    _vertexCount = 0;
    _fingerprint = 0;
    _topology = 0;
    _updatable = false;
}

bool BottomLevelStructure::Refit(VulkanAllocator& allocator,
                                 const MeshPrototype& prototype)
{
    if (!_updatable || _structure == VK_NULL_HANDLE || _context == nullptr) {
        return false;
    }
    if (prototype.TopologyFingerprint() != _topology) {
        return false;
    }
    // A curve prototype is never refitted. An update rewrites the vertex data
    // the structure was built over, and for curves that is the segment buffer
    // *and* the boxes the tree partitions -- neither of which this rewrites,
    // so a deforming groom would keep the shape it had on the frame its
    // structure was built and only its shading would follow. Rebuilding is
    // correct and says so; making the update handle boxes is the better answer
    // and is not what this is.
    if (_curve) {
        return false;
    }

    const std::string name =
        prototype.debugName.empty() ? std::string("prototype") : prototype.debugName;

    // The buffers keep their allocations and take new contents. The index
    // buffer is not touched: an update may not change it, and the topology
    // fingerprint above is what guarantees it has not.
    OverwriteDeviceLocal(*_context, allocator, _positions, prototype.positions,
                         (name + ".positions").c_str());
    OverwriteDeviceLocal(*_context, allocator, _normals, prototype.normals,
                         (name + ".normals").c_str());
    OverwriteDeviceLocal(*_context, allocator, _uvs, prototype.uvs,
                         (name + ".uvs").c_str());

    VkAccelerationStructureGeometryKHR geometry{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geometry.flags = _opacity == OpacityClass::Opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR
                                                      : VkGeometryFlagsKHR{0};

    VkAccelerationStructureGeometryTrianglesDataKHR& triangles =
        geometry.geometry.triangles;
    triangles.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    triangles.vertexData.deviceAddress = _positions.DeviceAddress();
    triangles.vertexStride = 3 * sizeof(float);
    triangles.maxVertex = _vertexCount > 0 ? _vertexCount - 1 : 0;
    // As the structure was built: an update must describe the same geometry.
    triangles.indexType =
        _indices16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    triangles.indexData.deviceAddress = _indices.DeviceAddress();
    triangles.transformData.deviceAddress = 0;

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    // The same flags the structure was built with, which an update requires.
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                      VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(
        _context->Device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &buildInfo, &_triangleCount, &sizes);

    const AlignedScratch scratch = MakeScratch(
        *_context, allocator, sizes.updateScratchSize, name + ".refit");

    // Updated in place: source and destination are the same structure, which is
    // what the update mode is for and what keeps a second copy from existing.
    buildInfo.srcAccelerationStructure = _structure;
    buildInfo.dstAccelerationStructure = _structure;
    buildInfo.scratchData.deviceAddress = scratch.address;

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = _triangleCount;
    const VkAccelerationStructureBuildRangeInfoKHR* ranges = &range;

    _context->SubmitImmediate([&](VkCommandBuffer command) {
        vkCmdBuildAccelerationStructuresKHR(command, 1, &buildInfo, &ranges);
    });

    _fingerprint = prototype.Fingerprint();
    return true;
}

BottomLevelStructure::~BottomLevelStructure() { Reset(); }

BottomLevelStructure::BottomLevelStructure(BottomLevelStructure&& other) noexcept
    : _context(std::exchange(other._context, nullptr)),
      _structure(std::exchange(other._structure, VK_NULL_HANDLE)),
      _address(std::exchange(other._address, 0)),
      _storage(std::move(other._storage)),
      _positions(std::move(other._positions)),
      _indices(std::move(other._indices)),
      _normals(std::move(other._normals)),
      _uvs(std::move(other._uvs)),
      _segments(std::move(other._segments)),
      _segmentMaterials(std::move(other._segmentMaterials)),
      _aabbs(std::move(other._aabbs)),
      _splats(std::move(other._splats)),
      _harmonics(std::move(other._harmonics)),
      _majorant(std::move(other._majorant)),
      _gridOffsets(std::move(other._gridOffsets)),
      _gridIndices(std::move(other._gridIndices)),
      _gridShape(other._gridShape),
      _curve(std::exchange(other._curve, false)),
      _splat(std::exchange(other._splat, false)),
      _harmonicsDegree(std::exchange(other._harmonicsDegree, 0)),
      _kernel(other._kernel),
      _triangleCount(std::exchange(other._triangleCount, 0)),
      _fingerprint(std::exchange(other._fingerprint, 0)),
      _topology(std::exchange(other._topology, 0)),
      _updatable(std::exchange(other._updatable, false)),
      _opacity(other._opacity),
      _vertexCount(std::exchange(other._vertexCount, 0)),
      _indices16(std::exchange(other._indices16, false))
{
}

BottomLevelStructure& BottomLevelStructure::operator=(
    BottomLevelStructure&& other) noexcept
{
    if (this != &other) {
        Reset();
        _context = std::exchange(other._context, nullptr);
        _structure = std::exchange(other._structure, VK_NULL_HANDLE);
        _address = std::exchange(other._address, 0);
        _storage = std::move(other._storage);
        _positions = std::move(other._positions);
        _indices = std::move(other._indices);
        _normals = std::move(other._normals);
        _uvs = std::move(other._uvs);
        _segments = std::move(other._segments);
        _segmentMaterials = std::move(other._segmentMaterials);
        _aabbs = std::move(other._aabbs);
        _splats = std::move(other._splats);
        _harmonics = std::move(other._harmonics);
        _majorant = std::move(other._majorant);
        _gridOffsets = std::move(other._gridOffsets);
        _gridIndices = std::move(other._gridIndices);
        _gridShape = other._gridShape;
        _curve = std::exchange(other._curve, false);
        _splat = std::exchange(other._splat, false);
        _harmonicsDegree = std::exchange(other._harmonicsDegree, 0);
        _kernel = other._kernel;
        _triangleCount = std::exchange(other._triangleCount, 0);
        _fingerprint = std::exchange(other._fingerprint, 0);
        _topology = std::exchange(other._topology, 0);
        _updatable = std::exchange(other._updatable, false);
        _opacity = other._opacity;
        _vertexCount = std::exchange(other._vertexCount, 0);
        _indices16 = std::exchange(other._indices16, false);
    }
    return *this;
}

// ---------------------------------------------------------------------------
// TopLevelStructure
// ---------------------------------------------------------------------------

void TopLevelStructure::Build(
    const VulkanContext& context, VulkanAllocator& allocator,
    const std::vector<VkAccelerationStructureInstanceKHR>& instances,
    bool hostResident)
{
    Build(context, allocator, instances.data(), instances.size(), hostResident);
}

void TopLevelStructure::Build(
    const VulkanContext& context, VulkanAllocator& allocator,
    const VkAccelerationStructureInstanceKHR* instanceData,
    std::size_t instanceTotal, bool hostResident)
{
    context.RequireLive("TopLevelStructure::Build");

    // A scene with no geometry is still a scene, and is built rather than
    // skipped. Since the analytic lights became emitters a ray can hit, a stage
    // that authors only lights has something to render; and either way the
    // descriptor set needs a real handle, because a null acceleration structure
    // is not a legal descriptor unless `nullDescriptor` is enabled, which it is
    // not. Vulkan permits a top-level build of zero instances, so the buffer
    // carries one zeroed entry purely to have an address and the build is told
    // there are none.
    //
    // Refused, not attempted, past the device's limit: a build over more
    // instances than `maxInstanceCount` is invalid usage, and what a driver
    // does with one is not something to find out from a picture.
    const std::uint64_t limit = context.Capabilities().maxInstanceCount;
    if (limit != 0 && instanceTotal > limit) {
        throw VulkanError(
            VK_ERROR_FEATURE_NOT_PRESENT,
            "the scene has " + std::to_string(instanceTotal) +
                " instances and this device builds at most " +
                std::to_string(limit) +
                " into one top-level acceleration structure "
                "(VkPhysicalDeviceAccelerationStructurePropertiesKHR::"
                "maxInstanceCount)");
    }
    // Not a copy of the instances: on a production stage that is gigabytes of
    // host memory held only to be uploaded.
    const VkAccelerationStructureInstanceKHR placeholder{};
    const VkAccelerationStructureInstanceKHR* uploaded =
        instanceTotal == 0 ? &placeholder : instanceData;
    const std::size_t uploadedCount = instanceTotal == 0 ? 1 : instanceTotal;

    // Built into locals; the existing structure stays traversable until the
    // replacement is complete.
    VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
    VulkanBuffer storage;
    VulkanBuffer instanceBuffer;

    // A copy source as well as a build input: once a frame has used a moved
    // instance's history, its current placement is copied from here over its
    // previous one (PathTracer, after the frame's readback).
    if (hostResident) {
        // Written straight into host-visible memory, with no staging copy
        // and no device copy: the build reads it across the bus once, and
        // shading once a hit (Scene::hostInstanceData). Named apart from the
        // device form so the memory breakdown says which a scene used.
        BufferDescription host;
        host.size = uploadedCount * sizeof(VkAccelerationStructureInstanceKHR);
        host.usage = kBuildInputUsage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        host.domain = BufferDomain::HostUpload;
        host.debugName = "tlas.instances.host";
        instanceBuffer = VulkanBuffer(allocator, host);
        instanceBuffer.Write(uploaded, host.size);
    } else {
        instanceBuffer = UploadDeviceLocal(
            context, allocator, uploaded, uploadedCount,
            kBuildInputUsage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            "tlas.instances");
    }

    VkAccelerationStructureGeometryKHR geometry{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geometry.geometry.instances.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    geometry.geometry.instances.arrayOfPointers = VK_FALSE;
    geometry.geometry.instances.data.deviceAddress = instanceBuffer.DeviceAddress();

    const auto instanceCount = static_cast<std::uint32_t>(instanceTotal);

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geometry;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(
        context.Device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &buildInfo, &instanceCount, &sizes);

    // Under the trace: what the same instances would cost under each build
    // preference, which is a question the driver answers from the count alone.
    // The top-level structure's storage is a per-placement cost the renderer
    // does not otherwise control, so it is worth knowing what is on offer.
    if (hdclaude::EnvironmentFlag("HDCLAUDE_TRACE") && instanceCount > 0) {
        const struct {
            const char* name;
            VkBuildAccelerationStructureFlagsKHR flags;
        } options[] = {
            {"fast trace", VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR},
            {"fast trace, low memory",
             VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                 VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR},
            {"fast build", VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR},
            {"fast build, low memory",
             VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR |
                 VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR},
            {"low memory", VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR},
        };
        for (const auto& option : options) {
            VkAccelerationStructureBuildGeometryInfoKHR probe = buildInfo;
            probe.flags = option.flags;
            VkAccelerationStructureBuildSizesInfoKHR probed{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vkGetAccelerationStructureBuildSizesKHR(
                context.Device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                &probe, &instanceCount, &probed);
            std::fprintf(
                stderr,
                "hdClaude tlas sizes: %-24s storage %.1f B/instance, scratch "
                "%.1f B/instance\n",
                option.name,
                double(probed.accelerationStructureSize) / instanceCount,
                double(probed.buildScratchSize) / instanceCount);
        }
    }

    BufferDescription storageDescription;
    storageDescription.size = sizes.accelerationStructureSize;
    storageDescription.usage =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    storageDescription.debugName = "tlas";
    storage = VulkanBuffer(allocator, storageDescription);

    VkAccelerationStructureCreateInfoKHR createInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    createInfo.buffer = storage.Handle();
    createInfo.size = sizes.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    context.Check(vkCreateAccelerationStructureKHR(context.Device(), &createInfo,
                                                   nullptr, &structure),
                  "vkCreateAccelerationStructureKHR(tlas)");

    AlignedScratch scratch =
        MakeScratch(context, allocator, sizes.buildScratchSize, "tlas.scratch");

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = instanceCount;
    BuildAndCompact(context, allocator, buildInfo, range,
                    VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
                    // Not compacted. Measured on 5.98 M island placements it
                    // saves 9% (179 to 162 bytes an instance), and for the
                    // length of the copy both forms are held: the peak goes
                    // from 1.07 GB to 2.04 GB. A top-level structure is the
                    // largest single allocation of an instanced stage, so its
                    // peak is the scene's.
                    /*compact=*/false, structure, storage, scratch);

    // Publish.
    Reset();
    _context = &context;
    _structure = structure;
    _storage = std::move(storage);
    _instanceBuffer = std::move(instanceBuffer);
    _instanceCount = instanceCount;
    _scratchBytes = sizes.buildScratchSize;
    _address = StructureAddress(context, _structure);
}

void TopLevelStructure::Reset()
{
    if (_context != nullptr && _structure != VK_NULL_HANDLE) {
        vkDestroyAccelerationStructureKHR(_context->Device(), _structure, nullptr);
    }
    _structure = VK_NULL_HANDLE;
    _address = 0;
    _storage.Reset();
    _instanceBuffer.Reset();
    _instanceCount = 0;
    _scratchBytes = 0;
    _context = nullptr;
}

TopLevelStructure::~TopLevelStructure() { Reset(); }

TopLevelStructure::TopLevelStructure(TopLevelStructure&& other) noexcept
    : _context(std::exchange(other._context, nullptr)),
      _structure(std::exchange(other._structure, VK_NULL_HANDLE)),
      _address(std::exchange(other._address, 0)),
      _storage(std::move(other._storage)),
      _instanceBuffer(std::move(other._instanceBuffer)),
      _instanceCount(std::exchange(other._instanceCount, 0)),
      _scratchBytes(std::exchange(other._scratchBytes, 0))
{
}

TopLevelStructure& TopLevelStructure::operator=(TopLevelStructure&& other) noexcept
{
    if (this != &other) {
        Reset();
        _context = std::exchange(other._context, nullptr);
        _structure = std::exchange(other._structure, VK_NULL_HANDLE);
        _address = std::exchange(other._address, 0);
        _storage = std::move(other._storage);
        _instanceBuffer = std::move(other._instanceBuffer);
        _instanceCount = std::exchange(other._instanceCount, 0);
        _scratchBytes = std::exchange(other._scratchBytes, 0);
    }
    return *this;
}

// ---------------------------------------------------------------------------
// SceneAccelerator
// ---------------------------------------------------------------------------

SceneAccelerator::SceneAccelerator(const VulkanContext& context,
                                   VulkanAllocator& allocator)
    : _context(context), _allocator(allocator)
{
}

const BottomLevelStructure* SceneAccelerator::SplatBlas(
    std::uint32_t prototype) const
{
    if (prototype >= _splatPrototypeFingerprints.size()) {
        return nullptr;
    }
    const std::uint64_t fingerprint = _splatPrototypeFingerprints[prototype];
    if (fingerprint == 0) {
        return nullptr;
    }
    const auto found = _bySplatFingerprint.find(fingerprint);
    return found == _bySplatFingerprint.end() ? nullptr : &found->second;
}

void SceneAccelerator::Update(const Scene& scene, const std::vector<bool>& nonOpaque,
                              const std::vector<bool>& fog)
{
    _context.RequireLive("SceneAccelerator::Update");

    _lastBuilt = 0;
    _lastReused = 0;
    _lastRefit = 0;

    // Build any prototype we do not already hold, keyed by geometry rather than
    // by index: a publication that reorders prototypes reuses everything.
    _prototypeFingerprints.assign(scene.prototypes.size(), 0);

    // Everything this scene could possibly want, before anything is built.
    //
    // The structures that survive are the ones whose geometry is asked for
    // again, plus the ones whose *topology* is, because those are the
    // candidates a deforming prototype refits onto. Everything else is released
    // here rather than at the end.
    //
    // The order is the whole point. Building into a second map and freeing the
    // old one afterwards means both exist at once, and for a scene whose
    // geometry has wholly changed that is two complete copies of it on the
    // device: switching ALab's groom from swept tubes to implicit segments
    // asked for 14.2 GiB of the old and 4.6 GiB of the new together, which is
    // more than the card has, and the frame died rather than the switch merely
    // being expensive.
    {
        std::unordered_set<std::uint64_t> wantedGeometry;
        std::unordered_set<std::uint64_t> wantedTopology;
        for (const MeshPrototype& prototype : scene.prototypes) {
            if (prototype.indices.empty() && prototype.segments.empty()) {
                continue;
            }
            wantedGeometry.insert(prototype.Fingerprint());
            wantedTopology.insert(prototype.TopologyFingerprint());
        }
        for (auto it = _byFingerprint.begin(); it != _byFingerprint.end();) {
            const bool keep = wantedGeometry.count(it->first) != 0 ||
                              wantedTopology.count(it->second.Topology()) != 0;
            it = keep ? std::next(it) : _byFingerprint.erase(it);
        }
    }

    std::unordered_map<std::uint64_t, BottomLevelStructure> retained;

    // What is held, indexed by the part of a prototype an update may keep. A
    // deforming mesh arrives with a fingerprint nothing matches and a topology
    // that matches its own previous frame, and this is where the two meet.
    // Several structures can share a topology -- two characters wearing the
    // same coat -- so each is handed out once and removed as it goes.
    std::unordered_multimap<std::uint64_t, std::uint64_t> byTopology;
    for (const auto& entry : _byFingerprint) {
        byTopology.emplace(entry.second.Topology(), entry.first);
    }

    for (std::size_t i = 0; i < scene.prototypes.size(); ++i) {
        const MeshPrototype& prototype = scene.prototypes[i];
        // A curve prototype has no indices at all -- its segments are the
        // primitives -- so "has nothing to build" is a question about both.
        if (prototype.indices.empty() && prototype.segments.empty()) {
            continue;
        }
        const std::uint64_t fingerprint = prototype.Fingerprint();
        _prototypeFingerprints[i] = fingerprint;

        if (retained.count(fingerprint) != 0) {
            // Two prototypes with identical geometry share one structure.
            ++_lastReused;
            continue;
        }

        auto existing = _byFingerprint.find(fingerprint);
        if (existing != _byFingerprint.end()) {
            const std::uint64_t topology = existing->second.Topology();
            retained.emplace(fingerprint, std::move(existing->second));
            _byFingerprint.erase(existing);
            EraseTopology(byTopology, topology, fingerprint);
            ++_lastReused;
            continue;
        }

        // Nothing has this geometry. Something may still have its *topology*,
        // which is the same mesh at a different moment of an animation.
        const std::uint64_t topology = prototype.TopologyFingerprint();
        auto candidate = byTopology.find(topology);
        if (candidate != byTopology.end()) {
            const std::uint64_t previous = candidate->second;
            byTopology.erase(candidate);
            auto held = _byFingerprint.find(previous);
            if (held != _byFingerprint.end()) {
                BottomLevelStructure structure = std::move(held->second);
                _byFingerprint.erase(held);
                if (structure.Refit(_allocator, prototype)) {
                    retained.emplace(fingerprint, std::move(structure));
                    ++_lastRefit;
                    continue;
                }
                // Built before there was any evidence this geometry moves, so
                // it cannot be updated. Rebuilt now *asking* to be, which makes
                // the frame after this one a refit. The old structure is
                // released first so its memory is available to the new one --
                // holding both is what a deforming groom cannot afford.
                structure.Reset();
                retained.emplace(fingerprint,
                                 BottomLevelStructure(_context, _allocator,
                                                      prototype, true));
                ++_lastBuilt;
                continue;
            }
        }

        retained.emplace(fingerprint,
                         BottomLevelStructure(_context, _allocator, prototype));
        ++_lastBuilt;
    }

    // Anything left in the old map is no longer referenced and is released here.
    _byFingerprint = std::move(retained);

    // --- Splat clouds -------------------------------------------------------
    //
    // The same reuse by fingerprint, in a map of their own: the two prototype
    // lists are numbered independently, so splat prototype 0 and mesh prototype
    // 0 both exist and are different bodies. No refit path, because a splat
    // cloud has no topology to keep -- every particle carries its own transform,
    // so a cloud that moved has different particles and not the same ones
    // somewhere else.
    _splatPrototypeFingerprints.assign(scene.splatPrototypes.size(), 0);
    {
        std::unordered_set<std::uint64_t> wanted;
        for (const SplatPrototype& prototype : scene.splatPrototypes) {
            if (prototype.ParticleCount() == 0) {
                continue;
            }
            wanted.insert(prototype.Fingerprint());
        }
        for (auto it = _bySplatFingerprint.begin();
             it != _bySplatFingerprint.end();) {
            it = wanted.count(it->first) != 0 ? std::next(it)
                                              : _bySplatFingerprint.erase(it);
        }
    }

    std::unordered_map<std::uint64_t, BottomLevelStructure> retainedSplats;
    for (std::size_t i = 0; i < scene.splatPrototypes.size(); ++i) {
        const SplatPrototype& prototype = scene.splatPrototypes[i];
        if (prototype.ParticleCount() == 0) {
            continue;
        }
        const std::uint64_t fingerprint = prototype.Fingerprint();
        _splatPrototypeFingerprints[i] = fingerprint;
        if (retainedSplats.count(fingerprint) != 0) {
            ++_lastReused;
            continue;
        }
        auto existing = _bySplatFingerprint.find(fingerprint);
        if (existing != _bySplatFingerprint.end()) {
            retainedSplats.emplace(fingerprint, std::move(existing->second));
            _bySplatFingerprint.erase(existing);
            ++_lastReused;
            continue;
        }
        retainedSplats.emplace(
            fingerprint, BottomLevelStructure(_context, _allocator, prototype));
        ++_lastBuilt;
    }
    _bySplatFingerprint = std::move(retainedSplats);

    // --- Instances ----------------------------------------------------------
    std::vector<VkAccelerationStructureInstanceKHR> instances;
    instances.reserve(scene.instances.size());

    //
    // One entry per scene placement, in scene order, including a placement
    // whose prototype has no structure: that one is *inactive*, with a null
    // reference and no mask bits, which the specification allows (Inactive
    // Primitives and Instances; VUID 12281 says a null reference is valid).
    // Keeping it in place is what lets a kernel use the instance's position in
    // this array -- rayQueryGetIntersectionInstanceIdEXT -- as its index into
    // every per-instance table. The custom index cannot be that index: it is
    // 24 bits, so placement 16,777,216 would read placement 0's material and
    // transform.
    for (const MeshInstance& instance : scene.instances) {
        const BottomLevelStructure* blas = nullptr;
        if (instance.prototype < _prototypeFingerprints.size()) {
            const std::uint64_t fingerprint =
                _prototypeFingerprints[instance.prototype];
            auto found = _byFingerprint.find(fingerprint);
            if (fingerprint != 0 && found != _byFingerprint.end()) {
                blas = &found->second;
            }
        }

        VkAccelerationStructureInstanceKHR entry{};
        std::memcpy(&entry.transform, instance.transform.m, sizeof(instance.transform.m));
        // Still written, for a test kernel that reads it, but no shading
        // kernel does: see above.
        entry.instanceCustomIndex =
            static_cast<std::uint32_t>(&instance - scene.instances.data()) & 0xFFFFFF;
        if (blas == nullptr) {
            instances.push_back(entry);
            continue;
        }
        // Which rays meet it: none when it is invisible, and otherwise every
        // kind of ray it is not hidden from, through either its regular or its
        // exception bit for that kind (scene.h, InstanceMask).
        entry.mask = instance.visible
                         ? InstanceMask(instance.cullLinks,
                                        scene.cullPrimaryVolumes,
                                        scene.cullSecondaryVolumes,
                                        instance.rayVisibility)
                         : 0x00;
        entry.instanceShaderBindingTableRecordOffset = 0;
        entry.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        // A cut-out placement overrides its geometry's opaque bit, so the
        // kernels' candidate loops see its triangles (cutout.glsl).
        const std::size_t index = static_cast<std::size_t>(&instance - scene.instances.data());
        if (index < nonOpaque.size() && nonOpaque[index]) {
            entry.flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
        }
        // A fog boundary is met by the fog walk alone, whichever volumes cull
        // what; it is not a surface for a cull volume to cull either.
        if (index < fog.size() && fog[index]) {
            entry.mask = instance.visible ? kInstanceMaskFog : 0x00;
        }
        entry.accelerationStructureReference = blas->DeviceAddress();
        instances.push_back(entry);
    }

    // Splat placements, after every mesh placement, because the custom index a
    // ray query reports indexes one instance table and the host builds that
    // table in this order (path_tracer.cpp).
    for (std::size_t i = 0; i < scene.splatInstances.size(); ++i) {
        const SplatInstance& instance = scene.splatInstances[i];
        const BottomLevelStructure* blas = nullptr;
        if (instance.prototype < _splatPrototypeFingerprints.size()) {
            const std::uint64_t fingerprint =
                _splatPrototypeFingerprints[instance.prototype];
            auto found = _bySplatFingerprint.find(fingerprint);
            if (fingerprint != 0 && found != _bySplatFingerprint.end() &&
                found->second.Valid()) {
                blas = &found->second;
            }
        }

        VkAccelerationStructureInstanceKHR entry{};
        std::memcpy(&entry.transform, instance.transform.m,
                    sizeof(instance.transform.m));
        entry.instanceCustomIndex =
            static_cast<std::uint32_t>(scene.instances.size() + i) & 0xFFFFFF;
        if (blas == nullptr) {
            instances.push_back(entry);
            continue;
        }
        entry.mask = instance.visible
                         ? InstanceMask(instance.cullLinks,
                                        scene.cullPrimaryVolumes,
                                        scene.cullSecondaryVolumes,
                                        instance.rayVisibility)
                         : 0x00;
        entry.instanceShaderBindingTableRecordOffset = 0;
        entry.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        entry.accelerationStructureReference = blas->DeviceAddress();
        instances.push_back(entry);
    }

    // Under the trace: what the instances span, so two publications of the
    // same stage can be compared. A tree over instances scattered far wider
    // than the model traverses badly however good each prototype is.
    //
    // Read through `EnvironmentFlag` like every other reader of this variable.
    // Asking only whether it is *set* made `HDCLAUDE_TRACE=0` switch the trace
    // on, which is the opposite of what anyone typing it means.
    if (hdclaude::EnvironmentFlag("HDCLAUDE_TRACE")) {
        float lo[3] = {1e30f, 1e30f, 1e30f};
        float hi[3] = {-1e30f, -1e30f, -1e30f};
        for (const auto& entry : instances) {
            if (entry.accelerationStructureReference == 0) {
                continue;
            }
            for (int axis = 0; axis < 3; ++axis) {
                const float t = entry.transform.matrix[axis][3];
                lo[axis] = std::min(lo[axis], t);
                hi[axis] = std::max(hi[axis], t);
            }
        }
        std::fprintf(stderr,
                     "hdClaude tlas: %zu instances, translations "
                     "(%g %g %g)-(%g %g %g)\n",
                     instances.size(), lo[0], lo[1], lo[2], hi[0],
                     hi[1], hi[2]);
    }
    // Chunks of at most the device's limit, or of the setting's size when
    // that is smaller, built one after another into a new list and swapped
    // in whole, so the previous chunks stay traversable until every new one
    // exists (docs/architecture.md 6 rule 1). Every chunk but the last holds
    // exactly `chunkSize` placements, which is what lets a kernel find a
    // placement's chunk by division.
    const std::uint64_t limit = _context.Capabilities().maxInstanceCount;
    std::uint64_t chunkSize = limit != 0 ? limit : instances.size();
    if (scene.tlasChunkSize != 0) {
        chunkSize = std::min<std::uint64_t>(chunkSize, scene.tlasChunkSize);
    }
    chunkSize = std::max<std::uint64_t>(chunkSize, 1);
    const std::size_t chunkCount = std::max<std::size_t>(
        1, (instances.size() + chunkSize - 1) / chunkSize);
    if (chunkCount > kMaxChunks) {
        throw VulkanError(
            VK_ERROR_FEATURE_NOT_PRESENT,
            "the scene has " + std::to_string(instances.size()) +
                " instances, which is " + std::to_string(chunkCount) +
                " top-level structures of " + std::to_string(chunkSize) +
                " and more than the " + std::to_string(kMaxChunks) +
                " the kernels trace through");
    }
    const auto tlasStart = std::chrono::steady_clock::now();
    std::vector<TopLevelStructure> chunks(chunkCount);
    for (std::size_t c = 0; c < chunkCount; ++c) {
        const std::size_t first = c * chunkSize;
        const std::size_t count =
            std::min<std::size_t>(chunkSize, instances.size() - std::min(first, instances.size()));
        chunks[c].Build(_context, _allocator,
                        instances.empty() ? nullptr : instances.data() + first,
                        count, scene.hostInstanceData);
    }
    _chunks = std::move(chunks);
    _chunkSize = static_cast<std::uint32_t>(chunkSize);
    _lastTlasMilliseconds = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - tlasStart)
                                .count();
}

const BottomLevelStructure* SceneAccelerator::Blas(std::uint32_t prototype) const
{
    if (prototype >= _prototypeFingerprints.size()) {
        return nullptr;
    }
    auto found = _byFingerprint.find(_prototypeFingerprints[prototype]);
    return found == _byFingerprint.end() ? nullptr : &found->second;
}

}  // namespace hdclaude
