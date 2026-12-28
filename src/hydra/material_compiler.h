#pragma once

// Hydra material network -> MaterialX document -> generated GLSL -> SPIR-V.
//
// The whole shading path in one place. Nothing here interprets a surface model:
// the network is handed to MaterialX, MaterialX generates it, and the result is
// executed (docs/architecture.md 1.1).
//
// A network that is not MaterialX -- a UsdPreviewSurface network, most often --
// is *reported*, not translated. hdClaude has no UsdPreviewSurface extractor and
// will not grow one; such a prim falls back to a generated diffuse material
// built from its displayColor, which is an honest "we did not shade this as
// authored" rather than a lookalike that quietly disagrees with the asset.

#include "texture_loader.h"

#include "hdclaude/core/spectrum.h"
#include "hdclaude/gpu/glsl_compiler.h"
#include "hdclaude/gpu/path_tracer.h"

#include <MaterialXCore/Document.h>
#include <MaterialXFormat/File.h>
#include <MaterialXGenShader/GenContext.h>
#include <MaterialXGenShader/Shader.h>

#include "pxr/imaging/hd/material.h"
#include "pxr/usd/sdf/assetPath.h"
#include "pxr/usd/sdf/path.h"

#include <map>
#include <future>
#include <mutex>
#include <string>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

struct HdClaudeStageStats;

class HdClaudeMaterialCompiler {
  public:
    /// `shadeKernel` is PathTracer::ShadeKernelSource() and `displaceKernel`
    /// is PathTracer::DisplaceKernelSource(): a material's surface program is
    /// joined to the first and its displacement program to the second, so
    /// each ABI is defined in one place rather than restated here.
    ///
    /// `extendKernel` and `shadowKernel` are PathTracer::ExtendKernelSource()
    /// and ShadowKernelSource(), which the opacity library of a scene's cut-out
    /// materials is spliced into (CompileTraversal).
    HdClaudeMaterialCompiler(std::string shadeKernel,
                             std::string displaceKernel,
                             std::string extendKernel = {},
                             std::string shadowKernel = {});

    /// One texture a material samples: where it is, and how to read it.
    ///
    /// The colour space travels with the path because only the material knows
    /// it. The pool decodes and caches on the pair.
    struct TextureRequest {
        std::string path;
        HdClaudeTextureColorSpace colorSpace = HdClaudeTextureColorSpace::Auto;
        /// Whether the image node can hand its alpha to anything: a `color4`
        /// or `vector4` image, or a multi-output one -- `UsdUVTexture` -- whose
        /// `a` or `rgba` output is connected. True when it cannot be told.
        bool readsAlpha = true;
        /// The colour space a colour image's material reads the file as, by
        /// MaterialX's name (`lin_rec709` when it declares nothing); empty
        /// for a data image, which is read without conversion. Compared with
        /// what an OpenEXR file says of itself once the path is bound.
        std::string readAs;
    };

    /// A measured reflectance a material's colour input carries, once it has
    /// been routed through `kSpectralGeomProp`: the table the program bakes in,
    /// and the colour it projects to under D65 for what must stay RGB.
    struct SpectralReflectance {
        hdclaude::TabulatedSpectrum spectrum;
        hdclaude::Vec3 reference;
    };

    struct Result {
        hdclaude::CompiledMaterial material;
        /// Empty when the authored network compiled. Otherwise says why it did
        /// not, in terms a user can act on.
        std::string fallbackReason;
        /// The textures the material samples, in the order the generator
        /// assigned their local indices. The caller loads these and fills in
        /// `material.textureSlots`.
        std::vector<TextureRequest> texturePaths;
        /// The same for the displacement program, which numbers its own
        /// samplers from zero and fills `material.displaceTextureSlots`.
        std::vector<TextureRequest> displacementTexturePaths;
        /// Empty when the network authors no displacement, or says why one it
        /// does author could not be compiled. A displacement that fails is not
        /// a reason to fall back on the whole material: the surface is still
        /// the surface, and the mesh is simply not displaced.
        std::string displacementReason;
        /// What this material compiled from: its network, with node paths
        /// relative to the material and every input value, its texture files
        /// included. Two materials with the same key are the same material --
        /// copies of an asset with its material embedded, or elements sharing
        /// a look -- and the scene shades both with one entry.
        std::string contentKey;
        /// True when this result is an earlier compile of the same *program*:
        /// the same network up to its texture files, which the program does not
        /// contain. Such a material is not generated or compiled at all; it
        /// takes the program and binds its own files (WithTexturePlaceholders).
        bool reused = false;
    };

    /// Compile a Hydra material network.
    ///
    /// When the network has no MaterialX surface terminal, or generation or
    /// compilation fails, the result carries a `fallbackReason` and no
    /// program: the material cannot be used, and the scene shades what binds
    /// it as though nothing did, with its displayColor.
    Result Compile(const HdMaterialNetworkMap& network, const SdfPath& path);

    /// The primvars `network` reads by name, sorted: what its `geompropvalue`,
    /// `UsdPrimvarReader`, `texcoord` and `geomcolor` nodes name, and those
    /// inside the nodegraphs that define its other nodes. The texture
    /// coordinates `st` are not among them; every mesh has those loaded.
    ///
    /// From the network rather than from the compiled program, because the
    /// prims that bind the material load them before it is compiled.
    std::vector<hdclaude::PrimvarRead> PrimvarsRead(
        const HdMaterialNetworkMap& network);

    /// A diffuse material of a given colour, with no authored network behind
    /// it. Used for unbound geometry and as the delegate's fallback.
    /// The one material for unbound geometry: diffuse, coloured by each
    /// placement's displayColor through a `displayColor` geomprop. Compiled
    /// once, where a colour baked into each program would compile a material
    /// per unbound mesh.
    hdclaude::CompiledMaterial CompileDisplayColor(const std::string& name);

    hdclaude::CompiledMaterial CompileDiffuse(const GfVec3f& color,
                                              const std::string& name);

    /// The traversal kernels a published scene's cut-out materials need.
    struct Traversal {
        /// Invalid when no material is cut out, or when the library failed --
        /// in which case `error` says why and every surface is drawn opaque.
        hdclaude::TraversalPrograms programs;
        /// The library's textures, in the order the generator numbered them.
        /// The caller acquires them and fills `programs.textureSlots`.
        std::vector<TextureRequest> textures;
        std::string error;
    };

    /// Generate one opacity library from every material in `materials` that
    /// carries a `cutoutOpacity`, indexed as the scene indexes them, and
    /// compile the `extend` and `shadow` kernels with it.
    ///
    /// Remembers the last set it compiled, so republishing a scene whose
    /// cut-out materials did not change compiles nothing.
    Traversal CompileTraversal(const std::vector<hdclaude::CompiledMaterial>& materials);

    /// True once the MaterialX libraries loaded. Everything fails cleanly if
    /// they did not, rather than crashing on a null document.
    bool Ready() const { return _libraries != nullptr; }

    /// Where to count what compiling costs, by part (MaterialX generations,
    /// glslang runs, SPIR-V cache hits, traversal builds). Null counts nothing.
    void SetStageStats(HdClaudeStageStats* stats) { _stats = stats; }

  private:
    /// MaterialX generation, timed and counted.
    MaterialX::ShaderPtr Generate(MaterialX::ShaderGenerator& generator,
                                  const std::string& name,
                                  MaterialX::ElementPtr element,
                                  MaterialX::GenContext& context);
    /// CompileMaterialSource, counted: a glslang run, or a SPIR-V cache hit.
    hdclaude::GlslCompileResult CompileSource(
        const std::string& source, const hdclaude::GlslCompileOptions& options);

    /// A geometry-reading node inside a node's definition: which it is, and
    /// where the name or index it reads comes from.
    struct DefinitionRead {
        std::string category;
        std::string type;
        /// The interface input that supplies it, or empty when `value` does.
        std::string interfaceName;
        std::string value;
    };
    /// Those of nodedef `identifier`, itself included. Remembered by
    /// identifier: a stage repeats a few dozen node types across thousands of
    /// materials. Caller holds _mutex.
    const std::vector<DefinitionRead>& DefinitionReads(const std::string& identifier,
                                                       int depth = 0);
    std::map<std::string, std::vector<DefinitionRead>> _definitionReads;

    HdClaudeStageStats* _stats = nullptr;

    /// Generate and compile one MaterialX document.
    ///
    /// `resolvedTextures` maps a generated sampler's uniform name to the
    /// resolved asset path Hydra supplied, which is the only place a relative
    /// path can still be anchored.
    hdclaude::CompiledMaterial CompileDocument(
        MaterialX::DocumentPtr document, const std::string& name,
        std::string* error,
        std::vector<TextureRequest>* texturePaths = nullptr,
        const std::map<std::string, std::string>* resolvedTextures = nullptr,
        const SpectralReflectance* spectral = nullptr,
        const std::string& label = std::string());

    /// Generate and compile a document's *displacement* terminal.
    ///
    /// A separate entry point rather than a flag on the one above, because
    /// almost nothing is shared: it generates from the terminal the document
    /// names rather than from `findRenderableElements`, which answers with
    /// surfaces; it joins the displace kernel rather than the shade kernel;
    /// and it has its own texture order, because the two programs each number
    /// their samplers from zero.
    ///
    /// Writes the SPIR-V and the space into `material`, and leaves it
    /// untouched when the document authors no displacement. Returns false, and
    /// says why in `error`, only when a displacement that *was* authored could
    /// not be compiled.
    bool CompileDisplacement(
        MaterialX::DocumentPtr document, const std::string& name,
        hdclaude::CompiledMaterial* material, std::string* error,
        std::vector<TextureRequest>* texturePaths = nullptr,
        const std::map<std::string, std::string>* resolvedTextures = nullptr,
        const std::string& label = std::string());

    /// Serialises generation and compilation.
    ///
    /// Hydra syncs Rprims in parallel, and an unbound mesh compiles its own
    /// displayColor material during Sync, so two threads can be inside this
    /// object at once. Neither MaterialX code generation nor glslang is
    /// thread-safe, and compilation is not on the interactive path, so one
    /// lock is the right trade rather than per-object copies of the generator.
    Result CompileUncached(const HdMaterialNetworkMap& network,
                           const SdfPath& path);

    mutable std::mutex _mutex;
    /// Every network compiled so far, by content key. Held for the delegate's
    /// lifetime: a key names exactly what was compiled, so an entry cannot go
    /// stale, and a material switched away from and back to costs nothing.
    std::map<std::string, Result> _compiled;
    /// Programs being compiled now, by the same key: a second material with
    /// the same program waits for the first rather than compiling it again,
    /// which matters once materials compile in parallel -- a scene's repeats
    /// arrive together.
    std::map<std::string, std::shared_future<Result>> _inFlight;
    std::string _shadeKernel;
    std::string _displaceKernel;
    std::string _extendKernel;
    std::string _shadowKernel;
    /// The last CompileTraversal, by the material indices and opacities it was
    /// compiled from.
    std::string _traversalKey;
    Traversal _traversal;
    hdclaude::GlslCompiler _compiler;
    MaterialX::FileSearchPath _sourceSearchPath;
    MaterialX::DocumentPtr _libraries;
};

PXR_NAMESPACE_CLOSE_SCOPE
