// The wavefront path tracer.
//
// Owns the path state, the queues, the kernel pipelines, and the film, and
// drives a frame as a sequence of dispatches. Knows nothing about OpenUSD: it
// takes a Scene and a set of compiled material modules, both of which the
// Hydra layer produces.

#ifndef HDCLAUDE_GPU_PATH_TRACER_H
#define HDCLAUDE_GPU_PATH_TRACER_H

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <array>
#include <utility>
#include <vector>

#include "hdclaude/core/color_space.h"
#include "hdclaude/gpu/acceleration_structure.h"
#include "hdclaude/gpu/compute_pipeline.h"
#include "hdclaude/gpu/displacement.h"
#include "hdclaude/gpu/glsl_compiler.h"
#include "hdclaude/gpu/reconstruction.h"
#include "hdclaude/gpu/scene.h"
#include "hdclaude/gpu/vulkan_context.h"
#include "hdclaude/gpu/vulkan_resources.h"

namespace hdclaude {

/// Camera for one frame. A world matrix and a field of view, so the delegate
/// can hand over what Hydra gives it without inventing a convention.
struct RenderCamera {
    /// Column-major camera-to-world, matching GLSL's mat4.
    float cameraToWorld[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float tanHalfFov = 0.414f;  // ~45 degrees vertical
    float aspect = 1.0f;
    /// Half the height of an orthographic view, in world units; zero for a
    /// perspective one. Non-zero means camera rays are parallel, each starting
    /// on the near plane of `worldToClip`, which then must be supplied.
    float orthographicHalfHeight = 0.0f;
    /// How far along the view axis the far plane is, in world units, and zero
    /// for none. Nothing past it is seen directly, light shapes included; it
    /// still lights what is, and shows in a reflection.
    ///
    /// Said apart from the matrices because it is not in them: a near plane of
    /// 0.1 and a far one of a million differ from an infinite one by a digit
    /// that a float does not hold.
    float farDistance = 0.0f;

    /// World to clip, column-major for GLSL: the host's view matrix times its
    /// own projection, carried rather than re-derived.
    ///
    /// The depth AOV is normalised device depth, and *which* normalisation is
    /// the right one is a question about the host's projection rather than
    /// about this renderer -- its near and far, whether its clip range is
    /// [-1, 1] or [0, 1], whether it is reversed. Rebuilding a projection here
    /// from a field of view would be inventing an answer; hdEmbree transforms
    /// the hit by the matrices it was handed and so does this.
    float worldToClip[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    /// View to clip, column-major: the host's projection by itself, which
    /// camera rays are made from.
    ///
    /// Left at the identity it is taken back out of `worldToClip` through
    /// `cameraToWorld`. Those are both rounded, and the error grows with the
    /// camera's distance from the origin, so a host that has the projection
    /// supplies it.
    float viewToClip[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    /// Exact equality, deliberately.
    ///
    /// This decides whether an accumulated film is still an average of the
    /// right thing, and there is no tolerance at which a camera has moved "not
    /// enough to matter": a hundredth of a pixel of parallax is a different
    /// integral, and accepting it would keep averaging two of them. A camera
    /// that has not moved produces bit-identical numbers from the same source
    /// data, so equality is the honest test and a comparison against an epsilon
    /// would be inventing a threshold nothing asked for.
    bool operator==(const RenderCamera& other) const
    {
        for (int i = 0; i < 16; ++i) {
            if (cameraToWorld[i] != other.cameraToWorld[i] ||
                worldToClip[i] != other.worldToClip[i] ||
                viewToClip[i] != other.viewToClip[i]) {
                return false;
            }
        }
        return tanHalfFov == other.tanHalfFov && aspect == other.aspect &&
               orthographicHalfHeight == other.orthographicHalfHeight &&
               farDistance == other.farDistance;
    }
    bool operator!=(const RenderCamera& other) const { return !(*this == other); }
};

/// The guides of a frame to copy to the host, by the FrameResult members they
/// fill. All of them come to 100 bytes a pixel at every call, 830 MB at 4K, and
/// most hosts read two. Reconstruction reads its own on the device.
struct GuideReads {
    bool depth = true;
    bool motion = true;
    /// `normalRoughness`, `diffuseAlbedo` and `specularAlbedo`.
    bool surface = true;
    bool specularHitDistance = true;
    bool pick = true;

    bool Any() const
    {
        return depth || motion || surface || specularHitDistance || pick;
    }
};

/// Lighting and sampling settings.
///
/// The environment and sun stand in for UsdLux, which arrives with the Hydra
/// delegate. Deliberately simple rather than approximate: nothing here has to be
/// unlearned when real lights land.
struct RenderSettings {
    /// The sub-pixel offset every camera ray of this frame is displaced by,
    /// measured from the pixel centre in pixels, and whether to use it at all.
    ///
    /// A reference render leaves this off and jitters each sample randomly,
    /// which is right for an estimator that will average hundreds of them. A
    /// reconstruction backend cannot work that way: it is given one sample and
    /// must be *told* where in the pixel it landed, so an interactive frame's
    /// offset is a known low-discrepancy sequence indexed by the frame and
    /// travels out on the FrameResult.
    ///
    /// Setting `fixedJitter` on an interactive frame states the offset instead
    /// of asking for that sequence, and it is then used exactly as given. A
    /// reference render ignores it and says so: there is no single offset an
    /// average of hundreds of independently jittered samples could report.
    ///
    /// The axes are the film's, so `+y` is the direction row indices increase
    /// in, which is upward in the picture (row 0 is the bottom, following
    /// Hydra). The offset should stay within +/-0.5 so a sample stays inside
    /// its own pixel.
    float jitter[2] = {0.0f, 0.0f};
    bool fixedJitter = false;

    std::uint32_t samplesPerPixel = 64;
    std::uint32_t maxBounces = 4;

    /// Index of the first sample this call traces.
    ///
    /// Progressive rendering is expressed as a sequence of calls that continue
    /// where the last left off, so an interactive host can spend a few
    /// milliseconds at a time instead of blocking for a whole image. The index
    /// seeds the sampler, so continuing at the right offset is what keeps the
    /// sequence decorrelated rather than re-tracing the same paths.
    std::uint32_t firstSample = 0;

    /// Clear the film before tracing. False continues an accumulation, which
    /// is only correct when the scene, the camera and the resolution are all
    /// unchanged since the previous call.
    ///
    /// Read in reference mode only. An interactive frame's film holds one
    /// frame's samples and restarts every frame by contract
    /// (docs/architecture.md 5), so there is no accumulation there to continue
    /// and nothing for this to say.
    bool resetAccumulation = true;

    /// This frame shares no history with the last: a camera cut, a teleport, a
    /// deliberate restart.
    ///
    /// Separate from `resetAccumulation`, and the separation is the point. A
    /// camera that *moved* restarts a reference accumulation -- the film was an
    /// average of a different integral -- but leaves a reconstructor's history
    /// perfectly valid, because motion vectors are exactly what carries it
    /// forward. A cut leaves nothing to carry. The renderer decides this for
    /// itself on a resize, a mode switch, a changed scene or a changed
    /// reconstruction plan; this is for the cases only the caller can know.
    bool resetHistory = false;

    float environmentColor[3] = {0.30f, 0.38f, 0.52f};
    /// Direction toward the stand-in sun, at 70 degrees of elevation for a
    /// Y-up stage. The Hydra render pass re-aims this about the stage's
    /// actual up axis, which it has to be told; this default is what a
    /// direct user of `PathTracer` gets.
    float sunDirection[3] = {0.24184476f, 0.93969262f, 0.24184476f};
    float sunAngularRadius = 0.02f;
    float sunRadiance[3] = {3.0f, 2.9f, 2.7f};

    /// What a scene with no lights of its own -- no `UsdLux` light and no dome
    /// -- is rendered with. Emissive geometry is not a light here, as it is not
    /// for the stand-in sun.
    ///
    /// `SunSky` lights it with the stand-in sun and `environmentColor`, and
    /// traces it as any other scene. `FacingRatio` lights nothing: each surface
    /// a ray reaches shows its material's albedo (the diffuse and specular
    /// reconstruction guides, so a metal or a glass reads by its tint) times
    /// |N.V|, plus its emission, and the path ends there. Rays that miss see
    /// `fallbackBackground`, which then replaces the environment and lights
    /// nothing either. A preview, not a lighting model: no shadows, no bounces,
    /// and fog volumes are not drawn. Colour is carried as RGB rather than as
    /// a spectrum, so every sample is the exact colour and only edges need
    /// more than one.
    ///
    /// `SunSky` here, so a direct user of `PathTracer` -- the test suite --
    /// keeps the lighting it was written against. The Hydra delegate defaults
    /// to `FacingRatio`.
    /// The host's current time code, and how many make a second: what
    /// MaterialX's `frame` node returns, and `time` as their ratio, read by
    /// every program that uses either without being compiled into it.
    double currentFrame = 0.0;
    double timeCodesPerSecond = 24.0;

    /// The working colour space, by its MaterialX name: what every authored
    /// colour is converted into before it becomes a spectrum, and what the
    /// film's RGB is in. `lin_rec709` or `acescg`
    /// (hdclaude/core/color_space.h); a name the renderer does not know is
    /// rendered as `lin_rec709`, and reporting it is the caller's job.
    std::string workingColorSpace = "lin_rec709";

    enum class FallbackLighting : std::uint8_t { SunSky, FacingRatio };
    FallbackLighting fallbackLighting = FallbackLighting::SunSky;
    float fallbackBackground[3] = {0.18f, 0.18f, 0.18f};

    /// Whether this frame is handed to a reconstruction backend, and how hard
    /// that backend is asked to work.
    ///
    /// Honoured only in `RenderMode::Interactive`. A reference render is never
    /// reconstructed, whatever this says: the two are different accumulation
    /// contracts, and passing a converged average through a temporal
    /// reconstructor would produce an image that is neither
    /// (docs/dlss-integration.md 6). Asking for it in reference mode is
    /// therefore ignored rather than refused -- a caller that renders both from
    /// one settings struct should not have to clear a field it never set.
    ///
    /// `NativeResolution` is DLAA: the frame is traced at the requested extent
    /// and anti-aliased. Every other quality traces smaller and upscales, and
    /// how much smaller is the backend's answer rather than this caller's --
    /// `FrameResult::renderWidth` reports what was actually traced.
    ///
    /// When no backend is available the frame is rendered exactly as it would
    /// have been without one, at the requested extent, and
    /// `FrameResult::reconstructed` is false. An optional backend that turned
    /// its own absence into a failed frame would make the renderer's behaviour
    /// depend on the machine.
    bool reconstruct = false;
    ReconstructionQuality reconstructionQuality =
        ReconstructionQuality::NativeResolution;

    /// Which of the backend's trained models to use.
    ///
    /// Read when the backend is built rather than per frame, so changing it
    /// rebuilds. `Default` is the backend's own choice and can move under a
    /// driver or model update; naming one is what makes a comparison between
    /// two of them reproducible.
    ReconstructionPreset reconstructionPreset = ReconstructionPreset::Default;

    /// Which reconstruction runs: Super Resolution, or Ray Reconstruction,
    /// which denoises as it upscales and reads the reconstruction guides.
    /// Chosen when the backend is built, so changing it rebuilds.
    ReconstructionModel reconstructionModel = ReconstructionModel::SuperResolution;

    /// Let the backend estimate the frame's exposure instead of being told it.
    ///
    /// Off, because the DLSS guide calls the exposure parameter the preferred
    /// method and its own estimate a thing for "some situations" (3.9, 3.10),
    /// and because a path-traced frame is the situation where the estimate is
    /// worst: a dark scene with a handful of very bright pixels in it lost 42%
    /// of its light to an auto-exposed DLAA pass. Kept as a setting because it
    /// is the comparison that establishes that, and because it is the only way
    /// back if a backend's own estimate is ever the better one
    /// (docs/dlss-integration.md 5b).
    bool reconstructionAutoExposure = false;

    /// Sum the denoiser's guides -- albedo and normal -- over the samples, as
    /// the film sums the colour, and read them back into the FrameResult.
    ///
    /// Two halves because they cost differently. Summing is what every frame of
    /// a denoised accumulation must do, from its first sample, or the guides
    /// cover fewer samples than the image. Reading back is 24 bytes a pixel
    /// across the bus, and only the frames that are denoised need it. The
    /// buffer is allocated the first time summing is asked for, and stays.
    bool accumulateDenoiseGuides = false;
    bool readDenoiseGuides = false;

    /// Which of the last sample's guides to read back into the FrameResult.
    GuideReads guides;

    /// Whether a light's own shape is part of the scene.
    ///
    /// Off, and the default is the point of it: a `UsdLux` light is usually
    /// standing in for a fixture that the asset also models, and rendering the
    /// bare rectangle beside the lamp it represents puts a shape in the picture
    /// that nothing in the scene is meant to show. Off removes every light's
    /// geometry **however the asset was authored** -- it overrides
    /// `Light::visibleGeometry` rather than combining with it as a preference,
    /// so a scene cannot surprise a render that asked for none. On hands the
    /// choice back to each light.
    ///
    /// It changes what is in the picture, never how much light is in it. A
    /// hidden light is still sampled by next-event estimation; what it loses is
    /// the second sampling strategy, so its next-event contribution stops being
    /// weighted against a ray that can no longer find it and is taken in full
    /// (shaders/shade.comp.glsl). A furnace lit by a hidden light reads exactly
    /// one.
    ///
    /// What does disappear is a light's *reflection*: with no geometry to hit,
    /// a mirror and a glass ball have nothing to show, because a delta closure
    /// skips next-event estimation entirely and hitting the light was its only
    /// way to find one. That is the correct consequence of the shape not being
    /// there, and it is the reason this is a setting rather than a fix.
    bool lightGeometry = false;

    /// Whether a camera ray that reaches nothing sees the dome light: Hydra's
    /// `domeLightCameraVisibility` render setting, which usdview's "Dome Light
    /// Texture visible" and usdrecord's `--enableDomeLightVisibility` drive.
    ///
    /// Off, such a ray takes nothing from the dome, and nothing else changes.
    /// The dome still lights every surface, and is still seen in a reflection,
    /// through glass and through a medium that scattered the ray: each of
    /// those rays left a surface or a medium and is not a camera ray. Only the
    /// dome is hidden: a distant light's disc and the stand-in sky of a stage
    /// with no lights are not dome lights. The image stays opaque; the
    /// background is black, not transparent.
    bool domeLightCameraVisibility = true;

    /// Whether a perspective camera ray starts on the near clipping plane
    /// instead of at the eye.
    ///
    /// Off, nothing between the eye and that plane is hidden, and a camera is
    /// wholly in a medium or wholly out of it. On, what is nearer than the
    /// plane is not seen, and each ray starts in the medium its own point of
    /// the plane is in, so a water surface that crosses the plane is a line
    /// across the picture. The plane is then the front of a housing with air
    /// behind it: radiance is read in air on both sides of that line, so a
    /// camera wholly under water reads 1 / n^2 of what it does with this off
    /// (docs/camera-medium.md).
    ///
    /// On by default, as a rasteriser clips. Ignored for a camera with no
    /// projection. An orthographic camera always starts at its near plane, and
    /// keeps one medium for the whole frame.
    bool cameraNearClip = true;

    /// How high water climbs the near plane where its surface crosses it, in
    /// scene units, for a camera held level; zero for no meniscus. Clean glass
    /// lifts water by 3.9 mm.
    ///
    /// The rim bends what is seen through it, which draws a thin band along the
    /// water line (shaders/meniscus.glsl). Only with `cameraNearClip`, and only
    /// for the material whose surface crosses the plane.
    float meniscusHeight = 0.0f;

    /// The angle, in degrees, the water's surface makes with that glass: 0 for
    /// clean glass, which water wets completely, more for a dirty or coated one.
    /// At a given height a larger angle is a wider and shallower rim.
    float meniscusContactAngle = 0.0f;
    static constexpr float kMaxMeniscusContactAngle = 80.0f;

    /// Whether lights shine through and off mirror-smooth surfaces onto
    /// everything else: the bright net on the floor of a pool, the light a
    /// water surface throws on a ceiling, the shafts under it.
    ///
    /// Those are paths no camera path finds (docs/caustics.md), so without this
    /// a light puts nothing at all behind water or glass. Photons are traced
    /// from up to four lights for each sample and gathered where camera paths
    /// land. Costs nothing in a scene with no light that can send any.
    bool caustics = true;

    /// Whether lamps -- sphere, disk, rectangle and cylinder lights -- do so as
    /// well as distant lights. Off, a lamp's are left to chance, which needs its
    /// geometry in the scene (`lightGeometry`) and a large lamp.
    bool causticLamps = true;

    /// Photons traced for each sample.
    std::uint32_t causticPhotons = 262144;

    /// How far around a point its photons are gathered, in pixels of the image.
    /// Smaller is sharper and takes more samples to settle.
    float causticRadius = 3.0f;

    /// How a Gaussian splat cloud is transported.
    ///
    /// The two readings of the schema are genuinely different pictures, not a
    /// quality setting (docs/gaussian-splats.md 3 and 7). Coverage estimates the
    /// alpha compositing the format defines and reproduces the appearance an
    /// asset was trained for. Volume reads the kernel as a density and lets a
    /// path travel through the cloud, which is what makes it a participant in
    /// transport -- and which needs a length scale the schema does not supply,
    /// so it looks different and says so.
    ///
    /// Coverage is the default because it is the schema's own answer.
    enum class SplatTransport : std::uint32_t {
        Coverage = 0,
        Volume = 1,
    };
    SplatTransport splatTransport = SplatTransport::Coverage;
};

/// A material ready to shade with: the SPIR-V of its generated MaterialX
/// program joined to the shade kernel.
struct CompiledMaterial {
    std::vector<std::uint32_t> spirv;
    std::string debugName;

    /// Where this material's textures live in the scene's texture pool.
    ///
    /// The generator numbers a material's samplers from zero, so index i in
    /// the generated code means "this material's i-th texture". That local
    /// index is resolved against this table when the material's descriptor set
    /// is written, which is what lets two materials both use local index 0 for
    /// different images while one pool holds each distinct image once.
    std::vector<std::uint32_t> textureSlots;

    /// The Abbe number of this material's transmission, or zero for none.
    ///
    /// The one material property that travels beside the program instead of
    /// inside it. MaterialX 1.39.3's `open_pbr_surface` declares
    /// `transmission_dispersion_abbe_number` and
    /// `transmission_dispersion_scale`, threads both into the generated
    /// function's signature, and reads neither; `ND_dielectric_bsdf` has no
    /// dispersion input to receive them. So the graph accepts dispersion,
    /// carries it as far as the function that would use it, and drops it, and
    /// no closure can be handed it through the ABI. The material compiler reads
    /// it from the authored network and the integrator applies it
    /// (docs/implementation-notes.md, 2026-09-07).
    ///
    /// Already scaled: OpenPBR's `transmission_dispersion_scale` multiplies the
    /// dispersive power `1 / V`, so a scale of zero -- the default, and what
    /// every material that does not ask for dispersion has -- leaves this zero.
    float dispersionAbbe = 0.0f;

    /// Whether the surface is a thin-walled sheet: no interior, and a
    /// dielectric that transmits without refracting. Read from the document,
    /// like `dispersionAbbe`; see `AuthoredThinWalled`.
    bool thinWalled = false;
    /// Whether the program -- its surface or its displacement -- reads the
    /// host's time through MaterialX's `frame` or `time` node. A scene holding
    /// such a material gives a new picture when only the frame changes.
    bool readsTime = false;
    /// Whether the displacement does. Apart from the other because a new time
    /// then moves vertices, which only a publication does; a surface that reads
    /// the time is shaded again with nothing published.
    bool displaceReadsTime = false;
    /// The primvars its surface program reads by name. Of a prototype's
    /// primvars, only the ones some program of the scene reads are uploaded.
    std::vector<PrimvarRead> primvarReads;
    /// The displacement program's own: a change to one of these moves
    /// vertices.
    std::vector<PrimvarRead> displacePrimvarReads;
    /// Whether its programs read the mesh's own texture coordinates, `st`.
    bool readsTexcoord = false;

    /// The material's cutout opacity, as the MaterialX document
    /// `AuthoredCutoutOpacity` extracts, or empty when the surface is opaque.
    ///
    /// Text rather than a program because it is not compiled on its own: every
    /// cut-out material's opacity is generated into one library that the
    /// traversal kernels are compiled with (TraversalPrograms). This layer
    /// never reads it; whoever builds those programs does.
    std::string cutoutOpacity;

    /// The material's volume, as the MaterialX document `AuthoredVolume`
    /// extracts, or empty when it is not a volume.
    ///
    /// Non-empty means the material is a *fog volume*: a mesh bound to it is
    /// the boundary of a participating medium rather than a surface. Like
    /// `cutoutOpacity` it is text for the traversal library, which every
    /// volume material's medium is generated into (TraversalPrograms).
    std::string volume;

    // --- Displacement -----------------------------------------------------
    //
    // A material's `displacement` terminal is a second graph with a second
    // program, run over a mesh's vertices before it is traced rather than
    // over paths while it is shaded (docs/architecture.md 7). It is carried
    // here rather than in a structure of its own because it belongs to the
    // same material: one authored network produces both, and separating them
    // would let a mesh be shaded by one material and displaced by another.

    /// The displacement program joined to the displace kernel, or empty when
    /// this material does not displace -- which is nearly all of them, and
    /// costs an empty vector.
    std::vector<std::uint32_t> displaceSpirv;

    /// Where the *displacement* program's textures live in the scene's pool.
    ///
    /// Its own table rather than a share of `textureSlots`, because the two
    /// programs are generated separately and each numbers its samplers from
    /// zero. A height map is usually the only image a displacement reads, and
    /// it is usually not one the surface reads.
    std::vector<std::uint32_t> displaceTextureSlots;

    /// How to read the offset the displacement program leaves.
    ///
    /// The one thing about a displacement that the generated code cannot
    /// carry: MaterialX has two constructors for one struct, they mean
    /// different things by the same three floats, and both emit the same two
    /// lines. See `AuthoredDisplacement`.
    DisplacementSpace displacementSpace = DisplacementSpace::AlongNormal;

    /// Whether this material displaces at all.
    bool Displaces() const { return !displaceSpirv.empty(); }
};

/// The traversal kernels a scene with cut-out materials needs, and what they
/// sample.
///
/// A cut-out material is one whose surface is partly absent: MaterialX's
/// `surface` node's opacity is its cutout opacity, and whether a ray meets such
/// a surface is decided during traversal rather than shading (cutout.glsl). So
/// the kernels that traverse -- `extend` for paths and `shadow` for light
/// samples -- are compiled with every cut-out material's opacity program
/// spliced in, by whoever generates those programs, and published with the
/// scene. Empty, the default kernels run and every surface is opaque.
struct TraversalPrograms {
    /// `extend.comp.glsl` and `shadow.comp.glsl`, each with the generated
    /// opacity library at `kOpacityLibraryMarker` (SpliceOpacityLibrary).
    std::vector<std::uint32_t> extendSpirv;
    std::vector<std::uint32_t> shadowSpirv;

    /// Where the library's textures live in the scene's texture pool, in the
    /// order the generator numbered them -- the counterpart of a material's
    /// `textureSlots`, for the one program every cut-out material shares.
    std::vector<std::uint32_t> textureSlots;

    /// The materials the library answers for. A placement whose material, or
    /// any of whose per-primitive materials, is one of these is marked
    /// non-opaque, so traversal hands its triangles to the kernel to ask.
    std::vector<std::uint32_t> cutoutMaterials;

    /// The volume materials the library answers for. A placement bound to one
    /// is a fog boundary: it leaves every ray's mask but the fog's, and the
    /// traversal kernels walk the medium it encloses (docs/fog-volumes.md).
    std::vector<std::uint32_t> volumeMaterials;
    /// Whether any opacity or medium in the library reads the host's time.
    bool readsTime = false;
    /// The primvars the library's opacities and media read by name.
    std::vector<PrimvarRead> primvarReads;

    bool Valid() const { return !extendSpirv.empty() && !shadowSpirv.empty(); }
};

/// The line in `extend.comp.glsl` and `shadow.comp.glsl` the opacity library
/// replaces. It follows their `#version`, which GLSL requires first, and
/// precedes everything else.
inline constexpr const char* kOpacityLibraryMarker = "// hdclaude:opacity-library";

/// A traversal kernel's source with `library` in place of its marker, and the
/// define that tells the kernel the library is there. Empty when the kernel
/// has no marker.
std::string SpliceOpacityLibrary(const std::string& kernel,
                                 const std::string& library);

/// Resolves `#include` directives in the kernel sources.
///
/// MaterialX resolves its own includes during generation, so the compiler
/// itself needs no includer; hdClaude's own kernels do, and this is the one
/// place that knows where they live.
std::string ResolveKernelIncludes(const std::filesystem::path& directory,
                                  const std::string& source);

/// Read a kernel source with its includes resolved.
std::string LoadKernel(const std::filesystem::path& directory,
                       const std::string& name);

/// Which accumulation contract a frame is rendered under.
///
/// The two never share storage and never share history (docs/architecture.md 5).
/// Interactive reduces sample count and path length; it does not change the
/// estimator, because a preview that is a different estimator produces
/// chromatic bias a temporal reconstructor will lock in.
enum class RenderMode {
    /// Persistent average, owned by the renderer. What the gallery renders.
    Reference,
    /// Per-frame noisy image plus guides, history owned by a reconstruction
    /// backend. Nothing produces one yet; the mode exists so the frame that
    /// carries it can be told apart from a reference frame, and so the
    /// invalidation below can treat a switch between them as the reset it is.
    Interactive,
};

/// Everything that could invalidate anything, in one place.
///
/// This is the single frame-scoped entry point's argument, and the reason it
/// exists is a lesson rather than a preference: hdCodex's `SetScene()` /
/// `SetShadingMode()` / implicit-resize-inside-`Trace()` triad each had to guess
/// what the others implied, each guessed wrong differently, and that triad is
/// the direct cause of four shipped defects (docs/lessons-from-hdcodex.md D3).
/// Carrying the lot in one struct is what lets the invalidation decision be
/// made once.
struct FrameDescription {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    RenderCamera camera;
    RenderSettings settings;
    RenderMode mode = RenderMode::Reference;

    /// Trace one pixel in this many along each axis, and show each of them over
    /// the pixels it stands for. One traces them all.
    ///
    /// For the first look at a view that may be gone by the next frame. The
    /// image comes back at `width` by `height`, and the guides at the extents
    /// it was traced at, which the result carries. A film holds samples of one
    /// extent, so a change of this starts it again; the memory for the whole
    /// frame is kept meanwhile, so that changing back and forth allocates
    /// nothing. Read in reference mode only: a reconstruction backend chooses
    /// its own extents.
    std::uint32_t downsample = 1;

    /// The scene revision this frame is rendered against.
    ///
    /// The renderer does not fetch the scene from this -- `SetScene` publishes
    /// it -- but a frame that names a different revision than the last one
    /// cannot continue its accumulation, and saying so here is what stops the
    /// caller having to remember.
    std::uint64_t sceneRevision = 0;

    /// That the camera differs from the last frame's because it moves while the
    /// shutter is open, and so belongs to the same film.
    bool cameraWithinShutter = false;
};

/// A frame in progress. Returned by BeginFrame and consumed by EndFrame.
///
/// Opaque on purpose: it carries the identity the result will be tagged with,
/// and nothing a caller should read directly.
struct FrameHandle {
    std::uint64_t index = 0;
    bool valid = false;
};

/// A finished frame, and what it is a frame *of*.
///
/// The extents travel with the image rather than being re-derived from whatever
/// the renderer's current extents happen to be. That is the whole point: a host
/// that resized between submitting a frame and receiving it would otherwise
/// write an image of one size into a buffer of another, which is how hdCodex
/// produced findings A2, A1, N1 and N8.
struct FrameResult {
    std::uint64_t index = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    /// The extents the estimator actually traced at.
    ///
    /// Equal to `width` and `height` unless a reconstruction backend upscaled
    /// the frame, in which case they are what the backend asked to be handed,
    /// or `FrameDescription::downsample` made them smaller. Either way the
    /// guides below are that size while the image is the size above.
    /// Reported rather than left to be inferred from the image: a caller
    /// reading `depth` at the image's stride would otherwise walk off the end
    /// of a perfectly correct buffer.
    std::uint32_t renderWidth = 0;
    std::uint32_t renderHeight = 0;

    /// Whether a backend produced this image, and which one.
    ///
    /// False with an empty name is the ordinary answer on a machine or a build
    /// without one, and on every reference frame.
    bool reconstructed = false;
    std::string reconstructionBackend;

    /// The sample range this frame added, for a caller tracking convergence.
    std::uint32_t firstSample = 0;
    std::uint32_t sampleCount = 0;

    /// True when the description's accumulation was restarted, whether the
    /// caller asked for it or the renderer decided it. A caller that tracks its
    /// own sample count needs to know which happened.
    bool accumulationReset = false;

    /// The sub-pixel offset this frame's camera rays were displaced by, in
    /// pixels, relative to the pixel centre. Zero in a reference render, which
    /// jitters per sample and has nothing single to report.
    float jitter[2] = {0.0f, 0.0f};

    /// True when a temporal reconstructor must discard its history rather than
    /// reproject it.
    ///
    /// A subset of `accumulationReset`, and deliberately so. A camera that
    /// moved restarts the reference accumulation -- the film was an average of
    /// a different integral -- but it does *not* invalidate a reconstructor's
    /// history, which is what motion vectors exist to carry forward. A resize,
    /// a mode switch or a changed scene leaves nothing to carry.
    bool historyReset = false;

    /// Linear RGBA, row-major, row 0 at the *bottom* -- Hydra's render-buffer
    /// convention, so the AOV write is a straight copy.
    std::vector<float> image;

    /// The guides, each empty unless `RenderSettings::guides` asked for it.
    ///
    /// Normalised device depth of the primary hit, one float per pixel of the
    /// *render* extent, in the same row order as the image. 1.0 where a ray hit
    /// nothing, which is the clear value Hydra gives a depth AOV.
    std::vector<float> depth;

    /// Screen-space motion of the primary hit, two floats per pixel of the
    /// *render* extent, in the same row order as the image, and in render
    /// pixels. The displacement in pixels from where this
    /// surface is now to where it was, so a reconstructor adds it to a pixel's
    /// coordinate to find that pixel's history. Zero where nothing was hit and
    /// on a frame with no previous one.
    std::vector<float> motion;

    /// The primary surface's reconstruction guides, per pixel of the *render*
    /// extent in the same row order as the image, with NVIDIA's definitions
    /// (docs/dlss-integration.md 4). `normalRoughness` is four floats per
    /// pixel -- the world-space shading normal and the linear roughness, the
    /// square root of GGX alpha -- and each albedo three. Where nothing was
    /// hit: no normal, no roughness, diffuse albedo one half, no specular.
    std::vector<float> normalRoughness;
    std::vector<float> diffuseAlbedo;
    std::vector<float> specularAlbedo;

    /// World-space distance along the specular probe from the primary surface,
    /// one float per pixel of the render extent; 65504, FP16_MAX, where the
    /// probe met nothing or there was no surface to leave.
    std::vector<float> specularHitDistance;

    /// What the primary ray hit, as the host named it: the `pickId` and
    /// `pickInstance` of the placement, two integers per pixel of the render
    /// extent in the same row order as the image; -1 and -1 where the ray hit
    /// nothing. From the last sample traced, like every guide, so an edge
    /// pixel names whichever surface that sample's jitter landed on.
    std::vector<std::int32_t> pick;

    /// The denoiser's guides, averaged over every sample of the accumulation,
    /// three floats a pixel each in the image's row order: the albedo, and
    /// the shading normal. Empty unless `RenderSettings::readDenoiseGuides`.
    std::vector<float> denoiseAlbedo;
    std::vector<float> denoiseNormal;

    bool Valid() const { return width != 0 && height != 0 && !image.empty(); }
};

class PathTracer {
  public:
    PathTracer(const VulkanContext& context, VulkanAllocator& allocator,
               std::filesystem::path shaderDirectory);
    ~PathTracer();

    PathTracer(const PathTracer&) = delete;
    PathTracer& operator=(const PathTracer&) = delete;

    /// Publish a scene and the materials its instances reference.
    ///
    /// `materials` is indexed by the `material` field of a MeshInstance, so
    /// there is one compiled pipeline per distinct material and the index in
    /// the scene is the index here.
    ///
    /// `traversal`, when valid, replaces the `extend` and `shadow` kernels with
    /// ones that know the scene's cut-out materials. Without it every surface
    /// is opaque, which is also what a scene with no cut-out material gets.
    void SetScene(const Scene& scene, const std::vector<CompiledMaterial>& materials,
                  const TraversalPrograms& traversal = {});

    /// Where the cull volumes are and what shape each is, indexed as the
    /// scene's `cullLinks` bits are.
    ///
    /// Separate from SetScene so that moving a volume -- the interactive case
    /// cull volumes exist for -- uploads 64 bytes a volume and rebuilds no
    /// acceleration structure (docs/cull-volumes.md 1). Which volumes affect
    /// which rays, and which placements they cull, are the scene's; a volume
    /// whose shape is `CullShape::None` is present but culls nothing.
    void SetCullVolumes(const std::vector<CullVolume>& volumes);

    /// Begin a frame. The one entry point; nothing else invalidates anything.
    ///
    /// Every decision this frame implies -- whether the resolution changed,
    /// whether the accumulation can continue, whether the mode switched -- is
    /// taken here, from the description alone, and taken once.
    ///
    /// The trace itself still happens inside this call and `EndFrame` only
    /// hands back what it produced. That is phase 9's first step and not its
    /// last: the split exists so that moving the submit here and the wait there
    /// changes the renderer and not its callers. Until that lands there is no
    /// overlap, and the phase 9 gate stays unmet.
    FrameHandle BeginFrame(const FrameDescription& description);

    /// Finish a frame and take its result, tagged with the extents it was
    /// rendered at.
    FrameResult EndFrame(FrameHandle handle);

    /// Read back guides that a finished frame was not asked for, for a buffer a
    /// host bound after it. False when another frame has been begun since, whose
    /// guides are what the device holds now.
    bool FetchGuides(const GuideReads& reads, FrameResult* frame);

    /// Render `settings.samplesPerPixel` samples and return the resolved image
    /// as linear RGBA floats, row-major.
    ///
    /// Row 0 is the *bottom* of the image. That is Hydra's render-buffer
    /// convention, so the AOV write is a straight copy and nothing downstream
    /// has to remember to flip.
    ///
    /// A convenience over BeginFrame/EndFrame for a caller with no interest in
    /// frame identity, which is every test and the gallery. It cannot overlap
    /// anything by construction, so it will stay a convenience rather than
    /// becoming the interactive path.
    std::vector<float> Render(std::uint32_t width, std::uint32_t height,
                              const RenderCamera& camera,
                              const RenderSettings& settings);

    /// The exposure value the backend was handed for the last reconstructed
    /// frame, read back off the device. Zero when nothing was reconstructed.
    float LastReconstructionExposure() const { return _lastExposure; }

    /// The reconstruction backend's name, or an empty string when there is
    /// none.
    ///
    /// Creating the backend is deferred until a frame asks to be
    /// reconstructed, so this is empty until then even on a machine that can
    /// run one: a gallery render must not initialise NGX. Call
    /// `ReconstructionUnavailable` for why, when it is.
    const char* ReconstructionBackendName() const
    {
        return _reconstruction ? _reconstruction->Name() : "";
    }

    /// Why there is no backend, when a frame has asked for one and not got it.
    ///
    /// Empty before anything has asked, and empty when one was created. This is
    /// the string `CreateNgxBackend` declined with -- a build without the SDK,
    /// a device from another vendor, and a driver too old are three different
    /// answers -- or the backend's own reason for refusing an extent.
    const std::string& ReconstructionUnavailable() const
    {
        return _reconstructionUnavailable;
    }

    /// The shade kernel source, joined to a generated material to produce a
    /// shading pipeline. Exposed so the Hydra layer can compile materials
    /// without duplicating knowledge of the ABI.
    const std::string& ShadeKernelSource() const { return _shadeKernelSource; }

    /// The displace kernel source, joined to a generated material's
    /// *displacement* program to produce a displacement pipeline.
    ///
    /// The geometry counterpart of the above, and exposed for the same reason:
    /// a material's two programs are compiled by the Hydra layer, and the ABI
    /// each is joined to is stated here rather than restated there.
    const std::string& DisplaceKernelSource() const
    {
        return _displaceKernelSource;
    }

    /// The traversal kernels' sources, which the opacity library is spliced
    /// into (SpliceOpacityLibrary) to build a scene's TraversalPrograms.
    /// Exposed for the reason ShadeKernelSource is.
    const std::string& ExtendKernelSource() const { return _extendKernelSource; }
    const std::string& ShadowKernelSource() const { return _shadowKernelSource; }

    /// How many prototypes the last `SetScene` displaced, and how many it
    /// took from the cache without running the program again.
    ///
    /// A displacement that silently does not happen looks exactly like a
    /// material that displaces by zero, and a displacement that re-runs every
    /// publication is a performance defect invisible in the image. Both are
    /// asserted by the tests, which is the only way either can be seen.
    std::uint32_t LastDisplacedCount() const { return _lastDisplaced; }
    std::uint32_t LastDisplacementReusedCount() const
    {
        return _lastDisplacementReused;
    }

    /// How many paths each material's dispatch covered in the last bounce of
    /// the last completed `Render`, read back from the device.
    ///
    /// This is the only way to observe the sort: the counts are written by the
    /// GPU and consumed by an indirect dispatch without ever crossing to the
    /// host during a frame, so a test that wants to assert the split has to ask
    /// afterwards. It is a diagnostic, not part of rendering -- calling it
    /// during a frame would be exactly the readback the design forbids.
    std::vector<std::uint32_t> MaterialCounts() const;

    /// Rays traced since construction, counted on the device.
    ///
    /// One per active path per bounce, and one per shadow ray shading asked
    /// for. Accumulated by the kernel that already reads those counts to size
    /// its dispatches, and read back once per call after every dispatch it
    /// describes has finished -- never during a frame, which is the stall this
    /// design exists to avoid.
    std::uint64_t TracedRays() const { return _tracedRayCount; }
    std::uint64_t ShadowRays() const { return _shadowRayCount; }

    /// A hash over every hit this tracer has resolved.
    ///
    /// Two runs that agree here resolved the same geometry for the same rays,
    /// whatever order they got to it in. It exists to answer one question that
    /// nothing else can: when two renders of one scene differ, is it what the
    /// rays *hit* or what was done with the hits.
    std::uint64_t HitHash() const { return _hitHash; }

    /// The same over the rays themselves, which is the other half of that
    /// question: two processes can trace the same *number* of rays without
    /// tracing the same rays. Read together, an agreeing ray hash and a
    /// disagreeing hit hash put the cause in the acceleration structure, and a
    /// disagreeing ray hash puts it upstream of traversal.
    std::uint64_t RayHash() const { return _rayHash; }

    /// Samples that were not finite, over every call. The film leaves them out,
    /// so the image does not show them, and none is what a render should have.
    std::uint64_t NonFiniteSamples() const { return _nonFiniteSamples; }

    /// The pixels the last frame traced, whatever extent it was shown at.
    std::uint64_t LastTracedPixels() const { return std::uint64_t(_width) * _height; }

    /// What the fog walk's limits (shaders/fog.glsl) cost, over every call.
    struct FogLimits {
        /// Rays that crossed more fog boundaries than the walk keeps.
        std::uint64_t crossingsCut = 0;
        /// Rays that ran out of steps before the end of the fog.
        std::uint64_t stepsCut = 0;
        /// Points where a fog was denser than the bound sampled for it.
        std::uint64_t majorantExceeded = 0;
    };
    const FogLimits& FogLimitsReached() const { return _fogLimits; }

    /// The material whose surfaces enclosed the camera on the last call, or -1
    /// when none did (docs/camera-medium.md). An enclosing material need not
    /// be a medium: a closed opaque room encloses the camera and has no
    /// interior, which `CameraInMedium` answers.
    int CameraMediumMaterial() const { return _cameraMediumMaterial; }

    /// The caustic photons the last call stored, over all its samples; zero
    /// when it traced none. See RenderSettings::caustics.
    std::uint32_t CausticPhotonsStored() const { return _lastCausticPhotons; }

    /// Whether the last call's camera rays started inside a medium.
    bool CameraInMedium() const { return _cameraInMedium; }

    /// Whether that medium's surface crosses the near plane, so only part of
    /// the frame starts in it (RenderSettings::cameraNearClip).
    bool CameraMediumCrossesNear() const { return _cameraMediumCrossesNear; }

    /// How many bottom-level structures the last publication built, and how
    /// many it reused because another prototype had identical geometry.
    ///
    /// Reported because the ratio is the difference between instancing and the
    /// appearance of it. A stage of two thousand instances over seven distinct
    /// prototypes should build seven; building two thousand means the
    /// deduplication is not seeing what it should, and the traversal cost of
    /// those two answers is not comparable.
    std::uint32_t BlasBuilt() const
    {
        return _accelerator ? _accelerator->LastBuiltCount() : 0;
    }
    /// The per-kernel GPU time of one sample, in milliseconds, when the
    /// kernel profile is enabled by HDCLAUDE_PROFILE_KERNELS.
    ///
    /// It exists because `traceMs` covers extend, sort, shade, shadow and film
    /// together and so cannot say which of them a slow scene is slow in.
    /// Measured on one sample rather than all of them: a sample is
    /// representative, and timestamping every dispatch of a thousand-sample
    /// render would change the thing being measured.
    struct KernelProfile {
        double prepareMs = 0.0;
        double extendMs = 0.0;
        double sortMs = 0.0;
        double environmentMs = 0.0;
        double shadeMs = 0.0;
        double shadowMs = 0.0;
        double filmMs = 0.0;
        /// Tracing the caustic photons and sorting them.
        double photonsMs = 0.0;
        bool valid = false;
    };
    const KernelProfile& LastKernelProfile() const { return _kernelProfile; }

    std::uint32_t BlasReused() const
    {
        return _accelerator ? _accelerator->LastReusedCount() : 0;
    }

    /// What the last SetScene did with the texture pool and the dome map:
    /// images uploaded, the bytes that took, and images kept from the scene
    /// before because they were the same images. A transform or light edit
    /// should upload none.
    std::uint32_t TexturesUploaded() const { return _texturesUploaded; }
    std::uint64_t TextureBytesUploaded() const { return _textureBytesUploaded; }
    std::uint32_t TexturesReused() const { return _texturesReused; }
    /// Of those uploaded, how many were deferred and decoded here, and the
    /// bytes they decoded to.
    std::uint32_t TexturesDecoded() const { return _texturesDecoded; }
    std::uint64_t TextureBytesDecoded() const { return _textureBytesDecoded; }

    /// The most device memory the texture pool may hold, in bytes; zero for
    /// whatever the device has free, less a reserve for what is built after
    /// it. Read by the next SetScene.
    ///
    /// A texture that would not fit is not uploaded and its slot samples the
    /// placeholder, so a scene too large for the device renders -- visibly
    /// incomplete -- instead of asking the driver for memory it does not have.
    /// That request does not fail cleanly on every driver: on NVIDIA's Windows
    /// driver with the device full it waited inside vkAllocateMemory for over
    /// an hour (docs/implementation-notes.md, 2026-11-16).
    void SetTextureMemoryLimit(std::uint64_t bytes) { _textureMemoryLimit = bytes; }

    /// Whether the next SetScene block-compresses textures as it uploads
    /// them: BC4 and BC5 for one and two channels of bytes, BC7 for four (and
    /// for one- and two-channel sRGB, which BC4 and BC5 have no form of), BC6H
    /// for half floats -- signed when the image holds a negative value. Lossy,
    /// and a quarter to an eighth of the memory. The dome's map is never
    /// compressed: it is the scene's light, and its sampling distribution is
    /// built from the exact texels. A half-float image holding an infinity or
    /// a NaN, or an alpha other than one, has no BC6H form and stays as it
    /// is. Changing it uploads every texture again.
    void SetTextureCompression(bool compress) { _textureCompression = compress; }
    /// The host's time at the next SetScene, for a displacement that reads
    /// MaterialX's `frame` or `time`: a displacement runs at publication, so
    /// it takes the time then. Shading reads RenderSettings::currentFrame.
    void SetSceneTime(double frame, double timeCodesPerSecond)
    {
        _sceneFrame = frame;
        _sceneTimeCodesPerSecond = timeCodesPerSecond;
    }

    /// Whether the device can sample block-compressed images at all.
    bool SupportsTextureCompression() const;
    /// Of those uploaded by the last SetScene, how many were compressed, and
    /// how many compression could not take.
    std::uint32_t TexturesCompressed() const { return _texturesCompressed; }
    std::uint32_t TexturesNotCompressed() const { return _texturesNotCompressed; }
    /// Of those uploaded by the last SetScene, how many arrived already
    /// block-compressed -- a DDS file's own blocks -- and were uploaded as
    /// authored, under either compression setting.
    std::uint32_t TexturesAuthoredCompressed() const
    {
        return _texturesAuthoredCompressed;
    }

    /// Shading pipelines the last SetScene created, and the milliseconds that
    /// took: what a publication pays per material on the device side.
    std::uint32_t ShadePipelinesCreated() const { return _shadePipelinesCreated; }
    double ShadePipelineMilliseconds() const { return _shadePipelineMilliseconds; }
    /// The same for the extend and shadow kernels, rebuilt when the scene's
    /// traversal library changed: two, or none.
    std::uint32_t TraversalPipelinesCreated() const { return _traversalPipelinesCreated; }
    double TraversalPipelineMilliseconds() const
    {
        return _traversalPipelineMilliseconds;
    }

    /// What the last SetScene could not upload: how many textures, and the
    /// bytes they needed. Zero when everything fitted.
    std::uint32_t TexturesOverBudget() const { return _texturesOverBudget; }
    std::uint64_t TextureBytesOverBudget() const { return _textureBytesOverBudget; }
    /// The device memory the texture pool was allowed, for the report.
    std::uint64_t TextureBudget() const { return _textureBudget; }

    /// How many kept their tree and moved its bounds to follow new vertices.
    ///
    /// The number that says whether a deforming scene is paying to be rebuilt
    /// every frame. A groom that refits and one that rebuilds render the same
    /// image, so nothing in the picture distinguishes them.
    std::uint32_t BlasRefit() const
    {
        return _accelerator ? _accelerator->LastRefitCount() : 0;
    }

    /// What the top-level structures of the last publication cost: their
    /// storage, the placement arrays they were built over, the largest
    /// scratch one build asked for, how many chunks, and the build time.
    /// Read from the structures themselves, so the figures are exactly what
    /// was allocated, wherever it was placed.
    struct TopLevelSummary {
        std::uint64_t storageBytes = 0;
        std::uint64_t instanceBytes = 0;
        std::uint64_t scratchBytes = 0;
        std::uint32_t chunks = 0;
        double buildMilliseconds = 0.0;
    };
    TopLevelSummary TopLevel() const
    {
        TopLevelSummary summary;
        if (!_accelerator) {
            return summary;
        }
        for (const TopLevelStructure& chunk : _accelerator->Chunks()) {
            if (!chunk.Valid()) {
                continue;
            }
            summary.storageBytes += chunk.StorageBytes();
            summary.instanceBytes += chunk.InstanceBuffer().Size();
            summary.scratchBytes = std::max<std::uint64_t>(
                summary.scratchBytes, chunk.ScratchBytes());
            ++summary.chunks;
        }
        summary.buildMilliseconds = _accelerator->LastTlasMilliseconds();
        return summary;
    }

    /// Start the counters and both hashes over. Called between two renders of
    /// the same image in one process, so each is described by its own numbers
    /// rather than by the sum of itself and everything before it.
    void ResetCounters()
    {
        _tracedRayCount = 0;
        _shadowRayCount = 0;
        _hitHash = 0;
        _rayHash = 0;
        _nonFiniteSamples = 0;
        _fogLimits = {};
    }

  private:
    /// Everything one frame in flight owns; defined with the members
    /// below, declared here because the descriptor writer and the
    /// reconstruction step each take one.
    struct FrameSlot;

    /// The guides' way to the host: landing places for the ones asked for, the
    /// copies into them, and the copies out into the `_last` members and the
    /// frame.
    void PrepareGuideReadbacks(FrameSlot& slot, const GuideReads& reads);
    void RecordGuideCopies(VkCommandBuffer command, const FrameSlot& slot,
                           VkDeviceSize paths, const GuideReads& reads) const;
    void UnpackGuides(const FrameSlot& slot, VkDeviceSize paths,
                      const GuideReads& reads);
    void TakeGuides(const GuideReads& reads, FrameResult* frame);

    /// The invalidation decision, made once and in one place.
    ///
    /// Returns whether the accumulation has to restart. A caller may also ask
    /// for a restart through `RenderSettings::resetAccumulation`; this decides
    /// the cases the caller cannot be relied on to notice.
    ///
    /// `description` is in the extents to trace at, and the last two are those
    /// to allocate for, which a downsampled frame traces less than.
    bool InvalidateFor(const FrameDescription& description,
                       bool reconstructionChanged, std::uint32_t allocateWidth,
                       std::uint32_t allocateHeight);

    /// What this frame will be traced at, and what a backend will be asked to
    /// turn that into.
    ///
    /// `Valid()` is false when the frame is not being reconstructed at all, in
    /// which case the render extents are the requested ones and nothing else
    /// here is read.
    struct ReconstructionPlan {
        bool active = false;
        ReconstructionResolution resolution;
    };

    /// Decide the plan, creating the backend the first time one is asked for.
    ///
    /// Returns an inactive plan, and sets `_reconstructionUnavailable`, on
    /// every ordinary way of not having a backend: a reference frame, a caller
    /// that did not ask, a build without the SDK, a device that cannot run it,
    /// or a backend that declines these extents.
    ReconstructionPlan PlanReconstruction(const FrameDescription& description);

    /// Build the images a backend reads and writes, and the descriptor set the
    /// packing kernel fills them through. Does nothing when they already match.
    bool EnsureReconstructionImages(const ReconstructionResolution& resolution,
                                    std::string* reason);

    /// Pack the film and the guides into images, evaluate the backend, and read
    /// the output back as linear RGBA floats at the output extent.
    ///
    /// Returns an empty vector on failure, which the caller reports by leaving
    /// `FrameResult::reconstructed` false and keeping the traced image.
    std::vector<float> Reconstruct(const FrameSlot& slot,
                                   const ReconstructionResolution& resolution,
                                   const RenderSettings& settings,
                                   bool historyReset,
                                   const RenderCamera& camera);


    /// The trace itself: the body the old Render() was, unchanged.
    ///
    /// Private because it takes no frame identity and makes no invalidation
    /// decision -- both were lifted out of it, which is the whole of this step.
    /// `photonCapacity` is the caustic photons to allocate for, of which a
    /// downsampled frame sends fewer.
    std::vector<float> Trace(std::uint32_t width, std::uint32_t height,
                             const RenderCamera& camera,
                             const RenderSettings& settings,
                             std::uint32_t photonCapacity);

    /// Trace at `width` by `height` from here on, with room for `allocateWidth`
    /// by `allocateHeight`. Allocates only when that room changes.
    void EnsureResolution(std::uint32_t width, std::uint32_t height,
                          std::uint32_t allocateWidth,
                          std::uint32_t allocateHeight);
    /// `domeSlot` is uploaded first, so it is the last to be left out.
    void UploadTextures(
        const std::vector<std::shared_ptr<const TextureImage>>& textures,
        std::int32_t domeSlot);
    /// The dome's map in the pool, or null when there is none or it did not
    /// fit.
    const VulkanImage* DomeImage() const
    {
        return _domeSlot >= 0 &&
                       static_cast<std::size_t>(_domeSlot) < _texturePool.size() &&
                       _texturePool[_domeSlot].Valid()
                   ? &_texturePool[_domeSlot]
                   : nullptr;
    }
    /// Sample the colour matching functions and the illuminant, fit the
    /// chromaticity table, and upload all of it. Once, at construction: none of
    /// it depends on the scene.
    void BuildSpectralTables();
    /// Rebuild the chromaticity table when the working space changes.
    void UseWorkingColorSpace(const std::string& name);

    VulkanImage UploadTexture(const TextureImage& texture);

    /// The image array for an arbitrary table of pool slots.
    ///
    /// Every element is written, the unused tail included: a declared
    /// descriptor that is never written is undefined the moment a shader
    /// indexes it. A null table writes the placeholder everywhere.
    std::vector<VkDescriptorImageInfo> TextureBindings(
        const std::vector<std::uint32_t>* slots) const;

    /// The flags table for the same slots, binding 41 beside the image array
    /// at 16: two planes of one bit a slot. The first is set where the pool
    /// image there is stored top row first (TextureImage::topDown), which the
    /// image function reads upside down; the second where it holds a signed
    /// normal's X and Y (TextureImage::signedNormal), whose Z the image
    /// function reconstructs. A null table is all zeros.
    VulkanBuffer TextureFlags(const std::vector<std::uint32_t>* slots,
                                    const char* name) const;

    /// Displace the prototypes whose material says where the surface is.
    ///
    /// Returns `scene` unchanged when nothing in it displaces, which is every
    /// scene hdClaude has rendered so far; otherwise fills `storage` with a
    /// copy whose displaced prototypes carry their new positions and returns
    /// that. Run before the acceleration structures, because a structure built
    /// over the undisplaced mesh is a structure over the wrong shape.
    const Scene& ApplyDisplacement(const Scene& scene,
                                   const std::vector<CompiledMaterial>& materials,
                                   Scene* storage);

    /// The image array a material's descriptor set should be written with.
    /// `material` indexes the compiled materials; `kTraversalTextures` means the
    /// traversal kernels, which sample the opacity library's images; any other
    /// negative index means a kernel that never samples, which gets
    /// placeholders throughout.
    std::vector<VkDescriptorImageInfo> TextureBindingsFor(int material) const;
    /// The flags table that goes with TextureBindingsFor(material).
    const VulkanBuffer& TextureFlagsFor(int material) const;
    void WriteDescriptors(VkDescriptorSet set, const ComputePipeline& pipeline,
                          const FrameSlot& slot, int material = -1);

    const VulkanContext& _context;
    VulkanAllocator& _allocator;
    std::filesystem::path _shaderDirectory;
    GlslCompiler _compiler;
    std::string _shadeKernelSource;
    std::string _displaceKernelSource;
    std::string _extendKernelSource;
    std::string _shadowKernelSource;
    /// The kernels with no opacity library, kept so a scene that drops its
    /// last cut-out material goes back to them without a compile.
    std::vector<std::uint32_t> _defaultExtendSpirv;
    std::vector<std::uint32_t> _defaultShadowSpirv;
    /// What `_extend` and `_shadow` were built from (SpirvKey), so a scene
    /// that brings the same traversal programs keeps them rather than handing
    /// the driver the same compile again; and the scene's texture slots for
    /// them when they are a scene's.
    std::uint64_t _extendKey = 0;
    std::uint64_t _shadowKey = 0;
    std::vector<std::uint32_t> _traversalTextureSlots;

    std::unique_ptr<SceneAccelerator> _accelerator;
    /// A header of three addresses, then one 24-byte record per placement.
    VulkanBuffer _instanceTable;
    /// One record per mesh prototype, then per splat prototype, then a zeroed
    /// one that a placement without a structure points at.
    VulkanBuffer _prototypeTable;
    /// The previous placement of each instance in `_instancesWithHistory`, in
    /// that order; absent when nothing moved.
    VulkanBuffer _historyTable;
    /// What placements share: one record per distinct material, history,
    /// colour, link, cull and pick combination.
    VulkanBuffer _attributeTable;
    std::uint32_t _attributeCount = 0;
    std::uint32_t _instanceCount = 0;
    VulkanBuffer _triangleMaterials;

    /// Upload the primvars `materials` and `traversal` read, and return each
    /// prototype's run of the table as (first entry, count).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> UploadPrimvars(
        const Scene& scene, const std::vector<CompiledMaterial>& materials,
        const TraversalPrograms& traversal);
    /// Every prototype's PrimvarEntry rows, one after another.
    VulkanBuffer _primvarTable;
    /// The values of the small ones, packed. Rebuilt with the scene.
    VulkanBuffer _primvarPool;
    /// The large ones, each in a buffer of its own that outlives a publication
    /// it did not change in. Keyed on the content and its size.
    std::map<std::pair<std::uint64_t, std::size_t>, VulkanBuffer> _primvarBuffers;
    /// One majorant-grid record per splat prototype, pointed at by every
    /// placement of that cloud.
    VulkanBuffer _splatVolumes;
    /// Where the splat placements begin in the instance table, and how many
    /// there are. Contiguous by construction, so the walk takes a range.
    std::uint32_t _splatInstanceBegin = 0;
    std::uint32_t _splatInstanceCount = 0;
    VulkanBuffer _lightTable;
    std::uint32_t _lightCount = 0;

    // --- Caustics (shaders/caustics.glsl) ----------------------------------
    /// The photons of the sample being traced, their hash grid, and where the
    /// lights should send them. Placeholders until a frame traces any.
    VulkanBuffer _causticPhotons;
    VulkanBuffer _causticBuckets;
    VulkanBuffer _causticSpots;
    VulkanBuffer _causticSorted;
    VulkanBuffer _causticGuide;
    std::uint32_t _causticCapacity = 0;
    /// The lights that can send photons, at most four: the distant ones, how
    /// many those are, then the lamps. And how many the last call used, which
    /// is without the lamps when RenderSettings::causticLamps is off.
    std::vector<std::uint32_t> _causticLights;
    std::uint32_t _causticDistantLights = 0;
    std::uint32_t _causticLightCount = 0;
    /// A sphere around everything in the scene.
    float _causticScene[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    /// Where the distant lights' grids are finest, and how much: see
    /// `causticFocus` in path_state.glsl.
    float _causticFocus[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    /// Whether the guide holds requests from this scene.
    bool _causticGuided = false;
    /// Calls still to go without photons, after one in which none was stored.
    std::uint32_t _causticIdleCalls = 0;
    /// Whether the last call that sent photons stored none, and whether its
    /// camera paths had asked for any. Both are about the view it was traced
    /// for: a camera on the sky asks for nothing, which says nothing about the
    /// water it turns to next (InvalidateFor).
    bool _causticFoundNone = false;
    bool _causticAsked = false;
    std::uint32_t _lastCausticPhotons = 0;
    void EnsureCaustics(std::uint32_t photons);
    /// Put the fine cells of the grids of distant lights where the camera is, in
    /// a scene many times as large as the camera is from its middle.
    void FocusCaustics(const float* eye);

    /// Which light-linking categories each instance belongs to: `_linkWords`
    /// 32-bit words an instance, one bit a category, indexed by the custom
    /// index a ray query reports. Always a real buffer, so a descriptor can
    /// name it; a scene with no categories has zero words an instance.
    VulkanBuffer _instanceLinks;
    std::uint32_t _linkWords = 0;
    std::int32_t _domeLightLink = -1;
    std::int32_t _domeShadowLink = -1;

    /// The cull volumes, kMaxCullVolumes of them always allocated, so a move
    /// rewrites the contents and never the descriptor sets.
    VulkanBuffer _cullVolumes;
    /// Which volumes cull each placement, one word each, indexed by the custom
    /// index a ray query reports.
    VulkanBuffer _instanceCullLinks;
    /// Each placement's `pickId` and `pickInstance`, by custom index, for the
    /// guides kernel to copy into the pick guide.
    VulkanBuffer _instancePicks;
    /// From the scene: how many volumes, and which affect each kind of ray.
    std::uint32_t _cullVolumeCount = 0;
    std::uint32_t _cullPrimaryVolumes = 0;
    std::uint32_t _cullSecondaryVolumes = 0;
    /// From the scene: bit 0 when some placement is a primary-ray exception,
    /// bit 1 a secondary-ray one. Without one, the kernels skip the exception
    /// query altogether.
    std::uint32_t _cullExceptions = 0;
    /// From SetCullVolumes: the volumes with a shape that can contain anything.
    std::uint32_t _cullValidVolumes = 0;

    /// The fog volumes: which placement bounds each, its material, and its
    /// object-space bounds. Always at least one entry, so the descriptor is
    /// valid in a scene with none. See shaders/fog.glsl.
    VulkanBuffer _fogVolumes;
    /// Scene::emitterSpectra, on binding 39.
    VulkanBuffer _emitterSpectra;
    std::uint32_t _fogVolumeCount = 0;

    // The scene's texture pool: each distinct image once, referred to by a
    // material's textureSlots.
    std::vector<VulkanImage> _texturePool;
    /// The image each `_texturePool` entry was uploaded from. Held, not just
    /// compared: an image kept alive here cannot be freed and its address
    /// handed to a different image that would then pass for it.
    std::vector<std::shared_ptr<const TextureImage>> _uploadedTextures;
    VulkanImage _placeholderTexture;
    /// The pool slot holding the dome's map, -1 for none.
    std::int32_t _domeSlot = -1;
    /// The image the environment distribution was built from, so it is
    /// rebuilt only when the dome's map changes.
    std::shared_ptr<const TextureImage> _uploadedDome;
    std::uint32_t _texturesUploaded = 0;
    std::uint64_t _textureBytesUploaded = 0;
    std::uint64_t _textureMemoryLimit = 0;
    bool _textureCompression = false;
    /// Whether the textures on the device were compressed, so a change of
    /// setting uploads them all again.
    bool _uploadedCompressed = false;
    std::uint32_t _texturesCompressed = 0;
    std::uint32_t _texturesNotCompressed = 0;
    std::uint32_t _texturesAuthoredCompressed = 0;
    double _sceneFrame = 0.0;
    double _sceneTimeCodesPerSecond = 24.0;
    std::uint32_t _shadePipelinesCreated = 0;
    double _shadePipelineMilliseconds = 0.0;
    std::uint32_t _traversalPipelinesCreated = 0;
    double _traversalPipelineMilliseconds = 0.0;
    std::uint32_t _texturesDecoded = 0;
    std::uint64_t _textureBytesDecoded = 0;
    /// The device bytes each slot of _texturePool holds.
    std::vector<std::uint64_t> _textureSlotBytes;
    /// Each slot of _texturePool's flags: kTextureTopDown, kTextureSignedNormal.
    std::vector<std::uint8_t> _textureFlags;
    /// Flags tables (TextureFlags): one per compiled material, one
    /// for the traversal kernels, and one of zeros for every kernel that
    /// samples nothing. Rebuilt with every published scene.
    std::vector<VulkanBuffer> _materialTextureFlags;
    VulkanBuffer _traversalTextureFlags;
    VulkanBuffer _noTextureFlags;
    /// Per slot, an image that was not uploaded and why: the bytes it needed
    /// when it did not fit, or zero when it could not be decoded. So a slot
    /// still holding that image is not decoded again only to be dropped.
    std::vector<std::pair<std::shared_ptr<const TextureImage>, std::uint64_t>>
        _textureUnplaced;
    std::uint32_t _texturesOverBudget = 0;
    std::uint64_t _textureBytesOverBudget = 0;
    std::uint64_t _textureBudget = 0;
    std::uint32_t _texturesReused = 0;
    float _domeWorldToLight[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float _domeLightToWorld[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    /// Whether the published scene supplied its own environment. The
    /// stand-in sun is withheld when it did.
    bool _hasDomeLight = false;
    float _domeColorTemperature = 0.0f;
    float _domeTemperatureScale = 1.0f;

    /// The dome map's sampling distribution, uploaded as one buffer. Always a
    /// real buffer -- a descriptor set cannot point at nothing -- and the
    /// kernels read `hasEnvironmentDistribution` rather than its size.

    /// The colour matching functions, the illuminant, and the chromaticity
    /// table, in one buffer. Built once at construction: none of it depends on
    /// the scene, and the table costs the better part of a second to fit.
    VulkanBuffer _spectralTables;
    /// The space the chromaticity table was built for.
    const WorkingColorSpace* _workingSpace = &LinearRec709WorkingSpace();
    std::uint32_t _spectralSamples = 0;
    std::uint32_t _chromaTableOffset = 0;
    std::uint32_t _chromaTableSize = 0;
    std::uint32_t _wideChromaTableOffset = 0;
    /// Whether the dome's map stores its rows top first.
    bool _domeTopDown = false;
    float _spectralNormalisation = 1.0f;

    VulkanBuffer _environmentDistribution;
    std::uint32_t _environmentWidth = 0;
    std::uint32_t _environmentHeight = 0;
    std::uint32_t _environmentConditional = 0;
    std::uint32_t _environmentDensity = 0;
    VkSampler _sampler = VK_NULL_HANDLE;
    /// Per-material texture slots, parallel to _shade.
    std::vector<std::vector<std::uint32_t>> _materialTextureSlots;
    /// Compiled displacement pipelines, keyed by a hash of the program they
    /// were built from, so republishing a scene does not rebuild one.
    std::unordered_map<std::uint64_t, DisplacementPass> _displacePasses;
    /// Displaced positions, keyed by the undisplaced prototype's fingerprint
    /// combined with the program's. A publication that changed neither the
    /// geometry nor the material reuses them and the program does not run.
    struct DisplacedPositions {
        std::vector<float> positions;
        /// What else the program read, which its key cannot name: the images
        /// that were in its texture slots, held so that a new one cannot take
        /// an old one's address, and the host's time, or zero when it reads
        /// none.
        std::vector<std::shared_ptr<const TextureImage>> textures;
        double frame = 0.0;
        double timeCodesPerSecond = 0.0;
    };
    std::unordered_map<std::uint64_t, DisplacedPositions> _displacedPositions;
    /// Prototypes whose displacement has already been complained about, so a
    /// scene that republishes every frame says it once.
    std::unordered_set<std::uint64_t> _displacementReported;
    std::uint32_t _lastDisplaced = 0;
    std::uint32_t _lastDisplacementReused = 0;

    /// Per-material Abbe number, parallel to _shade. Pushed with the material
    /// id at each shading dispatch.
    std::vector<float> _materialDispersion;
    std::vector<std::uint32_t> _materialThinWalled;

    ComputePipeline _raygen;
    ComputePipeline _extend;
    ComputePipeline _prepareDispatch;
    ComputePipeline _materialSort;
    ComputePipeline _environment;
    ComputePipeline _shadow;
    ComputePipeline _film;
    ComputePipeline _guides;
    ComputePipeline _specularHit;
    ComputePipeline _caustics;
    std::vector<ComputePipeline> _shade;
    /// What each of `_shade` was built from (SpirvKey). A publication keeps
    /// the pipeline of every material whose program did not change -- moving
    /// a light, dragging a transform -- instead of creating it again.
    std::vector<std::uint64_t> _shadeKeys;

    // --- Reconstruction ------------------------------------------------------
    //
    // All of it built on demand. A gallery render never asks to be
    // reconstructed, and nothing here -- not the backend, not the images, not
    // even the packing kernel's pipeline -- exists until a frame does. That is
    // what makes "reference output is bit-identical with DLSS present and
    // absent" (docs/dlss-integration.md 6) a property of the code rather than
    // of a branch somebody has to keep remembering to write.

    /// The kernel that moves the film and the guides out of their buffers and
    /// into the images a backend reads. Its own binding table, not the shared
    /// one: no other kernel has a storage image, and adding three to the table
    /// every kernel shares would mean every descriptor set carrying images that
    /// only exist in interactive mode.
    ComputePipeline _reconstructPack;
    VkDescriptorSet _reconstructSet = VK_NULL_HANDLE;

    /// The second half of the exposure reduction: the packing kernel leaves one
    /// luminance partial per workgroup and this turns them into the single value
    /// DLSS is told (docs/dlss-integration.md 5b). A separate dispatch because
    /// a reduction cannot finish inside the pass that produces its inputs --
    /// there is no barrier between workgroups.
    ComputePipeline _reconstructExposure;
    VkDescriptorSet _reconstructExposureSet = VK_NULL_HANDLE;

    std::unique_ptr<ReconstructionBackend> _reconstruction;
    /// Whether creating one has been attempted. The attempt is made once:
    /// NGX's answer does not change within a process, and retrying it every
    /// frame would mean initialising the SDK once per frame on a machine that
    /// cannot run it.
    bool _reconstructionAttempted = false;
    std::string _reconstructionUnavailable;
    /// The extents and model a backend accepted and then could not run, and
    /// why. Not planned again: the frame is traced whole instead.
    bool _reconstructionFailed = false;
    ReconstructionResolution _reconstructionFailedAt;
    std::string _reconstructionFailure;

    /// The images the packing kernel writes and the backend reads, and the one
    /// it writes.
    VulkanImage _reconstructColor;
    VulkanImage _reconstructDepth;
    VulkanImage _reconstructMotion;
    VulkanImage _reconstructNormalRoughness;
    VulkanImage _reconstructDiffuseAlbedo;
    VulkanImage _reconstructSpecularAlbedo;
    VulkanImage _reconstructSpecularHitDistance;
    VulkanImage _reconstructOutput;
    VulkanBuffer _reconstructReadback;
    /// One luminance partial per workgroup of the packing kernel, and the 1x1
    /// image carrying the exposure they reduce to.
    VulkanBuffer _reconstructLuminance;
    VulkanImage _reconstructExposureImage;
    VulkanBuffer _reconstructExposureReadback;
    /// The exposure the backend was told, read back rather than assumed.
    float _lastExposure = 0.0f;
    /// What the images and the backend's feature were built for. A frame whose
    /// plan differs rebuilds both.
    ReconstructionResolution _reconstructionResolution;
    bool _reconstructionBuilt = false;
    /// Whether the previous frame was reconstructed. A frame that turns
    /// reconstruction on or off changes what the extents mean, which is a
    /// history reset even when nothing else moved.
    bool _previousReconstructed = false;
    /// What the previous frame's reconstruction was built as, so a rebuild at an
    /// unchanged extent is still reported as a history reset.
    ReconstructionResolution _previousReconstructionResolution;

    // Path state, sized to the current resolution.
    VulkanBuffer _rayReadback;
    std::uint64_t _tracedRayCount = 0;
    std::uint64_t _shadowRayCount = 0;
    std::uint64_t _hitHash = 0;
    std::uint64_t _rayHash = 0;
    std::uint64_t _nonFiniteSamples = 0;
    FogLimits _fogLimits;
    int _cameraMediumMaterial = -1;
    bool _cameraInMedium = false;
    bool _cameraMediumCrossesNear = false;

    std::uint32_t _width = 0;
    std::uint32_t _height = 0;
    /// The paths there is room for: `_width` times `_height`, or more while a
    /// frame is downsampled.
    std::uint64_t _pathCapacity = 0;

    // --- Frame identity and the last description accepted -------------------
    //
    // Held so the next frame can be compared against it. Nothing else reads
    // them: a frame's own extents travel in its FrameResult, because
    // re-deriving them from here is precisely the mistake this records exist to
    // make impossible.
    std::uint64_t _frameIndex = 0;
    bool _hasPreviousFrame = false;
    RenderMode _previousMode = RenderMode::Reference;
    RenderCamera _previousCamera;
    /// The kernel profile and the query pool it is measured with. Created
    /// only when HDCLAUDE_PROFILE_KERNELS asks for it, so a normal render
    /// records no timestamps at all.
    KernelProfile _kernelProfile;
    VkQueryPool _timestampPool = VK_NULL_HANDLE;
    /// How many stamps it holds: a call with more bounces needs a larger one.
    std::uint32_t _timestampCount = 0;
    bool _profileKernels = false;

    /// The depth guide the last `Trace` produced. A second return value, kept
    /// here rather than threaded through `Trace`'s signature, which every
    /// caller of the plain `Render` would otherwise have to carry.
    std::vector<float> _lastDepth;
    std::vector<float> _lastMotion;
    std::vector<float> _lastNormalRoughness;
    std::vector<float> _lastDiffuseAlbedo;
    std::vector<float> _lastSpecularAlbedo;
    std::vector<float> _lastSpecularHitDistance;
    std::vector<std::int32_t> _lastPick;
    std::vector<float> _lastDenoiseAlbedo;
    std::vector<float> _lastDenoiseNormal;

    /// The world-to-clip the previous frame was rendered with, and whether
    /// there was one. Motion is measured against this.
    float _previousWorldToClip[16] = {1, 0, 0, 0, 0, 1, 0, 0,
                                      0, 0, 1, 0, 0, 0, 0, 1};
    bool _hasPreviousClip = false;

    /// The instance-table entries whose previous placement differs from
    /// their current one, as the last published scene supplied them.
    ///
    /// A published history is the motion *into* the first frame rendered
    /// with it, and no further: the frame after that sees the instance where
    /// it already was. So once a frame has completed, each of these has its
    /// current placement copied over its previous one on the device, as the
    /// camera's history is advanced, and the list is emptied.
    std::vector<std::uint32_t> _instancesWithHistory;
    /// The size of the history table those entries were published with,
    /// kept because the list is emptied once a frame consumes it.
    std::size_t _historySlots = 0;

    /// Whether a reference render has already been told that the fixed
    /// sub-pixel offset it asked for is not something a reference render has.
    /// Said once rather than once a frame, because a host that does it does it
    /// every frame and a message per frame would bury everything else.
    bool _warnedReferenceJitter = false;

    /// The last frame's history-reset decision; see InvalidateFor.
    bool _historyReset = false;
    std::uint64_t _previousSceneRevision = 0;

    /// How many frames may be in flight at once.
    ///
    /// Two is the number that does the work: it lets the next frame be
    /// recorded and submitted while this one is still being read back. A
    /// third would cost another full set of path state -- the renderer's
    /// largest allocation by far -- to overlap something nothing is waiting
    /// on.
    static constexpr std::size_t kFrameSlots = 2;

    /// Filled by BeginFrame, taken by EndFrame. One frame is in flight at a
    /// time in this step, which is why this is a single slot rather than a ring.
    FrameResult _pendingFrame;

    /// The film every frame accumulates into.
    ///
    /// Deliberately *not* per slot. Progressive accumulation is the one thing
    /// consecutive frames are meant to share, and giving each slot its own
    /// would not protect it but break it.
    VulkanBuffer _accumulation;

    /// The denoiser's guides, shared like the film and for the same reason;
    /// two vec4 a pixel once a denoiser has asked for them, a placeholder of
    /// one before (shaders/path_state.glsl). `_denoiseGuidesPixels` is how
    /// many pixels it holds.
    VulkanBuffer _denoiseGuides;
    std::uint32_t _denoiseGuidesPixels = 0;
    VulkanBuffer _denoiseGuidesReadback;

    /// Everything a frame writes, and therefore everything two frames in
    /// flight must not share.
    ///
    /// The descriptor sets live here too, and that is the half that matters.
    /// They used to be allocated per `Trace` from a pool reset at the top of
    /// it, which is correct only because every submit waits for the device:
    /// resetting a pool whose sets an earlier frame's command buffers still
    /// reference is undefined behaviour. Overlap is impossible until each
    /// frame in flight owns its own sets, so they are allocated once per slot
    /// and rewritten only when the resources they name actually change.
    struct FrameSlot {
        VulkanBuffer frameUniforms;
        VulkanBuffer origin, direction, throughput, radiance, pixel, rng;
        VulkanBuffer wavelengths;
        VulkanBuffer scatterPdf;
        /// Absorption coefficient of the medium each path is currently inside,
        /// or zero in vacuum. Written when a transmission event crosses into a
        /// surface whose closure published one.
        VulkanBuffer medium;
        /// The refractive index of the medium each path is in, one in vacuum.
        VulkanBuffer mediumIndex;
        /// Whether each path has already been collapsed onto its hero
        /// wavelength by a dispersive surface, so the collapse compensates
        /// exactly once.
        VulkanBuffer heroOnly;
        /// The instance each path last scattered from, or -1 for a camera ray,
        /// so an emitter a scattered ray reaches can be tested against that
        /// surface's light links.
        VulkanBuffer lastInstance;
        VulkanBuffer hits, counters, activeQueue, nextActiveQueue, shadowRays;
        /// Normalised device depth of the primary hit, and its landing place on
        /// the host.
        VulkanBuffer guideDepth;
        VulkanBuffer guideMotion;
        /// Normal and roughness, diffuse albedo, specular albedo: three vec4
        /// per pixel.
        VulkanBuffer guideSurface;
        /// Specular probe rays and the distances they met: two vec4 per pixel.
        VulkanBuffer guideSpecularRay;
        VulkanBuffer specularRayReadback;
        /// The primary hit's pick ids: two ints per pixel.
        VulkanBuffer guidePick;
        /// Each fog volume's majorant, as float bits: built at the start of
        /// every frame that walks fog (shaders/fog.glsl).
        VulkanBuffer fogMajorants;
        /// The medium the camera is in, found at the start of every call
        /// (shaders/path_state.glsl, docs/camera-medium.md).
        VulkanBuffer cameraMedium;
        VulkanBuffer pickReadback;
        VulkanBuffer guideReadback;
        VulkanBuffer motionReadback;
        VulkanBuffer surfaceReadback;
        VulkanBuffer readback;
        VulkanBuffer rayReadback;

        // The material sort. The queue is sized by the resolution; the table
        // and the indirect commands are sized by the number of materials, so
        // they are built when a scene is published rather than when the
        // resolution changes.
        VulkanBuffer materialQueue;
        VulkanBuffer materialTable;
        VulkanBuffer dispatchArgs;

        VkDescriptorSet raygenSet = VK_NULL_HANDLE;
        VkDescriptorSet extendSet = VK_NULL_HANDLE;
        VkDescriptorSet prepareSet = VK_NULL_HANDLE;
        VkDescriptorSet sortSet = VK_NULL_HANDLE;
        VkDescriptorSet environmentSet = VK_NULL_HANDLE;
        VkDescriptorSet shadowSet = VK_NULL_HANDLE;
        VkDescriptorSet filmSet = VK_NULL_HANDLE;
        VkDescriptorSet guidesSet = VK_NULL_HANDLE;
        VkDescriptorSet specularHitSet = VK_NULL_HANDLE;
        VkDescriptorSet causticsSet = VK_NULL_HANDLE;
        std::vector<VkDescriptorSet> shadeSets;

        /// The resource generation these sets were written against. Zero means
        /// they have never been written, and any value behind
        /// `_resourceGeneration` means the buffers or the scene have moved
        /// under them.
        std::uint64_t descriptorGeneration = 0;
    };

    /// Bumped whenever anything a descriptor set names is replaced -- a
    /// resolution change, a published scene, an uploaded texture. A slot whose
    /// sets are behind rewrites them before it is used.
    std::uint64_t _resourceGeneration = 1;

    std::array<FrameSlot, kFrameSlots> _slots;

    /// Which slot the frame most recently traced used, for the readbacks that
    /// happen after it.
    std::size_t _lastSlot = 0;
};

}  // namespace hdclaude

#endif  // HDCLAUDE_GPU_PATH_TRACER_H
