// The MaterialX `genglsl_pt` shader generator.
//
// This is the C++ half of the target described in docs/materialx-codegen.md.
// The other half is the data library under mtlx/, which overrides the pbrlib
// closure nodes to add importance sampling. Neither half works alone.
//
// Three pieces, each an existing MaterialX extension point with an upstream
// precedent:
//
//   PathTracerSyntax          extends the BSDF struct, which MaterialX
//                             registers as a type syntax rather than emitting
//                             from a library file.
//   PathTracerSurfaceNode     replaces the `surface` node's calling
//                             convention. The stock one builds ClosureData
//                             inside a rasteriser light loop.
//   PathTracerShaderGenerator emits a compute stage instead of vertex/pixel,
//                             and the hdClaude material ABI entry point.

#ifndef HDCLAUDE_MATERIALX_PATHTRACER_GENERATOR_H
#define HDCLAUDE_MATERIALX_PATHTRACER_GENERATOR_H

// MaterialX 1.39.3 header layout -- the version inside OpenUSD 26.03. 1.39.6
// moved the hardware-generator pieces into MaterialXGenHw and renamed
// SurfaceNodeGlsl to HwSurfaceNode; see docs/implementation-notes.md.
#include "hdclaude/core/primvar.h"
#include "hdclaude/gpu/scene.h"

#include <MaterialXGenGlsl/GlslShaderGenerator.h>
#include <MaterialXGenGlsl/Nodes/SurfaceNodeGlsl.h>
#include <MaterialXGenGlsl/VkShaderGenerator.h>
#include <MaterialXGenGlsl/VkSyntax.h>
#include <MaterialXGenShader/HwShaderGenerator.h>

#include <array>
#include <cstdint>

#include <map>
#include <set>
#include <string>
#include <vector>

namespace hdclaude {

namespace mx = MaterialX;

/// Revision of the generated-code contract between the shader generator and
/// the wavefront kernels.
///
/// Bumped whenever the entry-point signature, the BSDF struct, or the ClosureData
/// struct changes. It is part of the shader cache key, so a change here
/// invalidates every cached module by construction rather than by remembering.
inline constexpr std::uint32_t kMaterialAbiVersion = 6;

/// Name of the generated entry point the `shade` kernel calls.
inline constexpr const char* kMaterialShadeEntryPoint = "hdclaude_material_shade";

/// The primvar name a material's spectral input is read through.
///
/// A material whose colour input authors a measured reflectance
/// (`hdclaude:spectrum:*`, docs/spectral-rendering.md 6) has that input
/// connected, before generation, to a `geompropvalue` node reading this name.
/// No mesh carries such a primvar: the generator recognises the name and
/// routes the node to a value the `shade` kernel sets, which is how the kernel
/// evaluates the material's response with the input at zero and at white and
/// rebuilds it spectrally from the two. A `geompropvalue` rather than a custom
/// node because that is already the one way a value reaches a MaterialX graph
/// from the integrator.
inline constexpr const char* kSpectralGeomProp = "hdclaude_spectral_input";

/// The geomprop the shared material for unbound geometry reads its colour
/// from: the mesh's `displayColor` where it varies over the mesh, and the
/// placement's one colour otherwise. A name of its own because an authored
/// graph that reads `displayColor` means the primvar and nothing else -- on
/// geometry without one it gets the `default` its author gave, not the grey
/// unbound geometry is drawn in.
inline constexpr const char* kPlacementColorGeomProp = "hdclaude_placement_color";

/// `void hdclaude_set_spectral_value(vec3 value)`: sets what the spectral input
/// reads, until the next call or the next `hdclaude_set_surface_hit`, which
/// resets it to white. Emitted for every material; a no-op for one without a
/// spectral input.
inline constexpr const char* kSpectralValueSetter = "hdclaude_set_spectral_value";

/// `const bool hdclaude_spectral_material`: whether this material has one.
inline constexpr const char* kSpectralMaterialFlag = "hdclaude_spectral_material";

/// `float hdclaude_spectral_reflectance(float lambda)`: the measured spectrum,
/// baked into the program -- linear between samples and zero outside them, as
/// `EvaluateTabulated` defines it. Zero everywhere for a material without one.
inline constexpr const char* kSpectralReflectanceFunction =
    "hdclaude_spectral_reflectance";

/// Name of the generated entry point the `displace` kernel calls.
///
/// A material's displacement is a second program generated from the same
/// document: MaterialX's `displacement` terminal is a separate output from
/// `surface`, with its own graph, and a mesh is displaced before it is traced
/// rather than while it is shaded. It leaves its answer in
/// `hdclaude_displacement`, the `displacementshader` struct MaterialX defines
/// as an offset and a scale.
inline constexpr const char* kMaterialDisplaceEntryPoint =
    "hdclaude_material_displace";

/// Name of the generated function the traversal kernels call for a candidate
/// hit on a cut-out surface: `float hdclaude_material_opacity(uint material)`,
/// evaluated against whatever `hdclaude_set_surface_hit` last filled.
inline constexpr const char* kMaterialOpacityEntryPoint =
    "hdclaude_material_opacity";

/// Name of the generated function that says whether a material is cut out at
/// all: `bool hdclaude_material_cutout(uint material)`. Asked before a
/// candidate's surface is reconstructed, so a material that is opaque costs a
/// switch rather than an interpolation.
inline constexpr const char* kMaterialCutoutQuery = "hdclaude_material_cutout";

/// The output the traversal library is generated from. A graph whose output
/// socket has this name is emitted as the library rather than as a material.
/// The library holds every cut-out material's opacity and every volume
/// material's medium; the name is the opacity's because the opacity came first.
inline constexpr const char* kOpacityLibraryOutput = "hdclaude_opacity_library";

/// Name of the generated function the traversal kernels call to evaluate a
/// fog volume's medium at a point:
/// `HdclaudeMedium hdclaude_material_medium(uint material)`, against whatever
/// `hdclaude_set_surface_hit` last filled. See `AuthoredVolume`.
inline constexpr const char* kMaterialMediumEntryPoint = "hdclaude_material_medium";

/// Name of the generated function that says whether a material is a volume:
/// `bool hdclaude_material_volume(uint material)`.
inline constexpr const char* kMaterialVolumeQuery = "hdclaude_material_volume";

/// How many Henyey-Greenstein lobes a volume's phase function keeps. MaterialX
/// builds a phase function by mixing and adding `anisotropic_vdf` nodes, and
/// the mixture's lobes are carried individually rather than collapsed into one
/// mean cosine, because a fog's look is the forward peak *and* the backward
/// tail at once. Four covers every graph seen; more is reported.
inline constexpr int kMaxVolumeLobes = 4;

/// Syntax for `genglsl_pt`.
///
/// Identical to Vulkan GLSL except that `BSDF` carries the path-tracing fields.
/// MaterialX registers that struct as a type syntax in GlslSyntax:
///
///     registerTypeSyntax(Type::BSDF, AggregateTypeSyntax(
///         this, "BSDF", "BSDF(vec3(0.0),vec3(1.0))", ...,
///         "struct BSDF { vec3 response; vec3 throughput; };"));
///
/// so extending it means re-registering with a matching default value. Both
/// strings come from one registration and cannot drift apart.
class PathTracerSyntax : public mx::VkSyntax {
  public:
    explicit PathTracerSyntax(mx::TypeSystemPtr typeSystem);

    static mx::SyntaxPtr create(mx::TypeSystemPtr typeSystem)
    {
        return std::make_shared<PathTracerSyntax>(typeSystem);
    }
};

/// The `surface` node for `genglsl_pt`.
///
/// The stock `SurfaceNodeGlsl` constructs `ClosureData` itself, inside a loop
/// over `u_lightData` for reflection and an environment lookup for indirect.
/// A path tracer supplies its own direction and its own light sample, so the
/// construction has to be replaced -- not the closures it wraps.
///
/// This implementation evaluates the BSDF and EDF against the `closureData`
/// the *caller* passed in, and publishes the results through the ABI globals
/// the entry point reads. No light loop, no environment.
class PathTracerSurfaceNode : public mx::SurfaceNodeGlsl {
  public:
    static mx::ShaderNodeImplPtr create();

    /// Registers only what a path tracer needs.
    ///
    /// The stock implementation also declares `u_viewPosition` and the whole
    /// lighting uniform set. Both are rasteriser state: the view direction and
    /// the light sample reach a path tracer through `closureData`, supplied by
    /// the integrator. Leaving them registered would put members in the
    /// material's uniform interface -- part of the ABI -- that no kernel can
    /// meaningfully fill.
    void createVariables(const mx::ShaderNode& node, mx::GenContext& context,
                         mx::Shader& shader) const override;

    void emitFunctionCall(const mx::ShaderNode& node, mx::GenContext& context,
                          mx::ShaderStage& stage) const override;
};

/// Shader generator for `genglsl_pt`.
class PathTracerShaderGenerator : public mx::VkShaderGenerator {
  public:
    explicit PathTracerShaderGenerator(mx::TypeSystemPtr typeSystem);

    static mx::ShaderGeneratorPtr create(mx::TypeSystemPtr typeSystem = nullptr)
    {
        return std::make_shared<PathTracerShaderGenerator>(
            typeSystem ? typeSystem : mx::TypeSystem::create());
    }

    const mx::string& getTarget() const override { return TARGET; }

    /// Generate, enforcing the options this target requires.
    ///
    /// `hwSpecularEnvironmentMethod`, `hwMaxActiveLightSources` and the rest are
    /// not caller preferences here. A prefiltered environment, a light loop, a
    /// shadow map and an ambient-occlusion map are all rasteriser state that a
    /// path tracer supplies itself, and leaving any of them enabled emits
    /// uniforms and samplers into the material's descriptor interface -- part of
    /// the ABI -- that no kernel can fill. Forcing them here means a caller
    /// cannot forget one.
    mx::ShaderPtr generate(const mx::string& name, mx::ElementPtr element,
                           mx::GenContext& context) const override;

    static const mx::string TARGET;

    /// Whether a node's generated function takes `closureData` as a parameter.
    ///
    /// Upstream answers yes for BSDF, EDF and VDF nodes only. That is right for
    /// the stock target, whose surface node *constructs* its own ClosureData and
    /// so needs nothing passed in. hdClaude's surface node evaluates against the
    /// caller's, which means a shader nodegraph -- `standard_surface`,
    /// `open_pbr_surface`, any authored surface graph -- must thread it through
    /// too, or its generated function body references an undeclared identifier.
    ///
    /// Replacing the calling convention is what creates this requirement, so
    /// this override and PathTracerSurfaceNode belong together.
    bool nodeNeedsClosureData(const mx::ShaderNode& node) const override;

  protected:
    /// Emits a compute stage in place of the pixel stage. The stage *slot* is
    /// still Stage::PIXEL because that is simply where MaterialX puts the
    /// non-vertex stage; the content is a compute shader.
    void emitPixelStage(const mx::ShaderGraph& graph, mx::GenContext& context,
                        mx::ShaderStage& stage) const override;

    /// Geometric data reaches a compute shader as a struct the `shade` kernel
    /// fills, not as a rasteriser's interpolated stage connectors. The block
    /// MaterialX already computed is emitted as that struct, so the material
    /// declares exactly the geometry it uses and nothing more.
    /// Emit the material's uniforms without claiming a descriptor binding.
    ///
    /// The stock Vulkan binding context puts the public uniform block and every
    /// sampler into set 0 at bindings it counts from zero -- straight on top of
    /// the path state, which owns set 0. Two things follow.
    ///
    /// Sampler uniforms become indices into one shared texture array rather
    /// than separate descriptors: `#define <name> HdclaudeTexture(i, ...)`. One
    /// array is bound for the whole scene, so adding a texture never changes a
    /// pipeline layout, and the index is baked into the material that uses it.
    ///
    /// A filename is a *handle* rather than a sampler because a UDIM set is
    /// many images behind one `<image>` node, and which of them a sample reads
    /// is decided from that sample's own texture coordinate. A `sampler2D`
    /// parameter can carry one image and cannot express the choice; the handle
    /// carries the set's first slot and where its tile numbers live.
    ///
    /// Value uniforms become plain globals initialised to their defaults.
    /// SHADER_INTERFACE_REDUCED has already baked every value a node reads, so
    /// the block exists only to satisfy declarations and needs no storage.
    void emitUniforms(mx::GenContext& context, mx::ShaderStage& stage) const override;

  public:
    /// One image the material samples: which uniform declares it, and which
    /// UDIM tile it is, if it is one of a set.
    struct TextureSlot {
        std::string uniform;
        /// The UDIM tile number, or 0 for an image that is not part of a set.
        /// A set contributes one of these per tile, in ascending tile order.
        int tile = 0;
        /// The path MaterialX baked into the uniform, as the document authors
        /// it: unresolved, and with any `<UDIM>` token still in place. Never
        /// empty -- an `<image>` with no file takes no slot.
        std::string path;
    };

    /// The images this material samples, in the order their array indices were
    /// assigned.
    ///
    /// The caller needs this to know which image belongs at which index, and
    /// taking it from the generator rather than re-deriving it from the shader
    /// means the two orderings cannot drift apart. A UDIM set occupies a
    /// contiguous run of indices, one per tile that exists. An `<image>` with
    /// no file occupies none: its handle says so, and it reads its default.
    const std::vector<TextureSlot>& TextureOrder() const { return _textureOrder; }

    /// Whether the last generated program reads the host's time: MaterialX's
    /// `frame` or `time` node, whose `u_frame` and `u_time` uniforms are
    /// emitted as globals the kernels set each frame (`hdclaude_frame`,
    /// `hdclaude_time`) rather than as constants. A program that does gives a
    /// new picture when only the frame changes, with nothing recompiled.
    bool ReadsTime() const { return _readsTime; }

    /// The primvars the last generated program asks for by name
    /// (`hdclaude_primvar`), each once, in name order. Not the texture
    /// coordinates, which the kernel hands over with the hit; see
    /// ReadsTexcoord.
    const std::set<PrimvarRead>& PrimvarReads() const { return _primvarReads; }

    /// Where `read` is among them in PrimvarOrder, which is what the generated
    /// code calls it by.
    std::size_t PrimvarIndex(const PrimvarRead& read) const;

    /// Whether the last generated program reads the mesh's own texture
    /// coordinates, through a `texcoord` node or a geomprop named `st`.
    bool ReadsTexcoord() const { return _readsTexcoord; }

    /// Note that the program being generated reads `read`. For the node
    /// implementations, which learn it while the shader is being created --
    /// before anything is emitted, so the declarations can come first.
    void RecordPrimvar(PrimvarRead read) const
    {
        _primvarReads.insert(std::move(read));
    }

    /// The UDIM tiles each filename uniform resolves to, keyed by the uniform
    /// name MaterialX will give it.
    ///
    /// Supplied by the caller because only it can ask the asset resolver which
    /// tiles a `<UDIM>` path actually has, and it must be supplied *before*
    /// generation because the tile count decides how many array slots the set
    /// takes and what the generated table says. A uniform absent from this map,
    /// or present with fewer than two tiles, is an ordinary single image.
    void SetUdimTiles(std::map<std::string, std::vector<int>> tiles) const
    {
        _udimTiles = std::move(tiles);
    }

    /// The measured reflectance the material's spectral input carries, as
    /// strictly increasing wavelengths in nanometres and their values. Set
    /// before generation, and only together with the `geompropvalue` node
    /// reading `kSpectralGeomProp` that the caller connects it through; the
    /// generated program then bakes the table in and says it is spectral.
    ///
    /// `reference` is the linear sRGB the spectrum projects to under D65
    /// (`TabulatedReflectanceToLinearSrgb`), baked as
    /// `const vec3 hdclaude_spectral_reference` for whatever must stay RGB --
    /// the reconstruction guides' albedo.
    void SetSpectralReflectance(std::vector<float> wavelengths,
                                std::vector<float> values,
                                std::array<float, 3> reference) const
    {
        _spectralWavelengths = std::move(wavelengths);
        _spectralValues = std::move(values);
        _spectralReference = reference;
    }

  protected:

    void emitInputs(mx::GenContext& context, mx::ShaderStage& stage) const override;

    /// A compute stage has no pixel outputs. Results leave through the ABI.
    void emitOutputs(mx::GenContext& context, mx::ShaderStage& stage) const override;

  private:
    /// Filled during emitUniforms, which is const because MaterialX's emission
    /// interface is. One generator serves one generate() call, so this is the
    /// texture order of the material just produced.
    mutable std::vector<TextureSlot> _textureOrder;
    mutable bool _readsTime = false;
    mutable bool _readsSpaces = false;
    mutable bool _readsTexcoord = false;
    mutable std::set<PrimvarRead> _primvarReads;

    /// Set by the caller before generation; see SetUdimTiles.
    mutable std::map<std::string, std::vector<int>> _udimTiles;

    /// Set by the caller before generation; see SetSpectralReflectance.
    mutable std::vector<float> _spectralWavelengths;
    mutable std::vector<float> _spectralValues;
    mutable std::array<float, 3> _spectralReference{1.0f, 1.0f, 1.0f};
};



/// Name of the generated struct carrying interpolated geometry into shading.
inline constexpr const char* kSurfaceHitStruct = "SurfaceHit";

/// Name of the generated function that fills it.
///
/// The struct's members are whatever geometry the material actually reads, so
/// they differ per material and a kernel cannot assign them by name. The
/// generator emits this setter with exactly the assignments that apply, and
/// every kernel calls it regardless of which material it was linked against.
inline constexpr const char* kSurfaceHitSetter = "hdclaude_set_surface_hit";

/// Search path the generator resolves `#include` directives against.
///
/// Getting this wrong is not a subtle failure -- generation throws with the
/// unresolved filename -- but getting it *right* is fiddly enough to be worth
/// having in one place rather than in every caller.
///
/// MaterialX resolves an include relative to the including file first, then
/// against these entries. Two consequences shape the order below:
///
///  - hdClaude's `pbrlib/genglsl_pt` comes first, so `lib/mx_closure_type.glsl`
///    referenced from one of our overrides resolves to ours.
///  - the stock `pbrlib/genglsl` and `stdlib/genglsl` directories must be
///    present, because our overrides include shared helpers such as
///    `lib/mx_microfacet_specular.glsl` that we deliberately do not duplicate.
///
/// `stdlibDir` is the MaterialX library root of the OpenUSD distribution
/// (`<usd>/libraries`); `hdclaudeDir` is this repository's `mtlx` tree.
mx::FileSearchPath MaterialXSourceSearchPath(const mx::FilePath& stdlibDir,
                                             const mx::FilePath& hdclaudeDir);

/// The same, using the paths compiled in at build time.
mx::FileSearchPath DefaultMaterialXSourceSearchPath();

/// Load the stock MaterialX libraries plus hdClaude's genglsl_pt target into
/// one document. The targetdef's `inherit="genglsl"` is what makes every node
/// hdClaude does not override resolve to the stock implementation.
mx::DocumentPtr LoadMaterialXLibraries(const mx::FilePath& stdlibDir,
                                       const mx::FilePath& hdclaudeDir);

/// The same, using the paths compiled in at build time.
mx::DocumentPtr LoadDefaultMaterialXLibraries();

/// How the bytes of an image file are decoded before a material sees them.
enum class ImageDecode : std::uint8_t {
    /// The file decides: Hio's answer for an 8-bit image, linear for float.
    Auto,
    /// The sRGB transfer function, decoded by the sampler before filtering.
    Srgb,
    /// No decode: linear data, or a curve MaterialX applies after sampling.
    Raw,
};

/// What hdClaude does with one image's declared colour space.
///
/// MaterialX converts an image's colour space after the texel is read; hdClaude
/// decodes the sRGB curve in the sampler, before filtering, because filtering
/// encoded values averages the wrong thing. So an image declared in a space
/// whose curve *is* sRGB's is decoded by the sampler, and MaterialX is told the
/// linear space that leaves (`srgb_texture` becomes `lin_rec709`,
/// `srgb_displayp3` becomes `lin_displayp3`). Every other declared space is
/// read raw and converted by MaterialX exactly -- `g22_rec709`'s gamma 2.2
/// included, which the sampler can only approximate.
struct ImageColorSpaceDecision {
    ImageDecode decode = ImageDecode::Auto;
    /// The space MaterialX converts the sampled colour from. Empty for a data
    /// image, which has no colour space to convert.
    std::string materialxSource;
    /// False when the declared name is no colour space MaterialX defines.
    bool known = true;
};

/// Decide for an image declared `authored` (empty when nothing was declared;
/// `auto`, `sRGB` and `raw` are `UsdUVTexture`'s `sourceColorSpace` words;
/// OpenUSD's Color Interop Forum names, such as `srgb_rec709_scene` and
/// `lin_ap1_scene`, are read as the MaterialX spaces they are) whose node
/// returns colour when `colour` is true.
ImageColorSpaceDecision DecideImageColorSpace(const std::string& authored, bool colour);

/// A declared colour space under MaterialX's name: OpenUSD's Color Interop
/// Forum names translated (`lin_ap1_scene` is `acescg`), `raw` for data
/// (`data`, `identity`), empty for `unknown`, anything else as it is.
std::string MaterialXColorSpaceName(const std::string& name);

/// The attribute an image's `file` input keeps its authored colour space in,
/// once `PrepareColorManagement` has rewritten `colorspace` for MaterialX.
inline constexpr const char* kAuthoredColorSpaceAttribute = "hdclaude_authoredcolorspace";

/// The colour space an image's `file` input declared: the authored one when
/// `PrepareColorManagement` has run, its `colorspace` attribute -- not
/// inherited, since a document's own `colorspace` names its working space and
/// not its files' encoding -- or the node's `sourceColorSpace` input, which is
/// how a `UsdUVTexture` says it.
std::string AuthoredImageColorSpace(const mx::NodePtr& node, const mx::InputPtr& file);

/// Resolve every colour space a document declares to linear Rec.709 in the
/// generated code, and return what could not be resolved, one line each.
///
/// Registers MaterialX's own colour management system on `generator`, with
/// linear Rec.709 as its target: MaterialX's colour library converts *to*
/// linear Rec.709 and to nothing else, in every version hdClaude builds
/// against, and it is what MaterialX's own GLSL renderers do. The working space
/// takes it from there at the spectral boundary (hdclaude/core/color_space.h),
/// so no generated program depends on the working space.
///
/// Then rewrites `document` so that MaterialX converts what it should:
///  - every image's `file` input is given the space `DecideImageColorSpace`
///    says MaterialX converts from, with the authored name kept in
///    `kAuthoredColorSpaceAttribute`; a colour image that declared nothing is
///    given `lin_rec709`, so a document's working space is not read as its
///    files' encoding;
///  - a declared space MaterialX has no conversion for is reported and
///    removed, so it is read as linear Rec.709 rather than dropped silently.
///
/// Idempotent, so every generation of one document can call it.
std::vector<std::string> PrepareColorManagement(mx::ShaderGenerator& generator,
                                                mx::GenContext& context,
                                                const mx::DocumentPtr& document);

/// The effective Abbe number a document's surface authors, or zero for none.
///
/// The one material property that cannot travel inside the generated program.
/// MaterialX 1.39.3's `open_pbr_surface` declares
/// `transmission_dispersion_scale` and `transmission_dispersion_abbe_number`,
/// threads both into the generated function's signature, and reads neither;
/// `ND_dielectric_bsdf` has no dispersion input they could be passed to. The
/// graph therefore accepts dispersion, carries it as far as the function that
/// would use it, and drops it, and no closure can be handed it through the ABI
/// (docs/implementation-notes.md, 2026-09-07). So it is read from the document
/// here, and the integrator applies it.
///
/// OpenPBR's scale "linearly scales the amount of dispersion", which is the
/// dispersive power `1 / V`, so the two authored numbers resolve to a single
/// effective Abbe number `V / scale`. A scale of zero -- the nodedef default,
/// and what every material that never mentions dispersion has -- returns zero,
/// which is what makes this cost nothing where it is not used.
///
/// This lives beside the generator rather than in the Hydra layer because it is
/// a statement about a MaterialX document, and because that is what makes it
/// testable without OpenUSD.
///
/// `diagnostics`, when given, collects anything the caller should report: a
/// connected dispersion input, which cannot be honoured by a per-material
/// value, or a second surface node that disagrees with the first. They are
/// returned rather than logged so this stays free of a diagnostic system.
float AuthoredDispersion(const mx::DocumentPtr& document,
                         std::vector<std::string>* diagnostics = nullptr);

/// Whether a document's surface is thin-walled, read from the document for the
/// same reason dispersion is.
///
/// OpenPBR defines a thin-walled surface as "a 2d sheet with no interior" whose
/// translucent base "reduces to a thin sheet of dielectric", seen identically
/// from either side. MaterialX 1.39.3's `open_pbr_surface` graph reads
/// `geometry_thin_walled` for its subsurface lobe alone: the transmission lobe
/// still refracts, and still carries the interior volume whenever
/// `transmission_depth` is positive. The flag therefore travels beside the
/// program, and the dielectric closure and the integrator honour it.
///
/// `open_pbr_surface` names it `geometry_thin_walled`; `standard_surface` names
/// it `thin_walled`, and so does the PBR library's own `surface` node, which is
/// where the MaterialX specification defines it ("In thin-walled mode
/// refraction and scattering will be disabled"). A connected flag cannot be a
/// per-material value and is reported, as is a second surface node that
/// disagrees with the first.
bool AuthoredThinWalled(const mx::DocumentPtr& document,
                        std::vector<std::string>* diagnostics = nullptr);

/// What a document's `transformpoint`, `transformvector` and
/// `transformnormal` nodes say that the generator cannot do, one line per
/// space name, to be reported by the caller.
///
/// The generator knows `object` (and `model`, its other name), `world` and
/// `camera`; between a space and itself, or an empty name, there is nothing to
/// do. Any other name generates and compiles, and the node returns its input
/// unchanged -- MaterialX's own behaviour, and the reason this is said rather
/// than left for the render to show. Implementation graphs of nodedefs are not
/// walked: they belong to the libraries, which only use these names.
std::vector<std::string> UnknownTransformSpaces(const mx::DocumentPtr& document);

/// A document's displacement terminal, and how to read what it produces.
struct DisplacementTerminal {
    /// The element to generate the displacement program from, or null when the
    /// document does not displace.
    ///
    /// Returned rather than left for the caller to find again, because the
    /// generator has to be handed the terminal *by name*:
    /// `findRenderableElements` answers with surfaces, and a material that only
    /// displaces is not one -- which is precisely the case this exists for.
    mx::NodePtr terminal;

    /// How the offset that program leaves in `hdclaude_displacement` is to be
    /// read. Meaningless when `terminal` is null.
    DisplacementSpace space = DisplacementSpace::AlongNormal;
};

/// The displacement terminal a document authors, read from the document for the
/// same reason dispersion and thin-walledness are: the generated code cannot
/// carry it.
///
/// MaterialX declares two constructors for one `displacementshader` struct and
/// they mean different things by the same three floats --
/// `ND_displacement_float` a "scalar displacement amount along the surface
/// normal direction", `ND_displacement_vector3` a "vector displacement in
/// (dPdu, dPdv, N) tangent/normal space" -- and both emit the same two lines.
/// Which one was authored is therefore a fact about the *document*, and the
/// only place it can be read is here, before generation erases the
/// distinction. It is the declared type of the constructor's `displacement`
/// input that separates them, not the node's category, which is `displacement`
/// for both.
///
/// The terminal is whatever a `surfacematerial` connects to its
/// `displacementshader` input. A `displacement` node the document never
/// connects to a material is not a terminal and is ignored, exactly as an
/// unreferenced pattern node is. A `dot` between the two is followed rather
/// than reported, because MaterialX defines it as a no-op routing point.
///
/// `diagnostics`, when given, collects what the caller should report: a second
/// material whose displacement disagrees with the first, and a terminal that is
/// not one of MaterialX's two constructors, whose offset cannot be known to be
/// anything but along the normal.
DisplacementTerminal AuthoredDisplacement(
    const mx::DocumentPtr& document,
    std::vector<std::string>* diagnostics = nullptr);

/// The input that holds the value a `filename` input reads.
///
/// An <image> whose `file` is connected rather than set holds no path of its
/// own. Assets do this routinely: a material exposes its textures on its
/// interface and routes each one to its images through `dot` nodes. MaterialX
/// elides `dot` and `constant` nodes during generation and bakes the value they
/// carry into a sampler named after the *image* -- `<image>_file` -- so
/// whatever loads the textures has to make the same walk to find the path.
///
/// Follows `dot` and `constant` nodes and nodegraph interface inputs, and
/// returns the input the value lives on: `input` itself when it is not
/// connected. Null when the walk ends anywhere else -- a connection to a node
/// that computes a filename, or a `dot` with nothing behind it -- because no
/// path can be read from the document there.
mx::InputPtr FilenameSource(const mx::InputPtr& input);

/// A document's cut-out opacity, as a self-contained MaterialX document, or
/// empty when the surface is opaque.
///
/// MaterialX defines the `surface` node's `opacity` as the surface's *cutout*
/// opacity: where it is below one, the surface is partly not there. A ray that
/// meets such a surface passes it with probability `1 - opacity`, which is a
/// question traversal has to answer -- for camera rays and shadow rays alike --
/// before any shading kernel runs. So the opacity is taken out of the material
/// here and evaluated during traversal (see `OpacityLibraryDocument`), and the
/// shading program never reads it.
///
/// The surface shader the document's material binds is flattened -- only that
/// one node, so `standard_surface`, `open_pbr_surface`, `UsdPreviewSurface` and
/// `gltf_pbr` all reduce to the `surface` node their own nodegraphs end in --
/// and the graph upstream of its `opacity` input is copied into one nodegraph,
/// `hdclaude_opacity`, whose output `out` is the opacity. Every path a
/// `filename` input reads is baked in resolved, from `resolvedTextures` (keyed
/// by the uniform name, as everywhere else) or from the document's own
/// `fileprefix`, because the copy is read in another document later.
///
/// A graph that reads no texture and no geometry is folded to its value first,
/// for the nodes whose definition is simple enough to evaluate here. That is
/// what keeps a `UsdPreviewSurface` with no opacity authored -- its own graph
/// still says `opacity >= opacityThreshold ? 1 : 0` -- from making every
/// surface in an asset cut out. A value of one is opaque and returns empty.
///
/// Flattens the bound surface shader in `document` in place. Call it after the
/// document has been generated from.
///
/// `diagnostics`, when given, collects what the caller should report: a
/// surface whose opacity cannot be traced, which is then rendered opaque.
std::string AuthoredCutoutOpacity(
    const mx::DocumentPtr& document,
    const std::map<std::string, std::string>* resolvedTextures = nullptr,
    std::vector<std::string>* diagnostics = nullptr);

/// One document from which every cut-out material's opacity is generated as a
/// single program, and the output to generate it from.
///
/// Both are returned, and the caller holds the document for as long as it uses
/// the output: a MaterialX element holds its parent weakly, so an output whose
/// document has gone has no parent and cannot be generated from.
struct OpacityLibrary {
    mx::DocumentPtr document;
    mx::OutputPtr output;
};

/// `materials` pairs a material index with what `AuthoredCutoutOpacity`
/// returned for it. Each one's nodes are copied into one nodegraph under a
/// prefix of their own, and the output sums them through nodes the generator
/// never emits: generating from that output is what makes MaterialX define
/// every function the library needs exactly once, and the generator then
/// emits each material's nodes inside its own `case` of
/// `hdclaude_material_opacity`, so a candidate evaluates only its own
/// material's graph.
///
/// `volumes` does the same for what `AuthoredVolume` returned, and those land
/// in `hdclaude_material_medium`. Either list may be empty, not both.
///
/// Empty when both lists are empty or a document could not be read, with the
/// reason in `error`.
OpacityLibrary OpacityLibraryDocument(
    const std::vector<std::pair<std::uint32_t, std::string>>& materials,
    const mx::DocumentPtr& libraries, std::string* error = nullptr,
    const std::vector<std::pair<std::uint32_t, std::string>>& volumes = {});

/// A document's `volume` shader, as a self-contained MaterialX document of
/// patterns, or empty when the material binds no volume shader hdClaude can
/// transport.
///
/// A volume is transported by the integrator, not shaded: absorption,
/// scattering and emission happen along a ray inside the medium, at points
/// the walk chooses, so what traversal needs from the material is the medium's
/// coefficients *at a point* -- patterns, not closures. The VDF and EDF trees
/// under the `volume` node are flattened here into those patterns, exactly
/// where MaterialX's definitions make them linear:
///
///   anisotropic_vdf   absorption, scattering, and one phase lobe
///   absorption_vdf    absorption alone
///   mix (VDF)         both sides, weighted by `mix` and `1 - mix`
///   add (VDF)         both sides
///   multiply (VDF)    every coefficient, by the weight
///   uniform_edf       an emission, per unit length
///   mix, add, multiply (EDF)  as for a VDF
///
/// The result is one nodegraph, `hdclaude_volume`, with outputs `absorption`
/// and `scattering` (vector3), `emission` (color3), and for each phase lobe
/// `anisotropy<i>` and `weight<i>` (float), `i` below `kMaxVolumeLobes`. A
/// lobe's weight is its share of the scattering, as the mean of its three
/// coefficients; an absent lobe has weight zero.
///
/// Units: every coefficient is per *scene* unit, and so is the emission. The
/// MaterialX specification states VDF rates in inverse metres, and that is
/// deliberately not applied: the coefficients `standard_surface` and
/// `open_pbr_surface` build from `transmission_depth` are in scene units by
/// their own specifications, and pipelines author fog with the stage's unit
/// already folded into the density (docs/roadmap.md, open item 11).
///
/// `diagnostics` collects what the caller should report: a node the walk
/// cannot flatten, which then contributes nothing, or lobes beyond the cap.
std::string AuthoredVolume(
    const mx::DocumentPtr& document,
    const std::map<std::string, std::string>* resolvedTextures = nullptr,
    std::vector<std::string>* diagnostics = nullptr);

}  // namespace hdclaude

#endif  // HDCLAUDE_MATERIALX_PATHTRACER_GENERATOR_H
