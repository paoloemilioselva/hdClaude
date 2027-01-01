#include "hdclaude/gpu/path_tracer.h"

#include "hdclaude/core/hash.h"
#include "hdclaude/core/shader_cache.h"
#include "hdclaude/gpu/vertex_frames.h"

#include "hdclaude/gpu/environment_distribution.h"
#include "hdclaude/gpu/frame_limits.h"
#include "hdclaude/core/environment.h"
#include "hdclaude/core/downsample.h"
#include "hdclaude/core/progress.h"
#include "hdclaude/core/spectrum.h"
#include "hdclaude/core/texture_compression.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <thread>
#include <unordered_set>

namespace hdclaude {
namespace {

/// Whether a half float, as bits, is finite.
bool FiniteHalf(std::uint16_t bits) { return (bits & 0x7C00u) != 0x7C00u; }

/// Whether it is below zero; negative zero is zero.
bool NegativeHalf(std::uint16_t bits)
{
    return (bits & 0x8000u) != 0 && (bits & 0x7FFFu) != 0;
}

/// The eight-bit form of a sixteen-bit image, rounded.
TextureImage NarrowedToBytes(const TextureImage& image)
{
    TextureImage narrow;
    narrow.width = image.width;
    narrow.height = image.height;
    narrow.topDown = image.topDown;
    narrow.signedNormal = image.signedNormal;
    narrow.alphaRead = image.alphaRead;
    narrow.displaces = image.displaces;
    narrow.debugName = image.debugName;
    narrow.format =
        TexelWithChannels(TexelFormat::Rgba8Unorm, TexelChannels(image.format));
    narrow.texels.resize(image.texels.size() / 2);
    for (std::size_t i = 0; i < narrow.texels.size(); ++i) {
        std::uint16_t value = 0;
        std::memcpy(&value, image.texels.data() + i * 2, sizeof(value));
        narrow.texels[i] =
            static_cast<std::uint8_t>((value * 255u + 32767u) / 65535u);
    }
    return narrow;
}

/// `image` block-compressed into `compressed`, or false when its format or its
/// values have no block form (see PathTracer::SetTextureCompression), with
/// `reason` saying which.
bool CompressTexture(const TextureImage& image, TextureImage* compressed,
                     const char** reason)
{
    *reason = nullptr;
    if (TexelIsUnorm16(image.format)) {
        // The block forms for integers hold eight bits. Kept at sixteen, a
        // roughness map would take four times what it takes compressed.
        return CompressTexture(NarrowedToBytes(image), compressed, reason);
    }
    const std::size_t texels = static_cast<std::size_t>(image.width) * image.height;
    const std::uint8_t* bytes = image.texels.data();
    BlockEncoding encoding = BlockEncoding::Bc7;
    TexelFormat format = TexelFormat::Bc7Unorm;
    std::vector<std::uint8_t> widened;
    std::vector<std::uint16_t> rgb;
    const void* source = bytes;

    switch (image.format) {
        case TexelFormat::R8Unorm:
            encoding = BlockEncoding::Bc4;
            format = TexelFormat::Bc4Unorm;
            break;
        case TexelFormat::Rg8Unorm:
            encoding = BlockEncoding::Bc5;
            format = TexelFormat::Bc5Unorm;
            break;
        case TexelFormat::Rgba8Unorm:
        case TexelFormat::Rgba8Srgb:
            format = image.format == TexelFormat::Rgba8Srgb ? TexelFormat::Bc7Srgb
                                                            : TexelFormat::Bc7Unorm;
            break;
        case TexelFormat::R8Srgb:
        case TexelFormat::Rg8Srgb: {
            // BC4 and BC5 have no sRGB form, so these go to BC7_SRGB, written
            // as the four channels the image view would have shown.
            const bool two = image.format == TexelFormat::Rg8Srgb;
            widened.resize(texels * 4);
            for (std::size_t i = 0; i < texels; ++i) {
                const std::uint8_t r = bytes[two ? i * 2 : i];
                widened[i * 4 + 0] = r;
                widened[i * 4 + 1] = two ? bytes[i * 2 + 1] : r;
                widened[i * 4 + 2] = two ? 0 : r;
                widened[i * 4 + 3] = 255;
            }
            source = widened.data();
            format = TexelFormat::Bc7Srgb;
            break;
        }
        case TexelFormat::R16Sfloat:
        case TexelFormat::Rg16Sfloat:
        case TexelFormat::Rgba16Sfloat: {
            const std::uint32_t channels = TexelChannels(image.format);
            const auto* halves = reinterpret_cast<const std::uint16_t*>(bytes);
            rgb.resize(texels * 3);
            bool negative = false;
            for (std::size_t i = 0; i < texels; ++i) {
                std::uint16_t value[3];
                for (std::uint32_t c = 0; c < 3; ++c) {
                    if (channels == 1) {
                        value[c] = halves[i];
                    } else if (channels == 2) {
                        value[c] = c < 2 ? halves[i * 2 + c] : 0;
                    } else {
                        value[c] = halves[i * 4 + c];
                    }
                    if (!FiniteHalf(value[c])) {
                        *reason = "it holds an infinity or a NaN";
                        return false;
                    }
                    negative = negative || NegativeHalf(value[c]);
                    rgb[i * 3 + c] = (value[c] & 0x7FFFu) == 0 ? 0 : value[c];
                }
                // BC6H has no alpha: an image whose alpha is not one keeps it,
                // unless no material reads it.
                if (channels == 4 && image.alphaRead && halves[i * 4 + 3] != 0x3C00u) {
                    *reason = "its alpha is not one everywhere, and BC6H has none";
                    return false;
                }
            }
            // Unsigned unless something is below zero: the signed form keeps
            // one bit less magnitude, so it is used only where it is needed.
            source = rgb.data();
            encoding = negative ? BlockEncoding::Bc6hSigned : BlockEncoding::Bc6h;
            format = negative ? TexelFormat::Bc6hSfloat : TexelFormat::Bc6hUfloat;
            break;
        }
        default:
            *reason = "its format has no block form";
            return false;
    }

    compressed->width = image.width;
    compressed->height = image.height;
    compressed->format = format;
    compressed->debugName = image.debugName;
    compressed->alphaRead = image.alphaRead;
    // How the texels are to be read survives their encoding: the blocks keep
    // the rows in the order they were given. Dropping `topDown` here sampled
    // every top-row-first image hdClaude compressed itself upside down -- a
    // DDS decoded on the host, an OpenEXR read directly -- which showed as
    // Stirling's licence plate reading its blank half.
    compressed->topDown = image.topDown;
    compressed->signedNormal = image.signedNormal;
    compressed->texels = EncodeBlocks(encoding, source, image.width, image.height);
    return compressed->Valid();
}

/// Runs `prepare(i)` for every i below `count` on worker threads, and
/// `consume(i)` for each on this thread, strictly in order, as soon as it has
/// been prepared. The GPU layer has no task scheduler of its own and must not
/// depend on OpenUSD's, so it starts its own threads.
///
/// The workers run ahead of the consumer by at most `window` items, and stop
/// taking new ones while the items prepared and not yet consumed hold
/// `byteCap` bytes or more -- `prepare` returns what its item holds. Items
/// are taken in order, so the one the consumer waits for is always taken
/// before any after it, and the caps cannot deadlock: what they hold back is
/// only ever items past the one being waited for.
///
/// An exception from `prepare` is rethrown here when its item's turn comes;
/// one from `consume` stops the workers. Either way every thread is joined
/// before this returns.
template <typename Prepare, typename Consume>
void PrepareAhead(std::size_t count, std::size_t window, std::uint64_t byteCap,
                  Prepare&& prepare, Consume&& consume)
{
    if (count == 0) {
        return;
    }
    window = std::max<std::size_t>(1, window);
    byteCap = std::max<std::uint64_t>(1, byteCap);
    std::mutex mutex;
    std::condition_variable workReady;
    std::condition_variable itemReady;
    std::size_t taken = 0;
    std::size_t consumed = 0;
    std::uint64_t held = 0;
    bool stop = false;
    std::vector<std::uint64_t> bytes(count, 0);
    std::vector<std::uint8_t> ready(count, 0);
    std::vector<std::exception_ptr> errors(count);

    const auto work = [&] {
        for (;;) {
            std::size_t i = 0;
            {
                std::unique_lock<std::mutex> lock(mutex);
                workReady.wait(lock, [&] {
                    return stop || taken >= count ||
                           (taken < consumed + window && held < byteCap);
                });
                if (stop || taken >= count) {
                    return;
                }
                i = taken++;
            }
            std::uint64_t itemBytes = 0;
            std::exception_ptr error;
            try {
                itemBytes = prepare(i);
            } catch (...) {
                error = std::current_exception();
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                bytes[i] = itemBytes;
                errors[i] = error;
                ready[i] = 1;
                held += itemBytes;
            }
            itemReady.notify_all();
        }
    };

    std::vector<std::thread> threads;
    const auto stopAll = [&] {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stop = true;
        }
        workReady.notify_all();
        for (std::thread& thread : threads) {
            thread.join();
        }
    };
    try {
        const std::size_t workers = std::min<std::size_t>(
            count, std::max(1u, std::thread::hardware_concurrency()));
        threads.reserve(workers);
        for (std::size_t t = 0; t < workers; ++t) {
            threads.emplace_back(work);
        }
        for (std::size_t i = 0; i < count; ++i) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                itemReady.wait(lock, [&] { return ready[i] != 0; });
                if (errors[i]) {
                    std::rethrow_exception(errors[i]);
                }
            }
            consume(i);
            {
                std::lock_guard<std::mutex> lock(mutex);
                held -= bytes[i];
                consumed = i + 1;
            }
            workReady.notify_all();
        }
    } catch (...) {
        stopAll();
        throw;
    }
    stopAll();
}

/// How many bytes of decoded textures may wait for their upload at once.
/// HDCLAUDE_TEXTURE_DECODE_AHEAD_MB sets it; 2 GB by default, which keeps
/// every core decoding on a scene of 4K maps without the host holding more
/// than a sliver of the scene. One image larger than this still loads: the
/// cap stops further decodes, never the one being waited for.
std::uint64_t DecodeAheadBytes()
{
    std::uint64_t megabytes = 2048;
    const std::string configured =
        EnvironmentValue("HDCLAUDE_TEXTURE_DECODE_AHEAD_MB");
    if (!configured.empty()) {
        try {
            const long long value = std::stoll(configured);
            if (value > 0) {
                megabytes = static_cast<std::uint64_t>(value);
            }
        } catch (const std::exception&) {
            // Unreadable: the default stands.
        }
    }
    return megabytes << 20;
}

/// What decides whether a pipeline built from one SPIR-V binary can stand in
/// for one built from another: the binary itself, hashed.
std::uint64_t SpirvKey(const std::vector<std::uint32_t>& spirv)
{
    std::uint64_t hash = 1469598103934665603ull;   // FNV-1a, a word at a time
    for (const std::uint32_t word : spirv) {
        hash = (hash ^ word) * 1099511628211ull;
    }
    return HashCombine(hash, spirv.size());
}

/// How many pipelines the driver compiles at once. HDCLAUDE_PIPELINE_THREADS
/// lowers it: each compile of a large material holds its own working memory in
/// the driver, and a machine short of host memory may want fewer of them.
std::size_t PipelineThreads()
{
    std::size_t threads = std::max(1u, std::thread::hardware_concurrency());
    const std::string configured = EnvironmentValue("HDCLAUDE_PIPELINE_THREADS");
    if (!configured.empty()) {
        try {
            const long long value = std::stoll(configured);
            if (value > 0) {
                threads = static_cast<std::size_t>(value);
            }
        } catch (const std::exception&) {
            // Unreadable: the default stands.
        }
    }
    return threads;
}

/// Compute pipelines compiled on worker threads while the caller goes on with
/// something else.
///
/// The driver's compile is the slow part of publishing a scene of many
/// materials: seconds each for a large material on NVIDIA's driver, and a
/// production scene of 289 materials sat in it for a quarter of an hour, one
/// pipeline at a time on the render thread. Each compile is independent, and
/// vkCreateComputePipelines may be called from many threads at once -- the
/// pipeline cache they share is internally synchronised, as it was created
/// without VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT -- so they run
/// side by side. SetScene starts them before the textures are uploaded, so the
/// two overlap: the upload waits on the disk, the compiles on the CPU.
///
/// Every output is written by one worker and read only after Finish, so the
/// pipelines themselves need no locking. Destroying the builds without Finish
/// -- an exception on the caller's side -- stops at the jobs in flight and
/// joins.
class PipelineBuilds {
  public:
    struct Job {
        const std::vector<std::uint32_t>* spirv = nullptr;
        std::uint32_t pushBytes = 0;
        std::string name;
        ComputePipeline* out = nullptr;
        /// Which total the compile time is added to.
        double* milliseconds = nullptr;
    };

    PipelineBuilds(const VulkanContext& context,
                   const std::vector<BindingDescription>& bindings,
                   std::vector<Job> jobs)
        : _context(context),
          _bindings(bindings),
          _jobs(std::move(jobs)),
          _elapsed(_jobs.size(), 0.0),
          _progress("pipelines", _jobs.size())
    {
        const std::size_t workers =
            std::min<std::size_t>(_jobs.size(), PipelineThreads());
        _threads.reserve(workers);
        for (std::size_t t = 0; t < workers; ++t) {
            _threads.emplace_back([this] { Run(); });
        }
    }

    ~PipelineBuilds()
    {
        _stop.store(true);
        Join();
    }

    PipelineBuilds(const PipelineBuilds&) = delete;
    PipelineBuilds& operator=(const PipelineBuilds&) = delete;

    std::size_t Count() const { return _jobs.size(); }

    /// Help with whatever is left, wait for the rest, add each job's time to
    /// its total, and rethrow the first failure.
    void Finish()
    {
        Run();
        Join();
        _progress.Finish();
        if (_error) {
            std::rethrow_exception(_error);
        }
        for (std::size_t i = 0; i < _jobs.size(); ++i) {
            if (_jobs[i].milliseconds != nullptr) {
                *_jobs[i].milliseconds += _elapsed[i];
            }
        }
    }

  private:
    void Run()
    {
        for (std::size_t i = _next.fetch_add(1); i < _jobs.size() && !_stop.load();
             i = _next.fetch_add(1)) {
            const Job& job = _jobs[i];
            const auto start = std::chrono::steady_clock::now();
            try {
                *job.out = ComputePipeline(_context, *job.spirv, _bindings,
                                           job.pushBytes, job.name);
            } catch (...) {
                std::lock_guard<std::mutex> lock(_errorMutex);
                if (!_error) {
                    _error = std::current_exception();
                }
                _stop.store(true);
            }
            _elapsed[i] = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - start)
                              .count();
            _progress.Advance();
        }
    }

    void Join()
    {
        for (std::thread& thread : _threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    const VulkanContext& _context;
    const std::vector<BindingDescription> _bindings;
    std::vector<Job> _jobs;
    std::vector<double> _elapsed;
    Progress _progress;
    std::atomic<std::size_t> _next{0};
    std::atomic<bool> _stop{false};
    std::mutex _errorMutex;
    std::exception_ptr _error;
    std::vector<std::thread> _threads;
};

/// The `material` TextureBindingsFor takes for the traversal kernels, which
/// sample the opacity library's images rather than any one material's.
constexpr int kTraversalTextures = -2;

/// Descriptor bindings, matching shaders/path_state.glsl. Declared once and
/// shared by every kernel, so the layouts cannot disagree and a set written for
/// one pipeline is valid for another.
std::vector<BindingDescription> KernelBindings()
{
    auto storage = [](std::uint32_t binding, const char* name) {
        BindingDescription description;
        description.binding = binding;
        description.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        description.debugName = name;
        return description;
    };

    std::vector<BindingDescription> bindings;
    BindingDescription uniform;
    uniform.binding = 0;
    uniform.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    uniform.debugName = "frame";
    bindings.push_back(uniform);

    bindings.push_back(storage(1, "pathOrigin"));
    bindings.push_back(storage(2, "pathDirection"));
    bindings.push_back(storage(3, "pathThroughput"));
    bindings.push_back(storage(4, "pathRadiance"));
    bindings.push_back(storage(5, "pathPixel"));
    bindings.push_back(storage(6, "pathRng"));
    bindings.push_back(storage(7, "hits"));
    bindings.push_back(storage(8, "counters"));
    bindings.push_back(storage(9, "activeQueue"));
    bindings.push_back(storage(10, "nextActiveQueue"));
    bindings.push_back(storage(11, "shadowRays"));
    bindings.push_back(storage(12, "accumulation"));

    BindingDescription tlas;
    tlas.binding = 13;
    tlas.type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    tlas.debugName = "sceneTlas";
    bindings.push_back(tlas);

    bindings.push_back(storage(14, "instances"));
    bindings.push_back(storage(15, "lights"));

    // The shared texture array. Every kernel carries the binding because every
    // kernel shares one descriptor set layout, even though only `shade` reads
    // it; a layout that varied per kernel would mean a descriptor set per
    // kernel rather than one written identically for all of them.
    BindingDescription textures;
    textures.binding = 16;
    textures.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    textures.count = kTextureCapacity;
    textures.debugName = "hdclaude_textures";
    bindings.push_back(textures);

    // The dome light's environment map, as its own sampler. The environment
    // kernel has no generated material in front of it, so it has no texture
    // array to index into.
    BindingDescription dome;
    dome.binding = 17;
    dome.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    dome.debugName = "hdclaude_dome";
    bindings.push_back(dome);

    // The material sort and the indirect commands it sizes.
    bindings.push_back(storage(18, "materialQueue"));
    bindings.push_back(storage(19, "materialTable"));
    bindings.push_back(storage(20, "dispatchArgs"));
    bindings.push_back(storage(21, "pathScatterPdf"));
    bindings.push_back(storage(25, "pathMedium"));
    bindings.push_back(storage(26, "pathFlags"));
    bindings.push_back(storage(27, "guideDepth"));
    bindings.push_back(storage(28, "guideMotion"));
    bindings.push_back(storage(29, "guideSurface"));
    bindings.push_back(storage(30, "guideSpecularRay"));
    bindings.push_back(storage(31, "instanceLinks"));
    bindings.push_back(storage(32, "pathLastInstance"));
    bindings.push_back(storage(22, "environmentDistribution"));
    bindings.push_back(storage(23, "pathWavelengths"));
    bindings.push_back(storage(24, "spectralTables"));
    bindings.push_back(storage(33, "cullVolumes"));
    bindings.push_back(storage(34, "instanceCullLinks"));
    bindings.push_back(storage(35, "instancePicks"));
    bindings.push_back(storage(36, "guidePick"));
    bindings.push_back(storage(37, "fogVolumes"));
    bindings.push_back(storage(38, "fogMajorants"));
    bindings.push_back(storage(39, "emitterSpectra"));
    bindings.push_back(storage(40, "denoiseGuides"));
    // Which slots of the texture array at 16 hold a top-down image
    // (TextureImage::topDown). Read only by code that samples that array.
    bindings.push_back(storage(41, "hdclaude_texture_flags"));
    bindings.push_back(storage(42, "cameraMedium"));
    bindings.push_back(storage(43, "pathIndex"));
    bindings.push_back(storage(44, "causticPhotons"));
    bindings.push_back(storage(45, "causticBuckets"));
    bindings.push_back(storage(46, "causticGuide"));
    bindings.push_back(storage(47, "causticSpots"));
    bindings.push_back(storage(48, "causticSorted"));

    return bindings;
}

/// Mirrors the ShadeParams push constant in shade.comp.glsl.
///
/// The shading dispatch is already per material, so a material property that
/// cannot travel inside the generated program travels here at no cost: there is
/// exactly one dispatch per material and the value is constant across it.
struct ShadePush {
    std::uint32_t materialId = 0;
    float dispersionAbbe = 0.0f;
    /// Which bounce this dispatch is. See shade.comp.glsl: it is a push
    /// constant rather than a frame-uniform field so that a whole sample can be
    /// recorded into one command buffer.
    std::uint32_t bounce = 0;
    /// One when the material is a thin-walled sheet. See shade.comp.glsl.
    std::uint32_t thinWalled = 0;
    /// 0 shades the sorted queue; 1 answers the camera-medium probe; 2 stores
    /// or scatters caustic photons.
    std::uint32_t mode = 0;
};

/// Mirrors EnvironmentParams in environment.comp.glsl.
struct EnvironmentPush {
    std::uint32_t bounce = 0;
};

/// Mirrors ExtendParams in extend.comp.glsl. The bounce decides whether the
/// ray is primary, which is what a cull volume's two flags are about.
struct ExtendPush {
    std::uint32_t bounce = 0;
    /// 0 traces; 1 builds the fog majorants (shaders/fog.glsl); 2 finds the
    /// material enclosing the camera (docs/camera-medium.md); 3 puts each ray
    /// that starts on the near plane in the medium its starting point is in;
    /// 4 traces caustic photons (shaders/caustics.glsl).
    std::uint32_t mode = 0;
};

/// Mirrors Params in reconstruct_inputs.comp.glsl.
struct ReconstructPush {
    std::uint32_t extent[2] = {0, 0};
    float pad[2] = {0.0f, 0.0f};
    float luminance[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

/// Mirrors CausticParams in caustics.comp.glsl.
struct CausticPush {
    std::uint32_t mode = 0;
    std::uint32_t first = 0;
    std::uint32_t count = 0;
};

/// The sizes in shaders/caustics.glsl.
constexpr std::uint32_t kCausticLights = 4;
constexpr std::uint32_t kCausticCells = kCausticLights * 256 * 256;
constexpr std::uint32_t kCausticBuckets = 1u << 20;
constexpr std::uint32_t kCausticRing = 262144;
constexpr VkDeviceSize kCausticPhotonBytes = 52;
/// And as sorted: where it is, and what it carries.
constexpr VkDeviceSize kCausticSpotBytes = 16;
constexpr VkDeviceSize kCausticSortedBytes = 32;
constexpr VkDeviceSize kCausticGuideHeader = 16;
/// Where the guide's bits for the buckets in use start, after the ring, the
/// counts and the densities, and how long they are.
constexpr VkDeviceSize kCausticOccupied =
    kCausticGuideHeader + VkDeviceSize(kCausticRing + 2 * kCausticCells) * 4;
constexpr VkDeviceSize kCausticOccupiedBytes = kCausticBuckets / 8;
/// Surfaces a photon meets, at most. Its light has crossed several smooth ones
/// by then and is a small part of what the first ones carry.
constexpr std::uint32_t kCausticBounces = 8;
/// Calls that go without photons after one in which none was stored: a scene
/// with a sun and nothing smooth in view should not pay for them.
constexpr std::uint32_t kCausticIdleCalls = 15;

/// Mirrors CameraMediumSlot in path_state.glsl.
struct CameraMediumSlot {
    float interior[2][4];
    std::int32_t record[4];
    float position[4];
    float direction[4];
    std::uint32_t material;
    float index;
    std::uint32_t eyeInside;
    std::uint32_t crossesNear;
};
static_assert(sizeof(CameraMediumSlot) == 96,
              "CameraMediumSlot must match path_state.glsl");

/// HDCLAUDE_CAMERA_MEDIA in path_state.glsl.
constexpr std::uint32_t kCameraMedia = 4;

/// The bytes of the kernels' `Counters` that are for a whole call: everything
/// past the four that a bounce resets.
constexpr std::uint32_t kCallCounterBytes = 32;

/// Mirrors FogVolume in path_state.glsl, scalar layout: four words, then two
/// vec3s each followed by a pad.
struct FogVolume {
    std::uint32_t instance = 0;
    std::uint32_t material = 0;
    float emissionRate = 0.0f;
    std::uint32_t pad = 0;
    float lo[3] = {0.0f, 0.0f, 0.0f};
    float pad1 = 0.0f;
    float hi[3] = {0.0f, 0.0f, 0.0f};
    float pad2 = 0.0f;
};
static_assert(sizeof(FogVolume) == 48, "FogVolume must match path_state.glsl");

/// The fog volumes one frame walks, at most. One bit each in the kernels'
/// masks of which volumes a ray is inside.
constexpr std::uint32_t kMaxFogVolumes = 32;

/// Points the majorant pass samples per fog volume: shaders/fog.glsl's
/// resolution, cubed.
constexpr std::uint32_t kFogMajorantSamples = 32u * 32u * 32u;

/// Mirrors the FrameBlock uniform in path_state.glsl, scalar layout.
struct FrameBlock {
    float cameraToWorld[16];
    float environmentColor[4];
    float sunDirection[4];
    float sunRadiance[4];
    std::uint32_t resolution[2];
    std::uint32_t sampleIndex;
    std::uint32_t maxBounces;
    float tanHalfFov;
    float aspect;
    std::uint32_t pathCount;
    /// 1 when perspective camera rays start on the near plane. See
    /// RenderSettings::cameraNearClip.
    std::uint32_t cameraNearClip;
    std::uint32_t lightCount;
    std::uint32_t hasDomeTexture;
    std::uint32_t hasDomeLight;
    std::uint32_t materialCount;
    std::uint32_t hasEnvironmentDistribution;
    std::uint32_t environmentWidth;
    std::uint32_t environmentHeight;
    std::uint32_t environmentConditional;
    std::uint32_t environmentDensity;
    std::uint32_t spectralSamples;
    std::uint32_t chromaTableOffset;
    std::uint32_t chromaTableSize;
    float spectralNormalisation;
    float environmentTemperature;
    float environmentTemperatureScale;
    float domeWorldToLight[16];
    float domeLightToWorld[16];
    /// World to clip, for the depth guide. See RenderCamera::worldToClip.
    float worldToClip[16];
    /// The previous frame's world-to-clip, for motion vectors. Equal to
    /// `worldToClip` on a frame with no previous one, which reports no motion
    /// rather than motion from nowhere.
    float previousWorldToClip[16];
    /// The frame's sub-pixel offset, and whether raygen should use it rather
    /// than drawing one per sample.
    float jitter[2];
    std::uint32_t useFixedJitter;
    /// Whether light geometry is in the scene at all. Takes the slot a pad
    /// held, so the block's layout is unchanged.
    std::uint32_t lightGeometry;
    /// Words of light-linking membership each instance has in `instanceLinks`.
    std::uint32_t linkWords;
    /// The dome light's link categories, or -1.
    std::int32_t domeLightLink;
    std::int32_t domeShadowLink;
    /// How a splat cloud is transported: 0 coverage, 1 volume. See
    /// RenderSettings::splatTransport.
    std::uint32_t splatTransport;
    /// Where the splat placements start in the instance table, and how many
    /// there are. They are contiguous and after every mesh placement, so the
    /// walk needs a range rather than a list of its own.
    std::uint32_t splatInstanceBegin;
    std::uint32_t splatInstanceCount;
    /// Cull volumes: how many, which affect each kind of ray (and can contain
    /// anything), and whether each kind has exception placements. The first
    /// takes the slot a pad held. See Scene::cullVolumeCount.
    std::uint32_t cullVolumeCount;
    std::uint32_t cullPrimaryVolumes;
    std::uint32_t cullSecondaryVolumes;
    std::uint32_t cullExceptions;
    /// The inverse of the host's projection, column-major: what raygen
    /// unprojects a pixel through, so a camera ray goes where the host's own
    /// frustum puts that pixel -- off-centre and asymmetric windows included.
    /// Last, so every field above keeps its offset.
    float clipToView[16];
    /// How raygen makes camera rays: 1 from the eye through `clipToView` (a
    /// perspective projection), 2 parallel from its near plane (an
    /// orthographic one), 0 from the field of view, for a caller that
    /// supplied no projection.
    std::uint32_t cameraRays;
    /// Fog volumes in the fog table. See shaders/fog.glsl.
    std::uint32_t fogVolumeCount;
    /// Whether the film sums the denoiser's guides. See
    /// RenderSettings::accumulateDenoiseGuides.
    std::uint32_t denoiseGuides;
    /// 1 when a scene with no lights is shaded by facing ratio. See
    /// RenderSettings::fallbackLighting.
    std::uint32_t facingRatio;
    /// The host's time code and the time in seconds, for MaterialX's `frame`
    /// and `time` nodes. See RenderSettings::currentFrame.
    float currentFrame;
    float currentTime;
    /// The working colour space, as three rows of a 3x3 matrix each padded to
    /// four: linear Rec.709 to the working space, which every colour crossing
    /// into the spectral transport is converted by, and CIE XYZ to it, which
    /// the film resolves to. See hdclaude/core/color_space.h.
    float linearRec709ToWorking[12];
    float xyzToWorking[12];
    /// Where the working space's own chromaticity table starts, or zero when
    /// the working space is Rec.709 and colours outside it are clipped.
    std::uint32_t wideChromaTableOffset;
    /// 1 when the dome's map stores its rows top first. See
    /// hdclaude_environment.
    std::uint32_t domeTopDown;
    /// 0 when a camera ray takes nothing from the dome light. See
    /// RenderSettings::domeLightCameraVisibility.
    std::uint32_t domeLightCameraVisibility;
    /// The meniscus's capillary length in scene units, zero for none, and its
    /// contact angle in radians. See RenderSettings::meniscusHeight.
    float meniscusScale;
    float meniscusContactAngle;
    /// See RenderSettings::caustics. Photons a sample, zero for none; the
    /// lights that send them; the gather radius per unit of distance from the
    /// eye, and a constant added to it; and a sphere around the scene.
    std::uint32_t causticPhotons;
    std::uint32_t causticLightCount;
    float causticRadius[2];
    std::uint32_t causticLights[kCausticLights];
    float causticScene[4];
    float causticFocus[4];
    /// Where the far plane is along the view axis, or 1e30. See
    /// RenderCamera::farDistance.
    float cameraFar;
};

/// The radical inverse of `index` in `base`, one coordinate of a Halton
/// sequence.
///
/// Halton rather than a random draw because a reconstruction backend must be
/// told where the sample landed, and rather than a regular grid because a grid
/// of N offsets repeats with period N, and any period becomes a standing
/// pattern in the reconstructed image. Bases two and three are the pair every
/// temporal renderer uses: the first two primes, so the coordinates share no
/// common period.
inline float RadicalInverse(std::uint32_t index, std::uint32_t base)
{
    float result = 0.0f;
    float fraction = 1.0f / static_cast<float>(base);
    while (index > 0) {
        result += static_cast<float>(index % base) * fraction;
        index /= base;
        fraction /= static_cast<float>(base);
    }
    return result;
}

/// Mirrors the indirect command slots in path_state.glsl. Each slot is a
/// VkDispatchIndirectCommand followed by a word of padding, so a slot's byte
/// offset is its index times this stride.
constexpr VkDeviceSize kDispatchArgStride = 16;
constexpr std::uint32_t kDispatchSlotActive = 0;
constexpr std::uint32_t kDispatchSlotShadow = 1;
constexpr std::uint32_t kDispatchSlotFirstMaterial = 2;

/// Stages of the prepare_dispatch kernel, matching its push constant.
constexpr std::uint32_t kPrepareActive = 0;
constexpr std::uint32_t kPrepareMaterials = 1;
constexpr std::uint32_t kPrepareShadow = 2;

/// Passes of the material sort, matching its push constant.
constexpr std::uint32_t kSortCount = 0;
constexpr std::uint32_t kSortScatter = 1;

/// Mirrors SplatVolume in path_state.glsl.
///
/// Per *cloud*, not per instance, and reached from the instance by one address.
/// The alternative -- eleven more words on every PrototypeGeometry -- would
/// make every mesh in every scene carry a splat cloud's grid parameters.
struct SplatVolume {
    float origin[3];
    float cellSize[3];
    std::int32_t resolution[3];
    /// The largest density anywhere in the cloud, which delta tracking samples
    /// against. It also keeps the three addresses below eight-byte aligned, so
    /// neither this struct nor its GLSL mirror has any implicit padding.
    float majorantBound;
    std::uint64_t majorant;
    std::uint64_t offsets;
    std::uint64_t indices;
};
static_assert(sizeof(SplatVolume) == 64,
              "SplatVolume must be 64 bytes with no implicit padding; "
              "path_state.glsl mirrors this layout member for member");

/// What every placement of one prototype shares. Mirrors PrototypeGeometry in
/// path_state.glsl.
///
/// Split from the placement because it used to be repeated in every one: nine
/// addresses and four flags on each of the Moana island's 49 million
/// placements, of 49 thousand prototypes, was 4.3 GB of the same 49 thousand
/// records.
struct PrototypeGeometry {
    std::uint64_t positions;
    std::uint64_t indices;
    /// Curve segments, eight floats each. Non-zero exactly when this prototype
    /// is a curve set.
    std::uint64_t segments;
    std::uint64_t normals;
    std::uint64_t uvs;
    std::uint64_t triangleMaterials;
    /// Particles, thirteen floats each. Non-zero exactly when this prototype
    /// is a Gaussian splat cloud, which is how a kernel tells it from a mesh
    /// and a curve set -- the buffer's presence is the fact, as it is for
    /// `segments`.
    std::uint64_t splats;
    /// Spherical-harmonics coefficients, particle-major.
    std::uint64_t harmonics;
    /// This cloud's majorant grid, or zero. Non-zero only alongside `splats`.
    std::uint64_t splatVolume;
    /// This prototype's PrimvarEntry rows, or zero.
    std::uint64_t primvars;
    /// 1 when `uvs` holds one coordinate per triangle corner.
    std::uint32_t uvsPerCorner;
    /// 1 when `normals` holds one normal per triangle corner.
    std::uint32_t normalsPerCorner;
    /// The degree every particle of this cloud shares, which is what says how
    /// long each particle's block of coefficients is.
    std::uint32_t harmonicsDegree;
    /// Which spatial basis function the particles instantiate, matching
    /// `SplatKernel`.
    std::uint32_t splatKernel;
    /// 1 when `indices` holds 16-bit indices, two to a 32-bit word.
    std::uint32_t indices16;
    std::uint32_t primvarCount;
};
static_assert(sizeof(PrototypeGeometry) == 104,
              "PrototypeGeometry must be 104 bytes with no implicit padding; "
              "path_state.glsl mirrors this layout member for member");

/// What is a placement's own: which prototype, and which attributes. Mirrors
/// InstanceRecord in path_state.glsl.
///
/// Its transform is not here: the top-level structure's instance array holds
/// it already, in the layout the shaders read (path_state.glsl,
/// TopLevelInstance), and the inverse is computed where it is used. Nor is
/// anything else: material, colour, history, light links, cull links and
/// pick ids are what an *attribute* is, and placements that agree on all of
/// them share one. A PointInstancer's placements agree on all of them, which
/// is why 49 million placements on the Moana island need eight bytes each
/// rather than forty.
struct InstanceRecord {
    std::uint32_t prototype;
    std::uint32_t attributeIndex;
};
static_assert(sizeof(InstanceRecord) == 8,
              "InstanceRecord must be 8 bytes; path_state.glsl mirrors it");

/// What placements share. Mirrors InstanceAttributes in path_state.glsl. Its
/// link words, cull word and pick ids are in their own bindings, indexed by
/// the same attribute.
struct InstanceAttributes {
    std::uint32_t material;
    /// Index into the history table, or kNoHistory. A placement that moved
    /// has its own attribute, which is what makes this per-attribute.
    std::uint32_t history;
    /// The placement's displayColor, read by the shared material for unbound
    /// geometry.
    float displayColor[3];
};
static_assert(sizeof(InstanceAttributes) == 20,
              "InstanceAttributes must be 20 bytes with no implicit padding; "
              "path_state.glsl mirrors this layout member for member");

/// The instance table's header: where the other tables are, and the
/// top-level structures with their instance arrays, one per chunk. Then the
/// records.
struct InstanceTableHeader {
    std::uint64_t prototypes;
    std::uint64_t history;
    std::uint64_t attributes;
    std::uint32_t chunkCount;
    /// Placements in every chunk but the last, which a kernel divides by.
    std::uint32_t chunkSize;
    std::uint64_t structures[SceneAccelerator::kMaxChunks];
    std::uint64_t placements[SceneAccelerator::kMaxChunks];
};

/// What a pick reports for a placement with no instance index of its own.
constexpr std::int32_t kNoPickInstance = std::numeric_limits<std::int32_t>::min();
static_assert(sizeof(InstanceTableHeader) == 32 + 16 * SceneAccelerator::kMaxChunks,
              "InstanceTableHeader mirrors the head of InstanceTable in "
              "path_state.glsl");

constexpr std::uint32_t kNoHistory = 0xFFFFFFFFu;

/// The top-level instance layout the shaders read transforms from.
static_assert(sizeof(VkAccelerationStructureInstanceKHR) == 64 &&
                  offsetof(VkAccelerationStructureInstanceKHR, transform) == 0,
              "path_state.glsl's TopLevelInstance reads the transform as the "
              "first 48 bytes of a 64-byte instance");

VulkanBuffer MakeStorage(VulkanAllocator& allocator, VkDeviceSize size,
                         const char* name)
{
    BufferDescription description;
    description.size = size;
    description.usage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    description.domain = BufferDomain::DeviceLocal;
    description.debugName = name;
    return VulkanBuffer(allocator, description);
}

/// A device-local copy of a host array, through a staging buffer released as
/// soon as the copy has completed.
VulkanBuffer UploadStorage(const VulkanContext& context,
                           VulkanAllocator& allocator, const void* data,
                           VkDeviceSize size, const char* name)
{
    BufferDescription staging;
    staging.size = size;
    staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    staging.domain = BufferDomain::HostUpload;
    staging.debugName = std::string(name) + ".staging";
    VulkanBuffer source(allocator, staging);
    source.Write(data, size);
    VulkanBuffer destination = MakeStorage(allocator, size, name);
    context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = size;
        vkCmdCopyBuffer(command, source.Handle(), destination.Handle(), 1,
                        &region);
    });
    return destination;
}

/// A sphere around everything in `scene` a ray can meet: centre and radius,
/// the radius zero for a scene with nothing in it.
void SceneSphere(const Scene& scene, float out[4])
{
    constexpr float kFar = std::numeric_limits<float>::max();
    struct Box {
        float lo[3] = {kFar, kFar, kFar};
        float hi[3] = {-kFar, -kFar, -kFar};
        void Add(const float* p, float margin)
        {
            for (int axis = 0; axis < 3; ++axis) {
                lo[axis] = std::min(lo[axis], p[axis] - margin);
                hi[axis] = std::max(hi[axis], p[axis] + margin);
            }
        }
    };
    std::vector<Box> boxes(scene.prototypes.size());
    for (std::size_t p = 0; p < boxes.size(); ++p) {
        const MeshPrototype& prototype = scene.prototypes[p];
        for (std::size_t i = 0; i + 2 < prototype.positions.size(); i += 3) {
            boxes[p].Add(prototype.positions.data() + i, 0.0f);
        }
        // A segment is two points, each with a radius, then two more words.
        for (std::size_t i = 0; i + 9 < prototype.segments.size(); i += 10) {
            const float* segment = prototype.segments.data() + i;
            boxes[p].Add(segment, segment[3]);
            boxes[p].Add(segment + 5, segment[8]);
        }
    }
    Box world;
    for (const MeshInstance& instance : scene.instances) {
        if (!instance.visible || instance.prototype >= boxes.size()) {
            continue;
        }
        const Box& box = boxes[instance.prototype];
        if (box.lo[0] > box.hi[0]) {
            continue;
        }
        const float* m = instance.transform.m;
        for (int corner = 0; corner < 8; ++corner) {
            const float x = (corner & 1) != 0 ? box.hi[0] : box.lo[0];
            const float y = (corner & 2) != 0 ? box.hi[1] : box.lo[1];
            const float z = (corner & 4) != 0 ? box.hi[2] : box.lo[2];
            const float p[3] = {m[0] * x + m[1] * y + m[2] * z + m[3],
                                m[4] * x + m[5] * y + m[6] * z + m[7],
                                m[8] * x + m[9] * y + m[10] * z + m[11]};
            world.Add(p, 0.0f);
        }
    }
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (world.lo[0] > world.hi[0]) {
        return;
    }
    float squared = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        out[axis] = 0.5f * (world.lo[axis] + world.hi[axis]);
        const float half = 0.5f * (world.hi[axis] - world.lo[axis]);
        squared += half * half;
    }
    out[3] = 1.001f * std::sqrt(squared);
}

/// Words in one plane of a flags table: one bit for each slot of a texture
/// array. A table holds two planes (PathTracer::TextureFlags).
constexpr std::uint32_t kTextureFlagWords = (kTextureCapacity + 31) / 32;

/// A pool slot's flags, and the plane each sets in a flags table.
constexpr std::uint8_t kTextureTopDown = 1u;
constexpr std::uint8_t kTextureSignedNormal = 2u;

/// Column-major 4x4 product, `out = a * b`.
void MultiplyMatrix4(const float a[16], const float b[16], float out[16])
{
    float result[16];
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) {
                sum += double(a[k * 4 + row]) * double(b[column * 4 + k]);
            }
            result[column * 4 + row] = float(sum);
        }
    }
    std::memcpy(out, result, sizeof(result));
}

/// The camera's projection, column-major: the one the host supplied, or for a
/// caller that gave only `worldToClip`, that taken back through the camera's
/// placement (RenderCamera::viewToClip).
void ViewToClip(const RenderCamera& camera, float out[16])
{
    if (std::memcmp(camera.viewToClip, RenderCamera{}.viewToClip,
                    sizeof(camera.viewToClip)) != 0) {
        std::memcpy(out, camera.viewToClip, sizeof(camera.viewToClip));
        return;
    }
    MultiplyMatrix4(camera.worldToClip, camera.cameraToWorld, out);
}

/// General 4x4 inverse by cofactors, in double. A camera's placement is not
/// assumed rigid: a host may hand one with scale in it, and the inverse has to
/// be the inverse of what was handed.
void InvertMatrix4(const float m[16], float out[16])
{
    double a[16];
    for (int i = 0; i < 16; ++i) a[i] = m[i];
    double inv[16];
    inv[0] = a[5]*a[10]*a[15] - a[5]*a[11]*a[14] - a[9]*a[6]*a[15] + a[9]*a[7]*a[14] + a[13]*a[6]*a[11] - a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15] + a[4]*a[11]*a[14] + a[8]*a[6]*a[15] - a[8]*a[7]*a[14] - a[12]*a[6]*a[11] + a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15] - a[4]*a[11]*a[13] - a[8]*a[5]*a[15] + a[8]*a[7]*a[13] + a[12]*a[5]*a[11] - a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14] + a[4]*a[10]*a[13] + a[8]*a[5]*a[14] - a[8]*a[6]*a[13] - a[12]*a[5]*a[10] + a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15] + a[1]*a[11]*a[14] + a[9]*a[2]*a[15] - a[9]*a[3]*a[14] - a[13]*a[2]*a[11] + a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15] - a[0]*a[11]*a[14] - a[8]*a[2]*a[15] + a[8]*a[3]*a[14] + a[12]*a[2]*a[11] - a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15] + a[0]*a[11]*a[13] + a[8]*a[1]*a[15] - a[8]*a[3]*a[13] - a[12]*a[1]*a[11] + a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14] - a[0]*a[10]*a[13] - a[8]*a[1]*a[14] + a[8]*a[2]*a[13] + a[12]*a[1]*a[10] - a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15] - a[1]*a[7]*a[14] - a[5]*a[2]*a[15] + a[5]*a[3]*a[14] + a[13]*a[2]*a[7] - a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15] + a[0]*a[7]*a[14] + a[4]*a[2]*a[15] - a[4]*a[3]*a[14] - a[12]*a[2]*a[7] + a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15] - a[0]*a[7]*a[13] - a[4]*a[1]*a[15] + a[4]*a[3]*a[13] + a[12]*a[1]*a[7] - a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14] + a[0]*a[6]*a[13] + a[4]*a[1]*a[14] - a[4]*a[2]*a[13] - a[12]*a[1]*a[6] + a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11] + a[1]*a[7]*a[10] + a[5]*a[2]*a[11] - a[5]*a[3]*a[10] - a[9]*a[2]*a[7] + a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11] - a[0]*a[7]*a[10] - a[4]*a[2]*a[11] + a[4]*a[3]*a[10] + a[8]*a[2]*a[7] - a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11] + a[0]*a[7]*a[9] + a[4]*a[1]*a[11] - a[4]*a[3]*a[9] - a[8]*a[1]*a[7] + a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10] - a[0]*a[6]*a[9] - a[4]*a[1]*a[10] + a[4]*a[2]*a[9] + a[8]*a[1]*a[6] - a[8]*a[2]*a[5];
    const double det = a[0]*inv[0] + a[1]*inv[4] + a[2]*inv[8] + a[3]*inv[12];
    const double scale = det != 0.0 ? 1.0 / det : 0.0;
    for (int i = 0; i < 16; ++i) out[i] = float(inv[i] * scale);
}

/// Invert a 3x4 rigid-plus-scale transform.
///
/// Written out rather than pulled from a matrix library because the GPU side
/// needs the inverse *transpose* for normals, and a wrong inverse under
/// non-uniform scale produces normals that are subtly off in a way that reads
/// as a shading bug rather than a transform bug.
void InvertTransform3x4(const float m[12], float out[12])
{
    const float a = m[0], b = m[1], c = m[2];
    const float d = m[4], e = m[5], f = m[6];
    const float g = m[8], h = m[9], i = m[10];

    const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    const float inv = det != 0.0f ? 1.0f / det : 0.0f;

    out[0] = (e * i - f * h) * inv;
    out[1] = (c * h - b * i) * inv;
    out[2] = (b * f - c * e) * inv;
    out[4] = (f * g - d * i) * inv;
    out[5] = (a * i - c * g) * inv;
    out[6] = (c * d - a * f) * inv;
    out[8] = (d * h - e * g) * inv;
    out[9] = (b * g - a * h) * inv;
    out[10] = (a * e - b * d) * inv;

    const float tx = m[3], ty = m[7], tz = m[11];
    out[3] = -(out[0] * tx + out[1] * ty + out[2] * tz);
    out[7] = -(out[4] * tx + out[5] * ty + out[6] * tz);
    out[11] = -(out[8] * tx + out[9] * ty + out[10] * tz);
}

/// Half-precision to float, for the one image the renderer reads back that is
/// not already float: a reconstruction backend's output.
///
/// Written out rather than taken from a library because there is no portable
/// one -- `_Float16` is a compiler extension and `std::float16_t` is C++23 --
/// and because the whole of it is a bit rearrangement. Subnormals are rounded
/// to zero, which is the only inexactness here and is below what any display
/// transform can carry; infinities and NaNs survive, which matters: a
/// non-finite pixel out of a backend is a finding, not something to swallow.
float HalfToFloat(std::uint16_t half)
{
    const std::uint32_t sign = static_cast<std::uint32_t>(half & 0x8000u) << 16;
    const std::uint32_t exponent = (half >> 10) & 0x1Fu;
    const std::uint32_t mantissa = half & 0x3FFu;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        bits = sign;
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void Barrier(VkCommandBuffer command)
{
    // A blunt whole-pipeline barrier between kernels. The wavefront stages are
    // strictly sequential -- each reads what the previous wrote -- so there is
    // nothing to overlap within a bounce, and a finer barrier would buy nothing
    // while adding a way to be wrong.
    //
    // It covers three stages rather than compute alone, because the frame uses
    // all three on the same buffers:
    //
    //   transfer  the queue promotion and the counter resets between bounces
    //             are `vkCmdCopyBuffer` and `vkCmdFillBuffer`. A barrier that
    //             named only compute did not order the fill against the copy
    //             that read the same counters, which synchronisation validation
    //             reports as a write-after-read hazard.
    //   indirect  dispatch sizes are read by the command processor at
    //             VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, not by a shader, so a
    //             compute-only destination scope does not make a freshly
    //             written indirect command visible to the dispatch that reads
    //             it.
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT |
                            VK_ACCESS_2_SHADER_READ_BIT |
                            VK_ACCESS_2_TRANSFER_WRITE_BIT |
                            VK_ACCESS_2_TRANSFER_READ_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
                           VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT |
                            VK_ACCESS_2_SHADER_READ_BIT |
                            VK_ACCESS_2_TRANSFER_WRITE_BIT |
                            VK_ACCESS_2_TRANSFER_READ_BIT |
                            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;

    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(command, &dependency);
}

}  // namespace

// ---------------------------------------------------------------------------

std::string ResolveKernelIncludes(const std::filesystem::path& directory,
                                  const std::string& source)
{
    std::istringstream input(source);
    std::ostringstream output;
    std::string line;
    while (std::getline(input, line)) {
        const std::size_t directive = line.find("#include \"");
        if (directive == std::string::npos) {
            output << line << '\n';
            continue;
        }
        const std::size_t begin = directive + 10;
        const std::size_t end = line.find('"', begin);
        if (end == std::string::npos) {
            output << line << '\n';
            continue;
        }
        const std::string name = line.substr(begin, end - begin);
        std::ifstream included(directory / name);
        if (!included) {
            // Left in place so glslang reports the unresolved include with the
            // file named, rather than failing later on a missing declaration.
            output << line << '\n';
            continue;
        }
        std::ostringstream contents;
        contents << included.rdbuf();
        output << ResolveKernelIncludes(directory, contents.str());
    }
    return output.str();
}

std::string SpliceOpacityLibrary(const std::string& kernel,
                                 const std::string& library)
{
    const std::size_t marker = kernel.find(kOpacityLibraryMarker);
    if (marker == std::string::npos) {
        return {};
    }
    std::string spliced = kernel;
    spliced.replace(marker, std::string(kOpacityLibraryMarker).size(),
                    library +
                        "\n#define HDCLAUDE_TRAVERSAL_OPACITY 1"
                        "\n#define HDCLAUDE_TRAVERSAL_VOLUME 1\n");
    return spliced;
}

std::string LoadKernel(const std::filesystem::path& directory,
                       const std::string& name)
{
    std::ifstream file(directory / name);
    std::ostringstream contents;
    contents << file.rdbuf();
    return ResolveKernelIncludes(directory, contents.str());
}

/// Compile a kernel through the process-wide SPIR-V cache.
///
/// Safe to key on the source because LoadKernel has already inlined every
/// include: the text compiled is the whole translation unit, so an edit to a
/// shared header is a different key rather than a stale hit.
GlslCompileResult CompileKernel(const GlslCompiler& compiler,
                                const std::string& source,
                                const GlslCompileOptions& options)
{
    ShaderCacheKey key;
    key.generatorTarget = "hdclaude-kernel";
    return compiler.CompileCached(source, options, ProcessShaderCache(), key);
}

// ---------------------------------------------------------------------------

PathTracer::PathTracer(const VulkanContext& context, VulkanAllocator& allocator,
                       std::filesystem::path shaderDirectory)
    : _context(context),
      _allocator(allocator),
      _shaderDirectory(std::move(shaderDirectory))
{
    context.RequireLive("PathTracer");

    _shadeKernelSource = LoadKernel(_shaderDirectory, "shade.comp.glsl");
    if (_shadeKernelSource.empty()) {
        throw VulkanError(VK_ERROR_INITIALIZATION_FAILED,
                          "shade.comp.glsl not found under " +
                              _shaderDirectory.string());
    }

    // Not fatal when absent in the way the shade kernel is. A build without
    // it can still render everything that does not displace, and saying so at
    // the moment a displacement is compiled names the material as well as the
    // missing file.
    _displaceKernelSource = LoadKernel(_shaderDirectory, "displace.comp.glsl");

    const std::vector<BindingDescription> bindings = KernelBindings();

    auto build = [&](const char* name, std::uint32_t pushBytes) {
        const std::string source = LoadKernel(_shaderDirectory, name);
        GlslCompileOptions options;
        options.moduleName = name;
        options.label = std::string("kernel ") + name;
        const GlslCompileResult compiled =
            CompileKernel(_compiler, source, options);
        if (!compiled.ok) {
            throw VulkanError(VK_ERROR_INITIALIZATION_FAILED,
                              std::string("kernel ") + name + " failed:\n" +
                                  compiled.log);
        }
        if (std::string(name) == "extend.comp.glsl") {
            _defaultExtendSpirv = compiled.spirv;
        } else if (std::string(name) == "shadow.comp.glsl") {
            _defaultShadowSpirv = compiled.spirv;
        }
        return ComputePipeline(context, compiled.spirv, bindings, pushBytes, name);
    };

    // The traversal kernels are kept as source as well, because a scene with
    // cut-out materials replaces them with ones that have its opacity library
    // spliced in, and as SPIR-V, because a scene without goes back to these.
    _extendKernelSource = LoadKernel(_shaderDirectory, "extend.comp.glsl");
    _shadowKernelSource = LoadKernel(_shaderDirectory, "shadow.comp.glsl");

    _raygen = build("raygen.comp.glsl", 0);
    _extend = build("extend.comp.glsl", sizeof(ExtendPush));
    _prepareDispatch = build("prepare_dispatch.comp.glsl", sizeof(std::uint32_t));
    _materialSort = build("material_sort.comp.glsl", sizeof(std::uint32_t));
    _environment = build("environment.comp.glsl", sizeof(EnvironmentPush));
    _shadow = build("shadow.comp.glsl", 0);
    _extendKey = SpirvKey(_defaultExtendSpirv);
    _shadowKey = SpirvKey(_defaultShadowSpirv);
    _film = build("film.comp.glsl", 0);
    _guides = build("guides.comp.glsl", 0);
    _specularHit = build("specular_hit.comp.glsl", 0);
    _caustics = build("caustics.comp.glsl", sizeof(CausticPush));
    // Placeholders: every descriptor set names these, and most scenes never
    // trace a photon.
    _causticPhotons = MakeStorage(_allocator, kCausticPhotonBytes,
                                  "caustic.photons.placeholder");
    _causticSpots = MakeStorage(_allocator, kCausticSpotBytes,
                                "caustic.spots.placeholder");
    _causticSorted = MakeStorage(_allocator, kCausticSortedBytes,
                                 "caustic.sorted.placeholder");
    _causticBuckets = MakeStorage(_allocator, 16, "caustic.buckets.placeholder");
    _causticGuide = MakeStorage(_allocator, kCausticGuideHeader,
                                "caustic.guide.placeholder");

    _accelerator = std::make_unique<SceneAccelerator>(context, allocator);

    // --- Texture sampling ----------------------------------------------------
    // One sampler for every texture. Per-texture wrap and filter modes are a
    // MaterialX image-node parameter, and honouring them needs either a
    // sampler per combination or the address handling moved into the shader;
    // that choice is recorded in docs/roadmap.md rather than guessed at. Repeat
    // addressing and linear filtering are what an authored texture almost
    // always wants, and are what the stock mx_image_* defaults assume.
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
    context.Check(vkCreateSampler(context.Device(), &samplerInfo, nullptr, &_sampler),
                  "vkCreateSampler(textures)");

    // A one-pixel placeholder for every unused slot. Opaque magenta rather than
    // black or white: a material that samples a texture hdClaude failed to load
    // should look obviously wrong rather than plausibly dark.
    TextureImage placeholder;
    placeholder.width = 1;
    placeholder.height = 1;
    placeholder.texels = {255, 0, 255, 255};
    placeholder.debugName = "texture.placeholder";
    _placeholderTexture = UploadTexture(placeholder);
    _noTextureFlags = TextureFlags(nullptr, "texture.flags.none");
    _traversalTextureFlags = TextureFlags(nullptr, "texture.flags.traversal");

    BuildSpectralTables();

    UploadTextures({}, -1);
}

PathTracer::~PathTracer()
{
    // The sampler outlives every descriptor that referenced it only because
    // this runs after the caller has waited on all work; the context's
    // device-lost latch is honoured by skipping the wait, never the destroy.
    if (_sampler != VK_NULL_HANDLE) {
        vkDestroySampler(_context.Device(), _sampler, nullptr);
        _sampler = VK_NULL_HANDLE;
    }
    if (_timestampPool != VK_NULL_HANDLE) {
        vkDestroyQueryPool(_context.Device(), _timestampPool, nullptr);
        _timestampPool = VK_NULL_HANDLE;
    }
}

namespace {

/// A space's chromaticity table, built once per process: Rec.709's takes most
/// of a second and a wide space's longer, and a viewport that switches working
/// space back and forth should pay for each once.
const ChromaTable& CachedChromaTable(const WorkingColorSpace& space)
{
    static std::mutex mutex;
    static std::map<const WorkingColorSpace*, ChromaTable> tables;
    std::lock_guard<std::mutex> lock(mutex);
    auto found = tables.find(&space);
    if (found == tables.end()) {
        found = tables.emplace(&space, BuildChromaTable(space)).first;
    }
    return found->second;
}

}  // namespace

void PathTracer::BuildSpectralTables()
{
    // The colour matching functions and the illuminant, sampled at 5 nm across
    // the visible range, followed by the chromaticity table.
    //
    // Sampled rather than given to the shader in closed form: both already
    // exist on the host, where they are the definitions the upsampling fit and
    // its round-trip gate are written against. A second closed form in GLSL
    // would be a second thing to keep in agreement with them, and the
    // disagreement would show as every material being a slightly different
    // colour than its own unit test says it is.
    constexpr float kStep = 5.0f;
    std::vector<float> data;
    _spectralSamples = 0;
    for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += kStep) {
        const Vec3 bar = CieXyzBar(lambda);
        data.push_back(bar.x);
        data.push_back(bar.y);
        data.push_back(bar.z);
        data.push_back(IlluminantD65(lambda));
        ++_spectralSamples;
    }

    // The film divides by the illuminant's luminous integral, which is what
    // makes a white surface under a white light resolve to white rather than to
    // the illuminant's absolute power. Computed from the same samples the
    // shader interpolates, so the two cannot disagree about the grid.
    double luminous = 0.0;
    for (std::uint32_t i = 0; i < _spectralSamples; ++i) {
        luminous += static_cast<double>(data[i * 4 + 1]) *
                    static_cast<double>(data[i * 4 + 3]);
    }
    luminous *= static_cast<double>(kStep);
    _spectralNormalisation =
        luminous > 0.0 ? static_cast<float>(1.0 / luminous) : 1.0f;

    // Two tables, always: Rec.709's, which every colour inside Rec.709 is
    // upsampled through, and the working space's, for colours outside it
    // (hdclaude_upsample). Both are always present so the buffer is one size in
    // every working space; with Rec.709 the second is a copy nothing reads.
    _chromaTableOffset = static_cast<std::uint32_t>(data.size());
    const ChromaTable& table = CachedChromaTable(LinearRec709WorkingSpace());
    _chromaTableSize = static_cast<std::uint32_t>(table.size);
    data.insert(data.end(), table.coefficients.begin(), table.coefficients.end());
    const bool wide = !_workingSpace->fromLinearRec709.IsIdentity();
    _wideChromaTableOffset = wide ? static_cast<std::uint32_t>(data.size()) : 0u;
    const ChromaTable& wideTable =
        wide ? CachedChromaTable(*_workingSpace) : table;
    data.insert(data.end(), wideTable.coefficients.begin(),
                wideTable.coefficients.end());

    const VkDeviceSize size = data.size() * sizeof(float);
    // A new working space rewrites the buffer it already has: the table is the
    // same size in every space, so the descriptor sets that point at it stand.
    const bool rewrite = _spectralTables.Handle() != VK_NULL_HANDLE &&
                         _spectralTables.Size() == size;
    BufferDescription staging;
    staging.size = size;
    staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    staging.domain = BufferDomain::HostUpload;
    staging.debugName = "spectralTables.staging";
    VulkanBuffer upload(_allocator, staging);
    upload.Write(data.data(), size);

    if (!rewrite) {
        _spectralTables = MakeStorage(_allocator, size, "spectralTables");
    }
    _context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = size;
        vkCmdCopyBuffer(command, upload.Handle(), _spectralTables.Handle(), 1,
                        &region);
    });
}

VulkanImage PathTracer::UploadTexture(const TextureImage& texture)
{
    ImageDescription description;
    description.width = texture.width;
    description.height = texture.height;
    // sRGB decode in hardware rather than in the shader. MaterialX generates
    // no linearisation of its own -- it assumes the sampler returns linear --
    // so doing it here is what makes an authored colour map mean what it says.
    //
    // Every format here except the one- and two-channel sRGB ones, the 16-bit
    // integer ones and the 32-bit float one is mandatory for sampling with linear filtering
    // (Vulkan's required format support tables), so an HDR source keeps its
    // range and a one-channel map stays one channel with no capability query.
    // The sRGB two are optional, and on a device without them the texels are
    // widened to RGBA here, at upload, which costs that device the memory and
    // changes nothing it samples.
    static constexpr VkComponentSwizzle R = VK_COMPONENT_SWIZZLE_R;
    static constexpr VkComponentSwizzle G = VK_COMPONENT_SWIZZLE_G;
    static constexpr VkComponentSwizzle Zero = VK_COMPONENT_SWIZZLE_ZERO;
    static constexpr VkComponentSwizzle One = VK_COMPONENT_SWIZZLE_ONE;
    const VkComponentMapping grey{R, R, R, One};
    const VkComponentMapping twoChannel{R, G, Zero, One};
    switch (texture.format) {
        case TexelFormat::Rgba8Srgb:    description.format = VK_FORMAT_R8G8B8A8_SRGB; break;
        case TexelFormat::Rgba16Sfloat: description.format = VK_FORMAT_R16G16B16A16_SFLOAT; break;
        case TexelFormat::Rgba32Sfloat: description.format = VK_FORMAT_R32G32B32A32_SFLOAT; break;
        case TexelFormat::Rgba8Unorm:   description.format = VK_FORMAT_R8G8B8A8_UNORM; break;
        case TexelFormat::R16Unorm:     description.format = VK_FORMAT_R16_UNORM; break;
        case TexelFormat::Rg16Unorm:    description.format = VK_FORMAT_R16G16_UNORM; break;
        case TexelFormat::Rgba16Unorm:  description.format = VK_FORMAT_R16G16B16A16_UNORM; break;
        case TexelFormat::R8Unorm:      description.format = VK_FORMAT_R8_UNORM; break;
        case TexelFormat::R8Srgb:       description.format = VK_FORMAT_R8_SRGB; break;
        case TexelFormat::R16Sfloat:    description.format = VK_FORMAT_R16_SFLOAT; break;
        case TexelFormat::Rg8Unorm:     description.format = VK_FORMAT_R8G8_UNORM; break;
        case TexelFormat::Rg8Srgb:      description.format = VK_FORMAT_R8G8_SRGB; break;
        case TexelFormat::Rg16Sfloat:   description.format = VK_FORMAT_R16G16_SFLOAT; break;
        case TexelFormat::Bc4Unorm:     description.format = VK_FORMAT_BC4_UNORM_BLOCK; break;
        case TexelFormat::Bc5Unorm:     description.format = VK_FORMAT_BC5_UNORM_BLOCK; break;
        case TexelFormat::Bc6hUfloat:   description.format = VK_FORMAT_BC6H_UFLOAT_BLOCK; break;
        case TexelFormat::Bc6hSfloat:   description.format = VK_FORMAT_BC6H_SFLOAT_BLOCK; break;
        case TexelFormat::Bc7Unorm:     description.format = VK_FORMAT_BC7_UNORM_BLOCK; break;
        case TexelFormat::Bc7Srgb:      description.format = VK_FORMAT_BC7_SRGB_BLOCK; break;
        case TexelFormat::Bc1Unorm:     description.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
        case TexelFormat::Bc1Srgb:      description.format = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; break;
        case TexelFormat::Bc2Unorm:     description.format = VK_FORMAT_BC2_UNORM_BLOCK; break;
        case TexelFormat::Bc2Srgb:      description.format = VK_FORMAT_BC2_SRGB_BLOCK; break;
        case TexelFormat::Bc3Unorm:     description.format = VK_FORMAT_BC3_UNORM_BLOCK; break;
        case TexelFormat::Bc3Srgb:      description.format = VK_FORMAT_BC3_SRGB_BLOCK; break;
        case TexelFormat::Bc5Snorm:     description.format = VK_FORMAT_BC5_SNORM_BLOCK; break;
    }
    const std::uint32_t channels = TexelChannels(texture.format);
    if (channels == 1u) {
        description.components = grey;
    } else if (channels == 2u) {
        description.components = twoChannel;
    }

    const std::uint8_t* texels = texture.texels.data();
    VkDeviceSize size = static_cast<VkDeviceSize>(texture.texels.size());
    std::vector<std::uint8_t> widened;
    const auto filterable = [this](VkFormat format) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(_context.PhysicalDevice(), format,
                                            &properties);
        const VkFormatFeatureFlags needed =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        return (properties.optimalTilingFeatures & needed) == needed;
    };
    if (TexelIsUnorm16(texture.format) && !filterable(description.format)) {
        // Every desktop device has them. One without gets eight bits.
        return UploadTexture(NarrowedToBytes(texture));
    }
    if (TexelIsFloat32(texture.format) && !filterable(description.format)) {
        // Said rather than worked around: the values are ones a half turns to
        // infinity (TexelFormat::Rgba32Sfloat), so there is no narrower form
        // that holds them. No desktop device with ray queries is known to
        // lack this.
        throw std::runtime_error(
            "texture " + texture.debugName + " holds values above 65504, and "
            "this device cannot filter the 32-bit float format they need");
    }
    if (TexelIsSrgb(texture.format) && channels < 4u &&
        !TexelIsCompressed(texture.format) && !filterable(description.format)) {
        const std::size_t pixels =
            static_cast<std::size_t>(texture.width) * texture.height;
        widened.resize(pixels * 4u);
        for (std::size_t i = 0; i < pixels; ++i) {
            const std::uint8_t r = texels[i * channels];
            const std::uint8_t g = channels == 2u ? texels[i * 2u + 1u] : r;
            widened[i * 4u + 0u] = r;
            widened[i * 4u + 1u] = g;
            widened[i * 4u + 2u] = channels == 2u ? 0u : r;
            widened[i * 4u + 3u] = 255u;
        }
        description.format = VK_FORMAT_R8G8B8A8_SRGB;
        description.components = VkComponentMapping{};
        texels = widened.data();
        size = static_cast<VkDeviceSize>(widened.size());
    }
    description.usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    description.debugName = texture.debugName;

    VulkanImage image(_allocator, description);

    BufferDescription staging;
    staging.size = size;
    staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    staging.domain = BufferDomain::HostUpload;
    staging.debugName = texture.debugName + ".staging";
    VulkanBuffer upload(_allocator, staging);
    upload.Write(texels, size);

    _context.SubmitImmediate([&](VkCommandBuffer command) {
        image.RecordBarrier(command, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                            VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT);

        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {texture.width, texture.height, 1};
        vkCmdCopyBufferToImage(command, upload.Handle(), image.Handle(),
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        image.RecordBarrier(command, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COPY_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    });

    return image;
}

void PathTracer::UploadTextures(
    const std::vector<std::shared_ptr<const TextureImage>>& textures,
    std::int32_t domeSlot)
{
    // A slot holding the image it held last time keeps its GPU copy. Without
    // this every publication -- a transform dragged, a light changed --
    // uploaded every texture in the scene again, each through its own staging
    // buffer and its own synchronous submission.
    std::vector<VulkanImage> pool(textures.size());
    std::vector<std::uint64_t> poolBytes(textures.size(), 0);
    std::vector<std::uint8_t> poolFlags(textures.size(), 0);
    // Slots the new scene no longer has are freed before anything new is
    // allocated, for the same reason a replaced slot is.
    if (_texturePool.size() > textures.size()) {
        _texturePool.resize(textures.size());
    }
    // Compressed or not is a property of every image on the device, so a
    // change of setting makes none of them reusable -- and the sizes of those
    // that did not fit were sizes in the other form.
    const bool compress = _textureCompression && SupportsTextureCompression();
    if (compress != _uploadedCompressed) {
        _uploadedTextures.clear();
        _textureUnplaced.clear();
        _uploadedCompressed = compress;
    }
    _texturesCompressed = 0;
    _texturesNotCompressed = 0;
    _texturesAuthoredCompressed = 0;
    _textureSlotBytes.resize(_texturePool.size(), 0);
    _textureFlags.resize(_texturePool.size(), 0);
    _textureUnplaced.resize(textures.size());

    // An upload that throws -- the device out of memory after all -- leaves the
    // images that were kept where they were. They were moved out of the pool as
    // they were counted, and it would go on recording them as uploaded while
    // every material drew the placeholder.
    struct KeepOnFailure {
        std::vector<VulkanImage>& from;
        std::vector<VulkanImage>& to;
        const std::vector<std::shared_ptr<const TextureImage>>& uploaded;
        bool done = false;
        ~KeepOnFailure()
        {
            for (std::size_t slot = 0; !done && slot < from.size() &&
                                       slot < to.size() && slot < uploaded.size();
                 ++slot) {
                if (uploaded[slot] && from[slot].Valid()) {
                    to[slot] = std::move(from[slot]);
                }
            }
        }
    } keep{pool, _texturePool, _uploadedTextures};

    // What the pool may hold. A device allocation that cannot be met does not
    // fail cleanly everywhere -- NVIDIA's Windows driver, with the device full,
    // waited inside vkAllocateMemory for over an hour -- so a texture is
    // uploaded only when it fits, checked against what the device has free
    // now (other processes included, given VK_EXT_memory_budget) less a
    // reserve for what SetScene builds after the textures: the geometry, its
    // acceleration structures, and the frame's buffers. A tenth of the
    // device, and never under 256 MB.
    const auto& memory = _context.MemoryProperties();
    std::uint64_t deviceBytes = 0;
    for (std::uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
        if ((memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
            deviceBytes += memory.memoryHeaps[i].size;
        }
    }
    const std::uint64_t reserve =
        std::max<std::uint64_t>(256ull << 20, deviceBytes / 10);
    std::uint64_t held = 0;
    _texturesOverBudget = 0;
    _textureBytesOverBudget = 0;
    _textureBudget = _textureMemoryLimit;
    _texturesDecoded = 0;
    _textureBytesDecoded = 0;
    const auto fits = [&](std::uint64_t bytes) {
        if (_textureMemoryLimit != 0 && held + bytes > _textureMemoryLimit) {
            return false;
        }
        const std::uint64_t available = _allocator.DeviceLocalBytesAvailable();
        const std::uint64_t usable = available > reserve ? available - reserve : 0;
        if (bytes > usable) {
            if (_textureMemoryLimit == 0 || held + usable < _textureBudget) {
                _textureBudget = held + usable;
            }
            return false;
        }
        return true;
    };
    const auto leaveOut = [&](std::size_t slot,
                              const std::shared_ptr<const TextureImage>& texture,
                              std::uint64_t bytes) {
        // The placeholder, and the slot is left unrecorded so that a later
        // publication tries this image again rather than keeping the
        // placeholder as though it were the upload. Its size is remembered,
        // so that trying again does not mean decoding it again only to find
        // it still does not fit.
        ++_texturesOverBudget;
        _textureBytesOverBudget += bytes;
        _textureUnplaced[slot] = {texture, bytes};
    };

    // The dome's map first: when not everything fits, a scene should lose
    // surface detail before it loses the light that illuminates all of it.
    std::vector<std::size_t> order;
    order.reserve(textures.size());
    if (domeSlot >= 0 && static_cast<std::size_t>(domeSlot) < textures.size()) {
        order.push_back(static_cast<std::size_t>(domeSlot));
    }
    for (std::size_t slot = 0; slot < textures.size(); ++slot) {
        if (static_cast<std::int32_t>(slot) != domeSlot) {
            order.push_back(slot);
        }
    }

    // --- What is kept, what goes, and what has to be uploaded ----------------
    std::vector<std::size_t> pending;
    for (const std::size_t slot : order) {
        const std::shared_ptr<const TextureImage>& texture = textures[slot];
        if (slot < _uploadedTextures.size() && slot < _texturePool.size() &&
            texture == _uploadedTextures[slot]) {
            // Kept, unless a limit lowered since it was uploaded no longer
            // admits it. The device's free memory is not asked: the image
            // already holds its share of it.
            const std::uint64_t bytes = _textureSlotBytes[slot];
            if (_texturePool[slot].Valid() && _textureMemoryLimit != 0 &&
                held + bytes > _textureMemoryLimit) {
                _texturePool[slot] = VulkanImage();
                _uploadedTextures[slot].reset();
                leaveOut(slot, texture, bytes);
                continue;
            }
            pool[slot] = std::move(_texturePool[slot]);
            if (pool[slot].Valid()) {
                ++_texturesReused;
                poolBytes[slot] = bytes;
                poolFlags[slot] = _textureFlags[slot];
                held += poolBytes[slot];
            }
            continue;
        }
        // The image this slot held is released before its replacement is
        // allocated. Every submission waits for the device, so nothing in
        // flight still reads it, and holding it would make a scene whose
        // every texture changed -- a texture quality changed -- need its old
        // and new sets on the device at once.
        if (slot < _texturePool.size()) {
            _texturePool[slot] = VulkanImage();
        }
        if (slot < _uploadedTextures.size()) {
            _uploadedTextures[slot].reset();
        }
        if (!texture || !texture->Valid()) {
            // A texture that failed to decode still occupies its pool slot, so
            // every material's slot table keeps pointing at the right
            // neighbours. The slot resolves to the placeholder.
            continue;
        }
        if (_textureUnplaced[slot].first == texture) {
            if (_textureUnplaced[slot].second == 0) {
                continue;   // it failed to decode, and was reported then
            }
            if (!fits(_textureUnplaced[slot].second)) {
                leaveOut(slot, texture, _textureUnplaced[slot].second);
                continue;
            }
        }
        _textureUnplaced[slot] = {};
        pending.push_back(slot);
    }

    // --- Decode ahead, upload in order, let each go ---------------------------
    // A deferred image is decoded here, on every hardware thread, and each is
    // uploaded and released as soon as it is its turn. Decoding runs ahead of
    // the upload by a bounded window -- in images and in bytes held -- so the
    // host holds a few decoded images, never the scene's: ALab decodes to more
    // than the 31 GB of the machine it was measured on. An image that already
    // holds its texels -- a dome's map, which the host reads too -- is
    // uploaded as it is.
    //
    // The uploads stay in slot order, dome first, so which images a tight
    // budget leaves out is the same on every run. The decode does not wait
    // for that order: it used to go in batches of one image per thread, each
    // batch waiting for its slowest image, and on a scene read over a network
    // share one large file at a time held eleven threads idle.
    struct Prepared {
        TextureImage image;
        bool ok = false;       ///< `image` holds what to upload
        bool failed = false;   ///< a deferred image that would not decode
        bool compressed = false;
        bool notCompressible = false;
        /// Arrived block-compressed -- a DDS file's own blocks -- and is
        /// uploaded as it is, whatever the compression setting says.
        bool authoredCompressed = false;
        std::uint64_t decodedBytes = 0;
    };
    std::vector<Prepared> prepared(pending.size());
    const auto prepareOne = [&](Prepared& out, std::size_t slot) {
        const TextureImage& source = *textures[slot];
        const bool compressThis =
            compress && static_cast<std::int32_t>(slot) != domeSlot;
        const TextureImage* image = &source;
        if (source.Deferred()) {
            std::string error;
            bool decoded = false;
            try {
                decoded = source.decode(&out.image, &error) &&
                          out.image.Valid() && !out.image.Deferred();
            } catch (const std::exception&) {
                decoded = false;
            }
            if (!decoded) {
                out.failed = true;
                return;
            }
            out.decodedBytes = out.image.texels.size();
            out.ok = true;
            image = &out.image;
        }
        if (TexelIsCompressed(image->format)) {
            // Already blocks. Uploaded as authored: re-encoding them would
            // cost the time and the quality of a second lossy pass, and
            // leaving them out with compression off would decode them for
            // nothing. A device without BC sampling cannot use them, and
            // every desktop GPU has it, so that is a failure, not a path.
            if (!SupportsTextureCompression()) {
                out.ok = false;
                out.failed = true;
                std::fprintf(stderr,
                             "hdClaude: texture %s is block-compressed and "
                             "this device cannot sample BC formats\n",
                             image->debugName.c_str());
                return;
            }
            out.authoredCompressed = true;
            return;
        }
        if (!compressThis) {
            return;   // uploaded as decoded, or from the source itself
        }
        if (image->displaces) {
            out.notCompressible = true;
            return;
        }
        // Compressed on the thread that decoded it, so the encode runs
        // in parallel too, and the uncompressed copy goes at once.
        TextureImage blocks;
        const char* reason = nullptr;
        if (CompressTexture(*image, &blocks, &reason)) {
            out.image = std::move(blocks);
            out.ok = true;
            out.compressed = true;
        } else {
            out.notCompressible = true;
            if (EnvironmentFlag("HDCLAUDE_TRACE")) {
                std::fprintf(stderr,
                             "hdClaude: texture %s left uncompressed: %s\n",
                             image->debugName.c_str(),
                             reason ? reason : "unknown");
            }
        }
    };
    Progress progress("textures", pending.size());
    const std::size_t threads =
        std::max<std::size_t>(1, std::thread::hardware_concurrency());
    PrepareAhead(
        pending.size(), threads * 4, DecodeAheadBytes(),
        [&](std::size_t i) -> std::uint64_t {
            prepareOne(prepared[i], pending[i]);
            return prepared[i].image.texels.size();
        },
        [&](std::size_t i) {
            const std::size_t slot = pending[i];
            const std::shared_ptr<const TextureImage>& texture = textures[slot];
            if (prepared[i].failed) {
                // Reported by the decoder; remembered so it is not retried
                // until the slot holds a different image.
                _textureUnplaced[slot] = {texture, 0};
                progress.Advance();
                return;
            }
            const TextureImage& image = prepared[i].ok ? prepared[i].image : *texture;
            if (texture->Deferred()) {
                ++_texturesDecoded;
                _textureBytesDecoded += prepared[i].decodedBytes;
            }
            _texturesCompressed += prepared[i].compressed ? 1u : 0u;
            _texturesNotCompressed += prepared[i].notCompressible ? 1u : 0u;
            _texturesAuthoredCompressed += prepared[i].authoredCompressed ? 1u : 0u;
            const std::uint64_t bytes = image.texels.size();
            if (!fits(bytes)) {
                leaveOut(slot, texture, bytes);
                prepared[i] = {};
                progress.Advance();
                return;
            }
            pool[slot] = UploadTexture(image);
            poolBytes[slot] = bytes;
            poolFlags[slot] =
                static_cast<std::uint8_t>((image.topDown ? kTextureTopDown : 0u) |
                                          (image.signedNormal ? kTextureSignedNormal : 0u));
            held += bytes;
            ++_texturesUploaded;
            _textureBytesUploaded += bytes;
            prepared[i] = {};
            progress.Advance(bytes);
        });

    keep.done = true;
    _texturePool = std::move(pool);
    _textureSlotBytes = std::move(poolBytes);
    _textureFlags = std::move(poolFlags);
    _uploadedTextures = textures;
    for (std::size_t slot = 0; slot < _texturePool.size(); ++slot) {
        if (!_texturePool[slot].Valid()) {
            _uploadedTextures[slot].reset();
        }
    }
    if (_texturesOverBudget == 0) {
        _textureBudget = 0;
    }
}

bool PathTracer::SupportsTextureCompression() const
{
    return _context.Capabilities().textureCompressionBC;
}

std::vector<VkDescriptorImageInfo> PathTracer::TextureBindingsFor(
    int material) const
{
    const std::vector<std::uint32_t>* slots = nullptr;
    if (material == kTraversalTextures) {
        slots = &_traversalTextureSlots;
    } else if (material >= 0 &&
        static_cast<std::size_t>(material) < _materialTextureSlots.size()) {
        slots = &_materialTextureSlots[static_cast<std::size_t>(material)];
    }
    return TextureBindings(slots);
}

std::vector<VkDescriptorImageInfo> PathTracer::TextureBindings(
    const std::vector<std::uint32_t>* slots) const
{
    // Every element is written, the unused tail included. A declared
    // descriptor that is never written is undefined the moment a shader
    // indexes it, and an out-of-range index in generated code should give a
    // wrong pixel rather than a lost device.
    std::vector<VkDescriptorImageInfo> bindings(kTextureCapacity);

    for (std::uint32_t i = 0; i < kTextureCapacity; ++i) {
        VkImageView view = _placeholderTexture.View();
        if (slots != nullptr && i < slots->size()) {
            const std::uint32_t pool = (*slots)[i];
            if (pool < _texturePool.size() && _texturePool[pool].Valid()) {
                view = _texturePool[pool].View();
            }
        }
        bindings[i].sampler = _sampler;
        bindings[i].imageView = view;
        bindings[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return bindings;
}

VulkanBuffer PathTracer::TextureFlags(
    const std::vector<std::uint32_t>* slots, const char* name) const
{
    std::uint32_t words[2 * kTextureFlagWords] = {};
    if (slots != nullptr) {
        for (std::size_t i = 0; i < slots->size() && i < kTextureCapacity; ++i) {
            const std::uint32_t pool = (*slots)[i];
            if (pool >= _textureFlags.size() || pool >= _texturePool.size() ||
                !_texturePool[pool].Valid()) {
                continue;
            }
            const std::uint32_t bit = 1u << (i % 32);
            if (_textureFlags[pool] & kTextureTopDown) {
                words[i / 32] |= bit;
            }
            if (_textureFlags[pool] & kTextureSignedNormal) {
                words[kTextureFlagWords + i / 32] |= bit;
            }
        }
    }
    // Host-visible and written once: it changes only with a published scene.
    BufferDescription description;
    description.size = sizeof(words);
    description.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    description.domain = BufferDomain::HostUpload;
    description.debugName = name;
    VulkanBuffer buffer(_allocator, description);
    if (buffer.Valid()) {
        buffer.Write(words, sizeof(words));
    }
    return buffer;
}

const VulkanBuffer& PathTracer::TextureFlagsFor(int material) const
{
    if (material == kTraversalTextures) {
        return _traversalTextureFlags;
    }
    if (material >= 0 &&
        static_cast<std::size_t>(material) < _materialTextureFlags.size()) {
        return _materialTextureFlags[static_cast<std::size_t>(material)];
    }
    return _noTextureFlags;
}

const Scene& PathTracer::ApplyDisplacement(
    const Scene& scene, const std::vector<CompiledMaterial>& materials,
    Scene* storage)
{
    _lastDisplaced = 0;
    _lastDisplacementReused = 0;

    bool anyMaterialDisplaces = false;
    for (const CompiledMaterial& material : materials) {
        if (material.Displaces()) {
            anyMaterialDisplaces = true;
            break;
        }
    }
    if (!anyMaterialDisplaces) {
        // Every scene hdClaude has rendered so far. Nothing is copied and
        // nothing is allocated.
        _displacePasses.clear();
        _displacedPositions.clear();
        return scene;
    }

    // Which material displaces each prototype.
    //
    // A prototype is displaced once, because it has one set of vertices, and
    // it is shared by every instance that names it. Two materials asking for
    // two different displacements of one prototype is therefore a question
    // the geometry cannot answer, and it is reported rather than settled by
    // taking whichever was found first -- a subset that displaces and a
    // sibling subset that does not still share the vertices along the seam
    // between them.
    std::vector<int> displacer(scene.prototypes.size(), -1);
    std::vector<bool> conflicted(scene.prototypes.size(), false);
    const auto note = [&](std::size_t prototype, std::uint32_t material) {
        if (prototype >= displacer.size() || material >= materials.size() ||
            !materials[material].Displaces()) {
            return;
        }
        if (displacer[prototype] < 0) {
            displacer[prototype] = static_cast<int>(material);
        } else if (displacer[prototype] != static_cast<int>(material)) {
            conflicted[prototype] = true;
        }
    };

    for (std::size_t p = 0; p < scene.prototypes.size(); ++p) {
        for (const std::uint32_t material :
             scene.prototypes[p].triangleMaterials) {
            note(p, material);
        }
    }
    for (const MeshInstance& instance : scene.instances) {
        note(instance.prototype, instance.material);
    }

    *storage = scene;
    std::unordered_map<std::uint64_t, DisplacedPositions> stillUsed;
    bool displacedAny = false;

    for (std::size_t p = 0; p < storage->prototypes.size(); ++p) {
        if (displacer[p] < 0) {
            continue;
        }
        MeshPrototype& prototype = storage->prototypes[p];
        const CompiledMaterial& material =
            materials[static_cast<std::size_t>(displacer[p])];

        // Keyed on the program and on what it reads, not on the material's
        // index: a scene that reorders its materials has not changed any of
        // them, and recompiling on a reorder is exactly the reuse failure the
        // prototype fingerprints exist to avoid.
        std::uint64_t program = Fnv1a64(
            material.displaceSpirv.data(),
            material.displaceSpirv.size() * sizeof(std::uint32_t));
        program = HashCombine(
            program, static_cast<std::uint64_t>(material.displacementSpace));
        for (const std::uint32_t slot : material.displaceTextureSlots) {
            program = HashCombine(program, slot);
        }

        // The geometry, and the primvars the program reads by name, which the
        // fingerprint leaves out because no acceleration structure holds them.
        std::uint64_t geometry = prototype.Fingerprint();
        for (const PrimvarRead& read : material.displacePrimvarReads) {
            for (const MeshPrimvar& primvar : prototype.primvars) {
                if (primvar.name == read.name && primvar.kind == read.kind) {
                    geometry = HashCombine(geometry, PrimvarNameHash(primvar.name));
                    geometry = HashCombine(
                        geometry, PrimvarEntry::Format(primvar.kind,
                                                       primvar.interpolation));
                    geometry = HashCombine(geometry, primvar.values.ContentHash());
                }
            }
        }
        const std::uint64_t key = HashCombine(geometry, program);

        const auto report = [&](const char* why) {
            if (_displacementReported.insert(key).second) {
                std::fprintf(stderr,
                             "hdClaude: prototype '%s' is not displaced: %s\n",
                             prototype.debugName.c_str(), why);
            }
        };

        if (conflicted[p]) {
            report("two materials ask for two different displacements of it, "
                   "and it has one set of vertices");
            continue;
        }
        if (prototype.IsCurve()) {
            report("it is a curve, and a curve has no surface "
                   "parameterisation to displace along");
            continue;
        }

        // The normal of a displaced surface is the displaced surface's
        // normal. Whatever the mesh carried describes where the surface used
        // to be, and shading with it would light a shape that is no longer
        // there -- every peak of a displaced height field would be lit as
        // though it were still the flat plane it was cut from.
        //
        // Recomputed from the moved positions by the same accumulation the
        // frames use, so a vertex gets one normal and the surface stays
        // closed. A face-varying array cannot survive that: its two normals
        // at a crease belong to the undisplaced faces, and the displaced
        // vertex has one position and one neighbourhood. It is said rather
        // than silently dropped.
        const auto renormalise = [&]() {
            if (prototype.normalsPerCorner && !prototype.normals.empty()) {
                report("its face-varying normals describe the surface before "
                       "it moved; the displaced surface is shaded with the "
                       "normals of the shape it now has");
            }
            prototype.normals.clear();
            prototype.normalsPerCorner = false;
            VertexFrames moved = ComputeVertexFrames(prototype, true);
            prototype.normals = std::move(moved.normals);
        };

        // The slots are part of the key and what is in them is not: an image
        // is replaced in its slot when the texture quality changes or its file
        // does. As uploaded, so an image that did not fit and now does counts
        // as another.
        DisplacedPositions made;
        for (const std::uint32_t slot : material.displaceTextureSlots) {
            made.textures.push_back(slot < _uploadedTextures.size()
                                        ? _uploadedTextures[slot]
                                        : nullptr);
        }
        if (material.displaceReadsTime) {
            made.frame = _sceneFrame;
            made.timeCodesPerSecond = _sceneTimeCodesPerSecond;
        }

        const auto cached = _displacedPositions.find(key);
        if (cached != _displacedPositions.end() &&
            cached->second.textures == made.textures &&
            cached->second.frame == made.frame &&
            cached->second.timeCodesPerSecond == made.timeCodesPerSecond) {
            prototype.positions = cached->second.positions;
            stillUsed.emplace(key, cached->second);
            renormalise();
            ++_lastDisplacementReused;
            displacedAny = true;
            continue;
        }

        auto pass = _displacePasses.find(program);
        if (pass == _displacePasses.end()) {
            DisplacementPass created(_context, material.displaceSpirv,
                                     material.displacementSpace,
                                     material.debugName + ".displace");
            if (!created.Valid()) {
                report("its displacement program did not make a pipeline");
                continue;
            }
            pass = _displacePasses.emplace(program, std::move(created)).first;
        }
        // Written every publication rather than once at creation: the texture
        // pool is rebuilt with the scene, so a pass kept from the last one
        // holds image views that no longer exist.
        pass->second.SetTime(
            static_cast<float>(_sceneFrame),
            static_cast<float>(_sceneTimeCodesPerSecond > 0.0
                                   ? _sceneFrame / _sceneTimeCodesPerSecond
                                   : 0.0));
        pass->second.SetTextures(
            TextureBindings(&material.displaceTextureSlots),
            TextureFlags(&material.displaceTextureSlots,
                               "displace.textureFlags"));

        const VertexFrames frames = ComputeVertexFrames(prototype);
        std::vector<float> displaced =
            pass->second.Displace(_allocator, prototype, frames,
                                  material.displacePrimvarReads);
        if (displaced.size() != prototype.positions.size()) {
            report("the displacement pass produced nothing for it");
            continue;
        }
        // How far it actually moved, before the positions are replaced.
        //
        // Reported because "the displacement did not happen" and "the
        // displacement happened and was too small to see" are the same picture
        // and completely different problems, and nothing else in the renderer
        // can tell them apart. A range whose two ends are equal is a constant
        // displacement, which is what a material sampling a texture on a mesh
        // with no texture coordinates produces.
        // Read through a const view: `prototype` shares its arrays with the
        // published scene, and a non-const read would copy them.
        const SharedVector<float>& authored = prototype.positions;
        float shortest = std::numeric_limits<float>::max();
        float longest = 0.0f;
        for (std::size_t v = 0; v + 2 < displaced.size(); v += 3) {
            const float dx = displaced[v + 0] - authored[v + 0];
            const float dy = displaced[v + 1] - authored[v + 1];
            const float dz = displaced[v + 2] - authored[v + 2];
            const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
            shortest = std::min(shortest, moved);
            longest = std::max(longest, moved);
        }
        if (shortest > longest) {
            shortest = 0.0f;
        }
        std::fprintf(stderr,
                     "hdClaude: displaced '%s' by %.6g to %.6g over %zu "
                     "vertices%s%c",
                     prototype.debugName.c_str(),
                     static_cast<double>(shortest),
                     static_cast<double>(longest), prototype.VertexCount(),
                     longest - shortest <= 1.0e-9f
                         ? " (the same everywhere, so the surface keeps its "
                           "shape and only its size changes)"
                         : "",
                     10);

        made.positions = displaced;
        stillUsed.emplace(key, std::move(made));
        prototype.positions = std::move(displaced);
        renormalise();
        ++_lastDisplaced;
        displacedAny = true;
    }

    // Only what this scene used survives, so a cache entry does not outlive
    // the geometry it belongs to.
    _displacedPositions = std::move(stillUsed);

    if (!displacedAny) {
        *storage = Scene();
        return scene;
    }
    return *storage;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> PathTracer::UploadPrimvars(
    const Scene& scene, const std::vector<CompiledMaterial>& materials,
    const TraversalPrograms& traversal)
{
    std::vector<std::pair<std::uint32_t, std::uint32_t>> runs(
        scene.prototypes.size(), {0u, 0u});
    std::map<std::pair<std::uint64_t, std::size_t>, VulkanBuffer> used;

    std::set<PrimvarRead> wanted;
    for (const CompiledMaterial& material : materials) {
        wanted.insert(material.primvarReads.begin(), material.primvarReads.end());
    }
    wanted.insert(traversal.primvarReads.begin(), traversal.primvarReads.end());

    // Where each prototype's placements are, for the primvars that have one
    // value a placement. Found only when there is such a primvar: a stage can
    // have fifty million placements.
    struct Placements {
        std::size_t first = 0;
        std::size_t last = 0;
        std::size_t count = 0;
    };
    std::vector<Placements> placements;
    const auto placementsOf = [&](std::size_t prototype) -> const Placements& {
        if (placements.empty()) {
            placements.resize(scene.prototypes.size());
            for (std::size_t i = 0; i < scene.instances.size(); ++i) {
                if (scene.instances[i].prototype >= placements.size()) {
                    continue;
                }
                Placements& entry = placements[scene.instances[i].prototype];
                if (entry.count++ == 0) {
                    entry.first = i;
                }
                entry.last = i;
            }
        }
        return placements[prototype];
    };

    // Small primvars -- a constant, a few hundred instances' colours -- are
    // packed into one buffer: a stage can have a constant on every one of tens
    // of thousands of meshes, and a buffer each would run into the device's
    // allocation limit before its memory.
    constexpr std::size_t kOwnBuffer = 16384;   // words
    std::vector<std::uint32_t> pool;
    std::map<std::pair<std::uint64_t, std::size_t>, std::size_t> pooled;
    std::vector<PrimvarEntry> table;
    std::vector<std::pair<std::size_t, std::size_t>> inPool;   // row, offset

    for (std::size_t p = 0; p < scene.prototypes.size() && !wanted.empty(); ++p) {
        const MeshPrototype& prototype = scene.prototypes[p];
        const std::size_t first = table.size();
        for (const MeshPrimvar& primvar : prototype.primvars) {
            if (wanted.count({primvar.name, primvar.kind}) == 0) {
                continue;
            }
            // The kernels index these with nothing to stop them, so a count
            // that does not describe the prototype is refused here.
            std::size_t expected = 1;
            std::size_t firstPlacement = 0;
            switch (primvar.interpolation) {
                case PrimvarInterpolation::Constant:
                    break;
                case PrimvarInterpolation::Primitive:
                    expected = prototype.PrimitiveCount();
                    break;
                case PrimvarInterpolation::Vertex:
                    expected = prototype.IsCurve() ? 0 : prototype.VertexCount();
                    break;
                case PrimvarInterpolation::Corner:
                    expected = prototype.PrimitiveCount() *
                               (prototype.IsCurve() ? 2 : 3);
                    break;
                case PrimvarInterpolation::Instance: {
                    const Placements& placed = placementsOf(p);
                    firstPlacement = placed.first;
                    expected = placed.count == 0 ||
                                       placed.last - placed.first + 1 == placed.count
                                   ? placed.count
                                   : 0;
                    break;
                }
            }
            if (expected == 0 || primvar.ElementCount() != expected ||
                primvar.values.size() != expected * primvar.kind.components) {
                if (expected != 0 || primvar.ElementCount() != 0) {
                    std::fprintf(stderr,
                                 "hdClaude: prototype '%s' has %zu values of "
                                 "primvar '%s' where %zu are needed; the "
                                 "material's default is used\n",
                                 prototype.debugName.c_str(),
                                 primvar.ElementCount(), primvar.name.c_str(),
                                 expected);
                }
                continue;
            }

            PrimvarEntry entry;
            entry.name = PrimvarNameHash(primvar.name);
            entry.format =
                PrimvarEntry::Format(primvar.kind, primvar.interpolation);
            entry.firstPlacement = static_cast<std::uint32_t>(firstPlacement);

            const std::pair<std::uint64_t, std::size_t> key{
                primvar.values.ContentHash(), primvar.values.size()};
            if (primvar.values.size() < kOwnBuffer) {
                const auto [found, inserted] = pooled.try_emplace(key, pool.size());
                if (inserted) {
                    pool.insert(pool.end(), primvar.values.begin(),
                                primvar.values.end());
                }
                inPool.emplace_back(table.size(), found->second);
            } else {
                auto found = used.find(key);
                if (found == used.end()) {
                    const auto kept = _primvarBuffers.find(key);
                    VulkanBuffer buffer =
                        kept != _primvarBuffers.end()
                            ? std::move(kept->second)
                            : UploadStorage(_context, _allocator,
                                            primvar.values.data(),
                                            primvar.values.size() *
                                                sizeof(std::uint32_t),
                                            "primvar");
                    found = used.emplace(key, std::move(buffer)).first;
                }
                entry.values = found->second.DeviceAddress();
            }
            table.push_back(entry);
        }
        runs[p] = {static_cast<std::uint32_t>(first),
                   static_cast<std::uint32_t>(table.size() - first)};
    }

    _primvarBuffers = std::move(used);
    _primvarPool = VulkanBuffer();
    _primvarTable = VulkanBuffer();
    if (!pool.empty()) {
        _primvarPool = UploadStorage(_context, _allocator, pool.data(),
                                     pool.size() * sizeof(std::uint32_t),
                                     "primvarPool");
        for (const auto& [row, offset] : inPool) {
            table[row].values =
                _primvarPool.DeviceAddress() + offset * sizeof(std::uint32_t);
        }
    }
    // Each run as the kernels go through it. Once the addresses are in, since
    // `inPool` names rows by where they were made.
    for (const auto& [first, count] : runs) {
        std::stable_sort(table.begin() + first, table.begin() + first + count,
                         [](const PrimvarEntry& a, const PrimvarEntry& b) {
                             return a.Order() < b.Order();
                         });
    }
    if (!table.empty()) {
        _primvarTable = UploadStorage(_context, _allocator, table.data(),
                                      table.size() * sizeof(PrimvarEntry),
                                      "primvarTable");
    }
    return runs;
}

void PathTracer::SetScene(const Scene& publishedScene,
                          const std::vector<CompiledMaterial>& materials,
                          const TraversalPrograms& traversal)
{
    _context.RequireLive("PathTracer::SetScene");

    // --- Pipelines, started first --------------------------------------------
    // Every pipeline this scene needs and does not already have, compiled on
    // worker threads (PipelineBuilds) while the textures below are read and
    // uploaded, and collected before the shading section needs them.
    const std::vector<BindingDescription> bindings = KernelBindings();
    std::vector<PipelineBuilds::Job> jobs;

    // The traversal kernels: the scene's, when it has cut-out materials, and
    // the defaults otherwise -- each rebuilt only when what it is built from
    // changed. The descriptor sets are rewritten below with everything else,
    // because the generation is bumped for every publication.
    _traversalPipelinesCreated = 0;
    _traversalPipelineMilliseconds = 0.0;
    const std::vector<std::uint32_t>& extendSpirv =
        traversal.Valid() ? traversal.extendSpirv : _defaultExtendSpirv;
    const std::vector<std::uint32_t>& shadowSpirv =
        traversal.Valid() ? traversal.shadowSpirv : _defaultShadowSpirv;
    const std::uint64_t extendKey = SpirvKey(extendSpirv);
    const std::uint64_t shadowKey = SpirvKey(shadowSpirv);
    ComputePipeline newExtend;
    ComputePipeline newShadow;
    if (!_extend.Valid() || extendKey != _extendKey) {
        jobs.push_back({&extendSpirv, static_cast<std::uint32_t>(sizeof(ExtendPush)),
                        "extend.comp.glsl", &newExtend,
                        &_traversalPipelineMilliseconds});
        ++_traversalPipelinesCreated;
    }
    if (!_shadow.Valid() || shadowKey != _shadowKey) {
        jobs.push_back({&shadowSpirv, 0, "shadow.comp.glsl", &newShadow,
                        &_traversalPipelineMilliseconds});
        ++_traversalPipelinesCreated;
    }

    // One shading pipeline per material, each that material's generated
    // program joined to the shade kernel, so the dispatch contains only that
    // material's code. A material whose program the last publication already
    // had keeps that pipeline. Of those still to build, the first of each
    // program goes first and the repeats -- materials sharing one program
    // under different textures -- last, so a repeat usually finds its twin
    // already in the pipeline cache rather than compiling alongside it.
    constexpr std::size_t kNotKept = std::numeric_limits<std::size_t>::max();
    std::vector<ComputePipeline> shade(materials.size());
    std::vector<std::uint64_t> shadeKeys(materials.size(), 0);
    std::vector<std::size_t> keptFrom(materials.size(), kNotKept);
    _shadePipelinesCreated = 0;
    _shadePipelineMilliseconds = 0.0;
    {
        std::unordered_multimap<std::uint64_t, std::size_t> previous;
        for (std::size_t i = 0; i < _shadeKeys.size() && i < _shade.size(); ++i) {
            if (_shade[i].Valid()) {
                previous.emplace(_shadeKeys[i], i);
            }
        }
        std::unordered_set<std::uint64_t> queued;
        std::vector<std::size_t> repeats;
        const auto shadeJob = [&](std::size_t i) {
            return PipelineBuilds::Job{&materials[i].spirv,
                                       static_cast<std::uint32_t>(sizeof(ShadePush)),
                                       "shade." + materials[i].debugName, &shade[i],
                                       &_shadePipelineMilliseconds};
        };
        for (std::size_t i = 0; i < materials.size(); ++i) {
            const std::uint64_t key = SpirvKey(materials[i].spirv);
            shadeKeys[i] = key;
            const auto found = previous.find(key);
            if (found != previous.end()) {
                keptFrom[i] = found->second;
                previous.erase(found);
                continue;
            }
            if (queued.insert(key).second) {
                jobs.push_back(shadeJob(i));
            } else {
                repeats.push_back(i);
            }
            ++_shadePipelinesCreated;
        }
        for (const std::size_t i : repeats) {
            jobs.push_back(shadeJob(i));
        }
    }
    PipelineBuilds builds(_context, bindings, std::move(jobs));

    _traversalTextureSlots =
        traversal.Valid() ? traversal.textureSlots : std::vector<std::uint32_t>();

    // Textures first, because a displacement reads them: a height map is the
    // usual way a displacement varies, and the pass below samples the same
    // pool the shade kernel does.
    _texturesUploaded = 0;
    _textureBytesUploaded = 0;
    _texturesReused = 0;
    UploadTextures(publishedScene.textures, publishedScene.domeTexture);

    // Then the displacement, before anything is built over the geometry. A
    // displacement is where the surface *is*, so an acceleration structure
    // built over the undisplaced mesh would be a structure over the wrong
    // shape -- and the fingerprint that decides whether to rebuild one is
    // taken from the displaced positions, so a displacement that changed is a
    // rebuild and one that did not is not.
    Scene displacedStorage;
    const Scene& scene =
        ApplyDisplacement(publishedScene, materials, &displacedStorage);

    // Which placements traversal must ask about: those whose material, or one
    // of whose per-primitive materials, is cut out. Only when the kernels can
    // answer -- a cut-out material with no library is drawn opaque, which is
    // what it was before there was one.
    std::vector<bool> nonOpaque;
    if (traversal.Valid() && !traversal.cutoutMaterials.empty()) {
        const std::unordered_set<std::uint32_t> cutout(
            traversal.cutoutMaterials.begin(), traversal.cutoutMaterials.end());
        std::vector<bool> prototypeCutout(scene.prototypes.size(), false);
        for (std::size_t i = 0; i < scene.prototypes.size(); ++i) {
            const MeshPrototype& prototype = scene.prototypes[i];
            for (const std::uint32_t material :
                 prototype.IsCurve() ? prototype.segmentMaterials
                                     : prototype.triangleMaterials) {
                if (cutout.count(material) != 0) {
                    prototypeCutout[i] = true;
                    break;
                }
            }
        }
        nonOpaque.resize(scene.instances.size(), false);
        for (std::size_t i = 0; i < scene.instances.size(); ++i) {
            const MeshInstance& instance = scene.instances[i];
            nonOpaque[i] = cutout.count(instance.material) != 0 ||
                           (instance.prototype < prototypeCutout.size() &&
                            prototypeCutout[instance.prototype]);
        }
    }
    // Which placements bound a fog volume: those whose material is a volume
    // the library answers for. Only a triangle mesh with one material
    // encloses anything; a curve set, or a mesh whose subsets bind other
    // materials, is reported and drawn with the stand-in instead.
    std::vector<bool> fog;
    std::vector<FogVolume> fogTable;
    if (traversal.Valid() && !traversal.volumeMaterials.empty()) {
        const std::unordered_set<std::uint32_t> volumes(
            traversal.volumeMaterials.begin(), traversal.volumeMaterials.end());
        fog.resize(scene.instances.size(), false);
        for (std::size_t i = 0; i < scene.instances.size(); ++i) {
            const MeshInstance& instance = scene.instances[i];
            if (volumes.count(instance.material) == 0 || !instance.visible ||
                instance.prototype >= scene.prototypes.size()) {
                continue;
            }
            const MeshPrototype& prototype = scene.prototypes[instance.prototype];
            if (prototype.IsCurve() || !prototype.triangleMaterials.empty() ||
                prototype.positions.size() < 9) {
                std::fprintf(stderr,
                             "hdClaude: placement %zu is bound to a volume "
                             "material but is not a single-material triangle "
                             "mesh, so it bounds no fog\n",
                             i);
                continue;
            }
            if (fogTable.size() >= kMaxFogVolumes) {
                std::fprintf(stderr,
                             "hdClaude: more than %u fog volumes; placement %zu "
                             "is not walked\n",
                             kMaxFogVolumes, i);
                continue;
            }
            FogVolume entry;
            entry.instance = static_cast<std::uint32_t>(i);
            entry.material = instance.material;
            for (int axis = 0; axis < 3; ++axis) {
                entry.lo[axis] = std::numeric_limits<float>::max();
                entry.hi[axis] = -std::numeric_limits<float>::max();
            }
            for (std::size_t v = 0; v + 2 < prototype.positions.size(); v += 3) {
                for (int axis = 0; axis < 3; ++axis) {
                    entry.lo[axis] = std::min(entry.lo[axis], prototype.positions[v + axis]);
                    entry.hi[axis] = std::max(entry.hi[axis], prototype.positions[v + axis]);
                }
            }
            // Four emission samples across the world-space diagonal. Only a
            // volume that emits with no density to sample against uses it.
            float diagonal = 0.0f;
            for (int axis = 0; axis < 3; ++axis) {
                float extent = 0.0f;
                for (int column = 0; column < 3; ++column) {
                    extent += std::abs(instance.transform.m[4 * axis + column]) *
                              (entry.hi[column] - entry.lo[column]);
                }
                diagonal += extent * extent;
            }
            diagonal = std::sqrt(diagonal);
            entry.emissionRate = diagonal > 0.0f ? 4.0f / diagonal : 0.0f;
            fog[i] = true;
            fogTable.push_back(entry);
        }
    }
    _accelerator->Update(scene, nonOpaque, fog);

    _fogVolumeCount = static_cast<std::uint32_t>(fogTable.size());
    {
        if (fogTable.empty()) {
            fogTable.resize(1);
        }
        const VkDeviceSize size = fogTable.size() * sizeof(FogVolume);
        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "fogVolumes.staging";
        VulkanBuffer upload(_allocator, staging);
        upload.Write(fogTable.data(), size);

        _fogVolumes = MakeStorage(_allocator, size, "fogVolumes");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, upload.Handle(), _fogVolumes.Handle(), 1,
                            &region);
        });
    }

    // --- Per-triangle materials ----------------------------------------------
    // One buffer for the whole scene, with each prototype's run at a known
    // offset. It is deliberately *not* part of the BLAS: a material index
    // changes whenever the material set changes, and folding it into the
    // acceleration structure would throw away the fingerprint reuse that makes
    // a static scene cheap to republish.
    std::vector<std::uint32_t> triangleMaterials;
    std::vector<std::size_t> prototypeMaterialOffset(scene.prototypes.size(),
                                                     std::size_t(-1));
    for (std::size_t i = 0; i < scene.prototypes.size(); ++i) {
        const MeshPrototype& prototype = scene.prototypes[i];
        // Per-primitive materials, whichever kind of primitive this prototype
        // has. A curve's are per segment and a mesh's per triangle, and the
        // buffer, the offsets and the shader's indexing are the same either
        // way: the primitive index a ray query reports is what indexes it.
        const std::vector<std::uint32_t>& perPrimitive =
            prototype.IsCurve() ? prototype.segmentMaterials
                                : prototype.triangleMaterials;
        if (perPrimitive.empty()) {
            continue;
        }
        prototypeMaterialOffset[i] = triangleMaterials.size();
        triangleMaterials.insert(triangleMaterials.end(), perPrimitive.begin(),
                                 perPrimitive.end());
    }

    _triangleMaterials = VulkanBuffer();
    if (!triangleMaterials.empty()) {
        const VkDeviceSize size = triangleMaterials.size() * sizeof(std::uint32_t);
        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "triangleMaterials.staging";
        VulkanBuffer upload(_allocator, staging);
        upload.Write(triangleMaterials.data(), size);

        _triangleMaterials = MakeStorage(_allocator, size, "triangleMaterials");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, upload.Handle(), _triangleMaterials.Handle(),
                            1, &region);
        });
    }

    // --- Primvars ------------------------------------------------------------
    // Beside the acceleration structures rather than in them, as the
    // per-triangle materials are and for the same reason: which primvars are
    // read, and what they hold, changes without the geometry changing.
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> primvarRuns =
        UploadPrimvars(scene, materials, traversal);

    // One volume record per splat prototype, uploaded once and pointed at by
    // every placement of that cloud.
    std::vector<SplatVolume> volumes(scene.splatPrototypes.size());
    for (std::size_t i = 0; i < scene.splatPrototypes.size(); ++i) {
        const BottomLevelStructure* blas =
            _accelerator->SplatBlas(static_cast<std::uint32_t>(i));
        SplatVolume& volume = volumes[i];
        volume = SplatVolume{};
        if (blas == nullptr) {
            continue;
        }
        const SplatGridShape& shape = blas->GridShape();
        for (int axis = 0; axis < 3; ++axis) {
            volume.origin[axis] = shape.origin[axis];
            volume.cellSize[axis] = shape.cellSize[axis];
            volume.resolution[axis] = shape.resolution[axis];
        }
        volume.majorantBound = shape.majorantBound;
        volume.majorant =
            blas->Majorant().Valid() ? blas->Majorant().DeviceAddress() : 0;
        volume.offsets = blas->GridOffsets().Valid()
                             ? blas->GridOffsets().DeviceAddress()
                             : 0;
        volume.indices = blas->GridIndices().Valid()
                             ? blas->GridIndices().DeviceAddress()
                             : 0;
    }

    _splatVolumes = VulkanBuffer();
    if (!volumes.empty()) {
        const VkDeviceSize size = volumes.size() * sizeof(SplatVolume);
        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "splatVolumes.staging";
        VulkanBuffer upload(_allocator, staging);
        upload.Write(volumes.data(), size);

        _splatVolumes = MakeStorage(_allocator, size, "splatVolumes");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, upload.Handle(), _splatVolumes.Handle(), 1,
                            &region);
        });
    }

    // One record per prototype that any placement can name: mesh prototypes,
    // then splat prototypes, then one zeroed record. A placement whose
    // prototype has no structure points at the zeroed one; it is inactive in
    // the top-level structure, so no ray reports it, but the splat walk visits
    // every splat placement and must find nothing there.
    const std::size_t meshPrototypes = scene.prototypes.size();
    const std::size_t splatPrototypes = scene.splatPrototypes.size();
    const std::uint32_t emptyPrototype =
        static_cast<std::uint32_t>(meshPrototypes + splatPrototypes);
    // --- Instance table -----------------------------------------------------
    std::vector<PrototypeGeometry> prototypeTable(meshPrototypes +
                                                  splatPrototypes + 1);
    std::vector<bool> prototypeBuilt(meshPrototypes + splatPrototypes, false);
    for (std::size_t p = 0; p < meshPrototypes; ++p) {
        const BottomLevelStructure* blas =
            _accelerator->Blas(static_cast<std::uint32_t>(p));
        if (blas == nullptr) {
            continue;
        }
        prototypeBuilt[p] = true;
        PrototypeGeometry& entry = prototypeTable[p];
        entry.positions = blas->Positions().DeviceAddress();
        entry.indices = blas->Indices().DeviceAddress();
        entry.segments =
            blas->Segments().Valid() ? blas->Segments().DeviceAddress() : 0;
        entry.normals = blas->Normals().Valid() ? blas->Normals().DeviceAddress() : 0;
        entry.uvs = blas->Uvs().Valid() ? blas->Uvs().DeviceAddress() : 0;
        entry.triangleMaterials = 0;
        if (prototypeMaterialOffset[p] != std::size_t(-1) &&
            _triangleMaterials.Valid()) {
            entry.triangleMaterials =
                _triangleMaterials.DeviceAddress() +
                prototypeMaterialOffset[p] * sizeof(std::uint32_t);
        }
        entry.uvsPerCorner = scene.prototypes[p].uvsPerCorner ? 1u : 0u;
        entry.normalsPerCorner = scene.prototypes[p].normalsPerCorner ? 1u : 0u;
        entry.indices16 = blas->Indices16() ? 1u : 0u;
        if (primvarRuns[p].second > 0) {
            entry.primvars = _primvarTable.DeviceAddress() +
                             primvarRuns[p].first * sizeof(PrimvarEntry);
            entry.primvarCount = primvarRuns[p].second;
        }
    }
    for (std::size_t p = 0; p < splatPrototypes; ++p) {
        const BottomLevelStructure* blas =
            _accelerator->SplatBlas(static_cast<std::uint32_t>(p));
        if (blas == nullptr || !blas->Splats().Valid()) {
            continue;
        }
        prototypeBuilt[meshPrototypes + p] = true;
        PrototypeGeometry& entry = prototypeTable[meshPrototypes + p];
        entry.splats = blas->Splats().DeviceAddress();
        entry.harmonics =
            blas->Harmonics().Valid() ? blas->Harmonics().DeviceAddress() : 0;
        entry.harmonicsDegree = blas->HarmonicsDegree();
        entry.splatKernel = static_cast<std::uint32_t>(blas->Kernel());
        if (_splatVolumes.Valid()) {
            entry.splatVolume =
                _splatVolumes.DeviceAddress() + p * sizeof(SplatVolume);
        }
    }

    // Sized to the scene's instance lists and written *by index*, not
    // appended, because the index a ray query reports is the placement's
    // position in the top-level instance array, which the accelerator keeps in
    // scene order with an inactive entry wherever a placement has no
    // structure.
    const std::size_t placements =
        scene.instances.size() + scene.splatInstances.size();
    std::vector<InstanceRecord> records(placements);
    std::vector<float> history;
    _instancesWithHistory.clear();
    _linkWords = (scene.linkCategoryCount + 31u) / 32u;

    // Attributes, shared by every placement that agrees on all of them.
    //
    // Keyed on the bytes the shaders would read, so two placements share an
    // attribute exactly when no kernel could tell them apart by it. The pick
    // instance is keyed as `index - pickInstance`, which is the same for every
    // placement of one instancer laid out in order: that is what lets a
    // PointInstancer's placements share one. Consecutive placements usually
    // agree, so the last one is compared first and the map is the slow path.
    std::vector<InstanceAttributes> attributes;
    std::vector<std::uint32_t> attributeLinks;
    std::vector<std::uint32_t> attributeCull;
    std::vector<std::int32_t> attributePicks;
    std::unordered_map<std::string, std::uint32_t> attributeByKey;
    std::string key;
    std::string previousKey;
    std::uint32_t previousAttribute = 0;
    std::vector<std::uint32_t> words(std::max<std::uint32_t>(_linkWords, 1u));
    const auto attribute = [&](std::size_t index, std::uint32_t material,
                               std::uint32_t moved, const float colour[3],
                               const std::vector<std::uint32_t>& categories,
                               std::uint32_t cullLinks, std::int32_t pickId,
                               std::int32_t pickInstance) {
        std::fill(words.begin(), words.end(), 0u);
        for (const std::uint32_t category : categories) {
            if (category < scene.linkCategoryCount) {
                words[category / 32u] |= 1u << (category % 32u);
            }
        }
        const std::int32_t pickBase =
            pickInstance < 0
                ? kNoPickInstance
                : static_cast<std::int32_t>(static_cast<std::int64_t>(index) -
                                            pickInstance);
        InstanceAttributes value{};
        value.material = material;
        value.history = moved;
        std::memcpy(value.displayColor, colour, sizeof(value.displayColor));

        key.assign(reinterpret_cast<const char*>(&value), sizeof(value));
        key.append(reinterpret_cast<const char*>(&cullLinks), sizeof(cullLinks));
        key.append(reinterpret_cast<const char*>(&pickId), sizeof(pickId));
        key.append(reinterpret_cast<const char*>(&pickBase), sizeof(pickBase));
        key.append(reinterpret_cast<const char*>(words.data()),
                   _linkWords * sizeof(std::uint32_t));
        if (!attributes.empty() && key == previousKey) {
            return previousAttribute;
        }
        auto [found, inserted] = attributeByKey.try_emplace(
            key, static_cast<std::uint32_t>(attributes.size()));
        if (inserted) {
            attributes.push_back(value);
            attributeLinks.insert(attributeLinks.end(), words.begin(),
                                  words.begin() + _linkWords);
            attributeCull.push_back(cullLinks);
            attributePicks.push_back(pickId);
            attributePicks.push_back(pickBase);
        }
        previousKey = key;
        previousAttribute = found->second;
        return found->second;
    };

    const auto place = [&](std::size_t index, std::uint32_t prototype,
                           const Transform3x4& transform,
                           const Transform3x4* previous) {
        InstanceRecord& record = records[index];
        record.prototype =
            prototype < prototypeBuilt.size() && prototypeBuilt[prototype]
                ? prototype
                : emptyPrototype;
        std::uint32_t moved = kNoHistory;
        if (previous != nullptr &&
            std::memcmp(previous->m, transform.m, sizeof(transform.m)) != 0) {
            moved = static_cast<std::uint32_t>(history.size() / 12);
            history.insert(history.end(), previous->m, previous->m + 12);
            _instancesWithHistory.push_back(static_cast<std::uint32_t>(index));
        }
        return moved;
    };
    for (std::size_t index = 0; index < scene.instances.size(); ++index) {
        const MeshInstance& instance = scene.instances[index];
        const std::uint32_t moved =
            place(index, instance.prototype, instance.transform,
                  instance.hasPreviousTransform ? &instance.previousTransform
                                                : nullptr);
        records[index].attributeIndex = attribute(
            index, instance.material, moved, instance.displayColor,
            instance.linkCategories, instance.cullLinks, instance.pickId,
            instance.pickInstance);
    }
    // Splat placements occupy the table after every mesh placement, which is
    // the numbering the accelerator gives their top-level instances.
    for (std::size_t i = 0; i < scene.splatInstances.size(); ++i) {
        const SplatInstance& instance = scene.splatInstances[i];
        const std::size_t index = scene.instances.size() + i;
        const std::uint32_t moved =
            place(index,
                  static_cast<std::uint32_t>(meshPrototypes + instance.prototype),
                  instance.transform,
                  instance.hasPreviousTransform ? &instance.previousTransform
                                                : nullptr);
        // No material index. A splat cloud is shaded by nothing: its radiance
        // is its own, and index 0 here would name the fallback material as
        // though one applied.
        const float grey[3] = {0.5f, 0.5f, 0.5f};
        records[index].attributeIndex =
            attribute(index, 0u, moved, grey, instance.linkCategories,
                      instance.cullLinks, instance.pickId, instance.pickInstance);
    }
    // Never empty, so every binding below has something to bind.
    if (attributes.empty()) {
        const float grey[3] = {0.5f, 0.5f, 0.5f};
        attribute(0, 0u, kNoHistory, grey, {}, 0u, -1, -1);
    }
    _attributeCount = static_cast<std::uint32_t>(attributes.size());
    _splatInstanceBegin = static_cast<std::uint32_t>(scene.instances.size());
    _splatInstanceCount =
        static_cast<std::uint32_t>(scene.splatInstances.size());
    _instanceCount = static_cast<std::uint32_t>(placements);
    _historySlots = history.size() / 12;

    const auto uploadTable = [&](const void* data, VkDeviceSize size,
                            const char* name) {
        return UploadStorage(_context, _allocator, data, size, name);
    };

    _prototypeTable =
        uploadTable(prototypeTable.data(),
               prototypeTable.size() * sizeof(PrototypeGeometry),
               "prototypeTable");
    _historyTable = VulkanBuffer();
    if (!history.empty()) {
        _historyTable = uploadTable(history.data(), history.size() * sizeof(float),
                               "historyTable");
    }
    _attributeTable =
        uploadTable(attributes.data(),
                    attributes.size() * sizeof(InstanceAttributes),
                    "attributeTable");

    InstanceTableHeader header{};
    header.prototypes = _prototypeTable.DeviceAddress();
    const std::vector<TopLevelStructure>& chunks = _accelerator->Chunks();
    header.chunkCount = static_cast<std::uint32_t>(chunks.size());
    header.chunkSize = _accelerator->ChunkSize();
    for (std::size_t c = 0; c < chunks.size(); ++c) {
        header.structures[c] = chunks[c].DeviceAddress();
        header.placements[c] = chunks[c].InstanceBuffer().Valid()
                                   ? chunks[c].InstanceBuffer().DeviceAddress()
                                   : 0;
    }
    header.history = _historyTable.Valid() ? _historyTable.DeviceAddress() : 0;
    header.attributes = _attributeTable.DeviceAddress();
    {
        // Header and records in one staging write, so the table is one buffer
        // and one binding as it always was. Built in place rather than in a
        // second host array of the same size.
        const VkDeviceSize size =
            sizeof(InstanceTableHeader) + records.size() * sizeof(InstanceRecord);
        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "instanceTable.staging";
        VulkanBuffer source(_allocator, staging);
        source.Write(&header, sizeof(header));
        if (!records.empty()) {
            source.Write(records.data(), records.size() * sizeof(InstanceRecord),
                         sizeof(InstanceTableHeader));
        }
        _instanceTable = MakeStorage(_allocator, size, "instanceTable");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, source.Handle(), _instanceTable.Handle(), 1,
                            &region);
        });
    }

    // --- Light table --------------------------------------------------------
    // Always allocated, even when the scene has no lights: a descriptor set
    // must point at a real buffer, and a null binding is a validation error
    // rather than an empty table. The kernels read frame.lightCount, not the
    // buffer's size, so a one-entry placeholder is never sampled.
    {
        const std::size_t count = std::max<std::size_t>(1, scene.lights.size());
        const VkDeviceSize size = count * sizeof(Light);

        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "lightTable.staging";
        VulkanBuffer upload(_allocator, staging);

        std::vector<Light> lightTable = scene.lights;
        lightTable.resize(count);
        upload.Write(lightTable.data(), size);

        _lightTable = MakeStorage(_allocator, size, "lightTable");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, upload.Handle(), _lightTable.Handle(), 1,
                            &region);
        });
        _lightCount = static_cast<std::uint32_t>(scene.lights.size());
    }

    // --- Lights that send caustic photons ------------------------------------
    // The ones that cast shadows. One that does not already passes through every
    // surface, and one with a shadow link is blocked by some of them and not
    // others, which only its shadow rays can ask. Distant ones first, as the
    // scene lists them, then the lamps, the most powerful first.
    _causticLights.clear();
    _causticDistantLights = 0;
    _causticLightCount = 0;
    // What the paths asked for is still asked for a moment later in the shutter.
    if (!scene.anotherPose) {
        _causticGuided = false;
        _causticIdleCalls = 0;
        _causticFoundNone = false;
    }
    std::vector<std::pair<float, std::uint32_t>> lamps;
    for (std::size_t i = 0; i < scene.lights.size(); ++i) {
        const Light& light = scene.lights[i];
        const float brightest =
            std::max({light.radiance[0], light.radiance[1], light.radiance[2]});
        if (light.castsShadows == 0 || light.shadowLink >= 0 || !(brightest > 0.0f)) {
            continue;
        }
        if (light.type == static_cast<std::uint32_t>(LightType::Distant)) {
            if (_causticLights.size() < kCausticLights) {
                _causticLights.push_back(static_cast<std::uint32_t>(i));
            }
        } else if (light.area > 0.0f) {
            // Its power but for the cone's share: a cone's angle says how much of
            // the light is let out.
            lamps.emplace_back(brightest * light.area *
                                   std::min(1.0f, 1.0f - light.coneCosAngle),
                               static_cast<std::uint32_t>(i));
        }
    }
    _causticDistantLights = static_cast<std::uint32_t>(_causticLights.size());
    std::stable_sort(lamps.begin(), lamps.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& lamp : lamps) {
        if (_causticLights.size() < kCausticLights) {
            _causticLights.push_back(lamp.second);
        }
    }
    if (!_causticLights.empty()) {
        SceneSphere(scene, _causticScene);
        _causticFocus[3] = -1.0f;
        if (!(_causticScene[3] > 0.0f)) {
            _causticLights.clear();
            _causticDistantLights = 0;
        }
    }

    // --- Tabulated emission spectra -------------------------------------------
    // The measured spectra lights refer to through a negative colour
    // temperature (Scene::emitterSpectra). Allocated even when empty, for the
    // reason the light table is: the binding must point at a real buffer, and
    // no light refers into a placeholder.
    {
        std::vector<float> spectra = scene.emitterSpectra;
        if (spectra.empty()) {
            spectra.push_back(0.0f);
        }
        const VkDeviceSize size = spectra.size() * sizeof(float);

        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "emitterSpectra.staging";
        VulkanBuffer upload(_allocator, staging);
        upload.Write(spectra.data(), size);

        _emitterSpectra = MakeStorage(_allocator, size, "emitterSpectra");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, upload.Handle(), _emitterSpectra.Handle(), 1,
                            &region);
        });
    }

    // --- Light links, cull links, pick ids --------------------------------------
    // Per attribute, built with the instance table above: one bit a category
    // and `_linkWords` words an attribute, one cull word an attribute, and a
    // pick id with the base its placements' pick instances are counted from.
    // Shaders reach each through the hit placement's record.
    {
        if (attributeLinks.empty()) {
            attributeLinks.push_back(0u);
        }
        _instanceLinks = uploadTable(attributeLinks.data(),
                                     attributeLinks.size() * sizeof(std::uint32_t),
                                     "instanceLinks");
        _domeLightLink = scene.domeLightLink;
        _domeShadowLink = scene.domeShadowLink;
    }
    {
        // Which kinds of exception any visible placement is, which decides
        // whether the kernels look for exceptions at all. Over placements,
        // because visibility is a placement's and not an attribute's.
        _cullExceptions = 0;
        const auto note = [&](std::uint32_t cullLinks, bool visible) {
            if (!visible) {
                return;
            }
            const std::uint8_t mask = CullInstanceMask(
                cullLinks, scene.cullPrimaryVolumes, scene.cullSecondaryVolumes);
            if (mask & kInstanceMaskPrimaryException) {
                _cullExceptions |= 1u;
            }
            if (mask & kInstanceMaskSecondaryException) {
                _cullExceptions |= 2u;
            }
        };
        for (const MeshInstance& instance : scene.instances) {
            note(instance.cullLinks, instance.visible);
        }
        for (const SplatInstance& instance : scene.splatInstances) {
            note(instance.cullLinks, instance.visible);
        }
        _instanceCullLinks = uploadTable(
            attributeCull.data(), attributeCull.size() * sizeof(std::uint32_t),
            "instanceCullLinks");
        _cullVolumeCount = std::min(scene.cullVolumeCount, kMaxCullVolumes);
        _cullPrimaryVolumes = scene.cullPrimaryVolumes;
        _cullSecondaryVolumes = scene.cullSecondaryVolumes;
        if (!_cullVolumes.Valid()) {
            SetCullVolumes({});
        }
    }
    _instancePicks = uploadTable(attributePicks.data(),
                                 attributePicks.size() * sizeof(std::int32_t),
                                 "instancePicks");

    // --- Textures ------------------------------------------------------------
    // Uploaded at the top of this function, before the displacement pass that
    // samples them.

    // The dome map is bound separately from the array, so it is remembered
    // here rather than resolved per frame -- and, with its sampling
    // distribution below, kept while the published dome is the same image.
    // An HDR sky is the largest image most scenes have, and the distribution
    // over it the most expensive thing built here that is not geometry.
    std::shared_ptr<const TextureImage> dome;
    if (scene.domeTexture >= 0 &&
        static_cast<std::size_t>(scene.domeTexture) < scene.textures.size() &&
        scene.textures[scene.domeTexture] &&
        scene.textures[scene.domeTexture]->Valid()) {
        dome = scene.textures[scene.domeTexture];
    }
    // Bound from its slot in the pool, which already holds it: the map used to
    // be uploaded a second time for this binding, and an HDR sky is the
    // largest image most scenes have. A dome the pool could not fit has no
    // image here, and the environment falls back as for a dome with no map.
    _domeSlot = dome ? scene.domeTexture : -1;
    if (DomeImage() == nullptr) {
        dome.reset();   // recorded as absent, so it counts as new once it fits
    }
    const bool domeChanged = dome != _uploadedDome;
    _uploadedDome = dome;
    std::memcpy(_domeWorldToLight, scene.domeWorldToLight,
                sizeof(_domeWorldToLight));
    std::memcpy(_domeLightToWorld, scene.domeLightToWorld,
                sizeof(_domeLightToWorld));
    _hasDomeLight = scene.hasDomeLight;
    _domeColorTemperature = scene.domeColorTemperature;
    _domeTemperatureScale = scene.domeTemperatureScale;

    // --- The environment's sampling distribution ----------------------------
    // Built from the dome map, if there is one with any light in it. A constant
    // environment needs none: uniform sphere sampling is already its exact
    // density, and building a distribution over one texel would say nothing.
    if (domeChanged || !_environmentDistribution.Valid()) {
        EnvironmentDistribution distribution;
        if (DomeImage() != nullptr) {
            // A dome's map is decoded on the host, which reads it here; one
            // handed over deferred is decoded for this and let go.
            TextureImage decoded;
            std::string error;
            const TextureImage* map = dome.get();
            if (dome->Deferred() && dome->decode(&decoded, &error)) {
                map = &decoded;
            }
            // A deferred image knows its row order only once decoded, which
            // is here; the environment lookup reads it with the distribution.
            _domeTopDown = map->topDown;
            distribution = BuildEnvironmentDistribution(*map);
        }

        const std::vector<float> fallback{0.0f};
        const std::vector<float>& values =
            distribution.Valid() ? distribution.data : fallback;
        const VkDeviceSize size = values.size() * sizeof(float);

        BufferDescription staging;
        staging.size = size;
        staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        staging.domain = BufferDomain::HostUpload;
        staging.debugName = "environmentDistribution.staging";
        VulkanBuffer upload(_allocator, staging);
        upload.Write(values.data(), size);

        _environmentDistribution =
            MakeStorage(_allocator, size, "environmentDistribution");
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            VkBufferCopy region{};
            region.size = size;
            vkCmdCopyBuffer(command, upload.Handle(),
                            _environmentDistribution.Handle(), 1, &region);
        });

        _environmentWidth = distribution.Valid() ? distribution.width : 0;
        _environmentHeight = distribution.Valid() ? distribution.height : 0;
        _environmentConditional =
            distribution.Valid()
                ? static_cast<std::uint32_t>(distribution.ConditionalOffset())
                : 0;
        _environmentDensity =
            distribution.Valid()
                ? static_cast<std::uint32_t>(distribution.DensityOffset())
                : 0;
    }

    // --- Shading pipelines --------------------------------------------------
    // Collected: the compiles started at the top have had the texture upload
    // and the displacement to run in. The cache is saved as soon as it holds
    // anything new, not only when the device is destroyed: a session that
    // ends any other way -- killed while the first frame was still coming,
    // or crashed -- otherwise takes every compile it paid for with it.
    builds.Finish();
    if (builds.Count() > 0) {
        _context.SavePipelineCache();
    }
    if (newExtend.Valid()) {
        _extend = std::move(newExtend);
        _extendKey = extendKey;
    }
    if (newShadow.Valid()) {
        _shadow = std::move(newShadow);
        _shadowKey = shadowKey;
    }
    for (std::size_t i = 0; i < materials.size(); ++i) {
        if (keptFrom[i] != kNotKept) {
            shade[i] = std::move(_shade[keptFrom[i]]);
        }
    }
    _shade = std::move(shade);
    _shadeKeys = std::move(shadeKeys);

    _materialTextureSlots.clear();
    _materialTextureSlots.reserve(materials.size());
    _materialDispersion.clear();
    _materialDispersion.reserve(materials.size());
    _materialThinWalled.clear();
    _materialThinWalled.reserve(materials.size());
    for (const CompiledMaterial& material : materials) {
        _materialTextureSlots.push_back(material.textureSlots);
        _materialDispersion.push_back(material.dispersionAbbe);
        _materialThinWalled.push_back(material.thinWalled ? 1u : 0u);
    }

    // --- The sort's tables ---------------------------------------------------
    // Sized here rather than with the path state, because their stride is the
    // number of materials rather than the number of pixels. Both are allocated
    // even when the scene has no material at all: a descriptor set must name a
    // real buffer, and the kernels read frame.materialCount rather than a
    // buffer's size.
    const auto materialCount = static_cast<std::uint32_t>(_shade.size());
    const std::uint32_t tableEntries = std::max<std::uint32_t>(1, materialCount);
    BufferDescription argsDescription;
    argsDescription.size =
        (VkDeviceSize(kDispatchSlotFirstMaterial) + tableEntries) * kDispatchArgStride;
    argsDescription.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    argsDescription.domain = BufferDomain::DeviceLocal;
    argsDescription.debugName = "sort.dispatchArgs";
    for (FrameSlot& slot : _slots) {
        slot.materialTable = MakeStorage(
            _allocator, VkDeviceSize(tableEntries) * 3 * 4, "sort.materialTable");
        slot.dispatchArgs = VulkanBuffer(_allocator, argsDescription);
    }

    // The command processor reads every slot of an indirect buffer it is
    // pointed at, including one this frame's kernels never wrote. Zeroing
    // means an unwritten slot dispatches nothing rather than whatever the
    // allocation happened to contain.
    _context.SubmitImmediate([&](VkCommandBuffer command) {
        for (FrameSlot& slot : _slots) {
            vkCmdFillBuffer(command, slot.dispatchArgs.Handle(), 0, VK_WHOLE_SIZE, 0);
            vkCmdFillBuffer(command, slot.materialTable.Handle(), 0, VK_WHOLE_SIZE, 0);
        }
    });

    // The flags tables, now that the pool and every material's slots
    // are known. The sets written next read them.
    _materialTextureFlags.clear();
    _materialTextureFlags.reserve(_materialTextureSlots.size());
    for (const std::vector<std::uint32_t>& slots : _materialTextureSlots) {
        _materialTextureFlags.push_back(
            TextureFlags(&slots, "texture.flags.material"));
    }
    _traversalTextureFlags =
        TextureFlags(&_traversalTextureSlots, "texture.flags.traversal");

    // A published scene replaces the shading pipelines, so every set that named
    // the old ones is stale.
    ++_resourceGeneration;
}

void PathTracer::EnsureResolution(std::uint32_t width, std::uint32_t height,
                                  std::uint32_t allocateWidth,
                                  std::uint32_t allocateHeight)
{
    const VkDeviceSize paths = VkDeviceSize(allocateWidth) * allocateHeight;
    if (width == _width && height == _height && paths == _pathCapacity) {
        return;
    }

    const std::string tooLarge = FrameTooLarge(
        allocateWidth, allocateHeight, _context.Capabilities().maxStorageBufferRange,
        _context.Capabilities().maxComputeWorkGroupCount);
    if (!tooLarge.empty()) {
        throw std::runtime_error(tooLarge);
    }

    // The same room for another shape: a downsampled frame, or the whole one
    // after it. Everything here is indexed by path, so nothing has to move.
    if (paths == _pathCapacity) {
        _width = width;
        _height = height;
        return;
    }

    // No resolution until all of it is built. A slot's buffers replace the old
    // ones as they are made, so that a resize never needs three sets at once;
    // should one not fit, the next frame builds them all, at whatever size it
    // is, rather than finding a size it has half of.
    _width = 0;
    _height = 0;
    _pathCapacity = 0;
    ++_resourceGeneration;

    // The film first, and once: every slot accumulates into the same one.
    VulkanBuffer accumulation = MakeStorage(_allocator, paths * 16, "film");

    // Each slot's own path state.
    for (FrameSlot& slot : _slots) {
        VulkanBuffer origin = MakeStorage(_allocator, paths * 12, "path.origin");
        VulkanBuffer direction = MakeStorage(_allocator, paths * 12, "path.direction");
        // Sixteen bytes, not twelve: a path carries four spectral lanes, not three
        // colour channels.
        VulkanBuffer throughput = MakeStorage(_allocator, paths * 16, "path.throughput");
        VulkanBuffer radiance = MakeStorage(_allocator, paths * 16, "path.radiance");
        VulkanBuffer wavelengths = MakeStorage(_allocator, paths * 16, "path.wavelengths");
        VulkanBuffer pixel = MakeStorage(_allocator, paths * 4, "path.pixel");
        VulkanBuffer rng = MakeStorage(_allocator, paths * 4, "path.rng");
        // The density of the scattering behind each path's current ray, for the
        // MIS weight the environment kernel applies.
        VulkanBuffer scatterPdf = MakeStorage(_allocator, paths * 4, "path.scatterPdf");
        // The interior medium a path is inside, as an absorption coefficient.
        VulkanBuffer medium = MakeStorage(_allocator, paths * 32, "path.medium");
        // The refractive index of that medium.
        VulkanBuffer mediumIndex =
            MakeStorage(_allocator, paths * 4, "path.mediumIndex");
        // Whether a dispersive surface has already collapsed the path's packet onto
        // its hero wavelength.
        VulkanBuffer heroOnly = MakeStorage(_allocator, paths * 4, "path.heroOnly");
        // The instance each path last scattered from, for light linking.
        VulkanBuffer lastInstance =
            MakeStorage(_allocator, paths * 4, "path.lastInstance");
        VulkanBuffer hits = MakeStorage(_allocator, paths * 16, "path.hits");
        VulkanBuffer guideDepth =
            MakeStorage(_allocator, paths * 4, "guide.depth");
        VulkanBuffer guideMotion =
            MakeStorage(_allocator, paths * 8, "guide.motion");
        // Three vec4 per pixel: normal and roughness, diffuse albedo, specular
        // albedo.
        VulkanBuffer guideSurface =
            MakeStorage(_allocator, paths * 48, "guide.surface");
        VulkanBuffer guideSpecularRay =
            MakeStorage(_allocator, paths * 32, "guide.specularRay");
        // Two ints per pixel: the pick id and pick instance of the primary hit.
        VulkanBuffer guidePick = MakeStorage(_allocator, paths * 8, "guide.pick");
        // Each fog volume's majorant, rebuilt by every frame that walks fog.
        // Per slot because a frame in flight is still reading its own while
        // the next one builds.
        VulkanBuffer fogMajorants =
            MakeStorage(_allocator, kMaxFogVolumes * 4, "fog.majorants");
        // The camera's medium, and the others its near plane may cut. Per slot
        // because every call writes it before its first camera ray.
        VulkanBuffer cameraMedium =
            MakeStorage(_allocator, kCameraMedia * sizeof(CameraMediumSlot),
                        "camera.medium");
        // Twelve uints: activeCount, nextActiveCount, shadowCount, a pad, the two
        // ray accumulators, the two hashes -- over what the rays were and over
        // what they hit -- and the samples the film left out. Everything past
        // byte 16 is per call rather than per bounce, which is why it sits there:
        // the inter-bounce reset fills bytes 4 to 16 and would otherwise clear it
        // every bounce.
        VulkanBuffer counters =
            MakeStorage(_allocator, 16 + kCallCounterBytes, "counters");

        // A host-visible landing place for the accumulators and the hashes. Allocated with
        // the rest of the resolution-dependent state so it is created once rather
        // than per frame, though it does not depend on the resolution at all.
        BufferDescription rayReadbackDescription;
        // The per-call counters, then the camera-medium probe's answers, then the
        // caustic guide's header.
        rayReadbackDescription.size =
            kCallCounterBytes + kCameraMedia * sizeof(CameraMediumSlot) + kCausticGuideHeader;
        rayReadbackDescription.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        rayReadbackDescription.domain = BufferDomain::HostReadback;
        rayReadbackDescription.debugName = "counters.rayReadback";
        VulkanBuffer rayReadback(_allocator, rayReadbackDescription);
        VulkanBuffer activeQueue = MakeStorage(_allocator, paths * 4, "queue.active");
        VulkanBuffer nextQueue = MakeStorage(_allocator, paths * 4, "queue.nextActive");
        VulkanBuffer shadowRays = MakeStorage(_allocator, paths * 64, "queue.shadow");
        // The sorted queue holds the active paths that hit geometry, which is at
        // most every path.
        VulkanBuffer materialQueue = MakeStorage(_allocator, paths * 4, "queue.material");

        BufferDescription uniformDescription;
        uniformDescription.size = sizeof(FrameBlock);
        uniformDescription.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        uniformDescription.domain = BufferDomain::HostUpload;
        uniformDescription.debugName = "frame";
        VulkanBuffer frameUniforms(_allocator, uniformDescription);

        BufferDescription readbackDescription;
        readbackDescription.size = paths * 16;
        readbackDescription.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        readbackDescription.domain = BufferDomain::HostReadback;
        readbackDescription.debugName = "film.readback";
        VulkanBuffer readback(_allocator, readbackDescription);

        slot.origin = std::move(origin);
        slot.direction = std::move(direction);
        slot.throughput = std::move(throughput);
        slot.radiance = std::move(radiance);
        slot.wavelengths = std::move(wavelengths);
        slot.pixel = std::move(pixel);
        slot.rng = std::move(rng);
        slot.scatterPdf = std::move(scatterPdf);
        slot.medium = std::move(medium);
        slot.mediumIndex = std::move(mediumIndex);
        slot.heroOnly = std::move(heroOnly);
        slot.lastInstance = std::move(lastInstance);
        slot.hits = std::move(hits);
        slot.guideDepth = std::move(guideDepth);
        slot.guideMotion = std::move(guideMotion);
        slot.guideSurface = std::move(guideSurface);
        slot.guideSpecularRay = std::move(guideSpecularRay);
        slot.counters = std::move(counters);
        slot.rayReadback = std::move(rayReadback);
        slot.activeQueue = std::move(activeQueue);
        slot.nextActiveQueue = std::move(nextQueue);
        slot.shadowRays = std::move(shadowRays);
        slot.materialQueue = std::move(materialQueue);
        slot.frameUniforms = std::move(frameUniforms);
        slot.readback = std::move(readback);
        // Made again, at this size, when a frame first asks to read one.
        slot.guideReadback = VulkanBuffer();
        slot.motionReadback = VulkanBuffer();
        slot.surfaceReadback = VulkanBuffer();
        slot.specularRayReadback = VulkanBuffer();
        slot.pickReadback = VulkanBuffer();
        slot.guidePick = std::move(guidePick);
        slot.fogMajorants = std::move(fogMajorants);
        slot.cameraMedium = std::move(cameraMedium);
        }

    // The film is shared, so it is built once outside the loop.
    _accumulation = std::move(accumulation);
    // The denoiser's guides follow the film's extent, so a resize drops them
    // back to the placeholder; the next denoised frame allocates them again.
    _denoiseGuides = MakeStorage(_allocator, 32, "denoiseGuides.placeholder");
    _denoiseGuidesPixels = 0;
    _denoiseGuidesReadback = VulkanBuffer();
    _width = width;
    _height = height;
    _pathCapacity = paths;

    // Every descriptor set now names a buffer that no longer exists.
    ++_resourceGeneration;
}

void PathTracer::EnsureCaustics(std::uint32_t photons)
{
    // A photon can be stored on every surface it passes through on its way that
    // is not all delta, a coated one for one, so there is room for more than
    // one each. Those past the end are dropped.
    const std::uint32_t capacity = photons + photons / 4;
    if (capacity == _causticCapacity) {
        return;
    }
    _causticPhotons = MakeStorage(_allocator, capacity * kCausticPhotonBytes,
                                  "caustic.photons");
    _causticSpots =
        MakeStorage(_allocator, capacity * kCausticSpotBytes, "caustic.spots");
    _causticSorted =
        MakeStorage(_allocator, capacity * kCausticSortedBytes, "caustic.sorted");
    if (_causticCapacity == 0) {
        _causticBuckets =
            MakeStorage(_allocator, VkDeviceSize(kCausticBuckets) * 8, "caustic.buckets");
        _causticGuide = MakeStorage(
            _allocator,
            kCausticOccupied + kCausticOccupiedBytes,
            "caustic.guide");
        _causticGuided = false;
    }
    _causticCapacity = capacity;
    ++_resourceGeneration;
}

void PathTracer::FocusCaustics(const float* eye)
{
    // How far the camera is from the scene's middle says how large what it looks
    // at is. With a scene no more than five times that, even cells do, and a
    // moving camera has nothing to ask again.
    const auto apart = [&](const float* from) {
        return std::hypot(eye[0] - from[0], eye[1] - from[1], eye[2] - from[2]);
    };
    const float extent = _causticScene[3];
    const float away = std::max(apart(_causticScene), 1.0e-3f * extent);
    const float finer = away > 0.2f * extent ? 0.0f : 2.0f * extent / away - 2.0f;
    float& now = _causticFocus[3];
    if (now == 0.0f && finer == 0.0f) {
        return;
    }
    if (now > 0.0f && finer > 0.0f) {
        const float ratio = finer / now;
        if (apart(_causticFocus) < 0.5f * extent / now && ratio > 0.5f && ratio < 2.0f) {
            return;
        }
    }
    std::copy(eye, eye + 3, _causticFocus);
    now = finer;
    // What was asked for were cells of another grid.
    _causticGuided = false;
}

void PathTracer::WriteDescriptors(VkDescriptorSet set,
                                  const ComputePipeline& pipeline,
                                  const FrameSlot& slot, int material)
{
    pipeline.WriteBuffer(set, 0, slot.frameUniforms,
                         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    pipeline.WriteBuffer(set, 1, slot.origin);
    pipeline.WriteBuffer(set, 2, slot.direction);
    pipeline.WriteBuffer(set, 3, slot.throughput);
    pipeline.WriteBuffer(set, 4, slot.radiance);
    pipeline.WriteBuffer(set, 5, slot.pixel);
    pipeline.WriteBuffer(set, 6, slot.rng);
    pipeline.WriteBuffer(set, 7, slot.hits);
    pipeline.WriteBuffer(set, 8, slot.counters);
    pipeline.WriteBuffer(set, 9, slot.activeQueue);
    pipeline.WriteBuffer(set, 10, slot.nextActiveQueue);
    pipeline.WriteBuffer(set, 11, slot.shadowRays);
    pipeline.WriteBuffer(set, 12, _accumulation);

    VkAccelerationStructureKHR tlas = _accelerator->Tlas().Handle();
    VkWriteDescriptorSetAccelerationStructureKHR accelerationWrite{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    accelerationWrite.accelerationStructureCount = 1;
    accelerationWrite.pAccelerationStructures = &tlas;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = 13;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    write.pNext = &accelerationWrite;
    vkUpdateDescriptorSets(_context.Device(), 1, &write, 0, nullptr);

    pipeline.WriteBuffer(set, 14, _instanceTable);
    pipeline.WriteBuffer(set, 15, _lightTable);
    pipeline.WriteSampledImageArray(set, 16, TextureBindingsFor(material));
    pipeline.WriteBuffer(set, 41, TextureFlagsFor(material));

    VkDescriptorImageInfo dome{};
    dome.sampler = _sampler;
    dome.imageView = DomeImage() != nullptr ? DomeImage()->View()
                                            : _placeholderTexture.View();
    dome.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    pipeline.WriteSampledImageArray(set, 17, {dome});

    pipeline.WriteBuffer(set, 18, slot.materialQueue);
    pipeline.WriteBuffer(set, 19, slot.materialTable);
    pipeline.WriteBuffer(set, 20, slot.dispatchArgs);
    pipeline.WriteBuffer(set, 21, slot.scatterPdf);
    pipeline.WriteBuffer(set, 25, slot.medium);
    pipeline.WriteBuffer(set, 26, slot.heroOnly);
    pipeline.WriteBuffer(set, 27, slot.guideDepth);
    pipeline.WriteBuffer(set, 28, slot.guideMotion);
    pipeline.WriteBuffer(set, 29, slot.guideSurface);
    pipeline.WriteBuffer(set, 30, slot.guideSpecularRay);
    pipeline.WriteBuffer(set, 31, _instanceLinks);
    pipeline.WriteBuffer(set, 32, slot.lastInstance);
    pipeline.WriteBuffer(set, 22, _environmentDistribution);
    pipeline.WriteBuffer(set, 23, slot.wavelengths);
    pipeline.WriteBuffer(set, 24, _spectralTables);
    pipeline.WriteBuffer(set, 33, _cullVolumes);
    pipeline.WriteBuffer(set, 34, _instanceCullLinks);
    pipeline.WriteBuffer(set, 35, _instancePicks);
    pipeline.WriteBuffer(set, 36, slot.guidePick);
    pipeline.WriteBuffer(set, 37, _fogVolumes);
    pipeline.WriteBuffer(set, 38, slot.fogMajorants);
    pipeline.WriteBuffer(set, 42, slot.cameraMedium);
    pipeline.WriteBuffer(set, 43, slot.mediumIndex);
    pipeline.WriteBuffer(set, 44, _causticPhotons);
    pipeline.WriteBuffer(set, 45, _causticBuckets);
    pipeline.WriteBuffer(set, 46, _causticGuide);
    pipeline.WriteBuffer(set, 47, _causticSpots);
    pipeline.WriteBuffer(set, 48, _causticSorted);
    pipeline.WriteBuffer(set, 39, _emitterSpectra);
    pipeline.WriteBuffer(set, 40, _denoiseGuides);
}

void PathTracer::SetCullVolumes(const std::vector<CullVolume>& volumes)
{
    _context.RequireLive("PathTracer::SetCullVolumes");
    if (!_cullVolumes.Valid()) {
        _cullVolumes = MakeStorage(_allocator, kMaxCullVolumes * sizeof(CullVolume),
                                   "cullVolumes");
        ++_resourceGeneration;
    }

    // Every slot written, the unused ones as volumes that contain nothing, so
    // a kernel that read past the count would still cull nothing.
    std::vector<CullVolume> table(kMaxCullVolumes);
    _cullValidVolumes = 0;
    for (std::size_t i = 0; i < volumes.size() && i < kMaxCullVolumes; ++i) {
        table[i] = volumes[i];
        if (volumes[i].shape != CullShape::None) {
            _cullValidVolumes |= 1u << i;
        }
    }
    const VkDeviceSize size = table.size() * sizeof(CullVolume);

    BufferDescription staging;
    staging.size = size;
    staging.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    staging.domain = BufferDomain::HostUpload;
    staging.debugName = "cullVolumes.staging";
    VulkanBuffer upload(_allocator, staging);
    upload.Write(table.data(), size);
    // Safe between frames: a frame is traced and waited for inside
    // BeginFrame, so nothing is reading this buffer now.
    _context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = size;
        vkCmdCopyBuffer(command, upload.Handle(), _cullVolumes.Handle(), 1,
                        &region);
    });
}

std::vector<std::uint32_t> PathTracer::MaterialCounts() const
{
    const FrameSlot& slot = _slots[_lastSlot];
    if (_shade.empty() || !slot.materialTable.Valid()) {
        return {};
    }
    const VkDeviceSize size = VkDeviceSize(_shade.size()) * 4;

    BufferDescription description;
    description.size = size;
    description.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    description.domain = BufferDomain::HostReadback;
    description.debugName = "sort.materialTable.readback";
    VulkanBuffer readback(_allocator, description);

    _context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = size;
        vkCmdCopyBuffer(command, slot.materialTable.Handle(), readback.Handle(), 1,
                        &region);
    });

    std::vector<std::uint32_t> counts(_shade.size());
    std::memcpy(counts.data(), readback.MappedData(), size);
    return counts;
}

bool PathTracer::InvalidateFor(const FrameDescription& description,
                               bool reconstructionChanged,
                               std::uint32_t allocateWidth,
                               std::uint32_t allocateHeight)
{
    // Everything that could invalidate anything, decided here and nowhere else.
    //
    // The caller's own `resetAccumulation` is an input rather than the answer.
    // It says what the caller believes; these say what the renderer knows, and
    // a caller that forgets one of them gets a correct frame anyway. That
    // asymmetry is the point: hdCodex's independent setters each had to guess
    // what the others implied and each guessed wrong differently
    // (docs/lessons-from-hdcodex.md D3).
    const bool resized =
        description.width != _width || description.height != _height ||
        std::uint64_t(allocateWidth) * allocateHeight != _pathCapacity;
    const bool modeChanged =
        _hasPreviousFrame && description.mode != _previousMode;
    const bool sceneChanged =
        _hasPreviousFrame && description.sceneRevision != _previousSceneRevision;
    // The camera, which this decision did not previously include and should
    // have. An accumulated film is an average of one integral, and a camera
    // that has moved makes it an average of two. A caller that moves the camera
    // and forgets to ask for a reset was the one case the asymmetry this
    // function exists for did not actually cover.
    const bool cameraMoved =
        _hasPreviousFrame && !description.cameraWithinShutter &&
        description.camera != _previousCamera;

    // The resize is the only one with work attached. The others invalidate an
    // accumulation that is about to be cleared anyway, so they need no more
    // than to be noticed.
    if (resized) {
        EnsureResolution(description.width, description.height, allocateWidth,
                         allocateHeight);
    }

    _previousMode = description.mode;
    _previousSceneRevision = description.sceneRevision;
    _previousCamera = description.camera;
    _hasPreviousFrame = true;

    // What a reconstruction backend must discard its history for, which is not
    // the same set. A camera that merely *moved* is the case reprojection
    // exists to handle: the history is still of this scene and motion vectors
    // say where it went. A resize, a mode switch or a changed scene leaves
    // nothing to reproject from.
    // `reconstructionChanged` is the one of these the description does not
    // carry: a quality mode that traces at a different extent, or a backend
    // that has just appeared or gone away, leaves a reconstructor's history
    // describing an image of a different size. It arrives as an argument
    // because the plan is decided by BeginFrame, which is also where the
    // extents this function compares against come from.
    //
    // `resetAccumulation` counts here only in reference mode. An interactive
    // frame's film holds one frame's samples and its history lives in the
    // backend (docs/architecture.md 5), so that film restarts every frame by
    // contract -- and a restart that happens every frame is evidence of
    // nothing. Folding it in was wrong and measurably so: it raised
    // `historyReset` on every interactive frame, which reached DLSS as
    // `InReset` and threw away the history on the frame that had just built
    // it, leaving a temporal reconstructor with nothing temporal about it. A
    // caller that genuinely means a cut says so with `resetHistory`.
    const bool interactive = description.mode == RenderMode::Interactive;
    _historyReset = description.settings.resetHistory || resized ||
                    modeChanged || sceneChanged || reconstructionChanged ||
                    (!interactive && description.settings.resetAccumulation);

    const bool restarted = _historyReset || cameraMoved || interactive ||
                           description.settings.resetAccumulation;

    // A call that stored no caustic photon stops sending them for a while, and
    // that answer was about one view. Carried into the next it leaves a pool
    // dark for as long as the wait lasts, which in a reference render can be
    // the whole of it.
    //
    // So a film never starts on another film's answer. A viewport's film starts
    // every frame, and searching again at each of them is the cost the wait is
    // there to avoid: there only a camera that has moved ends it, and only if
    // the paths of the empty view had asked for nothing, which is no answer at
    // all. Otherwise it runs out within `kCausticIdleCalls` frames.
    //
    // Either way the next search asks this view first. A search that found
    // something is left alone: its requests are a good start for a camera that
    // moved a little, and photons sent by an old request are noisier, not wrong.
    if (_causticFoundNone) {
        const bool viewChanged = cameraMoved || resized;
        if (interactive ? viewChanged : restarted) {
            _causticGuided = false;
        }
        if (interactive ? viewChanged && !_causticAsked : restarted) {
            _causticIdleCalls = 0;
        }
    }

    return restarted;
}

// --- Reconstruction ---------------------------------------------------------

PathTracer::ReconstructionPlan PathTracer::PlanReconstruction(
    const FrameDescription& description)
{
    ReconstructionPlan plan;
    plan.resolution.renderWidth = description.width;
    plan.resolution.renderHeight = description.height;
    plan.resolution.outputWidth = description.width;
    plan.resolution.outputHeight = description.height;
    plan.resolution.quality = description.settings.reconstructionQuality;
    plan.resolution.preset = description.settings.reconstructionPreset;
    plan.resolution.model = description.settings.reconstructionModel;

    // Reference frames never reach a backend, and the test is here rather than
    // at the call site so there is one place it can be read from
    // (docs/dlss-integration.md 6).
    if (description.mode != RenderMode::Interactive ||
        !description.settings.reconstruct) {
        return plan;
    }

    if (!_reconstructionAttempted) {
        _reconstructionAttempted = true;
        std::string reason;
        _reconstruction = CreateNgxBackend(_context, &reason);
        if (!_reconstruction) {
            // An ordinary answer rather than an error: a build without the SDK,
            // a device from another vendor, a driver too old. The frame renders
            // without reconstruction and says so.
            _reconstructionUnavailable = reason;
        }
    }
    if (!_reconstruction) {
        return plan;
    }

    // The render extent is the backend's answer, not the caller's request:
    // DLSS chooses it per quality mode, and tracing at a size it did not ask
    // for either wastes work or hands its model less than it expects.
    const ReconstructionSizing sizing = _reconstruction->QuerySizing(
        description.width, description.height,
        description.settings.reconstructionQuality,
        description.settings.reconstructionModel);
    if (!sizing.valid || sizing.renderWidth == 0 || sizing.renderHeight == 0) {
        _reconstructionUnavailable = sizing.reason.empty()
                                         ? "backend declined these extents"
                                         : sizing.reason;
        return plan;
    }

    ReconstructionResolution wanted = plan.resolution;
    wanted.renderWidth = sizing.renderWidth;
    wanted.renderHeight = sizing.renderHeight;
    if (_reconstructionFailed &&
        wanted.renderWidth == _reconstructionFailedAt.renderWidth &&
        wanted.renderHeight == _reconstructionFailedAt.renderHeight &&
        wanted.outputWidth == _reconstructionFailedAt.outputWidth &&
        wanted.outputHeight == _reconstructionFailedAt.outputHeight &&
        wanted.quality == _reconstructionFailedAt.quality &&
        wanted.preset == _reconstructionFailedAt.preset &&
        wanted.model == _reconstructionFailedAt.model) {
        _reconstructionUnavailable = _reconstructionFailure;
        return plan;
    }

    _reconstructionUnavailable.clear();
    plan.active = true;
    plan.resolution = wanted;
    return plan;
}

bool PathTracer::EnsureReconstructionImages(
    const ReconstructionResolution& resolution, std::string* reason)
{
    const bool unchanged =
        _reconstructionBuilt &&
        _reconstructionResolution.renderWidth == resolution.renderWidth &&
        _reconstructionResolution.renderHeight == resolution.renderHeight &&
        _reconstructionResolution.outputWidth == resolution.outputWidth &&
        _reconstructionResolution.outputHeight == resolution.outputHeight &&
        _reconstructionResolution.quality == resolution.quality &&
        _reconstructionResolution.preset == resolution.preset &&
        _reconstructionResolution.model == resolution.model;
    if (unchanged) {
        return true;
    }

    // The packing kernel, compiled the first time a frame asks to be
    // reconstructed and never in a run that does not.
    if (!_reconstructPack.Valid()) {
        std::vector<BindingDescription> bindings;
        auto add = [&bindings](std::uint32_t binding, VkDescriptorType type,
                               const char* name) {
            BindingDescription description;
            description.binding = binding;
            description.type = type;
            description.debugName = name;
            bindings.push_back(description);
        };
        add(0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, "accumulation");
        add(1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, "guideDepth");
        add(2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, "guideMotion");
        add(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "colorImage");
        add(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "depthImage");
        add(5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "motionImage");
        add(6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, "partials");
        add(7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, "guideSurface");
        add(8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "normalRoughnessImage");
        add(9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "diffuseAlbedoImage");
        add(10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "specularAlbedoImage");
        add(11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, "guideSpecularRay");
        add(12, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, "specularHitDistanceImage");

        const std::string source =
            LoadKernel(_shaderDirectory, "reconstruct_inputs.comp.glsl");
        GlslCompileOptions options;
        options.moduleName = "reconstruct_inputs.comp.glsl";
        const GlslCompileResult compiled =
            CompileKernel(_compiler, source, options);
        if (!compiled.ok) {
            if (reason != nullptr) {
                *reason = "reconstruct_inputs.comp.glsl failed:\n" + compiled.log;
            }
            return false;
        }
        _reconstructPack =
            ComputePipeline(_context, compiled.spirv, bindings,
                            sizeof(ReconstructPush), "reconstruct_inputs");
        _reconstructSet = _reconstructPack.AllocateSet();
    }

    // The kernel that finishes the exposure reduction, compiled alongside it
    // and on the same terms: never in a run that reconstructs nothing.
    if (!_reconstructExposure.Valid()) {
        std::vector<BindingDescription> exposureBindings;
        BindingDescription partialsBinding;
        partialsBinding.binding = 0;
        partialsBinding.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        partialsBinding.debugName = "partials";
        exposureBindings.push_back(partialsBinding);
        BindingDescription exposureBinding;
        exposureBinding.binding = 1;
        exposureBinding.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        exposureBinding.debugName = "exposureImage";
        exposureBindings.push_back(exposureBinding);

        const std::string exposureSource =
            LoadKernel(_shaderDirectory, "reconstruct_exposure.comp.glsl");
        GlslCompileOptions exposureOptions;
        exposureOptions.moduleName = "reconstruct_exposure.comp.glsl";
        const GlslCompileResult exposureCompiled =
            CompileKernel(_compiler, exposureSource, exposureOptions);
        if (!exposureCompiled.ok) {
            if (reason != nullptr) {
                *reason = "reconstruct_exposure.comp.glsl failed:" +
                          exposureCompiled.log;
            }
            return false;
        }
        _reconstructExposure = ComputePipeline(
            _context, exposureCompiled.spirv, exposureBindings,
            sizeof(std::uint32_t) * 2, "reconstruct_exposure");
        _reconstructExposureSet = _reconstructExposure.AllocateSet();
    }

    // Storage support on every format the kernel writes, asked of the device
    // rather than assumed. Vulkan requires it of R16G16B16A16_SFLOAT and of
    // neither of the others, so a device that cannot should say so here rather
    // than through a validation error at the first dispatch.
    const auto storageSupported = [this](VkFormat format) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(_context.PhysicalDevice(), format,
                                            &properties);
        return (properties.optimalTilingFeatures &
                VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    };
    for (const VkFormat format :
         {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT,
          VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16_SFLOAT}) {
        if (!storageSupported(format)) {
            if (reason != nullptr) {
                *reason = "device supports no storage image in Vulkan format " +
                          std::to_string(static_cast<int>(format));
            }
            return false;
        }
    }

    const auto makeImage = [this](std::uint32_t width, std::uint32_t height,
                                  VkFormat format, VkImageUsageFlags usage,
                                  const char* name) {
        ImageDescription description;
        description.width = width;
        description.height = height;
        description.format = format;
        description.usage = usage;
        description.debugName = name;
        return VulkanImage(_allocator, description);
    };

    // Sampled because the backend reads them, storage because the packing
    // kernel writes them.
    constexpr VkImageUsageFlags kInputUsage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    _reconstructColor =
        makeImage(resolution.renderWidth, resolution.renderHeight,
                  VK_FORMAT_R16G16B16A16_SFLOAT, kInputUsage, "reconstruct.color");
    _reconstructDepth =
        makeImage(resolution.renderWidth, resolution.renderHeight,
                  VK_FORMAT_R32_SFLOAT, kInputUsage, "reconstruct.depth");
    _reconstructMotion =
        makeImage(resolution.renderWidth, resolution.renderHeight,
                  VK_FORMAT_R16G16_SFLOAT, kInputUsage, "reconstruct.motion");
    _reconstructNormalRoughness = makeImage(
        resolution.renderWidth, resolution.renderHeight,
        VK_FORMAT_R16G16B16A16_SFLOAT, kInputUsage, "reconstruct.normalRoughness");
    _reconstructDiffuseAlbedo = makeImage(
        resolution.renderWidth, resolution.renderHeight,
        VK_FORMAT_R16G16B16A16_SFLOAT, kInputUsage, "reconstruct.diffuseAlbedo");
    _reconstructSpecularAlbedo = makeImage(
        resolution.renderWidth, resolution.renderHeight,
        VK_FORMAT_R16G16B16A16_SFLOAT, kInputUsage, "reconstruct.specularAlbedo");
    _reconstructSpecularHitDistance = makeImage(
        resolution.renderWidth, resolution.renderHeight, VK_FORMAT_R32_SFLOAT,
        kInputUsage, "reconstruct.specularHitDistance");
    // Storage, because NGX refuses a read-write resource whose image was not
    // created with it; transfer-destination, because DLSS clears the output
    // itself before writing; transfer-source, because this is where the frame
    // is read back from.
    _reconstructOutput =
        makeImage(resolution.outputWidth, resolution.outputHeight,
                  VK_FORMAT_R16G16B16A16_SFLOAT,
                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  "reconstruct.output");

    BufferDescription readback;
    readback.size = static_cast<VkDeviceSize>(resolution.outputWidth) *
                    resolution.outputHeight * 4 * sizeof(std::uint16_t);
    readback.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    readback.domain = BufferDomain::HostReadback;
    readback.debugName = "reconstruct.readback";
    _reconstructReadback = VulkanBuffer(_allocator, readback);

    // One float per workgroup of the packing kernel, which is what decides the
    // size: the reduction's first stage leaves exactly that many partials.
    const std::uint32_t packGroupsX = (resolution.renderWidth + 7) / 8;
    const std::uint32_t packGroupsY = (resolution.renderHeight + 7) / 8;
    BufferDescription luminance;
    luminance.size = static_cast<VkDeviceSize>(packGroupsX) * packGroupsY *
                     sizeof(float);
    luminance.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    luminance.domain = BufferDomain::DeviceLocal;
    luminance.debugName = "reconstruct.luminance";
    _reconstructLuminance = VulkanBuffer(_allocator, luminance);

    BufferDescription exposureReadback;
    exposureReadback.size = sizeof(std::uint16_t);
    exposureReadback.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    exposureReadback.domain = BufferDomain::HostReadback;
    exposureReadback.debugName = "reconstruct.exposureReadback";
    _reconstructExposureReadback = VulkanBuffer(_allocator, exposureReadback);

    // Sampled because DLSS reads it, storage because the reduction writes it.
    // One texel, which is the shape the guide specifies (3.9).
    // Transfer-source as well as the usual pair, because the value is copied
    // back so it can be reported. Believing a number was delivered is not the
    // same as knowing it, and this is a single texel.
    _reconstructExposureImage = makeImage(
        1, 1, VK_FORMAT_R16_SFLOAT,
        kInputUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, "reconstruct.exposure");

    _reconstructPack.WriteStorageImage(_reconstructSet, 3, _reconstructColor);
    _reconstructPack.WriteStorageImage(_reconstructSet, 4, _reconstructDepth);
    _reconstructPack.WriteStorageImage(_reconstructSet, 5, _reconstructMotion);
    _reconstructPack.WriteBuffer(_reconstructSet, 6, _reconstructLuminance);
    _reconstructPack.WriteStorageImage(_reconstructSet, 8,
                                       _reconstructNormalRoughness);
    _reconstructPack.WriteStorageImage(_reconstructSet, 9,
                                       _reconstructDiffuseAlbedo);
    _reconstructPack.WriteStorageImage(_reconstructSet, 10,
                                       _reconstructSpecularAlbedo);
    _reconstructPack.WriteStorageImage(_reconstructSet, 12,
                                       _reconstructSpecularHitDistance);
    _reconstructExposure.WriteBuffer(_reconstructExposureSet, 0,
                                     _reconstructLuminance);
    _reconstructExposure.WriteStorageImage(_reconstructExposureSet, 1,
                                           _reconstructExposureImage);

    // The backend's own feature, built with a command buffer because DLSS's
    // creation is recorded rather than immediate, and submitted on its own: the
    // build has to have completed before an evaluation is recorded against it.
    bool built = false;
    std::string buildReason;
    _context.SubmitImmediate([&](VkCommandBuffer command) {
        built = _reconstruction->Resize(command, resolution, &buildReason);
    });
    if (!built) {
        if (reason != nullptr) {
            *reason = buildReason.empty() ? "backend failed to resize" : buildReason;
        }
        _reconstructionBuilt = false;
        return false;
    }

    _reconstructionResolution = resolution;
    _reconstructionBuilt = true;
    return true;
}

std::vector<float> PathTracer::Reconstruct(
    const FrameSlot& slot, const ReconstructionResolution& resolution,
    const RenderSettings& settings, bool historyReset,
    const RenderCamera& camera)
{
    std::string reason;
    if (!EnsureReconstructionImages(resolution, &reason)) {
        _reconstructionUnavailable = reason;
        return {};
    }

    // The film and the guides are the same buffers every kernel indexes, so the
    // set is pointed at this frame's slot rather than written once: the slots
    // alternate.
    _reconstructPack.WriteBuffer(_reconstructSet, 0, _accumulation);
    _reconstructPack.WriteBuffer(_reconstructSet, 1, slot.guideDepth);
    _reconstructPack.WriteBuffer(_reconstructSet, 2, slot.guideMotion);
    _reconstructPack.WriteBuffer(_reconstructSet, 7, slot.guideSurface);
    _reconstructPack.WriteBuffer(_reconstructSet, 11, slot.guideSpecularRay);

    ReconstructPush packPush;
    packPush.extent[0] = resolution.renderWidth;
    packPush.extent[1] = resolution.renderHeight;
    packPush.luminance[0] = _workingSpace->luminance.x;
    packPush.luminance[1] = _workingSpace->luminance.y;
    packPush.luminance[2] = _workingSpace->luminance.z;
    const std::uint32_t groupsX = (resolution.renderWidth + 7) / 8;
    const std::uint32_t groupsY = (resolution.renderHeight + 7) / 8;

    ReconstructionFrame frame;
    const auto describe = [](const VulkanImage& image) {
        ReconstructionTexture texture;
        texture.image = image.Handle();
        texture.view = image.View();
        texture.format = image.Description().format;
        texture.width = image.Description().width;
        texture.height = image.Description().height;
        return texture;
    };
    frame.color = describe(_reconstructColor);
    frame.depth = describe(_reconstructDepth);
    frame.motion = describe(_reconstructMotion);
    frame.output = describe(_reconstructOutput);
    frame.normalRoughness = describe(_reconstructNormalRoughness);
    frame.diffuseAlbedo = describe(_reconstructDiffuseAlbedo);
    frame.specularAlbedo = describe(_reconstructSpecularAlbedo);
    frame.specularHitDistance = describe(_reconstructSpecularHitDistance);
    // World to view is the inverse of the camera's placement, and view to clip
    // is the host's own projection, so the two compose to the world-to-clip the
    // depth guide was written with.
    InvertMatrix4(camera.cameraToWorld, frame.worldToView);
    ViewToClip(camera, frame.viewToClip);
    if (resolution.exposure == ReconstructionExposure::Measured) {
        frame.exposure = describe(_reconstructExposureImage);
    }
    frame.jitterX = settings.jitter[0];
    frame.jitterY = settings.jitter[1];
    // The film is linear HDR with nothing folded into it: hdClaude applies
    // exposure in the display transform, downstream of everything here.
    frame.preExposure = 1.0f;
    frame.reset = historyReset;

    _context.SubmitImmediate([&](VkCommandBuffer command) {
        // The inputs go from whatever they held -- nothing on the first frame,
        // the previous frame's guides on every one after, neither of which this
        // kernel reads -- to general, which is the layout a storage image is
        // written in.
        for (const VulkanImage* image :
             {&_reconstructColor, &_reconstructDepth, &_reconstructMotion,
              &_reconstructExposureImage, &_reconstructNormalRoughness,
              &_reconstructDiffuseAlbedo, &_reconstructSpecularAlbedo,
              &_reconstructSpecularHitDistance}) {
            image->RecordBarrier(command, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_GENERAL,
                                 VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
                                 VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        }
        _reconstructOutput.RecordBarrier(
            command, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, VK_ACCESS_2_MEMORY_WRITE_BIT);

        _reconstructPack.Dispatch(command, _reconstructSet, groupsX, groupsY, 1,
                                  &packPush, sizeof(packPush));

        // The reduction's second stage. It reads what the pass above wrote, and
        // a dispatch does not order itself against the one before it, so the
        // partials need a barrier of their own -- the images below get theirs
        // for the backend, and this is the same statement about the buffer.
        VkMemoryBarrier2 partialsBarrier{};
        partialsBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        partialsBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        partialsBarrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        partialsBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        partialsBarrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &partialsBarrier;
        vkCmdPipelineBarrier2(command, &dependency);

        const std::uint32_t reduction[2] = {groupsX * groupsY,
                                            resolution.renderWidth *
                                                resolution.renderHeight};
        _reconstructExposure.Dispatch(command, _reconstructExposureSet, 1, 1, 1,
                                      reduction, sizeof(reduction));

        // Written by a compute shader here, read by whatever the backend does
        // with them there, which this side of the boundary knows nothing about
        // and so names every stage.
        for (const VulkanImage* image :
             {&_reconstructColor, &_reconstructDepth, &_reconstructMotion,
              &_reconstructExposureImage, &_reconstructNormalRoughness,
              &_reconstructDiffuseAlbedo, &_reconstructSpecularAlbedo,
              &_reconstructSpecularHitDistance}) {
            image->RecordBarrier(command, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                 VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                 VK_ACCESS_2_MEMORY_READ_BIT);
        }

        // What the backend was told the exposure was, copied back so it can be
        // reported rather than assumed. One texel; it costs nothing and it is
        // the difference between believing a value was delivered and knowing
        // it.
        _reconstructExposureImage.RecordBarrier(
            command, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy exposureRegion{};
        exposureRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        exposureRegion.imageSubresource.layerCount = 1;
        exposureRegion.imageExtent.width = 1;
        exposureRegion.imageExtent.height = 1;
        exposureRegion.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(command, _reconstructExposureImage.Handle(),
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               _reconstructExposureReadback.Handle(), 1,
                               &exposureRegion);
        _reconstructExposureImage.RecordBarrier(
            command, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT, VK_ACCESS_2_MEMORY_READ_BIT);

        _reconstruction->Evaluate(command, frame);

        _reconstructOutput.RecordBarrier(
            command, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_MEMORY_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = resolution.outputWidth;
        region.imageExtent.height = resolution.outputHeight;
        region.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(command, _reconstructOutput.Handle(),
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               _reconstructReadback.Handle(), 1, &region);
    });

    {
        std::uint16_t stored = 0;
        std::memcpy(&stored, _reconstructExposureReadback.MappedData(),
                    sizeof(stored));
        _lastExposure = HalfToFloat(stored);
    }

    const std::size_t pixels =
        static_cast<std::size_t>(resolution.outputWidth) * resolution.outputHeight;
    std::vector<std::uint16_t> half(pixels * 4);
    std::memcpy(half.data(), _reconstructReadback.MappedData(),
                half.size() * sizeof(std::uint16_t));

    std::vector<float> image(pixels * 4);
    for (std::size_t i = 0; i < image.size(); ++i) {
        image[i] = HalfToFloat(half[i]);
    }
    // The alpha is the renderer's, not the backend's: every other path out of
    // the film returns an opaque image and so does this one.
    for (std::size_t i = 0; i < pixels; ++i) {
        image[i * 4 + 3] = 1.0f;
    }
    return image;
}

FrameHandle PathTracer::BeginFrame(const FrameDescription& description)
{
    _context.RequireLive("PathTracer::BeginFrame");

    FrameHandle handle;
    handle.index = ++_frameIndex;
    handle.valid = true;

    // What this frame will be traced at, which is not always what it was asked
    // for: an upscaling backend chooses its own render extent, and everything
    // below -- the invalidation, the trace, the guides -- is in those extents.
    // Only the image that comes out is in the requested ones.
    const ReconstructionPlan plan = PlanReconstruction(description);
    // A backend that turned on or off, or one rebuilt as a different model,
    // preset or quality -- each is a feature with no history, even at an
    // unchanged extent. Only the extent used to be noticed, through the resize,
    // so switching Super Resolution to Ray Reconstruction at one size reset the
    // backend's history without the frame saying so.
    const bool reconstructionChanged =
        _hasPreviousFrame &&
        (plan.active != _previousReconstructed ||
         (plan.active &&
          (plan.resolution.model != _previousReconstructionResolution.model ||
           plan.resolution.preset != _previousReconstructionResolution.preset ||
           plan.resolution.quality != _previousReconstructionResolution.quality)));
    _previousReconstructed = plan.active;
    _previousReconstructionResolution = plan.resolution;

    const std::uint32_t downsample =
        description.mode == RenderMode::Reference
            ? std::max(description.downsample, 1u)
            : 1u;
    FrameDescription traced = description;
    traced.width = DownsampledExtent(plan.resolution.renderWidth, downsample);
    traced.height = DownsampledExtent(plan.resolution.renderHeight, downsample);

    RenderSettings settings = description.settings;
    settings.resetAccumulation =
        InvalidateFor(traced, reconstructionChanged, plan.resolution.renderWidth,
                      plan.resolution.renderHeight);
    // Caustic photons are gathered over a number of pixels, so with pixels that
    // many times the size as few photons are as many to each of them. Sending
    // them all would cost the whole frame's gathering for a part of its pixels.
    if (downsample > 1 && settings.causticPhotons > 0) {
        settings.causticPhotons = static_cast<std::uint32_t>(std::max<std::uint64_t>(
            settings.causticPhotons / (std::uint64_t(downsample) * downsample), 1u));
    }

    // The frame's sub-pixel offset, decided here unless the caller stated one.
    //
    // Only an interactive frame has one. A reference render accumulates
    // hundreds of samples and jitters each independently, which is the correct
    // estimator and has no single offset to report; giving it a fixed one would
    // land every sample of a frame in the same place and turn an average into a
    // point sample. A caller that asks for one anyway is told, rather than
    // quietly given something else.
    //
    // Indexed by the frame rather than from zero, because the radical inverse
    // of zero is zero and a first frame with no jitter at all is the one frame
    // a reconstructor most needs jittered.
    //
    // A caller may state the offset instead, and it is then used exactly as
    // given and reported back unchanged. That is what a host already driving a
    // temporal pattern of its own needs -- the DLSS guide asks a renderer that
    // has TAA to jitter the way its TAA does (3.7.2) -- and it is what lets a
    // test hold the offset still, which is the only condition under which a
    // sign error in it is a displacement rather than a blur.
    if (description.mode == RenderMode::Interactive) {
        if (!settings.fixedJitter) {
            const auto index = static_cast<std::uint32_t>(handle.index);
            settings.jitter[0] = RadicalInverse(index, 2) - 0.5f;
            settings.jitter[1] = RadicalInverse(index, 3) - 0.5f;
            settings.fixedJitter = true;
        }
    } else {
        if (settings.fixedJitter && !_warnedReferenceJitter) {
            _warnedReferenceJitter = true;
            std::fprintf(stderr,
                         "hdClaude: a reference render was given a fixed "
                         "sub-pixel offset (%.4f %.4f) and is ignoring it; a "
                         "reference render jitters every sample independently "
                         "and has no single offset\n",
                         static_cast<double>(settings.jitter[0]),
                         static_cast<double>(settings.jitter[1]));
        }
        settings.jitter[0] = 0.0f;
        settings.jitter[1] = 0.0f;
        settings.fixedJitter = false;
    }

    _pendingFrame = FrameResult{};
    _pendingFrame.index = handle.index;
    _pendingFrame.width = description.width;
    _pendingFrame.height = description.height;
    _pendingFrame.renderWidth = traced.width;
    _pendingFrame.renderHeight = traced.height;
    _pendingFrame.firstSample = settings.firstSample;
    _pendingFrame.sampleCount = settings.samplesPerPixel;
    _pendingFrame.accumulationReset = settings.resetAccumulation;
    _pendingFrame.jitter[0] = settings.jitter[0];
    _pendingFrame.jitter[1] = settings.jitter[1];
    _pendingFrame.historyReset = _historyReset;
    _pendingFrame.image =
        Trace(traced.width, traced.height, description.camera, settings,
              description.settings.causticPhotons);
    if (downsample > 1) {
        _pendingFrame.image =
            UpsampleNearest(_pendingFrame.image, 4, traced.width, traced.height,
                            description.width, description.height);
    }
    TakeGuides(settings.guides, &_pendingFrame);
    _pendingFrame.denoiseAlbedo = std::move(_lastDenoiseAlbedo);
    _pendingFrame.denoiseNormal = std::move(_lastDenoiseNormal);

    if (plan.active) {
        // The traced image is what the backend is *given*, by way of the film
        // it came out of; what it produces replaces it. A backend that fails
        // here has left a frame of a size nobody asked for, which a caller can
        // only drop. So it is traced again whole, without the backend, with
        // `reconstructed` false and `ReconstructionUnavailable` saying why; and
        // so is every later frame of these extents.
        std::vector<float> reconstructed;
        try {
            reconstructed =
                Reconstruct(_slots[_lastSlot], plan.resolution, settings,
                            _pendingFrame.historyReset, description.camera);
        } catch (const std::exception& error) {
            // Its images did not fit, most likely. A lost device throws again
            // from the frame below.
            _reconstructionUnavailable = error.what();
        }
        if (!reconstructed.empty()) {
            _pendingFrame.image = std::move(reconstructed);
            _pendingFrame.reconstructed = true;
            _pendingFrame.reconstructionBackend = _reconstruction->Name();
        } else {
            _reconstructionFailed = true;
            _reconstructionFailedAt = plan.resolution;
            _reconstructionFailure = _reconstructionUnavailable.empty()
                                         ? "the backend produced no image"
                                         : _reconstructionUnavailable;
            return BeginFrame(description);
        }
    }

    return handle;
}

void PathTracer::TakeGuides(const GuideReads& reads, FrameResult* frame)
{
    if (reads.depth) {
        frame->depth = std::move(_lastDepth);
    }
    if (reads.motion) {
        frame->motion = std::move(_lastMotion);
    }
    if (reads.surface) {
        frame->normalRoughness = std::move(_lastNormalRoughness);
        frame->diffuseAlbedo = std::move(_lastDiffuseAlbedo);
        frame->specularAlbedo = std::move(_lastSpecularAlbedo);
    }
    if (reads.specularHitDistance) {
        frame->specularHitDistance = std::move(_lastSpecularHitDistance);
    }
    if (reads.pick) {
        frame->pick = std::move(_lastPick);
    }
}

void PathTracer::PrepareGuideReadbacks(FrameSlot& slot, const GuideReads& reads)
{
    // For the whole frame even when this one is downsampled: they are kept, and
    // the next one may be it.
    const auto prepare = [&](bool wanted, VulkanBuffer& buffer,
                             VkDeviceSize stride, const char* name) {
        if (!wanted || buffer.Valid()) {
            return;
        }
        BufferDescription description;
        description.size = _pathCapacity * stride;
        description.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        description.domain = BufferDomain::HostReadback;
        description.debugName = name;
        buffer = VulkanBuffer(_allocator, description);
    };
    prepare(reads.depth, slot.guideReadback, 4, "guide.readback");
    prepare(reads.motion, slot.motionReadback, 8, "guide.motionReadback");
    prepare(reads.surface, slot.surfaceReadback, 48, "guide.surfaceReadback");
    prepare(reads.specularHitDistance, slot.specularRayReadback, 32,
            "guide.specularRayReadback");
    prepare(reads.pick, slot.pickReadback, 8, "guide.pickReadback");
}

void PathTracer::RecordGuideCopies(VkCommandBuffer command, const FrameSlot& slot,
                                   VkDeviceSize paths,
                                   const GuideReads& reads) const
{
    const auto copy = [&](bool wanted, const VulkanBuffer& from,
                          const VulkanBuffer& to, VkDeviceSize stride) {
        if (!wanted) {
            return;
        }
        VkBufferCopy region{};
        region.size = paths * stride;
        vkCmdCopyBuffer(command, from.Handle(), to.Handle(), 1, &region);
    };
    copy(reads.depth, slot.guideDepth, slot.guideReadback, 4);
    copy(reads.motion, slot.guideMotion, slot.motionReadback, 8);
    copy(reads.surface, slot.guideSurface, slot.surfaceReadback, 48);
    copy(reads.specularHitDistance, slot.guideSpecularRay,
         slot.specularRayReadback, 32);
    copy(reads.pick, slot.guidePick, slot.pickReadback, 8);
}

void PathTracer::UnpackGuides(const FrameSlot& slot, VkDeviceSize paths,
                              const GuideReads& reads)
{
    const std::size_t pixels = static_cast<std::size_t>(paths);
    if (reads.depth) {
        const auto* depth = static_cast<const float*>(slot.guideReadback.MappedData());
        _lastDepth.assign(depth, depth + pixels);
    }
    if (reads.motion) {
        const auto* motion =
            static_cast<const float*>(slot.motionReadback.MappedData());
        _lastMotion.assign(motion, motion + pixels * 2);
    }
    // Split into the three guides a consumer asks for by name, rather than
    // handed on in the buffer's own stride.
    if (reads.surface) {
        const auto* surface =
            static_cast<const float*>(slot.surfaceReadback.MappedData());
        _lastNormalRoughness.resize(pixels * 4);
        _lastDiffuseAlbedo.resize(pixels * 3);
        _lastSpecularAlbedo.resize(pixels * 3);
        for (std::size_t i = 0; i < pixels; ++i) {
            const float* s = surface + i * 12;
            std::memcpy(&_lastNormalRoughness[i * 4], s, 4 * sizeof(float));
            std::memcpy(&_lastDiffuseAlbedo[i * 3], s + 4, 3 * sizeof(float));
            std::memcpy(&_lastSpecularAlbedo[i * 3], s + 8, 3 * sizeof(float));
        }
    }
    if (reads.specularHitDistance) {
        const auto* probes =
            static_cast<const float*>(slot.specularRayReadback.MappedData());
        _lastSpecularHitDistance.resize(pixels);
        for (std::size_t i = 0; i < pixels; ++i) {
            _lastSpecularHitDistance[i] = probes[i * 8 + 7];
        }
    }
    if (reads.pick) {
        const auto* pick =
            static_cast<const std::int32_t*>(slot.pickReadback.MappedData());
        _lastPick.assign(pick, pick + pixels * 2);
    }
}

bool PathTracer::FetchGuides(const GuideReads& reads, FrameResult* frame)
{
    // The kernels' buffers hold the guides of the last frame traced, and of no
    // other.
    if (frame == nullptr || frame->index == 0 || frame->index != _frameIndex ||
        _lastSlot >= _slots.size() || frame->renderWidth != _width ||
        frame->renderHeight != _height) {
        return false;
    }
    FrameSlot& slot = _slots[_lastSlot];
    const VkDeviceSize paths = static_cast<VkDeviceSize>(_width) * _height;
    PrepareGuideReadbacks(slot, reads);
    _context.SubmitImmediate([&](VkCommandBuffer command) {
        RecordGuideCopies(command, slot, paths, reads);
    });
    UnpackGuides(slot, paths, reads);
    TakeGuides(reads, frame);
    return true;
}

FrameResult PathTracer::EndFrame(FrameHandle handle)
{
    if (!handle.valid || handle.index != _pendingFrame.index) {
        // A handle from a frame that was never begun, or one that has already
        // been taken. Returning an empty result rather than the previous
        // frame's is what stops a caller writing a stale image into a buffer
        // and never knowing.
        return FrameResult{};
    }
    FrameResult result = std::move(_pendingFrame);
    _pendingFrame = FrameResult{};
    return result;
}

std::vector<float> PathTracer::Render(std::uint32_t width, std::uint32_t height,
                                      const RenderCamera& camera,
                                      const RenderSettings& settings)
{
    FrameDescription description;
    description.width = width;
    description.height = height;
    description.camera = camera;
    description.settings = settings;
    // No scene revision and no mode: a caller using this overload is not
    // tracking either, so every frame names the same ones and the invalidation
    // above reduces to the resize it would have done anyway. That is what keeps
    // this exactly the function it was.
    return EndFrame(BeginFrame(description)).image;
}

void PathTracer::UseWorkingColorSpace(const std::string& name)
{
    // An unknown name is the caller's to report; the renderer keeps to the
    // space it can describe rather than guessing at one.
    const WorkingColorSpace* space = FindWorkingColorSpace(name);
    if (space == nullptr) {
        space = &LinearRec709WorkingSpace();
    }
    if (space == _workingSpace) {
        return;
    }
    // The table is read by every kernel of a frame in flight, so it changes
    // only once the device has finished with it. A change of working space is
    // a change of what every accumulated sample means, and the caller resets
    // the film with it.
    _context.WaitIdle();
    _workingSpace = space;
    BuildSpectralTables();
}

std::vector<float> PathTracer::Trace(std::uint32_t width, std::uint32_t height,
                                     const RenderCamera& camera,
                                     const RenderSettings& settings,
                                     std::uint32_t photonCapacity)
{
    _context.RequireLive("PathTracer::Trace");
    UseWorkingColorSpace(settings.workingColorSpace);

    const std::uint32_t paths = width * height;

    // Return last frame's sets before taking new ones.
    //
    // Every submit this function makes is waited on before it returns, so no
    // set from a previous call can still be in flight here. Without the reset
    // the fixed-size pools are exhausted after a handful of progressive
    // frames, which is exactly how this surfaced: a one-shot render never
    // reached the limit.
    //
    // Allocating once and rewriting only on a resource change would be
    // cheaper still; it is recorded in docs/roadmap.md rather than done here,
    // because it needs the descriptor-generation tracking to be authoritative.
    // The slot this frame owns. Frames alternate, so the one still being read
    // back is never the one being written.
    // The denoiser's guides, allocated the first time they are summed, and
    // before the sets below are written so that this frame's name the buffer
    // rather than the placeholder. Cleared on allocation as well as on a
    // reset: a denoiser switched on part-way through an accumulation has
    // guides over fewer samples than the image, which the per-pixel count they
    // carry divides out.
    const bool allocateGuides =
        settings.accumulateDenoiseGuides && _denoiseGuidesPixels != paths;
    if (allocateGuides) {
        _denoiseGuides = MakeStorage(
            _allocator, static_cast<VkDeviceSize>(paths) * 32, "denoiseGuides");
        BufferDescription readback;
        readback.size = static_cast<VkDeviceSize>(paths) * 32;
        readback.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        readback.domain = BufferDomain::HostReadback;
        readback.debugName = "denoiseGuides.readback";
        _denoiseGuidesReadback = VulkanBuffer(_allocator, readback);
        _denoiseGuidesPixels = paths;
        ++_resourceGeneration;
    }
    // Caustic photons, where a light can send any and the last call that tried
    // stored some. The guide's requests name lights by their place in the list,
    // so they are dropped when its length changes.
    std::uint32_t causticPhotons = 0;
    const std::uint32_t causticLightCount =
        settings.causticLamps ? static_cast<std::uint32_t>(_causticLights.size())
                              : _causticDistantLights;
    if (causticLightCount != _causticLightCount) {
        _causticLightCount = causticLightCount;
        _causticGuided = false;
        _causticIdleCalls = 0;
    }
    if (settings.caustics && settings.causticPhotons > 0 &&
        settings.causticRadius > 0.0f && causticLightCount > 0) {
        if (_causticIdleCalls > 0) {
            --_causticIdleCalls;
        } else {
            causticPhotons = settings.causticPhotons;
            EnsureCaustics(photonCapacity);
            FocusCaustics(camera.cameraToWorld + 12);
        }
    }
    _lastSlot = static_cast<std::size_t>(_frameIndex % kFrameSlots);
    FrameSlot& slot = _slots[_lastSlot];

    // Sets are allocated once per slot and rewritten only when what they name
    // has moved, rather than allocated afresh out of a pool reset at the top of
    // every trace. The reset was the thing standing in the way: resetting a
    // pool whose sets an earlier frame's command buffers still reference is
    // undefined behaviour, and it is only safe today because every submit waits
    // for the device. A frame that owns its sets does not need anyone else to
    // have finished with theirs.
    if (slot.descriptorGeneration != _resourceGeneration) {
        // The sets a previous generation allocated are freed by resetting the
        // pool, which is safe *here* precisely because nothing is in flight:
        // the resource change that bumped the generation happened between
        // frames, not during one.
        _raygen.ResetSets();
        _extend.ResetSets();
        _prepareDispatch.ResetSets();
        _materialSort.ResetSets();
        _environment.ResetSets();
        _shadow.ResetSets();
        _film.ResetSets();
        _guides.ResetSets();
        _specularHit.ResetSets();
        _caustics.ResetSets();
        for (ComputePipeline& pipeline : _shade) {
            pipeline.ResetSets();
        }
        for (FrameSlot& other : _slots) {
            other.descriptorGeneration = 0;
            other.shadeSets.clear();
        }

        // Descriptor sets are allocated per pipeline but written identically:
        // the binding table is shared, so every kernel sees the same state.
        for (FrameSlot& other : _slots) {
            other.raygenSet = _raygen.AllocateSet();
            other.extendSet = _extend.AllocateSet();
            other.prepareSet = _prepareDispatch.AllocateSet();
            other.sortSet = _materialSort.AllocateSet();
            other.environmentSet = _environment.AllocateSet();
            other.shadowSet = _shadow.AllocateSet();
            other.filmSet = _film.AllocateSet();
            other.guidesSet = _guides.AllocateSet();
            other.specularHitSet = _specularHit.AllocateSet();
            other.causticsSet = _caustics.AllocateSet();
            other.shadeSets.reserve(_shade.size());
            for (ComputePipeline& pipeline : _shade) {
                other.shadeSets.push_back(pipeline.AllocateSet());
            }

            WriteDescriptors(other.raygenSet, _raygen, other);
            WriteDescriptors(other.extendSet, _extend, other, kTraversalTextures);
            WriteDescriptors(other.prepareSet, _prepareDispatch, other);
            WriteDescriptors(other.sortSet, _materialSort, other);
            WriteDescriptors(other.environmentSet, _environment, other);
            WriteDescriptors(other.shadowSet, _shadow, other, kTraversalTextures);
            WriteDescriptors(other.filmSet, _film, other);
            WriteDescriptors(other.guidesSet, _guides, other);
            WriteDescriptors(other.specularHitSet, _specularHit, other);
            WriteDescriptors(other.causticsSet, _caustics, other);
            for (std::size_t i = 0; i < _shade.size(); ++i) {
                // Each material's set carries its own textures, which is what
                // lets the generator number a material's samplers from zero.
                WriteDescriptors(other.shadeSets[i], _shade[i], other,
                                 static_cast<int>(i));
            }
            other.descriptorGeneration = _resourceGeneration;
        }
    }

    const VkDescriptorSet raygenSet = slot.raygenSet;
    const VkDescriptorSet extendSet = slot.extendSet;
    const VkDescriptorSet prepareSet = slot.prepareSet;
    const VkDescriptorSet sortSet = slot.sortSet;
    const VkDescriptorSet environmentSet = slot.environmentSet;
    const VkDescriptorSet shadowSet = slot.shadowSet;
    const VkDescriptorSet filmSet = slot.filmSet;
    const VkDescriptorSet guidesSet = slot.guidesSet;
    const VkDescriptorSet specularHitSet = slot.specularHitSet;
    const VkDescriptorSet causticsSet = slot.causticsSet;
    const std::vector<VkDescriptorSet>& shadeSets = slot.shadeSets;

    // Clear the film once; samples accumulate into it. A progressive caller
    // asks not to, and its samples land on top of what is already there.
    // A change of extent restarts the film (InvalidateFor), so a continued
    // accumulation can never read one of another shape.
    if (settings.resetAccumulation || allocateGuides) {
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            if (settings.resetAccumulation) {
                vkCmdFillBuffer(command, _accumulation.Handle(), 0, VK_WHOLE_SIZE, 0);
            }
            if (_denoiseGuidesPixels != 0) {
                vkCmdFillBuffer(command, _denoiseGuides.Handle(), 0, VK_WHOLE_SIZE, 0);
            }
        });
    }

    FrameBlock block{};
    std::memcpy(block.cameraToWorld, camera.cameraToWorld, sizeof(block.cameraToWorld));
    std::memcpy(block.environmentColor, settings.environmentColor, 3 * sizeof(float));
    std::memcpy(block.sunRadiance, settings.sunRadiance, 3 * sizeof(float));
    block.sunDirection[0] = settings.sunDirection[0];
    block.sunDirection[1] = settings.sunDirection[1];
    block.sunDirection[2] = settings.sunDirection[2];
    block.sunDirection[3] = settings.sunAngularRadius;
    block.resolution[0] = width;
    block.resolution[1] = height;
    block.maxBounces = settings.maxBounces;
    block.tanHalfFov = camera.tanHalfFov;
    block.aspect = camera.aspect;
    block.pathCount = paths;
    block.lightCount = _lightCount;
    block.materialCount = static_cast<std::uint32_t>(_shade.size());
    block.hasDomeTexture = DomeImage() != nullptr ? 1u : 0u;
    block.hasDomeLight = _hasDomeLight ? 1u : 0u;
    block.hasEnvironmentDistribution = _environmentWidth > 0 ? 1u : 0u;
    block.environmentWidth = _environmentWidth;
    block.environmentHeight = _environmentHeight;
    block.environmentConditional = _environmentConditional;
    block.environmentDensity = _environmentDensity;
    block.spectralSamples = _spectralSamples;
    block.chromaTableOffset = _chromaTableOffset;
    block.chromaTableSize = _chromaTableSize;
    block.wideChromaTableOffset = _wideChromaTableOffset;
    block.domeTopDown = _domeTopDown ? 1u : 0u;
    block.spectralNormalisation = _spectralNormalisation;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            block.linearRec709ToWorking[row * 4 + column] =
                _workingSpace->fromLinearRec709(row, column);
            block.xyzToWorking[row * 4 + column] = _workingSpace->fromXyz(row, column);
        }
        block.linearRec709ToWorking[row * 4 + 3] = 0.0f;
        block.xyzToWorking[row * 4 + 3] = 0.0f;
    }
    block.environmentTemperature = _domeColorTemperature;
    block.environmentTemperatureScale = _domeTemperatureScale;
    std::memcpy(block.domeWorldToLight, _domeWorldToLight,
                sizeof(block.domeWorldToLight));
    std::memcpy(block.domeLightToWorld, _domeLightToWorld,
                sizeof(block.domeLightToWorld));
    std::memcpy(block.worldToClip, camera.worldToClip, sizeof(block.worldToClip));
    {
        float viewToClip[16];
        ViewToClip(camera, viewToClip);
        InvertMatrix4(viewToClip, block.clipToView);
        // Only a perspective projection puts view z into clip w: column-major
        // [2][3] is zero, exactly, for an orthographic one and for the identity
        // a caller with no projection leaves. The camera says which of those
        // two it is. Not [3][3], which is zero for a perspective projection
        // only up to rounding when it is taken back out of `worldToClip`: a
        // camera 700 units from the origin leaves 6e-5 there.
        block.cameraRays = camera.orthographicHalfHeight > 0.0f     ? 2u
                           : viewToClip[11] != 0.0f ? 1u
                                                    : 0u;
        block.cameraNearClip =
            settings.cameraNearClip && block.cameraRays == 1u ? 1u : 0u;
        block.cameraFar = camera.farDistance > 0.0f ? camera.farDistance : 1.0e30f;
    }
    block.fogVolumeCount = _fogVolumeCount;
    // The previous frame's matrix, or this one's when there is no previous
    // frame. The second reports no motion, which is the truth: a surface seen
    // for the first time has not moved on screen, and inventing a displacement
    // would send a reconstructor to fetch history that does not exist.
    if (_hasPreviousClip) {
        std::memcpy(block.previousWorldToClip, _previousWorldToClip,
                    sizeof(block.previousWorldToClip));
    } else {
        std::memcpy(block.previousWorldToClip, camera.worldToClip,
                    sizeof(block.previousWorldToClip));
    }
    block.jitter[0] = settings.jitter[0];
    block.jitter[1] = settings.jitter[1];
    block.useFixedJitter = settings.fixedJitter ? 1u : 0u;
    block.lightGeometry = settings.lightGeometry ? 1u : 0u;
    block.domeLightCameraVisibility = settings.domeLightCameraVisibility ? 1u : 0u;
    if (block.cameraNearClip != 0u && settings.meniscusHeight > 0.0f) {
        // Against an upright glass the surface leans by a right angle less the
        // contact angle, and stands 2 a sin(lean / 2) high (meniscus.glsl).
        constexpr double kRadians = 3.14159265358979323846 / 180.0;
        const double contact =
            std::clamp(double(settings.meniscusContactAngle), 0.0,
                       double(RenderSettings::kMaxMeniscusContactAngle)) *
            kRadians;
        block.meniscusScale = static_cast<float>(
            settings.meniscusHeight / (2.0 * std::sin(45.0 * kRadians - 0.5 * contact)));
        block.meniscusContactAngle = static_cast<float>(contact);
    }
    if (causticPhotons > 0) {
        block.causticPhotons = causticPhotons;
        block.causticLightCount = causticLightCount;
        std::copy(_causticLights.begin(), _causticLights.begin() + causticLightCount,
                  block.causticLights);
        std::memcpy(block.causticScene, _causticScene, sizeof(block.causticScene));
        std::memcpy(block.causticFocus, _causticFocus, sizeof(block.causticFocus));
        // A pixel's size: per unit of distance for a perspective camera, and
        // the same everywhere for an orthographic one.
        const float pixels = settings.causticRadius * 2.0f / float(height);
        block.causticRadius[0] =
            block.cameraRays == 2u ? 0.0f
            : block.cameraRays == 1u
                ? pixels * std::abs(block.clipToView[5] / block.clipToView[14])
                : pixels * camera.tanHalfFov;
        block.causticRadius[1] =
            block.cameraRays == 2u ? pixels * camera.orthographicHalfHeight : 0.0f;
    }
    block.splatTransport = static_cast<std::uint32_t>(settings.splatTransport);
    block.splatInstanceBegin = _splatInstanceBegin;
    block.splatInstanceCount = _splatInstanceCount;
    block.cullVolumeCount = _cullVolumeCount;
    block.cullPrimaryVolumes = _cullPrimaryVolumes & _cullValidVolumes;
    block.cullSecondaryVolumes = _cullSecondaryVolumes & _cullValidVolumes;
    block.cullExceptions = _cullExceptions;
    block.linkWords = _linkWords;
    block.domeLightLink = _domeLightLink;
    block.domeShadowLink = _domeShadowLink;
    block.denoiseGuides =
        settings.accumulateDenoiseGuides && _denoiseGuidesPixels == paths ? 1u : 0u;
    block.currentFrame = static_cast<float>(settings.currentFrame);
    block.currentTime = static_cast<float>(
        settings.timeCodesPerSecond > 0.0
            ? settings.currentFrame / settings.timeCodesPerSecond
            : 0.0);

    // A scene with no light of its own, shaded by facing ratio: the background
    // takes the environment's place, which is what a ray that misses returns,
    // and the stand-in sun is withheld (hdclaude_has_stand_in_sun). Fog is not
    // walked: such a frame carries colour rather than a spectrum
    // (hdclaude_film_emission), and a fog's extinction weighs the lanes apart.
    if (settings.fallbackLighting == RenderSettings::FallbackLighting::FacingRatio &&
        _lightCount == 0 && !_hasDomeLight) {
        block.facingRatio = 1u;
        block.fogVolumeCount = 0;
        std::memcpy(block.environmentColor, settings.fallbackBackground,
                    3 * sizeof(float));
        for (float& channel : block.sunRadiance) {
            channel = 0.0f;
        }
        block.causticPhotons = 0;
        causticPhotons = 0;
    }

    const std::uint32_t pathGroups = (paths + 63) / 64;
    const std::uint32_t pixelGroupsX = (width + 7) / 8;
    const std::uint32_t pixelGroupsY = (height + 7) / 8;

    // One command buffer per sample, holding every bounce and the film.
    //
    // It used to be one per bounce plus one for the film, which at the
    // gallery's 32 samples and 8 bounces is 288 submits per call -- and every
    // `SubmitImmediate` allocates a command buffer and a fence, submits, and
    // *waits for the device to go idle* before returning. The GPU therefore
    // drained 288 times per frame for no reason: nothing between two bounces is
    // read by the host.
    //
    // Nothing was read by the host except the frame uniform, which is written
    // by it. That is what made the split necessary and what removing it needed:
    // `bounce` was a field of a host-written uniform, so every dispatch in a
    // batched buffer would have read whichever value was written last. It is a
    // push constant now, on the two kernels that vary with it, and the uniform
    // varies per *sample* -- which is exactly the granularity left here.
    //
    // The barriers were always there. A submit boundary is a full barrier for
    // free, so removing it means the explicit ones now carry the whole weight;
    // the synchronisation validation gate is what says they do, and it is part
    // of the GPU suite for exactly this class of change (2026-09-06).
    // Under HDCLAUDE_POISON_PATH_STATE: poison the path state before the
    // frame touches it.
    //
    // A rare, scale-dependent difference that is stable within a process and
    // varies between them is the shape of a read of uninitialised memory: the
    // contents are whatever the driver last left in that allocation, which is
    // fixed for one process and arbitrary across them. Filling every path
    // buffer with a known pattern makes that content the same everywhere, so if
    // the renderer becomes reproducible across processes with this on, the
    // cause is a slot read before it was written.
    // The kernel profile, asked for once. Declined rather than approximated
    // where the device or its queue cannot timestamp: a period of zero or no
    // valid bits means the numbers would be noise, and reporting noise as a
    // breakdown is worse than reporting nothing.
    // The frame log turns this on by itself: its whole purpose is to say
    // whether a slow frame was slow on the device or waiting on the host,
    // and it cannot answer that without the device's own time.
    const bool profileAsked =
        hdclaude::EnvironmentFlag("HDCLAUDE_PROFILE_KERNELS") ||
        !hdclaude::EnvironmentValue("HDCLAUDE_FRAME_LOG").empty();
    _profileKernels = profileAsked &&
                      _context.Capabilities().timestampPeriod > 0.0f &&
                      _context.Capabilities().timestampValidBits > 0;
    if (!_profileKernels) {
        _kernelProfile.valid = false;
    }

    if (hdclaude::EnvironmentFlag("HDCLAUDE_POISON_PATH_STATE")) {
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            for (VulkanBuffer* buffer :
                 {&slot.origin, &slot.direction, &slot.throughput, &slot.radiance,
                  &slot.wavelengths, &slot.pixel, &slot.rng, &slot.scatterPdf, &slot.medium,
                  &slot.mediumIndex, &slot.heroOnly, &slot.hits,
                  &slot.activeQueue, &slot.nextActiveQueue,
                  &slot.shadowRays, &slot.materialQueue}) {
                if (buffer->Valid()) {
                    vkCmdFillBuffer(command, buffer->Handle(), 0, VK_WHOLE_SIZE,
                                    0xCDCDCDCDu);
                }
            }
            Barrier(command);
        });
    }

    // The kernel profile's query slots. Twelve spans a bounce -- prepare,
    // extend, sort, environment, shade, shadow -- and two each for the film and
    // the caustic photons, which run once per sample rather than once per bounce.
    constexpr std::uint32_t kStampsPerBounce = 12;
    const std::uint32_t stampCount = settings.maxBounces * kStampsPerBounce + 4;
    if (_profileKernels && _timestampPool != VK_NULL_HANDLE &&
        _timestampCount < stampCount) {
        // Every submission is waited for, so nothing still writes to it.
        vkDestroyQueryPool(_context.Device(), _timestampPool, nullptr);
        _timestampPool = VK_NULL_HANDLE;
    }
    if (_profileKernels && _timestampPool == VK_NULL_HANDLE) {
        VkQueryPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        poolInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
        poolInfo.queryCount = stampCount;
        if (vkCreateQueryPool(_context.Device(), &poolInfo, nullptr,
                              &_timestampPool) != VK_SUCCESS) {
            _timestampPool = VK_NULL_HANDLE;
            _profileKernels = false;
        }
        _timestampCount = stampCount;
    }
    // Only the first sample is measured; every other one records nothing.
    const bool profileThisCall = _profileKernels && _timestampPool != VK_NULL_HANDLE;

    // The first sample of a scene has nothing to say where its photons should
    // go, so it is traced once more, beforehand, for the asking alone: without
    // photons, and without the film.
    const std::uint32_t pilots = causticPhotons > 0 && !_causticGuided ? 1u : 0u;
    _causticGuided = _causticGuided || causticPhotons > 0;

    // One sample's photons, from the light to where they are stored, in batches
    // no larger than the path state they borrow, all of it: a downsampled frame
    // has room for more photons than it has paths.
    const auto tracePhotons = [&](VkCommandBuffer command) {
        vkCmdFillBuffer(command, _causticBuckets.Handle(), 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(command, _causticGuide.Handle(), 0, 4, 0);
        vkCmdFillBuffer(command, _causticGuide.Handle(), 12, 4, 0);
        vkCmdFillBuffer(command, _causticGuide.Handle(), kCausticOccupied,
                        kCausticOccupiedBytes, 0);
        CausticPush push;
        _caustics.Dispatch(command, causticsSet, kCausticCells / 64, 1, 1, &push,
                           sizeof(push));
        Barrier(command);
        push.mode = 1;
        for (; push.first < causticPhotons; push.first += push.count) {
            push.count = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                _pathCapacity, causticPhotons - push.first));
            vkCmdFillBuffer(command, slot.counters.Handle(), 0, 16, 0);
            Barrier(command);
            _caustics.Dispatch(command, causticsSet, (push.count + 63) / 64, 1, 1,
                               &push, sizeof(push));
            Barrier(command);
            for (std::uint32_t bounce = 0; bounce < kCausticBounces; ++bounce) {
                if (bounce > 0) {
                    VkBufferCopy queue{};
                    queue.size = static_cast<VkDeviceSize>(push.count) * 4;
                    vkCmdCopyBuffer(command, slot.nextActiveQueue.Handle(),
                                    slot.activeQueue.Handle(), 1, &queue);
                    VkBufferCopy count{};
                    count.srcOffset = 4;
                    count.size = 4;
                    vkCmdCopyBuffer(command, slot.counters.Handle(),
                                    slot.counters.Handle(), 1, &count);
                    Barrier(command);
                    vkCmdFillBuffer(command, slot.counters.Handle(), 4, 12, 0);
                    Barrier(command);
                }
                _prepareDispatch.Dispatch(command, prepareSet, 1, 1, 1,
                                          &kPrepareActive, sizeof(kPrepareActive));
                Barrier(command);
                // Never bounce zero, which is a camera's ray.
                ExtendPush extendPush;
                extendPush.bounce = bounce + 1;
                extendPush.mode = 4;
                _extend.DispatchIndirect(command, extendSet, slot.dispatchArgs,
                                         kDispatchSlotActive * kDispatchArgStride,
                                         &extendPush, sizeof(extendPush));
                Barrier(command);
                _materialSort.DispatchIndirect(
                    command, sortSet, slot.dispatchArgs,
                    kDispatchSlotActive * kDispatchArgStride, &kSortCount,
                    sizeof(kSortCount));
                Barrier(command);
                _prepareDispatch.Dispatch(command, prepareSet, 1, 1, 1,
                                          &kPrepareMaterials,
                                          sizeof(kPrepareMaterials));
                Barrier(command);
                _materialSort.DispatchIndirect(
                    command, sortSet, slot.dispatchArgs,
                    kDispatchSlotActive * kDispatchArgStride, &kSortScatter,
                    sizeof(kSortScatter));
                Barrier(command);
                for (std::size_t i = 0; i < _shade.size(); ++i) {
                    ShadePush shadePush;
                    shadePush.materialId = static_cast<std::uint32_t>(i);
                    shadePush.dispersionAbbe = _materialDispersion[i];
                    shadePush.thinWalled = _materialThinWalled[i];
                    shadePush.bounce = bounce + 1;
                    shadePush.mode = 2;
                    _shade[i].DispatchIndirect(
                        command, shadeSets[i], slot.dispatchArgs,
                        (kDispatchSlotFirstMaterial + shadePush.materialId) *
                            kDispatchArgStride,
                        &shadePush, sizeof(shadePush));
                }
                Barrier(command);
            }
        }
        // The photons of each bucket next to each other, for the paths that
        // gather them.
        push.mode = 2;
        _caustics.Dispatch(command, causticsSet, kCausticBuckets / 64, 1, 1, &push,
                           sizeof(push));
        Barrier(command);
        push.mode = 3;
        _caustics.Dispatch(command, causticsSet, (_causticCapacity + 63) / 64, 1, 1,
                           &push, sizeof(push));
        Barrier(command);
    };

    for (std::uint32_t pass = 0; pass < settings.samplesPerPixel + pilots; ++pass) {
        const bool pilot = pass < pilots;
        const std::uint32_t sample = pilot ? 0 : pass - pilots;
        const bool stamping = profileThisCall && sample == 0 && !pilot;
        block.sampleIndex = settings.firstSample + sample;
        slot.frameUniforms.Write(&block, sizeof(block));

        const bool readStamps = stamping;
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            // Written with ALL_COMMANDS at both ends of a span. Every kernel is
            // already separated by a full barrier, so a span measures that
            // kernel and nothing either side of it.
            const auto stamp = [&](std::uint32_t index) {
                if (stamping) {
                    vkCmdWriteTimestamp2(command,
                                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                         _timestampPool, index);
                }
            };
            if (stamping) {
                vkCmdResetQueryPool(command, _timestampPool, 0, stampCount);
            }
            for (std::uint32_t bounce = 0; bounce < settings.maxBounces;
                 ++bounce) {
                const std::uint32_t base = bounce * kStampsPerBounce;
                if (bounce == 0) {
                    if (pass == 0) {
                        // The accumulators measure this call, so they start it
                        // at zero. Cleared here rather than by raygen because
                        // raygen runs once per *sample* and this must not.
                        vkCmdFillBuffer(command, slot.counters.Handle(), 16,
                                        kCallCounterBytes, 0);
                        Barrier(command);

                        // The fog majorants, once per call: every volume
                        // sampled densely, its extinction's maximum kept with
                        // a margin (shaders/fog.glsl). Rebuilt rather than
                        // remembered, because a medium can vary with anything
                        // its graph reads, and this costs one dispatch of a
                        // few thousand groups against a frame of tracing.
                        if (block.fogVolumeCount > 0) {
                            vkCmdFillBuffer(command, slot.fogMajorants.Handle(), 0,
                                            VK_WHOLE_SIZE, 0);
                            Barrier(command);
                            ExtendPush majorantPush;
                            majorantPush.mode = 1;
                            const std::uint32_t invocations =
                                block.fogVolumeCount * kFogMajorantSamples;
                            _extend.Dispatch(command, extendSet,
                                             (invocations + 63) / 64, 1, 1,
                                             &majorantPush, sizeof(majorantPush));
                            Barrier(command);
                        }

                        // The medium the camera is in, once per call because
                        // the camera can move between calls and not within one
                        // (docs/camera-medium.md). `extend` finds the material
                        // enclosing the eye and sizes that material's dispatch
                        // to one invocation and every other to none; the one
                        // pipeline that runs asks its material for the interior.
                        ExtendPush probePush;
                        probePush.mode = 2;
                        _extend.Dispatch(command, extendSet, 1, 1, 1, &probePush,
                                         sizeof(probePush));
                        Barrier(command);
                        for (std::size_t i = 0; i < _shade.size(); ++i) {
                            ShadePush push;
                            push.materialId = static_cast<std::uint32_t>(i);
                            push.thinWalled = _materialThinWalled[i];
                            push.mode = 1;
                            _shade[i].DispatchIndirect(
                                command, shadeSets[i], slot.dispatchArgs,
                                (kDispatchSlotFirstMaterial + push.materialId) *
                                    kDispatchArgStride,
                                &push, sizeof(push));
                            Barrier(command);
                        }
                    }
                    // Written whether or not there are photons: the readback
                    // waits for every stamp.
                    stamp(settings.maxBounces * kStampsPerBounce + 2);
                    if (causticPhotons > 0) {
                        if (pass == 0) {
                            // What is stored is counted over the call, and the
                            // requests are kept from one to the next.
                            vkCmdFillBuffer(command, _causticGuide.Handle(), 0, 8, 0);
                        }
                        Barrier(command);
                        if (!pilot) {
                            tracePhotons(command);
                        } else {
                            vkCmdFillBuffer(command, _causticBuckets.Handle(), 0,
                                            VK_WHOLE_SIZE, 0);
                            vkCmdFillBuffer(command, _causticGuide.Handle(), 8, 4, 0);
                            vkCmdFillBuffer(command, _causticGuide.Handle(),
                                            kCausticGuideHeader, kCausticRing * 4,
                                            0xFFFFFFFFu);
                            vkCmdFillBuffer(command, _causticGuide.Handle(),
                                            kCausticGuideHeader + kCausticRing * 4,
                                            VkDeviceSize(kCausticCells) * 4, 0);
                            vkCmdFillBuffer(command, _causticGuide.Handle(),
                                            kCausticOccupied,
                                            kCausticOccupiedBytes, 0);
                            Barrier(command);
                        }
                    }
                    stamp(settings.maxBounces * kStampsPerBounce + 3);
                    _raygen.Dispatch(command, raygenSet, pixelGroupsX, pixelGroupsY);
                    Barrier(command);
                    if (block.cameraNearClip != 0u) {
                        // Which side of a water surface each ray's point of the
                        // near plane is on: per sample, since the point moves
                        // with the sample's place in the pixel.
                        ExtendPush nearPush;
                        nearPush.mode = 3;
                        _extend.Dispatch(command, extendSet, pathGroups, 1, 1,
                                         &nearPush, sizeof(nearPush));
                        Barrier(command);
                    }
                } else {
                    // Promote the compacted queue into the active one, then
                    // reset the counters this bounce writes.
                    //
                    // Copied rather than swapped so the descriptor sets stay
                    // valid across bounces: rebinding would mean rewriting
                    // every set every bounce, and the copy is one pass over an
                    // index buffer against a bounce of tracing.
                    //
                    // Order matters. activeCount must take the previous
                    // nextActiveCount *before* that counter is zeroed, or the
                    // bounce dispatches over nothing.
                    VkBufferCopy queueRegion{};
                    queueRegion.size = static_cast<VkDeviceSize>(paths) * 4;
                    vkCmdCopyBuffer(command, slot.nextActiveQueue.Handle(),
                                    slot.activeQueue.Handle(), 1, &queueRegion);

                    VkBufferCopy countRegion{};
                    countRegion.srcOffset = 4;   // nextActiveCount
                    countRegion.dstOffset = 0;   // activeCount
                    countRegion.size = 4;
                    vkCmdCopyBuffer(command, slot.counters.Handle(), slot.counters.Handle(),
                                    1, &countRegion);
                    Barrier(command);

                    // nextActiveCount and shadowCount start this bounce at zero.
                    vkCmdFillBuffer(command, slot.counters.Handle(), 4, 12, 0);
                    Barrier(command);
                }

                // Every dispatch from here is sized by the GPU. The counters
                // that size them -- how many paths are still active, how many
                // each material claims, how many shadow rays shading produced
                // -- are written on the device, and reading one back to size
                // the next dispatch would stall the middle of every bounce
                // (docs/wavefront-integrator.md 2).
                stamp(base + 0);
                _prepareDispatch.Dispatch(command, prepareSet, 1, 1, 1,
                                          &kPrepareActive, sizeof(kPrepareActive));
                Barrier(command);
                stamp(base + 1);

                stamp(base + 2);
                ExtendPush extendPush;
                extendPush.bounce = bounce;
                _extend.DispatchIndirect(command, extendSet, slot.dispatchArgs,
                                         kDispatchSlotActive * kDispatchArgStride,
                                         &extendPush, sizeof(extendPush));
                Barrier(command);
                stamp(base + 3);

                // The guides, from the primary hit and only from it. This is
                // the one point in a frame where the first bounce's hit
                // exists: the next bounce overwrites the record and the origin
                // it left behind.
                if (bounce == 0) {
                    _guides.Dispatch(command, guidesSet, pixelGroupsX,
                                     pixelGroupsY);
                    Barrier(command);
                }

                // Group the hits by material: count, prefix-sum, scatter.
                stamp(base + 4);
                _materialSort.DispatchIndirect(
                    command, sortSet, slot.dispatchArgs,
                    kDispatchSlotActive * kDispatchArgStride, &kSortCount,
                    sizeof(kSortCount));
                Barrier(command);

                _prepareDispatch.Dispatch(command, prepareSet, 1, 1, 1,
                                          &kPrepareMaterials,
                                          sizeof(kPrepareMaterials));
                Barrier(command);

                _materialSort.DispatchIndirect(
                    command, sortSet, slot.dispatchArgs,
                    kDispatchSlotActive * kDispatchArgStride, &kSortScatter,
                    sizeof(kSortScatter));
                Barrier(command);
                stamp(base + 5);

                // The misses are still on the active queue; the sort left them
                // there rather than giving them a group.
                stamp(base + 6);
                EnvironmentPush environmentPush;
                environmentPush.bounce = bounce;
                _environment.DispatchIndirect(
                    command, environmentSet, slot.dispatchArgs,
                    kDispatchSlotActive * kDispatchArgStride, &environmentPush,
                    sizeof(environmentPush));
                Barrier(command);
                stamp(base + 7);

                // No barrier between one material and the next: each path is in
                // one material's group, and what they share -- the shadow
                // rays, the next queue, the photons -- is handed out by
                // atomics. Waiting for each to finish left the device mostly
                // idle in a scene of many materials.
                stamp(base + 8);
                for (std::size_t i = 0; i < _shade.size(); ++i) {
                    ShadePush push;
                    push.materialId = static_cast<std::uint32_t>(i);
                    push.dispersionAbbe = _materialDispersion[i];
                    push.thinWalled = _materialThinWalled[i];
                    push.bounce = bounce;
                    _shade[i].DispatchIndirect(
                        command, shadeSets[i], slot.dispatchArgs,
                        (kDispatchSlotFirstMaterial + push.materialId) *
                            kDispatchArgStride,
                        &push, sizeof(push));
                }
                Barrier(command);

                // The specular hit distance, from the probes the first
                // bounce's shading recorded and before the next bounce's
                // extend moves anything.
                if (bounce == 0) {
                    _specularHit.Dispatch(command, specularHitSet, pixelGroupsX,
                                          pixelGroupsY);
                    Barrier(command);
                }

                stamp(base + 9);
                stamp(base + 10);
                _prepareDispatch.Dispatch(command, prepareSet, 1, 1, 1,
                                          &kPrepareShadow, sizeof(kPrepareShadow));
                Barrier(command);

                _shadow.DispatchIndirect(command, shadowSet, slot.dispatchArgs,
                                         kDispatchSlotShadow * kDispatchArgStride);
                Barrier(command);
                stamp(base + 11);
            }

            // The film, in the same buffer as the bounces that filled the
            // radiance it reads. The barrier that ends the last bounce is
            // what orders it; it used to be a submit boundary, which was a
            // full barrier obtained by stalling the device.
            stamp(settings.maxBounces * kStampsPerBounce + 0);
            if (!pilot) {
                _film.Dispatch(command, filmSet, pathGroups);
                Barrier(command);
            }
            stamp(settings.maxBounces * kStampsPerBounce + 1);
        });

        // Read back while the sample that wrote them is the last thing the
        // device did, which `SubmitImmediate` guarantees by waiting.
        if (readStamps) {
            std::vector<std::uint64_t> ticks(stampCount, 0);
            if (vkGetQueryPoolResults(
                    _context.Device(), _timestampPool, 0, stampCount,
                    ticks.size() * sizeof(std::uint64_t), ticks.data(),
                    sizeof(std::uint64_t),
                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) ==
                VK_SUCCESS) {
                const double period =
                    static_cast<double>(_context.Capabilities().timestampPeriod);
                // Ticks to milliseconds. A span whose end is not after its start
                // is dropped rather than counted: a timestamp the queue did not
                // write reads as zero, and subtracting it would manufacture a
                // negative or a vast interval out of nothing.
                const auto span = [&](std::uint32_t a, std::uint32_t b) {
                    if (ticks[b] <= ticks[a]) {
                        return 0.0;
                    }
                    return static_cast<double>(ticks[b] - ticks[a]) * period /
                           1.0e6;
                };
                KernelProfile profile;
                for (std::uint32_t bounce = 0; bounce < settings.maxBounces;
                     ++bounce) {
                    const std::uint32_t base = bounce * kStampsPerBounce;
                    profile.prepareMs += span(base + 0, base + 1);
                    profile.extendMs += span(base + 2, base + 3);
                    profile.sortMs += span(base + 4, base + 5);
                    profile.environmentMs += span(base + 6, base + 7);
                    profile.shadeMs += span(base + 8, base + 9);
                    profile.shadowMs += span(base + 10, base + 11);
                }
                const std::uint32_t filmBase =
                    settings.maxBounces * kStampsPerBounce;
                profile.filmMs = span(filmBase + 0, filmBase + 1);
                profile.photonsMs = span(filmBase + 2, filmBase + 3);
                profile.valid = true;
                _kernelProfile = profile;
            }
        }
    }

    // --- Resolve ------------------------------------------------------------
    PrepareGuideReadbacks(slot, settings.guides);
    _context.SubmitImmediate([&](VkCommandBuffer command) {
        VkBufferCopy region{};
        region.size = static_cast<VkDeviceSize>(paths) * 16;
        vkCmdCopyBuffer(command, _accumulation.Handle(), slot.readback.Handle(), 1,
                        &region);
        // The ray accumulators, copied in the same submit as the film. One
        // readback for a whole call, after every dispatch it describes has
        // finished, which is the only point a count of rays can be taken
        // without stalling the frame that is producing it.
        RecordGuideCopies(command, slot, paths, settings.guides);

        const bool readGuides =
            settings.readDenoiseGuides && _denoiseGuidesPixels == paths;
        if (readGuides) {
            VkBufferCopy denoise{};
            denoise.size = static_cast<VkDeviceSize>(paths) * 32;
            vkCmdCopyBuffer(command, _denoiseGuides.Handle(),
                            _denoiseGuidesReadback.Handle(), 1, &denoise);
        }

        VkBufferCopy rays{};
        rays.srcOffset = 16;
        rays.size = kCallCounterBytes;
        vkCmdCopyBuffer(command, slot.counters.Handle(), slot.rayReadback.Handle(), 1,
                        &rays);
        VkBufferCopy probe{};
        probe.dstOffset = kCallCounterBytes;
        probe.size = kCameraMedia * sizeof(CameraMediumSlot);
        vkCmdCopyBuffer(command, slot.cameraMedium.Handle(),
                        slot.rayReadback.Handle(), 1, &probe);
        if (causticPhotons > 0) {
            VkBufferCopy caustic{};
            caustic.dstOffset = kCallCounterBytes + probe.size;
            caustic.size = kCausticGuideHeader;
            vkCmdCopyBuffer(command, _causticGuide.Handle(),
                            slot.rayReadback.Handle(), 1, &caustic);
        }
    });

    std::uint32_t rayCounts[kCallCounterBytes / 4] = {};
    std::memcpy(rayCounts, slot.rayReadback.MappedData(), sizeof(rayCounts));
    _tracedRayCount += rayCounts[0];
    _shadowRayCount += rayCounts[1];
    // Folded rather than summed, so the order calls arrive in is part of the
    // answer: a render is the whole sequence, not a bag of them.
    _hitHash = _hitHash * 1099511628211ull + rayCounts[2];
    _rayHash = _rayHash * 1099511628211ull + rayCounts[3];
    _nonFiniteSamples += rayCounts[4];
    _fogLimits.crossingsCut += rayCounts[5];
    _fogLimits.stepsCut += rayCounts[6];
    _fogLimits.majorantExceeded += rayCounts[7];

    {
        const auto* bytes =
            static_cast<const unsigned char*>(slot.rayReadback.MappedData());
        CameraMediumSlot media[kCameraMedia];
        std::memcpy(media, bytes + kCallCounterBytes, sizeof(media));
        _lastCausticPhotons = 0;
        if (causticPhotons > 0) {
            std::uint32_t guide[4];
            std::memcpy(guide, bytes + kCallCounterBytes + sizeof(media),
                        sizeof(guide));
            _lastCausticPhotons = guide[1];
            _causticAsked = guide[2] != 0;
            _causticFoundNone = guide[1] == 0;
            if (_causticFoundNone) {
                _causticIdleCalls = kCausticIdleCalls;
            }

        }
        // The first with an interior, which is the one the kernels use, or
        // the first asked when none has.
        const CameraMediumSlot* found = &media[0];
        for (const CameraMediumSlot& medium : media) {
            if (medium.interior[1][3] > 0.5f) {
                found = &medium;
                break;
            }
        }
        _cameraMediumMaterial = found->material < _shade.size()
                                    ? static_cast<int>(found->material)
                                    : -1;
        _cameraInMedium = found->interior[1][3] > 0.5f;
        _cameraMediumCrossesNear = _cameraInMedium && found->crossesNear != 0u;
    }

    UnpackGuides(slot, paths, settings.guides);
    {
        const std::size_t pixels = static_cast<std::size_t>(paths);
        // The denoiser's guides, each divided by the samples it holds.
        _lastDenoiseAlbedo.clear();
        _lastDenoiseNormal.clear();
        if (settings.readDenoiseGuides && _denoiseGuidesPixels == paths) {
            const auto* sums =
                static_cast<const float*>(_denoiseGuidesReadback.MappedData());
            _lastDenoiseAlbedo.assign(pixels * 3, 0.0f);
            _lastDenoiseNormal.assign(pixels * 3, 0.0f);
            for (std::size_t i = 0; i < pixels; ++i) {
                const float* s = sums + i * 8;
                const float inverse = s[3] > 0.0f ? 1.0f / s[3] : 0.0f;
                for (int c = 0; c < 3; ++c) {
                    _lastDenoiseAlbedo[i * 3 + c] = s[c] * inverse;
                    _lastDenoiseNormal[i * 3 + c] = s[4 + c] * inverse;
                }
            }
        }
    }

    // This frame becomes the next frame's past.
    std::memcpy(_previousWorldToClip, camera.worldToClip,
                sizeof(_previousWorldToClip));
    _hasPreviousClip = true;

    // And so do the instances' placements. Without this an instance moved
    // once goes on reporting that move on every frame until the next
    // publication, however still it and the camera are. Device to device,
    // touching only the entries that moved, and once per publication.
    //
    // The current placement is the first 48 bytes of the instance's top-level
    // entry, and its history slot is the `moved`-th 48 bytes of the history
    // table, in the order the list was built.
    //
    // A placement's entry is in its chunk's array, at its index within the
    // chunk; the copies are grouped by chunk, one copy command each.
    const std::vector<TopLevelStructure>& chunks = _accelerator->Chunks();
    const std::uint32_t chunkSize = std::max(_accelerator->ChunkSize(), 1u);
    if (!_instancesWithHistory.empty() && _historyTable.Valid()) {
        std::vector<std::vector<VkBufferCopy>> regions(chunks.size());
        for (std::size_t moved = 0; moved < _instancesWithHistory.size(); ++moved) {
            const std::uint32_t index = _instancesWithHistory[moved];
            const std::size_t chunk = index / chunkSize;
            if (chunk >= chunks.size() || !chunks[chunk].InstanceBuffer().Valid()) {
                continue;
            }
            VkBufferCopy region{};
            region.srcOffset = static_cast<VkDeviceSize>(index % chunkSize) *
                               sizeof(VkAccelerationStructureInstanceKHR);
            region.dstOffset =
                static_cast<VkDeviceSize>(moved) * 12 * sizeof(float);
            region.size = 12 * sizeof(float);
            regions[chunk].push_back(region);
        }
        _context.SubmitImmediate([&](VkCommandBuffer command) {
            for (std::size_t c = 0; c < chunks.size(); ++c) {
                if (regions[c].empty()) {
                    continue;
                }
                vkCmdCopyBuffer(command, chunks[c].InstanceBuffer().Handle(),
                                _historyTable.Handle(),
                                static_cast<std::uint32_t>(regions[c].size()),
                                regions[c].data());
            }
        });
        _instancesWithHistory.clear();
    }

    std::vector<float> image(static_cast<std::size_t>(paths) * 4);
    std::memcpy(image.data(), slot.readback.MappedData(), image.size() * sizeof(float));

    // Divide by the sample count each pixel actually received.
    for (std::size_t i = 0; i < paths; ++i) {
        const float count = image[i * 4 + 3];
        if (count > 0.0f) {
            const float inverse = 1.0f / count;
            image[i * 4 + 0] *= inverse;
            image[i * 4 + 1] *= inverse;
            image[i * 4 + 2] *= inverse;
        }
        image[i * 4 + 3] = 1.0f;
    }
    return image;
}

}  // namespace hdclaude
