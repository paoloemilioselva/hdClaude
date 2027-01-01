// Geometry and traversal tests.
//
// Scenes are built programmatically, never read from USD: the GPU backend has
// no USD dependency, and geometry reaches it only through the Scene struct that
// the Hydra mesh adapter will fill. Testing with a stage here would couple the
// two and hide whichever of them was wrong.
//
// The traversal check compares a hit *pattern*, not a hit count. A structure
// built at the wrong scale, or with an instance transform transposed, still
// produces hits -- just the wrong ones.

#include "test_support.h"

#include "hdclaude/gpu/acceleration_structure.h"
#include "hdclaude/gpu/compute_pipeline.h"
#include "hdclaude/gpu/environment_distribution.h"
#include "hdclaude/gpu/glsl_compiler.h"
#include "hdclaude/gpu/scene.h"
#include "hdclaude/gpu/vertex_frames.h"
#include "hdclaude/gpu/vulkan_context.h"
#include "hdclaude/gpu/vulkan_resources.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

using namespace hdclaude;

namespace {

constexpr std::uint32_t kWidth = 64;
constexpr std::uint32_t kHeight = 64;

struct PushParams {
    std::uint32_t width;
    std::uint32_t height;
    float orthoHalfExtent;
    float rayOriginZ;
};

struct Hit {
    std::int32_t instance;
    std::int32_t primitive;
    std::int32_t baryU;
    std::int32_t distance;
};

std::string ReadFile(const char* path)
{
    std::ifstream file(path);
    std::ostringstream out;
    out << file.rdbuf();
    return out.str();
}

/// A unit quad in the z = 0 plane, spanning [-1, 1] in x and y.
MeshPrototype MakeQuad(const char* name)
{
    MeshPrototype prototype;
    prototype.debugName = name;
    prototype.positions = {
        -1.0f, -1.0f, 0.0f,
         1.0f, -1.0f, 0.0f,
         1.0f,  1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f,
    };
    prototype.indices = {0, 1, 2, 0, 2, 3};
    prototype.normals = {
        0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
    };
    return prototype;
}

Transform3x4 Translation(float x, float y, float z)
{
    Transform3x4 t;
    t.m[3] = x;
    t.m[7] = y;
    t.m[11] = z;
    return t;
}

class Tracer {
  public:
    Tracer(const VulkanContext& context, VulkanAllocator& allocator,
           const GlslCompiler& compiler)
        : _context(context), _allocator(allocator)
    {
        const GlslCompileResult compiled =
            compiler.Compile(ReadFile(HDCLAUDE_TRAVERSAL_KERNEL),
                             GlslCompileOptions{ShaderStage::Compute, "main",
                                                "traversal", false});
        if (!compiled.ok) {
            std::fprintf(stderr, "traversal kernel failed:\n%s\n",
                         compiled.log.c_str());
            return;
        }

        std::vector<BindingDescription> bindings(2);
        bindings[0].binding = 0;
        bindings[0].type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        bindings[0].debugName = "scene";
        bindings[1].binding = 1;
        bindings[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[1].debugName = "results";

        _pipeline = ComputePipeline(context, compiled.spirv, bindings,
                                    sizeof(PushParams), "traversal");
        _ready = true;
    }

    bool Ready() const { return _ready; }

    std::vector<Hit> Trace(const TopLevelStructure& tlas, float halfExtent,
                           float originZ)
    {
        BufferDescription description;
        description.size = kWidth * kHeight * sizeof(Hit);
        description.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        description.domain = BufferDomain::HostReadback;
        description.debugName = "traversal.results";
        VulkanBuffer results(_allocator, description);
        std::memset(results.MappedData(), 0,
                    static_cast<std::size_t>(description.size));

        VkDescriptorSet set = _pipeline.AllocateSet();

        VkAccelerationStructureKHR handle = tlas.Handle();
        VkWriteDescriptorSetAccelerationStructureKHR accelerationWrite{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        accelerationWrite.accelerationStructureCount = 1;
        accelerationWrite.pAccelerationStructures = &handle;

        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        write.pNext = &accelerationWrite;
        vkUpdateDescriptorSets(_context.Device(), 1, &write, 0, nullptr);

        _pipeline.WriteBuffer(set, 1, results);

        PushParams push{kWidth, kHeight, halfExtent, originZ};
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            _pipeline.Dispatch(command, set, (kWidth + 7) / 8, (kHeight + 7) / 8, 1,
                               &push, sizeof(push));
        });

        std::vector<Hit> hits(kWidth * kHeight);
        std::memcpy(hits.data(), results.MappedData(),
                    static_cast<std::size_t>(description.size));
        return hits;
    }

  private:
    const VulkanContext& _context;
    VulkanAllocator& _allocator;
    ComputePipeline _pipeline;
    bool _ready = false;
};

std::uint32_t CountHits(const std::vector<Hit>& hits)
{
    std::uint32_t count = 0;
    for (const Hit& hit : hits) {
        if (hit.instance >= 0) ++count;
    }
    return count;
}

/// The hit at a normalised viewport coordinate, for pattern assertions.
const Hit& At(const std::vector<Hit>& hits, float u, float v)
{
    const auto x = static_cast<std::uint32_t>(u * (kWidth - 1));
    const auto y = static_cast<std::uint32_t>(v * (kHeight - 1));
    return hits[y * kWidth + x];
}

/// Every moment of the shutter is taken once, whatever their number, and the first
/// few are spread over all of it; and a posed scene is where its motion has it.
void TestTheShutterIsSpannedAndTheScenePosed()
{
    for (std::uint32_t poses = 1; poses <= 40; ++poses) {
        std::vector<int> taken(poses, 0);
        for (std::uint32_t pose = 0; pose < poses; ++pose) {
            const std::uint32_t moment = hdclaude::ShutterPose(pose, poses);
            CHECK(moment < poses);
            ++taken[moment < poses ? moment : 0];
        }
        CHECK(std::all_of(taken.begin(), taken.end(), [](int n) { return n == 1; }));
    }
    CHECK_EQ(hdclaude::ShutterPose(0, 32), std::uint32_t(0));
    CHECK_EQ(hdclaude::ShutterPose(1, 32), std::uint32_t(16));
    CHECK_EQ(hdclaude::ShutterPose(2, 32), std::uint32_t(8));

    hdclaude::Scene base;
    base.prototypes.resize(1);
    base.prototypes[0].positions = std::vector<float>{1.0f, 2.0f, 3.0f};
    // A point that turns back: 2 behind where the frame has it, there, and 1 behind.
    base.prototypes[0].motion = std::vector<float>{-2.0f, 0.0f, 4.0f, 0.0f, 0.0f,
                                                   0.0f,  -1.0f, 0.0f, 0.0f};
    base.prototypes[0].motionKeys = 3;
    base.instances.resize(2);
    CHECK(hdclaude::SceneMoves(base));
    // The second instance goes 0, 1, 4 along x at three times.
    std::vector<hdclaude::Transform3x4> keys(3);
    keys[1].m[3] = 1.0f;
    keys[2].m[3] = 4.0f;
    base.instanceMotions.push_back({1, 1, 3, keys.data(), nullptr});
    hdclaude::Scene posed = base;
    hdclaude::PoseScene(base, 0.75f, &posed);
    CHECK_NEAR(posed.prototypes[0].positions.data()[0], 0.5, 1.0e-6);
    CHECK_NEAR(posed.prototypes[0].positions.data()[2], 3.0, 1.0e-6);
    CHECK_NEAR(posed.instances[1].transform.m[3], 2.5, 1.0e-6);
    CHECK_NEAR(posed.instances[0].transform.m[3], 0.0, 1.0e-6);
    hdclaude::PoseScene(base, 0.25f, &posed);
    CHECK_NEAR(posed.prototypes[0].positions.data()[0], 0.0, 1.0e-6);
    CHECK_NEAR(posed.prototypes[0].positions.data()[2], 5.0, 1.0e-6);
    // From where it is now and not from the last pose.
    hdclaude::PoseScene(base, 0.5f, &posed);
    CHECK_NEAR(posed.prototypes[0].positions.data()[0], 1.0, 1.0e-6);
    CHECK_NEAR(posed.instances[1].transform.m[3], 1.0, 1.0e-6);
}

void TestSingleQuadIsHitEverywhere(Tracer& tracer, const VulkanContext& context,
                                   VulkanAllocator& allocator)
{
    Scene scene;
    scene.prototypes.push_back(MakeQuad("quad"));
    scene.instances.push_back({0, Transform3x4{}, 0, true});

    SceneAccelerator accelerator(context, allocator);
    accelerator.Update(scene);

    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastReusedCount(), std::uint32_t(0));
    CHECK(accelerator.Tlas().Valid());
    CHECK_EQ(accelerator.Tlas().InstanceCount(), std::uint32_t(1));

    // Viewport exactly covers the quad, so every ray must hit it.
    const std::vector<Hit> hits = tracer.Trace(accelerator.Tlas(), 0.99f, 5.0f);
    CHECK_EQ(CountHits(hits), kWidth * kHeight);

    // Distance from z = 5 to the plane at z = 0.
    const Hit& centre = At(hits, 0.5f, 0.5f);
    CHECK_EQ(centre.instance, 0);
    CHECK_NEAR(centre.distance / 65536.0, 5.0, 0.01);

    // Both triangles of the quad must be represented, or the index buffer was
    // uploaded wrong in a way a hit count alone would not reveal.
    bool sawFirst = false;
    bool sawSecond = false;
    for (const Hit& hit : hits) {
        if (hit.primitive == 0) sawFirst = true;
        if (hit.primitive == 1) sawSecond = true;
    }
    CHECK(sawFirst);
    CHECK(sawSecond);
}

void TestViewportLargerThanQuadMissesOutside(Tracer& tracer,
                                             const VulkanContext& context,
                                             VulkanAllocator& allocator)
{
    Scene scene;
    scene.prototypes.push_back(MakeQuad("quad"));
    scene.instances.push_back({0, Transform3x4{}, 0, true});

    SceneAccelerator accelerator(context, allocator);
    accelerator.Update(scene);

    // Viewport twice the quad's extent: the quad covers the centre quarter, so
    // roughly a quarter of rays hit. This is what catches a structure built at
    // the wrong scale, which a full-coverage test cannot.
    const std::vector<Hit> hits = tracer.Trace(accelerator.Tlas(), 2.0f, 5.0f);
    const double coverage =
        static_cast<double>(CountHits(hits)) / (kWidth * kHeight);
    CHECK_NEAR(coverage, 0.25, 0.03);

    CHECK(At(hits, 0.5f, 0.5f).instance == 0);
    CHECK(At(hits, 0.02f, 0.02f).instance == -1);
    CHECK(At(hits, 0.98f, 0.98f).instance == -1);
}

void TestInstanceTransformsArePlaced(Tracer& tracer, const VulkanContext& context,
                                     VulkanAllocator& allocator)
{
    // One prototype, two placements. Reuse must give them a single structure,
    // and the transforms must actually move them apart.
    Scene scene;
    scene.prototypes.push_back(MakeQuad("quad"));
    scene.instances.push_back({0, Translation(-2.0f, 0.0f, 0.0f), 0, true});
    scene.instances.push_back({0, Translation(2.0f, 0.0f, 0.0f), 1, true});

    SceneAccelerator accelerator(context, allocator);
    accelerator.Update(scene);

    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.Tlas().InstanceCount(), std::uint32_t(2));

    const std::vector<Hit> hits = tracer.Trace(accelerator.Tlas(), 4.0f, 5.0f);

    // Left instance at x = -2, right at x = +2, nothing at the centre. A
    // transposed or ignored transform puts both at the origin and fails here.
    CHECK_EQ(At(hits, 0.25f, 0.5f).instance, 0);
    CHECK_EQ(At(hits, 0.75f, 0.5f).instance, 1);
    CHECK_EQ(At(hits, 0.5f, 0.5f).instance, -1);
}

void TestIdenticalGeometryReusesOneStructure(const VulkanContext& context,
                                             VulkanAllocator& allocator)
{
    // Two prototypes with identical geometry and different names. Reuse follows
    // the fingerprint, so they must share one structure.
    Scene scene;
    scene.prototypes.push_back(MakeQuad("first"));
    scene.prototypes.push_back(MakeQuad("second"));
    scene.instances.push_back({0, Transform3x4{}, 0, true});
    scene.instances.push_back({1, Translation(3.0f, 0.0f, 0.0f), 0, true});

    SceneAccelerator accelerator(context, allocator);
    accelerator.Update(scene);

    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastReusedCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.Tlas().InstanceCount(), std::uint32_t(2));

    // Which material a triangle has is in a table of the scene's own, rebuilt
    // with it, and not in the structure: binding a subset to another material
    // builds nothing.
    scene.prototypes[0].triangleMaterials = {0, 1};
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(0));
    scene.prototypes[0].triangleMaterials = {1, 0};
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(0));
}

/// A deforming mesh keeps its structure and moves its bounds.
///
/// Two claims, and the second is the one that matters. The counters must say a
/// refit happened -- a refit that silently turns into a rebuild is a
/// performance defect with no trace in the image, which is the same reason the
/// reuse counters exist. And the refit must actually move the geometry: an
/// update that wrote new vertices but left the tree describing the old ones
/// would still report a hit, at the place the mesh used to be, and every
/// counter would look right.
void TestDeformationRefitsRatherThanRebuilds(Tracer& tracer,
                                             const VulkanContext& context,
                                             VulkanAllocator& allocator)
{
    Scene scene;
    scene.prototypes.push_back(MakeQuad("deforming"));
    scene.instances.push_back({0, Transform3x4{}, 0, true});

    SceneAccelerator accelerator(context, allocator);
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastRefitCount(), std::uint32_t(0));

    // The same mesh at a later moment: the vertices move, the topology does
    // not. Nothing holds an updatable structure for it yet -- the first build
    // had no evidence this geometry deforms -- so this rebuilds, and asks for
    // one, which is what makes the frame after it cheap.
    const auto shift = [&scene](float by) {
        for (std::size_t i = 0; i < scene.prototypes[0].positions.size(); i += 3) {
            scene.prototypes[0].positions.Mutable()[i] += by;
        }
    };

    shift(2.0f);
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastRefitCount(), std::uint32_t(0));

    // Moved again. Now there is an updatable structure of this topology, and
    // the tree is kept.
    shift(-2.0f);
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(0));
    CHECK_EQ(accelerator.LastRefitCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastReusedCount(), std::uint32_t(0));

    // Back at the origin, which is where the last shift put it. The view spans
    // x in [-4, 4], so the quad's own two units are around the middle.
    {
        const std::vector<Hit> hits = tracer.Trace(accelerator.Tlas(), 4.0f, 5.0f);
        CHECK_EQ(At(hits, 0.5f, 0.5f).instance, 0);
        CHECK_EQ(At(hits, 0.8f, 0.5f).instance, -1);
    }

    // And now the assertion the counters cannot make: refit once more, to a
    // place the quad has never been, and look. A tree still describing the old
    // bounds answers at 0.5 and misses at 0.75.
    shift(2.0f);
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastRefitCount(), std::uint32_t(1));
    {
        const std::vector<Hit> hits = tracer.Trace(accelerator.Tlas(), 4.0f, 5.0f);
        CHECK_EQ(At(hits, 0.75f, 0.5f).instance, 0);
        CHECK_EQ(At(hits, 0.5f, 0.5f).instance, -1);
    }

    // A topology change is not refittable and must rebuild: the tree partitions
    // primitives, and there is no sense in which a different set of them is the
    // same tree moved.
    scene.prototypes[0].indices = {0, 1, 2};
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastRefitCount(), std::uint32_t(0));

    std::printf("  deformation refits, and the refit moves the geometry\n");
}

void TestUnchangedSceneRebuildsNothing(const VulkanContext& context,
                                       VulkanAllocator& allocator)
{
    Scene scene;
    scene.prototypes.push_back(MakeQuad("a"));
    MeshPrototype other = MakeQuad("b");
    other.positions.Mutable()[0] = -1.5f;  // genuinely different geometry
    scene.prototypes.push_back(other);
    scene.instances.push_back({0, Transform3x4{}, 0, true});
    scene.instances.push_back({1, Translation(3.0f, 0.0f, 0.0f), 0, true});

    SceneAccelerator accelerator(context, allocator);
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(2));

    // Republishing the same scene must rebuild nothing. Reuse that silently
    // fails is a performance defect invisible in an image, so it is asserted
    // rather than assumed (docs/lessons-from-hdcodex.md R7).
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(0));
    CHECK_EQ(accelerator.LastReusedCount(), std::uint32_t(2));

    // Moving an instance is not a geometry change: still no BLAS rebuild.
    scene.instances[1].transform = Translation(5.0f, 1.0f, 0.0f);
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(0));
    CHECK_EQ(accelerator.LastReusedCount(), std::uint32_t(2));

    // Changing a vertex is, and must rebuild exactly the one prototype.
    scene.prototypes[1].positions.Mutable()[1] = -1.25f;
    accelerator.Update(scene);
    CHECK_EQ(accelerator.LastBuiltCount(), std::uint32_t(1));
    CHECK_EQ(accelerator.LastReusedCount(), std::uint32_t(1));
}

void TestAMapsSkyIsItsSkyWhicheverRowIsFirst()
{
    // A sky of 1 over a ground of 0.25: pi on an upward-facing surface, and a
    // quarter of that on one facing down. The same picture stored bottom row
    // first and top row first, which is how OpenEXR and DDS files are read.
    constexpr std::uint32_t kMapWidth = 64;
    constexpr std::uint32_t kMapHeight = 32;
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (const bool topDown : {false, true}) {
        TextureImage map;
        map.width = kMapWidth;
        map.height = kMapHeight;
        map.format = TexelFormat::Rgba32Sfloat;
        map.topDown = topDown;
        std::vector<float> texels;
        for (std::uint32_t y = 0; y < kMapHeight; ++y) {
            const bool sky = (y < kMapHeight / 2) == topDown;
            for (std::uint32_t x = 0; x < kMapWidth; ++x) {
                const float value = sky ? 1.0f : 0.25f;
                texels.insert(texels.end(), {value, value, value, 1.0f});
            }
        }
        map.texels.resize(texels.size() * sizeof(float));
        std::memcpy(map.texels.data(), texels.data(), map.texels.size());

        const double up[3] = {0.0, 1.0, 0.0};
        const double down[3] = {0.0, -1.0, 0.0};
        double sky[3];
        double ground[3];
        EnvironmentUpperHemisphereIrradiance(map, identity, up, sky);
        EnvironmentUpperHemisphereIrradiance(map, identity, down, ground);
        std::printf("  map stored %s row first: %.4f from its sky, %.4f from its "
                    "ground\n",
                    topDown ? "top" : "bottom", sky[1], ground[1]);
        CHECK_NEAR(sky[1], 3.14159265, 0.01);
        CHECK_NEAR(ground[1], 0.25 * 3.14159265, 0.0025);
    }
}

void TestOpacityClassIsPartOfIdentity()
{
    // A structure built for opaque geometry uses different build flags and
    // cannot be reused for cut-out geometry, so the opacity class has to be
    // part of the fingerprint.
    MeshPrototype opaque = MakeQuad("q");
    MeshPrototype cutout = MakeQuad("q");
    cutout.opacity = OpacityClass::Cutout;
    CHECK(opaque.Fingerprint() != cutout.Fingerprint());

    // A rename is not a geometry change.
    MeshPrototype renamed = MakeQuad("different name");
    CHECK_EQ(opaque.Fingerprint(), renamed.Fingerprint());
}

/// A placement hidden from a kind of ray loses both bits of that kind's pair
/// and nothing else (scene.h, InstanceMask).
///
/// Each kind of ray asks for its own pair when no cull volume affects it
/// (path_state.glsl): camera rays the primary bits, indirect rays the
/// secondary ones, shadow rays the shadow ones. So a mask that kept one bit of
/// a hidden kind's pair would leave the placement in that kind's rays, and one
/// that cleared a bit of another kind's pair would hide it from rays it was
/// not hidden from; either shows here, for every combination of hidden kinds
/// and of regular and exception placements.
void TestInstanceMaskHidesEachKindOfRay()
{
    const std::uint8_t camera =
        kInstanceMaskPrimary | kInstanceMaskPrimaryException;
    const std::uint8_t indirect =
        kInstanceMaskSecondary | kInstanceMaskSecondaryException;
    const std::uint8_t shadow =
        kInstanceMaskShadow | kInstanceMaskShadowException;

    // The pairs are disjoint from each other and from the fog's bit.
    CHECK_EQ(camera & indirect, 0);
    CHECK_EQ((camera | indirect) & shadow, 0);
    CHECK_EQ((camera | indirect | shadow) & kInstanceMaskFog, 0);

    // With no volume, every placement is regular for every kind.
    CHECK_EQ(static_cast<int>(InstanceMask(0u, 0u, 0u, kRayAll)),
             static_cast<int>(kInstanceMaskPrimary | kInstanceMaskSecondary |
                              kInstanceMaskShadow));

    // Shadow rays are culled by the volumes that cull secondary rays, so a
    // placement that is an exception for one is an exception for the other.
    CHECK_EQ(static_cast<int>(CullInstanceMask(0u, 0u, 1u) & shadow),
             static_cast<int>(kInstanceMaskShadowException));
    CHECK_EQ(static_cast<int>(CullInstanceMask(1u, 0u, 1u) & shadow),
             static_cast<int>(kInstanceMaskShadow));

    const std::uint32_t links[] = {0u, 1u, 2u, 3u};
    for (std::uint32_t cullLinks : links) {
        for (std::uint32_t primary = 0u; primary < 4u; ++primary) {
            for (std::uint32_t secondary = 0u; secondary < 4u; ++secondary) {
                const std::uint8_t full =
                    CullInstanceMask(cullLinks, primary, secondary);
                CHECK_EQ(static_cast<int>(InstanceMask(cullLinks, primary,
                                                       secondary, kRayAll)),
                         static_cast<int>(full));
                for (std::uint8_t kinds = 0; kinds <= kRayAll; ++kinds) {
                    const std::uint8_t mask =
                        InstanceMask(cullLinks, primary, secondary, kinds);
                    CHECK_EQ(mask & camera,
                             (kinds & kRayCamera) ? full & camera : 0);
                    CHECK_EQ(mask & indirect,
                             (kinds & kRayIndirect) ? full & indirect : 0);
                    CHECK_EQ(mask & shadow,
                             (kinds & kRayShadow) ? full & shadow : 0);
                    CHECK_EQ(mask & kInstanceMaskFog, 0);
                }
            }
        }
    }
}

/// Direction of an interleaved xyz entry, or the zero vector.
std::array<float, 3> Direction(const std::vector<float>& values,
                               std::size_t index)
{
    const float x = values[index * 3 + 0];
    const float y = values[index * 3 + 1];
    const float z = values[index * 3 + 2];
    const float length = std::sqrt(x * x + y * y + z * z);
    if (!(length > 0.0f)) {
        return {0.0f, 0.0f, 0.0f};
    }
    return {x / length, y / length, z / length};
}

bool NearlyEqual(const std::array<float, 3>& value,
                 const std::array<float, 3>& expected, float tolerance = 1.0e-5f)
{
    return std::fabs(value[0] - expected[0]) <= tolerance &&
           std::fabs(value[1] - expected[1]) <= tolerance &&
           std::fabs(value[2] - expected[2]) <= tolerance;
}

/// A large mesh's frames are made in parts, on many threads. Each vertex must
/// have, to the last bit, what it has in a mesh of nothing but its own triangles,
/// which is too small for more than one part.
void TestALargeMeshHasTheFramesOfItsParts()
{
    constexpr std::uint32_t kSide = 500;
    MeshPrototype grid;
    std::vector<float> positions, uvs;
    std::vector<std::uint32_t> indices;
    for (std::uint32_t y = 0; y < kSide; ++y) {
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const float u = static_cast<float>(x) / kSide;
            const float v = static_cast<float>(y) / kSide;
            positions.insert(positions.end(),
                             {u, v, 0.1f * std::sin(31.0f * u) * std::cos(17.0f * v)});
            uvs.insert(uvs.end(), {u * u + 0.1f * v, v});
        }
    }
    // Strewn, so that a vertex's triangles are far apart in the list.
    const std::uint32_t cells = (kSide - 1) * (kSide - 1);
    for (std::uint32_t c = 0; c < cells; ++c) {
        const std::uint32_t cell =
            static_cast<std::uint32_t>((std::uint64_t{c} * 7919u) % cells);
        const std::uint32_t at = cell / (kSide - 1) * kSide + cell % (kSide - 1);
        indices.insert(indices.end(), {at, at + 1, at + kSide, at + 1,
                                       at + kSide + 1, at + kSide});
    }
    grid.positions = positions;
    grid.indices = indices;
    grid.uvs = uvs;
    const VertexFrames whole = ComputeVertexFrames(grid);
    const VertexFrames normals = ComputeVertexFrames(grid, true);
    CHECK(normals.normals == whole.normals);
    CHECK(normals.dpdu.empty() && normals.dpdv.empty() && normals.uvs.empty());

    std::vector<std::vector<std::uint32_t>> around(kSide * kSide);
    for (std::size_t i = 0; i < indices.size(); ++i) {
        around[indices[i]].push_back(static_cast<std::uint32_t>(i / 3));
    }
    std::size_t different = 0;
    for (std::uint32_t vertex = 0; vertex < kSide * kSide; vertex += 13) {
        MeshPrototype small;
        std::vector<float> p, t;
        std::vector<std::uint32_t> list;
        std::size_t own = 0;
        for (const std::uint32_t triangle : around[vertex]) {
            for (std::size_t c = 0; c < 3; ++c) {
                const std::uint32_t from = indices[triangle * 3 + c];
                // Its own corners are one vertex, the others each their own.
                if (from == vertex && !list.empty() && own != 0) {
                    list.push_back(static_cast<std::uint32_t>(own - 1));
                    continue;
                }
                list.push_back(static_cast<std::uint32_t>(p.size() / 3));
                p.insert(p.end(), positions.begin() + from * 3,
                         positions.begin() + from * 3 + 3);
                t.insert(t.end(), uvs.begin() + from * 2, uvs.begin() + from * 2 + 2);
                if (from == vertex) {
                    own = p.size() / 3;
                }
            }
        }
        small.positions = p;
        small.uvs = t;
        small.indices = list;
        const VertexFrames frames = ComputeVertexFrames(small);
        for (std::size_t c = 0; c < 3; ++c) {
            different += frames.normals[(own - 1) * 3 + c] != whole.normals[vertex * 3 + c];
            different += frames.dpdu[(own - 1) * 3 + c] != whole.dpdu[vertex * 3 + c];
            different += frames.dpdv[(own - 1) * 3 + c] != whole.dpdv[vertex * 3 + c];
        }
        different += frames.uvs[(own - 1) * 2] != whole.uvs[vertex * 2];
    }
    CHECK(different == 0);
}

/// The frame at a vertex is the surface around it, not the surface of one of
/// its triangles.
///
/// Displacement moves a vertex, and a vertex belongs to every triangle that
/// shares it. Answering per triangle would move the same vertex to several
/// places and open the mesh along every edge, so the frame is accumulated and
/// the answers here are closed forms a quad can be checked against exactly.
void TestVertexFramesAreTheSurfaceAtEachVertex()
{
    // The quad spans [-1, 1] in x and y, so a texture coordinate running 0 to
    // 1 across it makes dP/du exactly (2, 0, 0) and dP/dv exactly (0, 2, 0) --
    // the same value on both triangles, so the accumulation cannot hide a
    // wrong one behind a right one.
    {
        MeshPrototype quad = MakeQuad("frames");
        quad.uvs = {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};

        const VertexFrames frames = ComputeVertexFrames(quad);
        CHECK_EQ(frames.VertexCount(), quad.VertexCount());
        CHECK_EQ(frames.uvs.size(), quad.uvs.size());
        for (std::size_t v = 0; v < frames.VertexCount(); ++v) {
            CHECK(NearlyEqual(Direction(frames.normals, v), {0.0f, 0.0f, 1.0f}));
            CHECK(NearlyEqual(Direction(frames.dpdu, v), {1.0f, 0.0f, 0.0f}));
            CHECK(NearlyEqual(Direction(frames.dpdv, v), {0.0f, 1.0f, 0.0f}));
        }
        std::printf("  vertex frames: dP/du along +x, dP/dv along +y\n");
    }

    // A mirrored UV island runs u the other way, which is how half of a
    // symmetric asset is normally laid out. The derivative has to turn with
    // it: a frame that did not would displace the two halves of such an asset
    // in opposite directions.
    {
        MeshPrototype quad = MakeQuad("mirrored");
        quad.uvs = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};

        const VertexFrames frames = ComputeVertexFrames(quad);
        for (std::size_t v = 0; v < frames.VertexCount(); ++v) {
            CHECK(NearlyEqual(Direction(frames.dpdu, v), {-1.0f, 0.0f, 0.0f}));
            CHECK(NearlyEqual(Direction(frames.dpdv, v), {0.0f, 1.0f, 0.0f}));
        }
    }

    // No coordinates at all: the parameterisation is the triangle's own
    // barycentrics, the same fallback the shade kernel takes, so a frame still
    // exists and still lies in the surface.
    {
        const MeshPrototype quad = MakeQuad("no uvs");
        const VertexFrames frames = ComputeVertexFrames(quad);
        CHECK(frames.uvs.empty());
        for (std::size_t v = 0; v < frames.VertexCount(); ++v) {
            const std::array<float, 3> dpdu = Direction(frames.dpdu, v);
            const std::array<float, 3> dpdv = Direction(frames.dpdv, v);
            CHECK(!NearlyEqual(dpdu, {0.0f, 0.0f, 0.0f}));
            CHECK(!NearlyEqual(dpdv, {0.0f, 0.0f, 0.0f}));
            // In the surface: the quad is flat in z, so nothing in its
            // parameterisation may point out of the plane.
            CHECK(std::fabs(dpdu[2]) <= 1.0e-5f);
            CHECK(std::fabs(dpdv[2]) <= 1.0e-5f);
        }
    }

    // A UV seam authors two coordinates at one vertex. Their mean is a
    // coordinate that appears nowhere on the surface -- u = 0 and u = 1 average
    // to the middle of the map -- so the first authored one is kept instead.
    {
        MeshPrototype quad = MakeQuad("seam");
        quad.uvsPerCorner = true;
        quad.uvs = {
            // Triangle 0: vertices 0, 1, 2 at the right-hand end of the map.
            1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f,
            // Triangle 1: vertices 0, 2, 3, the same two vertices at the left.
            0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f,
        };

        const VertexFrames frames = ComputeVertexFrames(quad);
        CHECK_EQ(frames.uvs.size(), quad.VertexCount() * 2);
        // Vertex 0 is authored 1.0 by the first triangle and 0.0 by the
        // second. The first wins, and 0.5 -- which is what an average would
        // give -- appears nowhere.
        CHECK(std::fabs(frames.uvs[0] - 1.0f) <= 1.0e-5f);
        // Vertex 3 is only in the second triangle and keeps its own.
        CHECK(std::fabs(frames.uvs[3 * 2 + 0] - 0.0f) <= 1.0e-5f);
    }

    // Face-varying normals: a crease authors two normals at one vertex, and a
    // vertex can only be displaced in one direction. The sum of the two is the
    // only direction that keeps both faces attached to it.
    {
        MeshPrototype quad = MakeQuad("crease");
        quad.normalsPerCorner = true;
        quad.normals = {
            // Triangle 0 faces +z.
            0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
            // Triangle 1 faces +x, which is what a hard edge looks like.
            1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
        };

        const VertexFrames frames = ComputeVertexFrames(quad);
        // Vertex 1 belongs to the first triangle alone and keeps +z; vertex 3
        // belongs to the second alone and keeps +x; vertex 0 is in both and
        // takes the direction between them, the two triangles having equal
        // area.
        const float root = 1.0f / std::sqrt(2.0f);
        CHECK(NearlyEqual(Direction(frames.normals, 1), {0.0f, 0.0f, 1.0f}));
        CHECK(NearlyEqual(Direction(frames.normals, 3), {1.0f, 0.0f, 0.0f}));
        CHECK(NearlyEqual(Direction(frames.normals, 0), {root, 0.0f, root}));
    }

    // A curve prototype has no surface parameterisation, and displacing one is
    // a different question. It answers with nothing rather than with zeros.
    {
        MeshPrototype curve;
        curve.debugName = "curve";
        curve.segments = {0.0f, 0.0f, 0.0f, 0.1f, 0.0f,
                          0.0f, 1.0f, 0.0f, 0.1f, 1.0f};
        const VertexFrames frames = ComputeVertexFrames(curve);
        CHECK(frames.Empty());
    }
}

}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::printf("hdClaudeGeometryTests\n");

    TestAMapsSkyIsItsSkyWhicheverRowIsFirst();
    TestOpacityClassIsPartOfIdentity();
    TestVertexFramesAreTheSurfaceAtEachVertex();
    TestALargeMeshHasTheFramesOfItsParts();
    TestInstanceMaskHidesEachKindOfRay();
    TestTheShutterIsSpannedAndTheScenePosed();

    std::unique_ptr<VulkanContext> context;
    try {
        VulkanContextOptions options;
        options.enableValidation = true;
        context = std::make_unique<VulkanContext>(options);
    } catch (const VulkanError& error) {
        std::printf("SKIP: no usable Vulkan device (%s)\n", error.what());
        return hdclaude_test::kSkipReturnCode;
    }
    if (!context->ValidationEnabled()) {
        std::fprintf(stderr,
                     "FAIL: validation layer unavailable; see docs/building.md\n");
        return 1;
    }

    // Core validation alone is not the gate. Synchronisation validation is what
    // reports a buffer one kernel writes that the next cannot yet see, and it
    // can be off with the layer present, so a clean count would say nothing.
    if (!context->SynchronisationValidationEnabled()) {
        std::fprintf(stderr,
                     "FAIL: the validation layer is running without "
                     "synchronisation validation (it lacks "
                     "VK_EXT_layer_settings), so the validation gate would "
                     "pass without checking kernel hazards; see "
                     "docs/building.md\n");
        return 1;
    }

    const GlslCompiler compiler;
    {
        VulkanAllocator allocator(*context);
        Tracer tracer(*context, allocator, compiler);
        CHECK(tracer.Ready());
        if (tracer.Ready()) {
            TestSingleQuadIsHitEverywhere(tracer, *context, allocator);
            TestViewportLargerThanQuadMissesOutside(tracer, *context, allocator);
            TestInstanceTransformsArePlaced(tracer, *context, allocator);
            TestDeformationRefitsRatherThanRebuilds(tracer, *context, allocator);
        }
        TestIdenticalGeometryReusesOneStructure(*context, allocator);
        TestUnchangedSceneRebuildsNothing(*context, allocator);

        const std::uint64_t errors = context->ValidationErrorCount();
        if (errors != 0) {
            std::fprintf(stderr, "FAIL: %llu validation error(s). Last: %s\n",
                         static_cast<unsigned long long>(errors),
                         context->LastValidationError().c_str());
        }
        CHECK_EQ(errors, std::uint64_t(0));
    }

    return hdclaude_test::Summarize("hdClaudeGeometryTests");
}
