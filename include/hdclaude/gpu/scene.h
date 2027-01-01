// The renderer's scene snapshot.
//
// Plain data with no Vulkan and no OpenUSD in it. Hydra adapters publish one of
// these; the GPU backend consumes it. That boundary is what lets scene
// synchronisation be tested without a GPU and traversal be tested without a USD
// runtime (docs/architecture.md 3).
//
// Geometry is kept in *object space*, with instancing expressed as transforms.
// A prototype's acceleration structure is then independent of where it is
// placed, which is what makes it reusable across scene publications and across
// the many copies a PointInstancer produces.

#ifndef HDCLAUDE_GPU_SCENE_H
#define HDCLAUDE_GPU_SCENE_H

#include "hdclaude/core/shared_vector.h"
#include "hdclaude/core/gaussian_splats.h"
#include "hdclaude/core/primvar.h"
#include "hdclaude/core/ray_visibility.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hdclaude {

/// Row-major 3x4 object-to-world transform, matching the layout Vulkan's
/// instance structure expects, so no conversion happens at upload.
struct Transform3x4 {
    float m[12] = {1.0f, 0.0f, 0.0f, 0.0f,
                   0.0f, 1.0f, 0.0f, 0.0f,
                   0.0f, 0.0f, 1.0f, 0.0f};
};

/// How a mesh participates in traversal.
///
/// An opaque mesh lets the driver take its fast path and skip any-hit
/// evaluation entirely. This is part of a prototype's identity because changing
/// it changes the acceleration structure's build flags.
///
/// Cut-out materials do not use it. Whether a ray meets a cut-out surface is
/// asked per *placement*, through a TLAS instance flag (SceneAccelerator::Update),
/// because one prototype can be placed under an opaque binding and a cut-out
/// one, and because a material that becomes cut out should not rebuild a BLAS.
/// Every prototype is built `Opaque`.
enum class OpacityClass : std::uint8_t {
    Opaque,
    Cutout,
};

/// A primvar a material reads by name, laid out over one prototype.
///
/// The adapter resolves whatever the scene authored -- indices, half floats,
/// face-varying values on a polygon mesh, values on a subdivision cage or a
/// curve's control points -- into one of five layouts the kernels index
/// directly (PrimvarInterpolation).
struct MeshPrimvar {
    std::string name;
    PrimvarKind kind;
    PrimvarInterpolation interpolation = PrimvarInterpolation::Constant;
    /// The components of every element in order: the bits of a float or of an
    /// integer, as `kind` says.
    SharedVector<std::uint32_t> values;

    std::size_t ElementCount() const
    {
        return kind.components == 0 ? 0 : values.size() / kind.components;
    }
};

/// One object-space mesh prototype.
struct MeshPrototype {
    /// Interleaved xyz, three floats per vertex.
    SharedVector<float> positions;
    /// Triangle indices, three per triangle.
    SharedVector<std::uint32_t> indices;
    /// Interleaved xyz shading normals. May be empty.
    ///
    /// Three per *vertex* normally, and three per triangle *corner* when
    /// `normalsPerCorner` is set. Face-varying normals are how a hard edge is
    /// authored -- the two sides of a crease need different normals at the
    /// same point -- so an adapter that only accepts a vertex-length array
    /// throws away exactly the meshes whose shading was authored most
    /// deliberately.
    SharedVector<float> normals;
    /// True when `normals` holds one normal per triangle corner rather than
    /// per vertex, which is how a face-varying or uniform primvar arrives.
    bool normalsPerCorner = false;
    /// Interleaved uv. May be empty. On a curve set, one pair per segment, or
    /// -- with `uvsPerCorner` -- two, one at each of its ends; where empty, a
    /// curve's coordinates are around and along it.
    ///
    /// Two per *vertex* normally, and two per triangle *corner* when
    /// `uvsPerCorner` is set. Face-varying is not a variant hdClaude can
    /// ignore: a UV seam is authored that way, and a mesh as small as a
    /// textured quad -- the StandardShaderBall's ground is one -- carries six
    /// coordinates on four vertices and cannot be expressed any other way.
    SharedVector<float> uvs;
    /// True when `uvs` holds one coordinate per triangle corner rather than
    /// per vertex, which is how a face-varying primvar arrives.
    bool uvsPerCorner = false;
    /// Per-triangle material index, one per triangle. May be empty, in which
    /// case every triangle uses the instance's material.
    SharedVector<std::uint32_t> triangleMaterials;

    /// Curve segments, ten floats each: start xyz, start radius, start v, end
    /// xyz, end radius, end v. When this is non-empty the prototype is a
    /// *curve* set and the triangle arrays above are ignored.
    ///
    /// The `v` is how far along its own strand each end is, and it is carried
    /// rather than derived because a segment does not otherwise know: the
    /// texture coordinate a curve material reads runs from root to tip of the
    /// whole curve, and a segment that measured only itself would hand every
    /// strand a sawtooth instead of a gradient. That is not a subtle
    /// difference -- it is what turned ALab's knitted sweater from red to
    /// white.
    ///
    /// A segment is a round cone -- a truncated cone with a sphere at each end
    /// -- which is the shape a swept tube approximates and the shape a hair
    /// renderer intersects directly. Carrying it as geometry rather than as
    /// triangles is the difference between about 32 bytes a segment and about
    /// 500: ALab's stoat and Remi are 122 million triangles and 14.2 GiB swept,
    /// and 7.5 million segments implicit.
    ///
    /// The renderer builds these into an acceleration structure of axis-aligned
    /// boxes and intersects the cone itself in the traversal kernel, so nothing
    /// here is an approximation of the curve's cross-section and there is no
    /// `sides` to choose.
    SharedVector<float> segments;
    /// Per-segment material index. May be empty, in which case every segment
    /// uses the instance's material. The curve counterpart of
    /// `triangleMaterials`.
    SharedVector<std::uint32_t> segmentMaterials;

    /// What its materials read by name. Not part of the fingerprints: no
    /// acceleration structure holds any of it, so a primvar that changes --
    /// an animated colour, a painted mask -- rebuilds nothing.
    std::vector<MeshPrimvar> primvars;

    /// How far each vertex goes from the shutter's opening to its closing, xyz
    /// each, or empty for a mesh that keeps its shape. Read by PoseScene, and by
    /// nothing on the GPU, so it is in no fingerprint.
    SharedVector<float> motion;

    OpacityClass opacity = OpacityClass::Opaque;
    std::string debugName;

    std::size_t VertexCount() const { return positions.size() / 3; }
    std::size_t TriangleCount() const { return indices.size() / 3; }
    /// Ten floats a segment: two positions, two radii, two strand parameters.
    std::size_t SegmentCount() const { return segments.size() / 10; }
    /// Whether this prototype is curve segments rather than triangles.
    bool IsCurve() const { return !segments.empty(); }
    /// What the acceleration structure will be built over, either way.
    std::size_t PrimitiveCount() const
    {
        return IsCurve() ? SegmentCount() : TriangleCount();
    }

    /// Identity for acceleration-structure reuse.
    ///
    /// Covers the vertex and index data and the opacity class -- everything a
    /// built structure depends on. Two prototypes with the same fingerprint
    /// share a BLAS; a prototype whose fingerprint is unchanged across a scene
    /// publication keeps the one it has.
    ///
    /// A fingerprint collision costs a wrong reuse, so this is a 64-bit hash of
    /// the actual bytes rather than of a summary.
    std::uint64_t Fingerprint() const;

    /// The part of the identity a Vulkan acceleration-structure *update* is
    /// allowed to keep.
    ///
    /// An update may change where the vertices are and nothing else: the
    /// primitive count, the index data, the formats and the geometry flags all
    /// have to be what the structure was built with. So this hashes exactly
    /// those, and deliberately not the positions -- two frames of the same
    /// deforming mesh differ in `Fingerprint` and agree here, which is what
    /// distinguishes a refit from a rebuild.
    ///
    /// The sizes of the shading arrays are included, not their contents. A
    /// prototype that gained or lost normals needs different buffers and cannot
    /// be refitted; one whose normals merely moved with the vertices can, and
    /// the refit re-uploads them.
    std::uint64_t TopologyFingerprint() const;
};

/// One placement of a prototype.
struct MeshInstance {
    std::uint32_t prototype = 0;
    Transform3x4 transform;
    /// Material for triangles whose prototype does not name one.
    std::uint32_t material = 0;
    /// Visible to camera rays. Invisible instances still cast shadows unless
    /// excluded separately, matching UsdGeom's purpose semantics.
    bool visible = true;

    // --- Motion ----------------------------------------------------------
    //
    // These are *last* on purpose. Adding a member in the middle of an
    // aggregate silently changes what every positional initialiser means:
    // brace elision let `{0, Transform3x4{}, 1, true}` keep compiling with
    // its material index flowing into the first float of a transform, and
    // thirty-seven call sites lost their materials without a diagnostic.
    // A field appended after every existing one cannot do that.

    /// Where this placement was on the previous published scene.
    ///
    /// Rigid only. A mesh whose *points* changed has moved in a way one
    /// matrix cannot describe, and this does not pretend otherwise.
    Transform3x4 previousTransform;
    /// Whether `previousTransform` was actually supplied.
    ///
    /// False means this instance has no history, and the renderer then
    /// treats its previous placement as its current one and reports no
    /// motion. That is the only safe default: an unset transform is the
    /// identity, and believing it would say every instance had just flown
    /// in from the origin. A caller that knows nothing of motion gets
    /// none, rather than nonsense.
    bool hasPreviousTransform = false;

    /// The light-linking categories this placement belongs to, as indices
    /// into `Scene::linkCategoryCount`. Empty for geometry no light links.
    std::vector<std::uint32_t> linkCategories;

    /// The placement's displayColor, linear RGB. Read by a material through a
    /// `displayColor` geomprop -- which is how unbound geometry is shaded, by
    /// one material for every colour rather than one material per colour.
    float displayColor[3] = {0.5f, 0.5f, 0.5f};

    /// Which cull volumes cull this placement, one bit per index into the
    /// frame's cull volumes: its membership of each volume's `cullLink`
    /// collection. See `CullVolume`.
    std::uint32_t cullLinks = 0;

    /// Two numbers the host chose to name this placement by, handed back per
    /// pixel for whatever a camera ray hit first (`RenderedFrame::pick`).
    /// Opaque to the renderer, which only copies them. Hydra puts its rprim's
    /// prim id and the instance index there, which is what a picking host
    /// reads out of the `primId` and `instanceId` AOVs.
    std::int32_t pickId = -1;
    std::int32_t pickInstance = -1;

    /// The kinds of ray that meet this placement, `kRayCamera`, `kRayIndirect`
    /// and `kRayShadow` (ray_visibility.h): RenderMan's and Karma's per-ray
    /// visibility. Carried by the TLAS instance mask (InstanceMask).
    std::uint8_t rayVisibility = kRayAll;
};

/// One object-space Gaussian splat cloud prototype.
///
/// A separate prototype kind rather than a third variant of `MeshPrototype`.
/// Curve segments earned their place inside the mesh prototype because they
/// share its shading path -- a swept tube and an implicit cone are the same
/// material on the same surface -- and a splat cloud shares none of it: it has
/// no material, no texture coordinates, no normals, and its radiance is
/// geometry rather than shading (docs/gaussian-splats.md 3).
struct SplatPrototype {
    SplatCloud cloud;
    std::string debugName;

    std::size_t ParticleCount() const { return cloud.Count(); }

    /// Identity for acceleration-structure reuse, over the actual bytes, as
    /// `MeshPrototype::Fingerprint` is.
    std::uint64_t Fingerprint() const;
};

/// The shape of a splat cloud's majorant grid, without its contents.
///
/// Carried beside the device buffers so a kernel can find the cell a point
/// falls in. The contents -- the bounds and the particle lists -- live on the
/// device; this is the handful of numbers needed to index them, and it is
/// separate so that nothing holds a second host copy of a grid that can run to
/// tens of megabytes.
struct SplatGridShape {
    float origin[3] = {0.0f, 0.0f, 0.0f};
    float cellSize[3] = {1.0f, 1.0f, 1.0f};
    std::int32_t resolution[3] = {1, 1, 1};
    /// The largest of every cell's bound, which bounds the whole cloud.
    ///
    /// Delta tracking needs *a* majorant; the per-cell ones make it efficient
    /// and this one makes it possible without marching the grid. The first
    /// implementation of the walk uses this, which is unbiased and wasteful in
    /// a sparse cloud, and the per-cell bounds are what a later one steps
    /// through to stop being wasteful.
    float majorantBound = 0.0f;
};

/// One placement of a splat cloud.
struct SplatInstance {
    std::uint32_t prototype = 0;
    Transform3x4 transform;
    bool visible = true;

    /// Where this placement was on the previous published scene, and whether
    /// that is actually known. Same contract as `MeshInstance`: no history
    /// means no motion rather than motion from the origin.
    Transform3x4 previousTransform;
    bool hasPreviousTransform = false;

    /// The light-linking categories this placement belongs to. A splat cloud
    /// emits rather than reflects, so these do not decide whether it is lit;
    /// they decide whose shadow rays it occludes.
    std::vector<std::uint32_t> linkCategories;

    /// Which cull volumes cull this placement. See `MeshInstance::cullLinks`.
    std::uint32_t cullLinks = 0;

    /// What the host calls this placement. See `MeshInstance::pickId`.
    std::int32_t pickId = -1;
    std::int32_t pickInstance = -1;

    /// The kinds of ray that meet it. See `MeshInstance::rayVisibility`.
    std::uint8_t rayVisibility = kRayAll;
};

// --- Cull volumes --------------------------------------------------------------
//
// Regions inside which hits on linked geometry are discarded, per ray kind
// (extensions/cullVolume/README.md). hdClaude culls in ray space: each volume
// is convex, so a ray is inside it over one interval of t, and the kernels
// trace only the parts of a ray that are kept (docs/cull-volumes.md 2).

/// The most cull volumes a frame honours. Each placement carries its linking
/// as one word and each ray one interval per volume; volumes beyond this are
/// reported and ignored, never merged.
inline constexpr std::uint32_t kMaxCullVolumes = 32;

/// Mirrors the HDCLAUDE_CULL_* constants in path_state.glsl.
enum class CullShape : std::uint32_t {
    /// Contains nothing: a volume that is invalid as authored, which is
    /// reported and ignored (README semantics rule 5).
    None = 0,
    /// [-1, 1] on each axis of the unit frame.
    Cube = 1,
    /// Radius one about the unit frame's origin.
    Sphere = 2,
    /// The half-space whose `axis` coordinate is negative.
    Plane = 3,
};

inline constexpr std::uint32_t kCullAffectsPrimary = 1u;
inline constexpr std::uint32_t kCullAffectsSecondary = 2u;
inline constexpr std::uint32_t kCullInvert = 4u;

/// One cull volume as the kernels read it. Mirrors CullVolume in
/// path_state.glsl, scalar layout, 64 bytes.
///
/// The transform takes a world point into the shape's *unit* frame, with the
/// size or radius folded in, so the kernels test against fixed shapes and an
/// affine map keeps the ray parameter t unchanged.
struct CullVolume {
    /// World to unit frame, row-major 3x4.
    float worldToUnit[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    CullShape shape = CullShape::None;
    /// The plane's normal axis, 0 to 2. Unused by the other shapes.
    std::uint32_t axis = 2;
    /// kCullAffectsPrimary, kCullAffectsSecondary, kCullInvert.
    std::uint32_t flags = 0;
    std::uint32_t pad = 0;
};
static_assert(sizeof(CullVolume) == 64, "CullVolume mirrors a 64-byte GLSL struct");

/// TLAS instance mask bits. A ray of each kind traces its *regular* bit over
/// the parts of the ray that are kept, and its *exception* bit over the whole
/// ray with an exact test per hit. Regular means culled by every volume that
/// affects that kind of ray, so the kept parts of the ray are the same for it
/// as for every other regular placement (docs/cull-volumes.md 2.1).
inline constexpr std::uint8_t kInstanceMaskPrimary = 0x01;
inline constexpr std::uint8_t kInstanceMaskPrimaryException = 0x02;
inline constexpr std::uint8_t kInstanceMaskSecondary = 0x04;
inline constexpr std::uint8_t kInstanceMaskSecondaryException = 0x08;
/// A fog volume's boundary. Not a surface, so it carries this bit and no
/// other, and only the fog walk asks for it (shaders/fog.glsl). Every ray that
/// looks for surfaces asks for everything but this.
inline constexpr std::uint8_t kInstanceMaskFog = 0x10;
/// Shadow rays' own pair. They are culled by the volumes that cull secondary
/// rays, so a placement's shadow bits are chosen as its secondary bits are;
/// they are separate so that per-ray visibility can hide a placement from
/// indirect rays and not from shadows, or the reverse (InstanceMask). `0x80`
/// is free.
inline constexpr std::uint8_t kInstanceMaskShadow = 0x20;
inline constexpr std::uint8_t kInstanceMaskShadowException = 0x40;

/// The mask a visible placement is given, from which volumes cull it and which
/// volumes affect each kind of ray.
inline std::uint8_t CullInstanceMask(std::uint32_t cullLinks,
                                     std::uint32_t primaryVolumes,
                                     std::uint32_t secondaryVolumes)
{
    const bool primaryRegular = (cullLinks & primaryVolumes) == primaryVolumes;
    const bool secondaryRegular =
        (cullLinks & secondaryVolumes) == secondaryVolumes;
    return static_cast<std::uint8_t>(
        (primaryRegular ? kInstanceMaskPrimary : kInstanceMaskPrimaryException) |
        (secondaryRegular ? kInstanceMaskSecondary
                          : kInstanceMaskSecondaryException) |
        (secondaryRegular ? kInstanceMaskShadow : kInstanceMaskShadowException));
}

/// The mask a visible placement is given: its cull mask, less both bits of
/// every kind of ray it is hidden from (`rayVisibility`, ray_visibility.h).
/// Each kind of ray asks for its own pair, so a placement hidden from a kind
/// is met by no ray of that kind and is unchanged for the rest, at no cost
/// per hit.
inline std::uint8_t InstanceMask(std::uint32_t cullLinks,
                                 std::uint32_t primaryVolumes,
                                 std::uint32_t secondaryVolumes,
                                 std::uint8_t rayVisibility)
{
    std::uint8_t mask =
        CullInstanceMask(cullLinks, primaryVolumes, secondaryVolumes);
    if ((rayVisibility & kRayCamera) == 0) {
        mask &= static_cast<std::uint8_t>(
            ~(kInstanceMaskPrimary | kInstanceMaskPrimaryException));
    }
    if ((rayVisibility & kRayIndirect) == 0) {
        mask &= static_cast<std::uint8_t>(
            ~(kInstanceMaskSecondary | kInstanceMaskSecondaryException));
    }
    if ((rayVisibility & kRayShadow) == 0) {
        mask &= static_cast<std::uint8_t>(
            ~(kInstanceMaskShadow | kInstanceMaskShadowException));
    }
    return mask;
}

/// What kind of emitter a Light is. Mirrors `path_state.glsl`.
enum class LightType : std::uint32_t {
    /// Infinitely distant, an angular radius wide. UsdLuxDistantLight.
    Distant = 0,
    /// A sphere of `radius` at `position`. UsdLuxSphereLight.
    Sphere = 1,
    /// A rectangle spanned by `uAxis` and `vAxis`, emitting along `direction`.
    /// UsdLuxRectLight.
    Rect = 2,
    /// A disk of `radius` in the plane normal to `direction`. UsdLuxDiskLight.
    Disk = 3,
    /// A capsule-less cylinder of `radius` and `length` about `uAxis`.
    /// UsdLuxCylinderLight.
    Cylinder = 4,
};

/// One analytic light.
///
/// Analytic rather than geometric: hdClaude's lights are not in the
/// acceleration structure, so only next-event estimation finds them and there
/// is no double counting to weigh away. That costs variance on glossy
/// reflections of large area lights, which is the price of not needing MIS in
/// the first implementation, and is recorded in docs/roadmap.md.
///
/// Field order and padding mirror the GLSL struct exactly. `scalar` layout
/// packs a vec3 followed by a float into 16 bytes, which is why every vec3 here
/// is followed by a scalar rather than by another vector.
struct Light {
    /// World-space centre. Unused by Distant.
    float position[3] = {0.0f, 0.0f, 0.0f};
    /// Sphere and disk radius, in world units.
    float radius = 0.0f;

    /// The direction the light emits *along*: USD's -Z of the light's
    /// transform. A surface is lit from `-direction`.
    float direction[3] = {0.0f, 0.0f, -1.0f};
    /// Distant light angular radius, in radians.
    float angularRadius = 0.0f;

    /// Emitted radiance: colour * intensity * 2^exposure, already divided by
    /// area when the light asked to be normalised.
    float radiance[3] = {1.0f, 1.0f, 1.0f};
    std::uint32_t type = static_cast<std::uint32_t>(LightType::Distant);

    /// Half-extent along the rectangle's local X, in world space.
    float uAxis[3] = {1.0f, 0.0f, 0.0f};
    /// Whether this light is occluded by geometry. A light with shadows
    /// disabled still needs a shadow ray slot, so this is a flag rather than a
    /// separate list.
    std::uint32_t castsShadows = 1;

    /// Half-extent along the rectangle's local Y, in world space. For a
    /// cylinder this is unused; `uAxis` carries the half-length along its axis.
    float vAxis[3] = {0.0f, 1.0f, 0.0f};
    /// Surface area, for the area-to-solid-angle conversion. Zero for Distant.
    float area = 0.0f;

    /// Cosine of the cone's outer angle from UsdLuxShapingAPI. -1 means the
    /// light is unshaped and emits over the whole hemisphere.
    float coneCosAngle = -1.0f;
    /// Softness of the cone edge, 0 for a hard edge and 1 for a full falloff
    /// across the cone.
    float coneSoftness = 0.0f;
    /// Focus exponent, sharpening emission about the emitting surface's
    /// normal (UsdLuxShapingAPI). 0 is uniform.
    float focus = 0.0f;

    /// The illuminant this light's colour is referred to.
    ///
    /// Positive: a blackbody temperature in kelvin. Zero: D65, the default.
    /// Negative: a tabulated spectrum, `-(offset + 1)`, where `offset` is the
    /// spectrum's record in `Scene::emitterSpectra` -- the measured emission
    /// a light's `physical:illuminant` resolves to (docs/spectral-rendering.md
    /// 6). A dome's environment uses the same encoding.
    /// One field for the three, because all three answer the same question,
    /// and every kernel that resolves a light's emission already asks it.
    ///
    /// Carried rather than resolved to a colour on the host, because a
    /// temperature *is* a spectrum: a light at 2700 K emits Planck's law, and
    /// collapsing that to an RGB tint before transport is exactly the
    /// approximation a spectral renderer exists to avoid. A measured spectrum
    /// is the same argument with no closed form behind it.
    float colorTemperature = 0.0f;
    /// Multiplies the peak-normalised blackbody, or the tabulated spectrum, so
    /// it carries the same luminous power as the default illuminant.
    /// `BlackbodyLuminousScale`, `TabulatedLuminousScale`.
    float temperatureScale = 1.0f;

    /// Whether this light's own shape is rendered, as the asset asked for it.
    ///
    /// One for every light today, and that is a statement about USD rather than
    /// a placeholder: **UsdLux defines no per-light camera-visibility
    /// attribute**. The only per-light visibility USD has is
    /// `UsdGeomImageable`'s, and an invisible light prim is removed from the
    /// scene entirely rather than kept as an invisible emitter -- which is what
    /// hdClaude already does. The field exists because the render setting's
    /// semantics are an override of a per-light choice, and writing that as
    /// `global && perLight` keeps the two separable for the day USD names one.
    ///
    /// `RenderSettings::lightGeometry` can only take geometry away. A light
    /// cannot force its shape into a frame that asked for none.
    std::uint32_t visibleGeometry = 1;

    /// The light-linking category this light illuminates, or -1 for every
    /// surface. UsdLux's `collection:lightLink`, resolved by Hydra into a
    /// category that geometry either belongs to or does not; the index is into
    /// `Scene::linkCategoryCount`.
    std::int32_t lightLink = -1;
    /// The category of geometry that occludes this light, or -1 for all of it.
    /// UsdLux's `collection:shadowLink`.
    std::int32_t shadowLink = -1;
};

/// How the offset in `hdclaude_displacement` is to be read.
///
/// MaterialX has two constructors for one struct, and they mean different
/// things by the same three floats: `ND_displacement_float` documents "scalar
/// displacement amount along the surface normal direction" and packs it as
/// `vec3(disp)`, while `ND_displacement_vector3` documents "vector
/// displacement in (dPdu, dPdv, N) tangent/normal space". The generated code
/// is identical for both -- it is the constructor that carries the meaning --
/// so the host records which one it compiled and the kernel is told.
enum class DisplacementSpace : std::uint32_t {
    /// Along the shading normal, from `ND_displacement_float`.
    AlongNormal = 0,
    /// In the (dPdu, dPdv, N) frame, from `ND_displacement_vector3`.
    Tangent = 1,
};

/// Slots in the shared texture array.
///
/// Fixed rather than sized to the scene, because every kernel shares one
/// descriptor set layout and that layout is built before any texture is known.
/// This is the only definition: the MaterialX generator emits the GLSL array
/// declaration from it, so the shaders cannot disagree with the host.
///
/// The binding is in every kernel's layout, so it is sized for the busiest
/// user -- the traversal library, which gathers the cut-out opacity and volume
/// textures of every material in the scene into this one array, a UDIM set
/// taking a slot per tile. The cost is descriptor-pool memory rather than
/// speed: each pipeline's pool reserves kDescriptorSetsPerPipeline times this
/// many, and there is a shade pipeline per material. Devices allow far more
/// (65,535 samplers per stage on the weakest one tested), so that memory, not
/// the hardware, is what bounds it.
inline constexpr std::uint32_t kTextureCapacity = 1024;

/// How a decoded texture's texels are laid out.
///
/// Quantising a wider *integer* source to eight bits loses precision, which is
/// a fair trade for a mask or a roughness map. Quantising a *float* source
/// clamps it, which is not a trade at all: an HDRI's windows and lamps are the
/// only part of it that lights anything, and they live entirely above 1.0. A
/// dome light whose map has been clamped is a dome light with no highlights,
/// no sun, and a flat grey sky.
///
/// An image keeps the channels it was authored with -- one, two, or four, a
/// three-channel source gaining an opaque alpha -- because a one-channel map
/// widened to four occupies four times the memory to say nothing more. Most of
/// a production asset's maps are one channel (roughness, metalness, masks,
/// displacement): ALab ships 3,584 of them. What the sampler returns does not
/// depend on how many were kept: the image view swizzles a one-channel texture
/// to (r, r, r, 1) and a two-channel one to (r, g, 0, 1), the values the
/// four-channel form held, so no material reads a different number.
enum class TexelFormat : std::uint8_t {
    /// Eight bits a channel, linear.
    Rgba8Unorm,
    /// Eight bits a channel, sRGB-encoded; the sampler decodes.
    Rgba8Srgb,
    /// Half a channel. What a float or half source is kept in.
    Rgba16Sfloat,
    /// 32 bits a channel: a float source holding a value a half cannot
    /// (kLargestHalf), such as the sun in an HDRI. Always four channels.
    Rgba32Sfloat,
    /// Sixteen bits a channel, linear: an integer source of more than eight.
    /// Eight would cut a height map to 256 steps.
    R16Unorm,
    Rg16Unorm,
    Rgba16Unorm,
    /// The one- and two-channel forms of the first three above.
    R8Unorm,
    R8Srgb,
    R16Sfloat,
    Rg8Unorm,
    Rg8Srgb,
    Rg16Sfloat,
    /// Block-compressed, 4x4 texels a block (core/texture_compression.h):
    /// what an uncompressed form above becomes when texture compression is
    /// on, and what a DDS file's blocks arrive as when they are uploaded as
    /// authored. Nothing reads their texels on the host.
    Bc4Unorm,     ///< one channel, 8 bytes a block
    Bc5Unorm,     ///< two channels
    Bc6hUfloat,   ///< RGB half floats, none negative
    Bc6hSfloat,   ///< RGB half floats, signed
    Bc7Unorm,     ///< RGBA bytes
    Bc7Srgb,      ///< RGBA bytes, sRGB-encoded colour
    /// BC1 to BC3, which only a DDS file supplies: hdClaude's encoder writes
    /// none of them. BC1 is read with its one-bit alpha, as bcdec decodes it.
    Bc1Unorm,     ///< RGB with one-bit alpha, 8 bytes a block
    Bc1Srgb,
    Bc2Unorm,     ///< RGB with explicit four-bit alpha
    Bc2Srgb,
    Bc3Unorm,     ///< RGB with interpolated alpha
    Bc3Srgb,
    /// Two signed channels, -1 to 1: a tangent-space normal's X and Y, as a
    /// DDS file's BC5S blocks hold it (TextureImage::signedNormal).
    Bc5Snorm,
};

/// Whether `format` is block-compressed.
inline constexpr bool TexelIsCompressed(TexelFormat format)
{
    return format == TexelFormat::Bc4Unorm || format == TexelFormat::Bc5Unorm ||
           format == TexelFormat::Bc6hUfloat || format == TexelFormat::Bc6hSfloat ||
           format == TexelFormat::Bc7Unorm || format == TexelFormat::Bc7Srgb ||
           format == TexelFormat::Bc1Unorm || format == TexelFormat::Bc1Srgb ||
           format == TexelFormat::Bc2Unorm || format == TexelFormat::Bc2Srgb ||
           format == TexelFormat::Bc3Unorm || format == TexelFormat::Bc3Srgb ||
           format == TexelFormat::Bc5Snorm;
}

/// Channels one texel of `format` holds: 1, 2 or 4.
inline constexpr std::uint32_t TexelChannels(TexelFormat format)
{
    switch (format) {
        case TexelFormat::R8Unorm:
        case TexelFormat::R8Srgb:
        case TexelFormat::R16Unorm:
        case TexelFormat::R16Sfloat:  return 1u;
        case TexelFormat::Rg8Unorm:
        case TexelFormat::Rg8Srgb:
        case TexelFormat::Rg16Unorm:
        case TexelFormat::Rg16Sfloat: return 2u;
        case TexelFormat::Bc4Unorm:   return 1u;
        case TexelFormat::Bc5Unorm:
        case TexelFormat::Bc5Snorm:   return 2u;
        default:                      return 4u;
    }
}

/// Whether `format` stores half floats.
inline constexpr bool TexelIsHalf(TexelFormat format)
{
    return format == TexelFormat::Rgba16Sfloat ||
           format == TexelFormat::R16Sfloat || format == TexelFormat::Rg16Sfloat;
}

/// Whether `format` stores sixteen-bit integers, 0 to 1.
inline constexpr bool TexelIsUnorm16(TexelFormat format)
{
    return format == TexelFormat::Rgba16Unorm ||
           format == TexelFormat::R16Unorm || format == TexelFormat::Rg16Unorm;
}

/// The largest finite value a half float holds.
inline constexpr float kLargestHalf = 65504.0f;

/// Whether `format` stores 32-bit floats.
inline constexpr bool TexelIsFloat32(TexelFormat format)
{
    return format == TexelFormat::Rgba32Sfloat;
}

/// Whether the sampler sRGB-decodes `format`'s colour channels.
inline constexpr bool TexelIsSrgb(TexelFormat format)
{
    return format == TexelFormat::Rgba8Srgb || format == TexelFormat::R8Srgb ||
           format == TexelFormat::Rg8Srgb || format == TexelFormat::Bc7Srgb ||
           format == TexelFormat::Bc1Srgb || format == TexelFormat::Bc2Srgb ||
           format == TexelFormat::Bc3Srgb;
}

/// `format`'s encoding with `channels` channels (1, 2 or 4). Not for
/// Rgba32Sfloat, which has no narrower form.
inline constexpr TexelFormat TexelWithChannels(TexelFormat format,
                                               std::uint32_t channels)
{
    const bool half = TexelIsHalf(format);
    const bool srgb = TexelIsSrgb(format);
    if (TexelIsUnorm16(format)) {
        return channels == 1u   ? TexelFormat::R16Unorm
               : channels == 2u ? TexelFormat::Rg16Unorm
                                : TexelFormat::Rgba16Unorm;
    }
    if (channels == 1u) {
        return half ? TexelFormat::R16Sfloat
                    : (srgb ? TexelFormat::R8Srgb : TexelFormat::R8Unorm);
    }
    if (channels == 2u) {
        return half ? TexelFormat::Rg16Sfloat
                    : (srgb ? TexelFormat::Rg8Srgb : TexelFormat::Rg8Unorm);
    }
    return half ? TexelFormat::Rgba16Sfloat
                : (srgb ? TexelFormat::Rgba8Srgb : TexelFormat::Rgba8Unorm);
}

/// Bytes one texel of an uncompressed `format` occupies.
inline constexpr std::uint32_t TexelSize(TexelFormat format)
{
    return TexelChannels(format) *
           (TexelIsFloat32(format)                             ? 4u
            : TexelIsHalf(format) || TexelIsUnorm16(format) ? 2u
                                                            : 1u);
}

/// Bytes a `width` by `height` image in `format` occupies.
inline constexpr std::size_t TextureByteSize(TexelFormat format, std::uint32_t width,
                                             std::uint32_t height)
{
    if (TexelIsCompressed(format)) {
        return static_cast<std::size_t>((width + 3u) / 4u) * ((height + 3u) / 4u) *
               (format == TexelFormat::Bc4Unorm || format == TexelFormat::Bc1Unorm ||
                        format == TexelFormat::Bc1Srgb
                    ? 8u
                    : 16u);
    }
    return static_cast<std::size_t>(width) * height * TexelSize(format);
}

/// One decoded texture, ready to upload.
///
/// Plain bytes with no image library in the interface: decoding belongs to the
/// Hydra layer, which already has OpenUSD's image plugins, and the GPU layer
/// stays free of both OpenUSD and any codec.
struct TextureImage {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Tightly packed texels of `TexelChannels(format)` components in
    /// `format`, `width * height * TexelSize(format)` bytes, **bottom row
    /// first**: row 0 is v = 0, which is where USD and
    /// MaterialX put the origin of a texture and what the sampler reads as
    /// v = 0. Unless `topDown` says otherwise.
    std::vector<std::uint8_t> texels;

    /// The rows are top row first, and the sampler flips v to read them.
    ///
    /// Only a DDS file's own blocks are stored this way. DDS is top-down, and
    /// a BC6H or BC7 block cannot in general be flipped in place: its
    /// partition shapes are not closed under a vertical flip, and BC6H's
    /// endpoint deltas may not survive the endpoint swap a flipped anchor
    /// needs. So the blocks are uploaded exactly as authored and the image
    /// function reads them upside down (mx_hdclaude_image.glsl) -- exact,
    /// where decoding and re-encoding them was slow and lossy twice over.
    bool topDown = false;

    /// The texels are a tangent-space normal's X and Y, signed, -1 to 1 -- a
    /// DDS file's BC5S blocks -- with Z left for the reader to reconstruct.
    /// The image function returns what an ordinary normal map holds instead:
    /// (x, y, sqrt(1 - x^2 - y^2)), encoded 0 to 1, so a graph that feeds the
    /// image to a `normalmap` node reads it unchanged (mx_hdclaude_image.glsl).
    bool signedNormal = false;
    /// How to read `texels`, and -- for the two eight-bit forms -- whether the
    /// sampler decodes sRGB.
    ///
    /// The sRGB choice is a property of what the image *means*, not of how it
    /// is stored: a normal, roughness or metalness map is data, and is
    /// routinely shipped in the same 8-bit JPEG a colour map would be. Decoding
    /// one of those as sRGB bends every value it holds -- a flat normal map
    /// stops being flat, so the whole surface tilts and its detail is
    /// exaggerated.
    TexelFormat format = TexelFormat::Rgba8Unorm;
    std::string debugName;

    /// For an image not decoded yet, how to decode it: fills `decoded` with
    /// the image and returns true, or says why not in `error`. Empty for an
    /// image that already holds its texels.
    ///
    /// Deferred because the decoded copy is needed only for as long as it
    /// takes to upload: a scene's images, decoded together before any of them
    /// was uploaded and then kept, are what ran a 31 GB machine out of memory
    /// on ALab, whose images decode to more than that. The renderer decodes a
    /// few at a time, uploads each and lets it go (PathTracer::UploadTextures).
    /// Callable from any thread, and from several at once.
    std::function<bool(TextureImage* decoded, std::string* error)> decode;

    /// Whether any material samples this image's alpha. False lets texture
    /// compression drop an alpha BC6H has no room for -- a four-channel half
    /// image read as a colour or a float, which is what ALab's ambient
    /// occlusion maps are. True when it is not known.
    bool alphaRead = true;

    /// Whether a displacement samples this image. Texture compression leaves it
    /// alone: what an encoder gets wrong in a height is a step in the surface.
    bool displaces = false;

    /// Whether the texels are still to be decoded.
    bool Deferred() const { return texels.empty() && static_cast<bool>(decode); }

    bool Valid() const
    {
        if (Deferred()) {
            return true;
        }
        return width > 0 && height > 0 &&
               texels.size() == TextureByteSize(format, width, height);
    }
};

/// An immutable published scene.
///
/// Published as a whole so the renderer never observes a half-updated scene.
/// The revision is what the frame description carries, so a single comparison
/// decides whether acceleration structures need rebuilding
/// (docs/architecture.md 4).
/// Where a run of a scene's instances is at `keys` evenly spaced times of the
/// shutter: every one of them at the first time, then every one at the second.
struct InstanceMotion {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    std::uint32_t keys = 0;
    const Transform3x4* transforms = nullptr;
    /// What keeps them.
    std::shared_ptr<const void> owner;
};

struct Scene {
    std::vector<MeshPrototype> prototypes;
    std::vector<MeshInstance> instances;

    /// The instances that move while the shutter is open (PoseScene).
    std::vector<InstanceMotion> instanceMotions;
    /// Where in the shutter the frame itself is, 0 as it opens and 1 as it
    /// closes, and outside that when the shutter does not span it.
    float shutterNow = 0.0f;
    /// That this is the last published scene a moment later in one shutter, and
    /// not another scene: what was found out about it still holds.
    bool anotherPose = false;
    std::vector<Light> lights;

    /// The tabulated emission spectra the lights refer to, one record each:
    /// the sample count `n`, then `n` wavelengths in nanometres, then `n`
    /// values -- `[n, l0 .. l(n-1), v0 .. v(n-1)]` -- with `n` stored as a
    /// float, which is exact far beyond any table's length. A light reaches
    /// its record through a negative `Light::colorTemperature`. Empty when no
    /// light authors one.
    std::vector<float> emitterSpectra;

    /// Gaussian splat clouds, and their placements. Separate lists from the
    /// mesh ones because they build a different kind of acceleration structure
    /// and are shaded by no material at all.
    std::vector<SplatPrototype> splatPrototypes;
    std::vector<SplatInstance> splatInstances;

    /// Textures, indexed by the array index a generated material refers to.
    ///
    /// Shared and immutable, so a snapshot copies pointers rather than
    /// texels, and so the pointer *is* the image's identity: whoever decodes
    /// a slot again puts a new image there rather than changing the old one.
    /// The renderer keeps the GPU copy of every slot whose pointer is the one
    /// it uploaded last time, which is what lets an edit that touches no
    /// image upload none. Never null.
    std::vector<std::shared_ptr<const TextureImage>> textures;

    /// Radiance returned by a ray that leaves the scene. A dome light sets
    /// this; without one it is the stand-in sky.
    ///
    /// Bright enough to light an interior, because that is the stand-in's whole
    /// purpose: a stage with no `UsdLux` prim should render as a lit room with
    /// a lighting gap, not as a silhouette that could equally be a shading bug.
    /// At the earlier tenth of this it failed that test on the first real
    /// lightless asset -- Intel Sponza rendered as a black rectangle with a few
    /// fireflies in it. A dome light replaces it entirely, so raising it moves
    /// no scene that authors its own lighting.
    float environmentColor[3] = {0.30f, 0.38f, 0.52f};
    /// True once a dome light has supplied the environment, so the render pass
    /// knows not to apply its stand-in on top.
    bool hasDomeLight = false;

    /// Where the top-level structure's instance array lives once built: in
    /// system memory when true, read across the bus, and in device memory
    /// otherwise. The `hostInstanceData` render setting.
    ///
    /// After the build the array is read only for a hit's transform, once a
    /// hit, so it costs a few per cent of trace time in system memory and 64
    /// bytes a placement of device memory anywhere else: 3.1 GB on the Moana
    /// island (docs/implementation-notes.md, 2026-11-11).
    bool hostInstanceData = true;

    /// How many placements one top-level structure holds at most; zero for
    /// the device's own limit (`maxInstanceCount`). A stage with more
    /// placements than that is traced through several, one after another.
    /// The `tlasChunkSize` render setting, a diagnostic: a small value makes
    /// a small stage trace through several structures, which is how that
    /// path is tested without a stage of 17 million placements.
    std::uint32_t tlasChunkSize = 0;

    /// Latitude-longitude environment map, if the dome light has one. Index
    /// into `textures`, or -1.
    int domeTexture = -1;
    /// World-to-light rotation for the dome, column-major, so a direction can
    /// be taken into the map's own frame. Identity when the light is unrotated.
    float domeWorldToLight[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    /// Blackbody temperature of the dome, or zero. A dome is an emitter like
    /// any other and gets the same treatment.
    float domeColorTemperature = 0.0f;
    float domeTemperatureScale = 1.0f;

    /// And back, for a direction the environment sampler chose *in* the map.
    /// Carried rather than transposed on the GPU: a dome's transform is a
    /// rotation in every scene that means anything, but "in every scene that
    /// means anything" is not a thing to build a shader on.
    float domeLightToWorld[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    /// A dome authored by the illuminance it delivers, through the draft
    /// UsdLux `PhotometricDomeLightAPI` or `RadiometricDomeLightAPI`, whose
    /// scale needs the map and so waits for it. Host only: the render pass
    /// resolves these into `environmentColor` once the snapshot has its
    /// textures, and the GPU never sees them (docs/usd-proposals.md).
    struct PendingDomeIlluminance {
        /// The dome's colour, before the scale; not yet in `environmentColor`.
        float color[3] = {0.0f, 0.0f, 0.0f};
        /// The illuminance to deliver to an upward-facing surface, in lux.
        double lux = 0.0;
        /// What was authored and where, for the report if it cannot be met.
        std::string statement;
    };
    std::vector<PendingDomeIlluminance> pendingDomeIlluminance;
    /// The stage's up axis in world space, which "upward-facing" means: the
    /// `upAxis` render setting, since Hydra does not pass the stage's.
    double upAxis[3] = {0.0, 1.0, 0.0};

    // --- Light linking ------------------------------------------------------
    //
    // UsdLux's `collection:lightLink` and `collection:shadowLink`, as Hydra
    // delivers them: each non-trivial collection is a *category*, a light names
    // the category it links, and a piece of geometry lists the categories that
    // include it. A collection that includes everything is no category at all,
    // which is what -1 means on a light.

    /// How many distinct categories the lights name. Instance categories and
    /// light links index below this.
    std::uint32_t linkCategoryCount = 0;
    /// The dome light's `lightLink` category, or -1.
    std::int32_t domeLightLink = -1;
    /// The dome light's `shadowLink` category, or -1.
    std::int32_t domeShadowLink = -1;

    // --- Cull volumes ---------------------------------------------------------
    //
    // Which volumes affect each kind of ray, one bit per volume. These decide
    // which placements are regular and which are exceptions, so they are part
    // of the scene. Where each volume *is* is not: that is uploaded on its own
    // (PathTracer::SetCullVolumes), so moving one rebuilds nothing.

    /// How many cull volumes there are, at most kMaxCullVolumes.
    std::uint32_t cullVolumeCount = 0;
    std::uint32_t cullPrimaryVolumes = 0;
    std::uint32_t cullSecondaryVolumes = 0;

    std::uint64_t revision = 0;

    std::size_t TotalTriangles() const;
    /// How many particles the placed splat clouds amount to, instances
    /// included, which is what the scene costs rather than what it stores.
    std::size_t TotalSplats() const;
};

/// Whether anything in `scene` moves while the shutter is open.
bool SceneMoves(const Scene& scene);

/// `posed`, which is a copy of `base`, moved to where `base`'s motion has it at
/// `u` of the shutter, 0 as it opens and 1 as it closes. What does not move is
/// not touched, so one copy is posed over and over.
void PoseScene(const Scene& base, float u, Scene* posed);

/// Which of `poses` evenly spaced moments of the shutter is taken `pose`-th.
///
/// Each once, and any run of the first ones spread over the whole shutter, so
/// that a film stopped early is blurred all the same.
std::uint32_t ShutterPose(std::uint32_t pose, std::uint32_t poses);

}  // namespace hdclaude

#endif  // HDCLAUDE_GPU_SCENE_H
