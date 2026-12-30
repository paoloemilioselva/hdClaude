#include "material_compiler.h"

#include "hdclaude/core/environment.h"
#include "hdclaude/core/hash.h"

#include "exr_image.h"
#include "stage_stats.h"
#include "trace.h"

#include "hdclaude/materialx/pathtracer_generator.h"

#include <MaterialXGenShader/GenContext.h>
#include <MaterialXGenShader/HwShaderGenerator.h>
#include <MaterialXGenShader/GenOptions.h>
#include <MaterialXGenShader/Shader.h>
#include <MaterialXGenShader/Util.h>
#include <MaterialXFormat/XmlIo.h>

#include "pxr/base/gf/vec3f.h"
#include "pxr/base/plug/plugin.h"
#include "pxr/base/plug/registry.h"
#include "pxr/usd/ar/resolver.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/tf/getenv.h"
#include "pxr/base/tf/stringUtils.h"
#include "pxr/base/vt/array.h"
#include "pxr/usd/sdf/assetPath.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/hdMtlx/hdMtlx.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <fstream>
#include <stdexcept>
#include <utility>

PXR_NAMESPACE_OPEN_SCOPE

namespace mx = MaterialX;

namespace {

/// The compiler lock this thread holds while it generates, so CompileSource
/// can let it go for the length of glslang's compile and take it back. Set by
/// a CompileLockScope; null when the caller holds the lock some other way,
/// and the compile then runs under it, as everything did before.
thread_local std::unique_lock<std::mutex>* t_compileLock = nullptr;

/// Names a held unique_lock as this thread's compiler lock for a scope.
class CompileLockScope {
  public:
    explicit CompileLockScope(std::unique_lock<std::mutex>* lock)
        : _previous(t_compileLock)
    {
        t_compileLock = lock;
    }
    ~CompileLockScope() { t_compileLock = _previous; }
    CompileLockScope(const CompileLockScope&) = delete;
    CompileLockScope& operator=(const CompileLockScope&) = delete;

  private:
    std::unique_lock<std::mutex>* _previous;
};


/// Where hdClaude's own MaterialX tree (the genglsl_pt target) lives at run
/// time: the plugin resource directory, so an installed hdClaude is
/// self-contained, else the build-tree source directory compiled in.
///
/// Never only the compiled-in one. That names the machine the plugin was built
/// on, and anywhere else the genglsl_pt implementations are silently missing,
/// so every material fails to find one.
mx::FilePath ResolveMtlxLibraryDirectory()
{
    if (PlugPluginPtr plugin =
            PlugRegistry::GetInstance().GetPluginWithName("hdClaude")) {
        const std::filesystem::path resources =
            std::filesystem::path(plugin->GetResourcePath()) / "mtlx";
        std::error_code code;
        if (std::filesystem::exists(resources / "targets" / "genglsl_pt.mtlx",
                                    code)) {
            return mx::FilePath(resources.string());
        }
    }
    return mx::FilePath(HDCLAUDE_MTLX_LIBRARY_DIR);
}

/// What a material network compiles from, as a hex digest.
///
/// Everything that reaches the generated program: every node's type and
/// inputs, every connection, the primvars, the terminals and the network's
/// config. Node paths are taken relative to the material, so the same network
/// under `/elementA/mtl` and `/elementB/mtl` keys the same -- that is the whole
/// point -- while anything that differs in content does not.
///
/// An asset path keys on where it *resolves*. Copies of an asset that name
/// their textures relatively author identical paths that may resolve to
/// different files, and those must not share a program's texture bindings.
/// Other values key on both their text and their exact hash, so two floats
/// that print alike but differ still key apart.
std::string NetworkContentKey(const HdMaterialNetworkMap& networkMap,
                              const SdfPath& material)
{
    hdclaude::Sha256Builder hash;
    const auto relative = [&](const SdfPath& path) {
        return path.MakeRelativePath(material).GetString();
    };
    const auto asset = [&](const SdfAssetPath& path) {
        const std::string& resolved = path.GetResolvedPath();
        hash.Field(resolved.empty() ? path.GetAssetPath() : resolved);
    };
    const auto value = [&](const VtValue& held) {
        hash.Field(held.GetTypeName());
        if (held.IsHolding<SdfAssetPath>()) {
            asset(held.UncheckedGet<SdfAssetPath>());
            return;
        }
        if (held.IsHolding<VtArray<SdfAssetPath>>()) {
            for (const SdfAssetPath& path :
                 held.UncheckedGet<VtArray<SdfAssetPath>>()) {
                asset(path);
            }
            return;
        }
        hash.Field(TfStringify(held));
        hash.Value(static_cast<std::uint64_t>(held.GetHash()));
    };

    for (const auto& [type, network] : networkMap.map) {
        hash.Field(type.GetString());
        hash.Value(static_cast<std::uint64_t>(network.nodes.size()));
        for (const HdMaterialNode& node : network.nodes) {
            hash.Field(relative(node.path));
            hash.Field(node.identifier.GetString());
            hash.Value(static_cast<std::uint64_t>(node.parameters.size()));
            for (const auto& [name, parameter] : node.parameters) {
                hash.Field(name.GetString());
                value(parameter);
            }
        }
        hash.Value(static_cast<std::uint64_t>(network.relationships.size()));
        for (const HdMaterialRelationship& connection : network.relationships) {
            hash.Field(relative(connection.inputId));
            hash.Field(connection.inputName.GetString());
            hash.Field(relative(connection.outputId));
            hash.Field(connection.outputName.GetString());
        }
        hash.Value(static_cast<std::uint64_t>(network.primvars.size()));
        for (const TfToken& primvar : network.primvars) {
            hash.Field(primvar.GetString());
        }
    }
    hash.Value(static_cast<std::uint64_t>(networkMap.terminals.size()));
    for (const SdfPath& terminal : networkMap.terminals) {
        hash.Field(relative(terminal));
    }
    hash.Value(static_cast<std::uint64_t>(networkMap.config.size()));
    for (const auto& [name, setting] : networkMap.config) {
        hash.Field(name);
        value(setting);
    }
    return hdclaude::ToHex(hash.Finish());
}

// --- One program for every material that differs only in its texture files --
//
// A generated program does not contain its texture paths. An image is a handle
// into the material's own slots, numbered in the order the generator met the
// images (pathtracer_generator.cpp), and the files behind the slots are bound
// on the host. So materials whose networks differ only in which files they name
// -- a set of cards, one atlas each; a shader ball in four finishes -- generate
// byte-identical code, and generating it again for each is pure cost: about
// half a second of MaterialX a material.
//
// Each such material is compiled from its network with every file replaced by a
// numbered placeholder, and the program is keyed on *that* network. Identical
// code is then the same key by construction rather than by inspection, and
// each material binds its own files to the placeholders afterwards
// (BindTextureFiles).
//
// Two kinds of file stay as they are, because they do change the code. An
// empty one: an image with no file returns its default, which the generator
// writes into the handle. And a `<UDIM>` set, whose tiles the generator lays out
// in the program's tile table.

constexpr char kTexturePlaceholder[] = "hdclaude:texture:";

/// `networkMap` with each texture file replaced by `hdclaude:texture:<k>:`, and
/// the files in `files`, in placeholder order.
HdMaterialNetworkMap WithTexturePlaceholders(const HdMaterialNetworkMap& networkMap,
                                             std::vector<std::string>* files)
{
    HdMaterialNetworkMap program = networkMap;
    for (auto& [type, network] : program.map) {
        for (HdMaterialNode& node : network.nodes) {
            for (auto& [name, value] : node.parameters) {
                if (!value.IsHolding<SdfAssetPath>()) {
                    continue;
                }
                const SdfAssetPath& asset = value.UncheckedGet<SdfAssetPath>();
                if (asset.GetAssetPath().empty() ||
                    asset.GetAssetPath().find("<UDIM>") != std::string::npos) {
                    continue;
                }
                // The file as the uncompiled path would have used it: resolved
                // when USD resolved it, else as authored (ResolvedTexturePaths).
                const std::string& resolved = asset.GetResolvedPath();
                files->push_back(resolved.empty() ? asset.GetAssetPath() : resolved);
                value = VtValue(SdfAssetPath(kTexturePlaceholder +
                                             std::to_string(files->size() - 1) + ":"));
            }
        }
    }
    return program;
}

/// `text` with every placeholder replaced by its file, XML-escaped when the
/// text is a MaterialX document (a cut-out opacity, a volume).
std::string BindTextureFiles(const std::string& text,
                             const std::vector<std::string>& files, bool xml)
{
    static const std::string kToken = kTexturePlaceholder;
    if (files.empty() || text.find(kToken) == std::string::npos) {
        return text;
    }
    const auto escape = [](const std::string& path) {
        std::string out;
        out.reserve(path.size());
        for (const char c : path) {
            switch (c) {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += "&quot;"; break;
                case '\'': out += "&apos;"; break;
                default: out += c; break;
            }
        }
        return out;
    };
    std::string bound;
    bound.reserve(text.size());
    std::size_t at = 0;
    while (true) {
        const std::size_t found = text.find(kToken, at);
        if (found == std::string::npos) {
            bound.append(text, at, std::string::npos);
            break;
        }
        bound.append(text, at, found - at);
        const std::size_t digits = found + kToken.size();
        const std::size_t end = text.find(':', digits);
        std::size_t index = files.size();
        if (end != std::string::npos && end > digits) {
            try {
                index = std::stoul(text.substr(digits, end - digits));
            } catch (const std::exception&) {
                index = files.size();
            }
        }
        if (index >= files.size()) {
            // Not one of this material's placeholders. Kept as it is; it then
            // fails to load and shows the missing-texture colour.
            bound.append(kToken);
            at = digits;
            continue;
        }
        bound += xml ? escape(files[index]) : files[index];
        at = end + 1;
    }
    return bound;
}

void ReportFileColorSpaceMismatch(const std::string& assetPath,
                                  const std::string& readAs);

/// A compiled program given one material's files.
HdClaudeMaterialCompiler::Result BindTextureFiles(
    HdClaudeMaterialCompiler::Result result, const std::vector<std::string>& files)
{
    if (files.empty()) {
        return result;
    }
    for (auto* requests : {&result.texturePaths, &result.displacementTexturePaths}) {
        for (HdClaudeMaterialCompiler::TextureRequest& request : *requests) {
            request.path = BindTextureFiles(request.path, files, /*xml=*/false);
            // Against the file the loader will read, now that the path is the
            // real one rather than the program's placeholder.
            ReportFileColorSpaceMismatch(request.path, request.readAs);
        }
    }
    result.material.cutoutOpacity =
        BindTextureFiles(result.material.cutoutOpacity, files, /*xml=*/true);
    result.material.volume =
        BindTextureFiles(result.material.volume, files, /*xml=*/true);
    return result;
}

/// Compile a generated material, with its kernel, through the process-wide
/// SPIR-V cache.
///
/// The source is the whole translation unit -- MaterialX resolves its includes
/// during generation and the kernel's are inlined when it is loaded -- so it
/// keys the entry completely; the generator's identity and the material ABI
/// revision go in beside it, so a new MaterialX or a changed contract cannot be
/// served an old module.
hdclaude::GlslCompileResult CompileMaterialSource(
    const hdclaude::GlslCompiler& compiler, const std::string& source,
    const hdclaude::GlslCompileOptions& options)
{
    hdclaude::ShaderCacheKey key;
    key.generatorTarget = "genglsl_pt";
    key.generatorVersion = mx::getVersionString();
    key.abiVersion = hdclaude::kMaterialAbiVersion;
    return compiler.CompileCached(source, options, hdclaude::ProcessShaderCache(),
                                  key);
}

/// Node types hdClaude shades through MaterialX.
///
/// A terminal outside this set is not a MaterialX surface and is reported
/// rather than translated.
///
/// `UsdPreviewSurface` belongs here, which is not the exception it looks like.
/// MaterialX declares `ND_UsdPreviewSurface_surfaceshader` and implements it as
/// a *nodegraph* of ordinary MaterialX nodes, so a USD-native material is
/// generated and executed by the same path as every other one -- no extractor,
/// no surface-model special case, no third approximated state
/// (docs/architecture.md 1.1). Refusing it and shading `displayColor` instead
/// was not fidelity; it was leaving MaterialX's own translation unused, and it
/// cost every material in a USD-authored asset. Intel Sponza has 137 of them.
bool IsMaterialXSurface(const TfToken& nodeType)
{
    static const TfToken kNdPrefix("ND_");
    const std::string& name = nodeType.GetString();
    return name.rfind(kNdPrefix.GetString(), 0) == 0 ||
           name == "standard_surface" || name == "open_pbr_surface" ||
           name == "surface" || name == "gltf_pbr" ||
           name == "UsdPreviewSurface" ||
           name == "UsdPreviewSurface_to_MaterialX";
}

/// The asset path behind a generated texture uniform.
///
/// The generator names its samplers after the MaterialX node and input they
/// came from -- `mtlximage1_file` for the `file` input of node `mtlximage1` --
/// so the document is searched for the input whose variable name the generator
/// used. Going back to the document rather than trusting the uniform's baked
/// default matters because hdMtlx resolves asset paths as it builds it.
/// Resolved asset paths, keyed by the uniform name the generator will produce.
///
/// hdMtlx writes the *authored* asset path into the document -- it calls
/// SdfAssetPath::GetAssetPath -- so a relative path stays relative and no
/// resolver can anchor it afterwards. The Hydra network is where the resolved
/// path lives, because USD resolved it against the layer that authored it.
///
/// The join is not a guess: hdMtlx names a MaterialX node
/// HdMtlxCreateNameFromPath(hdNodePath), which is the path's last element, and
/// MaterialX names a sampler uniform after its node and input. Both halves are
/// public API, so this reproduces the name rather than pattern-matching it.
/// The asset path a `dot` or `constant` routes to a downstream input, or empty.
///
/// The network side of hdclaude::FilenameSource: the nodes MaterialX elides
/// during generation, followed to the one that holds the path, which USD has
/// resolved against the layer that authored it.
std::string RoutedAssetPath(const HdMaterialNetwork2& network, SdfPath nodePath)
{
    static const std::map<TfToken, TfToken> kRouting = {
        {TfToken("ND_dot_filename"), TfToken("in")},
        {TfToken("ND_constant_filename"), TfToken("value")},
    };

    // Bounded rather than recursive, as FilenameSource is.
    for (int hop = 0; hop < 64; ++hop) {
        const auto node = network.nodes.find(nodePath);
        if (node == network.nodes.end()) {
            return std::string();
        }
        const auto routing = kRouting.find(node->second.nodeTypeId);
        if (routing == kRouting.end()) {
            return std::string();
        }
        const auto connection =
            node->second.inputConnections.find(routing->second);
        if (connection != node->second.inputConnections.end() &&
            connection->second.size() == 1) {
            nodePath = connection->second.front().upstreamNode;
            continue;
        }
        const auto parameter = node->second.parameters.find(routing->second);
        if (parameter == node->second.parameters.end() ||
            !parameter->second.IsHolding<SdfAssetPath>()) {
            return std::string();
        }
        const SdfAssetPath& asset =
            parameter->second.UncheckedGet<SdfAssetPath>();
        std::string path = asset.GetResolvedPath();
        return path.empty() ? asset.GetAssetPath() : path;
    }
    return std::string();
}

std::map<std::string, std::string> ResolvedTexturePaths(
    const HdMaterialNetwork2& network, const HdMtlxTexturePrimvarData& mxHdData)
{
    std::map<std::string, std::string> resolved;
    for (const SdfPath& texturePath : mxHdData.hdTextureNodes) {
        const auto node = network.nodes.find(texturePath);
        if (node == network.nodes.end()) {
            continue;
        }
        const std::string mxNodeName = HdMtlxCreateNameFromPath(texturePath);
        for (const auto& [parameter, value] : node->second.parameters) {
            if (!value.IsHolding<SdfAssetPath>()) {
                continue;
            }
            const SdfAssetPath& asset = value.UncheckedGet<SdfAssetPath>();
            std::string path = asset.GetResolvedPath();
            if (path.empty()) {
                path = asset.GetAssetPath();
            }
            resolved[mx::createValidName(mxNodeName + "_" +
                                         parameter.GetString())] = path;
        }
    }

    // An image whose `file` is connected holds no path of its own; a `dot` or
    // a `constant` upstream does. MaterialX elides those and names the sampler
    // after the image, so the path is recorded under the image's name. Every
    // node is visited rather than only hdTextureNodes, since what makes an
    // input routed is the node upstream of it, not the node it is on.
    for (const auto& [nodePath, node] : network.nodes) {
        for (const auto& [input, connections] : node.inputConnections) {
            if (connections.size() != 1) {
                continue;
            }
            std::string path =
                RoutedAssetPath(network, connections.front().upstreamNode);
            if (path.empty()) {
                continue;
            }
            resolved.emplace(
                mx::createValidName(HdMtlxCreateNameFromPath(nodePath) + "_" +
                                    input.GetString()),
                std::move(path));
        }
    }
    return resolved;
}

/// How the bytes behind an <image> node are to be read.
///
/// The decision is `hdclaude::DecideImageColorSpace`'s, shared with the
/// generator so that what the sampler decodes and what MaterialX converts
/// afterwards cannot disagree: an sRGB curve is decoded here, before filtering,
/// and every other declared space is read raw and converted by MaterialX.
HdClaudeTextureColorSpace ImageColorSpace(const mx::NodePtr& node,
                                          const mx::InputPtr& fileInput)
{
    const std::string& type = node->getType();
    const bool colour =
        type == "color3" || type == "color4" || type == "multioutput";
    switch (hdclaude::DecideImageColorSpace(
                hdclaude::AuthoredImageColorSpace(node, fileInput), colour)
                .decode) {
        case hdclaude::ImageDecode::Srgb: return HdClaudeTextureColorSpace::Srgb;
        case hdclaude::ImageDecode::Raw:  return HdClaudeTextureColorSpace::Raw;
        case hdclaude::ImageDecode::Auto: break;
    }
    return HdClaudeTextureColorSpace::Auto;
}

/// The UDIM tiles a `<UDIM>` path actually has, in ascending order.
///
/// Asked of the asset resolver rather than assumed, over the 10x10 grid UDIM
/// defines. A set is not required to be contiguous or to start at 1001 -- ALab's
/// turntable ships 1001 to 1007 and then 1013, and the OpenPBR playground's
/// tools start at 1003 -- so the only way to know is to ask for each of the
/// hundred.
///
/// Returns empty for a path with no `<UDIM>` token, which is every ordinary
/// texture, and for a set whose every tile is missing; the caller then treats
/// the path as a single image and the loader reports it if it cannot be read.
std::vector<int> ResolveUdimTiles(const std::string& assetPath)
{
    static const std::string kToken = "<UDIM>";
    const std::size_t token = assetPath.find(kToken);
    if (token == std::string::npos) {
        return {};
    }

    std::vector<int> tiles;
    for (int tile = 1001; tile <= 1100; ++tile) {
        std::string candidate = assetPath;
        candidate.replace(token, kToken.size(), std::to_string(tile));
        if (ArGetResolver().Resolve(candidate)) {
            tiles.push_back(tile);
        }
    }
    return tiles;
}

/// One entry of `path` with `<UDIM>` replaced by `tile`.
std::string SubstituteUdimTile(const std::string& path, int tile)
{
    static const std::string kToken = "<UDIM>";
    const std::size_t token = path.find(kToken);
    if (token == std::string::npos || tile <= 0) {
        return path;
    }
    std::string substituted = path;
    substituted.replace(token, kToken.size(), std::to_string(tile));
    return substituted;
}

/// Whether an image node's alpha can reach anything. A single-output image
/// returns its own type, so only a four-component one carries alpha; a
/// multi-output one carries it only where an input connects to an output that
/// includes it. Anything else is assumed to, which costs only the compression
/// of that image.
bool ImageReadsAlpha(const mx::DocumentPtr& document, const mx::NodePtr& node)
{
    const std::string& type = node->getType();
    if (type == "float" || type == "color3" || type == "vector3" ||
        type == "vector2" || type == "integer" || type == "boolean") {
        return false;
    }
    if (type != "multioutput") {
        return true;
    }
    const mx::ElementPtr scope = node->getParent();
    for (const mx::ElementPtr& element : document->traverseTree()) {
        const mx::InputPtr input = element ? element->asA<mx::Input>() : nullptr;
        if (!input || input->getNodeName() != node->getName()) {
            continue;
        }
        // The same name in another graph is another node.
        const mx::ElementPtr consumer = input->getParent();
        if (!consumer || consumer->getParent() != scope) {
            continue;
        }
        const std::string& output = input->getOutputString();
        if (output.empty() || output.find('a') != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// Say so when an OpenEXR file names its own colour space and a colour image
/// reads it as another.
///
/// An EXR written by OpenImageIO records its colour space in a
/// `colorInteropID` attribute, under the Color Interop Forum's names. The
/// material is the authority -- it is what the generated code converts from
/// -- so nothing is overridden; but a disagreement is either the material or
/// the file being wrong, and it is reported once per texture and declaration
/// to be fixed in the scene. Data images are left alone: MaterialX reads a
/// `float` or `vector` image without converting it, whatever the file says.
void ReportFileColorSpaceMismatch(const std::string& assetPath,
                                  const std::string& readAs)
{
    if (readAs.empty() || assetPath.empty() ||
        assetPath.find("<UDIM>") != std::string::npos) {
        return;
    }
    const ArResolvedPath resolved = ArGetResolver().Resolve(assetPath);
    if (!resolved) {
        return;
    }

    static std::mutex mutex;
    static std::map<std::string, std::string> fileSpaces;
    static std::set<std::string> reported;
    std::string fileSpace;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = fileSpaces.find(resolved.GetPathString());
        if (found != fileSpaces.end()) {
            fileSpace = found->second;
        } else {
            fileSpace = hdclaude::MaterialXColorSpaceName(
                HdClaudeExrColorInteropId(resolved.GetPathString()));
            fileSpaces.emplace(resolved.GetPathString(), fileSpace);
        }
    }
    if (fileSpace.empty() || fileSpace == readAs) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (reported.insert(resolved.GetPathString() + "\n" + readAs).second) {
        TF_WARN("hdClaude: '%s' says it is %s (its OpenEXR colorInteropID), but "
                "its material reads it as %s; it is shaded as the material says",
                assetPath.c_str(), fileSpace.c_str(), readAs.c_str());
    }
}

/// What a colour image's material reads its file as, by MaterialX's name;
/// empty for a data image.
std::string ImageReadAs(const mx::NodePtr& node, const mx::InputPtr& file)
{
    const std::string& type = node->getType();
    if (type != "color3" && type != "color4" && type != "multioutput") {
        return std::string();
    }
    const std::string authored = hdclaude::AuthoredImageColorSpace(node, file);
    // An sRGB curve is decoded by the sampler, so what the file is read as is
    // the encoded space it declared.
    if (hdclaude::DecideImageColorSpace(authored, true).decode ==
        hdclaude::ImageDecode::Srgb) {
        const std::string read = hdclaude::MaterialXColorSpaceName(authored);
        return read == "sRGB" ? std::string("srgb_texture") : read;
    }
    // Otherwise it is the space MaterialX converts from, which
    // PrepareColorManagement has settled on the input by now: linear Rec.709
    // for one that declared nothing, `raw`, or a name MaterialX does not know.
    const std::string converted = file->getColorSpace();
    return converted.empty() ? std::string("lin_rec709") : converted;
}

HdClaudeMaterialCompiler::TextureRequest ResolveTexturePath(
    const mx::DocumentPtr& document, const std::string& uniformName)
{
    // The whole tree, not just the document's own children: hdMtlx wraps a
    // material's pattern nodes in a nodegraph, so every <image> in a real
    // asset is a grandchild rather than a child.
    for (const mx::ElementPtr& element : document->traverseTree()) {
        mx::NodePtr node = element ? element->asA<mx::Node>() : nullptr;
        if (!node) {
            continue;
        }
        for (const mx::InputPtr& input : node->getInputs()) {
            if (input->getType() != "filename") {
                continue;
            }
            // MaterialX builds the uniform name by joining the node and input
            // names with an underscore, after replacing characters GLSL cannot
            // take. Comparing on that join is what ties the two together.
            const std::string candidate =
                mx::createValidName(node->getName() + "_" + input->getName());
            if (candidate == uniformName) {
                HdClaudeMaterialCompiler::TextureRequest request;
                // Through any `dot` in between, as the generator went through
                // it when it named this sampler after the image.
                if (const mx::InputPtr source = hdclaude::FilenameSource(input)) {
                    request.path = source->getResolvedValueString();
                }
                request.colorSpace = ImageColorSpace(node, input);
                request.readsAlpha = ImageReadsAlpha(document, node);
                request.readAs = ImageReadAs(node, input);
                return request;
            }
        }
    }
    return HdClaudeMaterialCompiler::TextureRequest();
}

/// The MaterialX nodedef behind a USD-native shader node type.
///
/// `HdMtlxCreateMtlxDocumentFromHdNetwork` looks a node's type up as a
/// MaterialX nodedef name, which is what a MaterialX-authored network already
/// carries. A USD-native one carries USD's own names -- `UsdPreviewSurface`,
/// `UsdUVTexture` -- and hdMtlx cannot map them, so it emits nodes with no
/// category and no definition and generation fails on the first of them.
///
/// MaterialX declares every one of these itself, with the same input names, so
/// this is a rename and nothing more: the shading is still MaterialX's, built
/// from its own `IMP_UsdPreviewSurface_surfaceshader` nodegraph. Anything not
/// in this table keeps its type and is reported if it cannot be generated.
const std::map<TfToken, TfToken>& UsdNodeTypeTranslations()
{
    static const std::map<TfToken, TfToken> kTranslations = {
        {TfToken("UsdPreviewSurface"), TfToken("ND_UsdPreviewSurface_surfaceshader")},
        {TfToken("UsdUVTexture"), TfToken("ND_UsdUVTexture")},
        {TfToken("UsdTransform2d"), TfToken("ND_UsdTransform2d")},
        {TfToken("UsdPrimvarReader_float"), TfToken("ND_UsdPrimvarReader_float")},
        {TfToken("UsdPrimvarReader_float2"), TfToken("ND_UsdPrimvarReader_vector2")},
        {TfToken("UsdPrimvarReader_float3"), TfToken("ND_UsdPrimvarReader_vector3")},
        {TfToken("UsdPrimvarReader_float4"), TfToken("ND_UsdPrimvarReader_vector4")},
        {TfToken("UsdPrimvarReader_normal"), TfToken("ND_UsdPrimvarReader_vector3")},
        {TfToken("UsdPrimvarReader_point"), TfToken("ND_UsdPrimvarReader_vector3")},
        {TfToken("UsdPrimvarReader_vector"), TfToken("ND_UsdPrimvarReader_vector3")},
        {TfToken("UsdPrimvarReader_int"), TfToken("ND_UsdPrimvarReader_integer")},
        {TfToken("UsdPrimvarReader_string"), TfToken("ND_UsdPrimvarReader_string")},
        {TfToken("UsdPrimvarReader_matrix"), TfToken("ND_UsdPrimvarReader_matrix44")},
    };
    return kTranslations;
}

/// Rewrite a network's USD-native node types into their MaterialX nodedefs.
///
/// The network is copied rather than edited: it belongs to the caller, and a
/// material that cannot be translated must be reported against what the stage
/// actually authored.
HdMaterialNetwork2 TranslateUsdNodeTypes(const HdMaterialNetwork2& network)
{
    HdMaterialNetwork2 translated = network;
    for (auto& [path, node] : translated.nodes) {
        const auto found = UsdNodeTypeTranslations().find(node.nodeTypeId);
        if (found == UsdNodeTypeTranslations().end()) {
            continue;
        }
        node.nodeTypeId = found->second;

        // The wrap modes are spelled differently on the two sides. USD says
        // `repeat` and MaterialX's enum says `periodic`, and a value outside
        // the enum stops generation for the whole material -- which for a
        // textured asset is every material in it. `useMetadata` asks the image
        // file what to do, which hdClaude cannot answer, so it takes the
        // MaterialX default rather than refusing the material over it.
        if (node.nodeTypeId != TfToken("ND_UsdUVTexture")) {
            continue;
        }
        for (const TfToken& wrap : {TfToken("wrapS"), TfToken("wrapT")}) {
            const auto parameter = node.parameters.find(wrap);
            if (parameter == node.parameters.end()) {
                continue;
            }
            std::string value;
            if (parameter->second.IsHolding<TfToken>()) {
                value = parameter->second.UncheckedGet<TfToken>().GetString();
            } else if (parameter->second.IsHolding<std::string>()) {
                value = parameter->second.UncheckedGet<std::string>();
            } else {
                continue;
            }
            if (value == "repeat" || value == "useMetadata") {
                parameter->second = VtValue(std::string("periodic"));
            } else {
                parameter->second = VtValue(value);
            }
        }
    }
    return translated;
}

/// Give the connections USD's preview nodes make between a colour and a vector
/// the `convert` that MaterialX needs there.
///
/// The UsdPreviewSurface specification wires a texture's `float3 outputs:rgb`
/// into `color3f inputs:diffuseColor` and into `normal3f inputs:normal`, and a
/// `UsdPrimvarReader_float3` is how it has a colour primvar read: in USD the
/// three are one type in different roles. MaterialX's definitions of the same
/// nodes give a texture's `rgb` as `color3`, a reader's result as `vector3` and
/// `normal` as `vector3`, and its specification connects only equal types, so
/// the wiring one of them prescribes the other cannot express.
///
/// Between USD's own nodes and no others. In a graph of MaterialX's nodes the
/// same connection is a mistake by the only specification it is written to, and
/// PruneUndeclaredInputs reports it.
void ConvertUsdRoles(const mx::DocumentPtr& document)
{
    const auto isUsd = [](const mx::NodePtr& node) {
        return node && node->getCategory().rfind("Usd", 0) == 0;
    };
    struct Connection {
        mx::NodePtr node;
        mx::InputPtr input;
        std::string declared;
    };
    std::vector<Connection> connections;
    for (const mx::ElementPtr& element : document->traverseTree()) {
        const mx::NodePtr node = element ? element->asA<mx::Node>() : nullptr;
        if (!isUsd(node)) {
            continue;
        }
        for (const mx::InputPtr& input : node->getInputs()) {
            mx::NodePtr source = input->getConnectedNode();
            if (const mx::OutputPtr output = input->getConnectedOutput();
                !source && output) {
                source = output->getConnectedNode();
            }
            if (!isUsd(source)) {
                continue;
            }
            // By category and type: the usual lookup fails because of the very
            // mismatch this is here for.
            for (const mx::NodeDefPtr& candidate :
                 document->getMatchingNodeDefs(node->getCategory())) {
                const mx::InputPtr declared =
                    candidate->getType() == node->getType()
                        ? candidate->getActiveInput(input->getName())
                        : nullptr;
                if (!declared) {
                    continue;
                }
                const std::string& from = input->getType();
                const std::string& to = declared->getType();
                if ((from == "color3" && to == "vector3") ||
                    (from == "vector3" && to == "color3")) {
                    connections.push_back({node, input, to});
                }
                break;
            }
        }
    }

    for (const Connection& connection : connections) {
        const mx::InputPtr& input = connection.input;
        const mx::GraphElementPtr graph =
            connection.node->getParent()->asA<mx::GraphElement>();
        if (!graph) {
            continue;
        }
        const mx::NodePtr convert = graph->addNode(
            "convert",
            graph->createValidChildName(connection.node->getName() + "_" +
                                        input->getName() + "_role"),
            connection.declared);
        convert->setNodeDefString("ND_convert_" + input->getType() + "_" +
                                  connection.declared);
        const mx::InputPtr in = convert->addInput("in", input->getType());
        for (const std::string& attribute :
             {mx::PortElement::NODE_NAME_ATTRIBUTE,
              mx::PortElement::NODE_GRAPH_ATTRIBUTE,
              mx::PortElement::OUTPUT_ATTRIBUTE}) {
            if (input->hasAttribute(attribute)) {
                in->setAttribute(attribute, input->getAttribute(attribute));
                input->removeAttribute(attribute);
            }
        }
        input->setType(connection.declared);
        input->setNodeName(convert->getName());
    }
}

/// Turn `UsdPrimvarReader` nodes into the `geompropvalue` nodes they wrap.
///
/// MaterialX implements `ND_UsdPrimvarReader_*` as a nodegraph containing a
/// `geompropvalue` whose `geomprop` input is connected to the graph's
/// `varname` interface. The GLSL implementation of `geompropvalue` reads that
/// input's *value* to know which primvar to declare, and an interface
/// connection is not a value, so generation stops with
///
///     No 'geomprop' parameter found on geompropvalue node 'primvar'.
///     Don't know what property to bind
///
/// which is one node costing a whole scene -- Collective Project 001 in this
/// gallery. The node is rewritten in place rather than replaced, so every
/// connection into and out of it survives untouched.
void ResolvePrimvarReaders(const mx::DocumentPtr& document, const std::string& name)
{
    std::vector<mx::NodePtr> readers;
    for (const mx::ElementPtr& element : document->traverseTree()) {
        mx::NodePtr node = element ? element->asA<mx::Node>() : nullptr;
        if (node && node->getCategory() == "UsdPrimvarReader") {
            readers.push_back(node);
        }
    }

    for (const mx::NodePtr& node : readers) {
        const mx::InputPtr varname = node->getInput("varname");
        const std::string primvar = varname ? varname->getValueString() : "";
        if (primvar.empty()) {
            TF_WARN(
                "hdClaude: material %s: '%s' reads a primvar it does not name; "
                "it is left alone and will fail to generate",
                name.c_str(), node->getName().c_str());
            continue;
        }

        const std::string type = node->getType();
        node->setCategory("geompropvalue");
        node->setNodeDefString("ND_geompropvalue_" + type);
        node->removeInput("varname");

        if (const mx::InputPtr geomprop = node->addInput("geomprop", "string")) {
            geomprop->setValueString(primvar);
        }
        // `fallback` and `default` are the same input under two names.
        if (const mx::InputPtr fallback = node->getInput("fallback")) {
            const std::string value = fallback->getValueString();
            node->removeInput("fallback");
            if (!value.empty()) {
                if (const mx::InputPtr fallbackValue =
                        node->addInput("default", type)) {
                    fallbackValue->setValueString(value);
                }
            }
        }
    }
}

/// Whether an input is authored exactly as USD's own specification types it,
/// where MaterialX's definition of the same node spells that type differently.
///
/// Only these: USD's shaderDefs declare `UsdUVTexture`'s `fallback`, `scale`
/// and `bias` as `float4` (hdMtlx's `vector4`), and MaterialX's
/// `ND_UsdUVTexture` declares them `color4`. The scene is valid; the two
/// specifications disagree. An input authored *against* USD's specification --
/// `emissiveColor` as `float3` where USD says `color3f` -- is the scene's
/// mistake, and is reported and dropped like any other mismatch.
bool SameTupleUnderUsdSpelling(const mx::NodePtr& node, const std::string& input,
                               const std::string& declared, const std::string& authored)
{
    return node->getCategory() == "UsdUVTexture" &&
           (input == "fallback" || input == "scale" || input == "bias") &&
           declared == "color4" && authored == "vector4";
}

/// What of the libraries hdMtlx looks at for a network: the definitions of its
/// nodes and what those are made of, but not what that is made of in turn. Null
/// when one of the nodes is not in there.
mx::DocumentPtr LibraryOf(const HdMaterialNetwork2& network,
                          const mx::DocumentPtr& libraries)
{
    std::set<std::string> kept;
    for (const auto& [path, node] : network.nodes) {
        mx::NodeDefPtr definition = libraries->getNodeDef(node.nodeTypeId.GetString());
        if (!definition && node.nodeTypeId == "ND_normalmap") {
            // Its name before MaterialX 1.39, which hdMtlx knows too.
            definition = libraries->getNodeDef("ND_normalmap_float");
        }
        if (!definition) {
            return nullptr;
        }
        for (mx::ElementPtr from = definition; from; from = from->getInheritsFrom()) {
            if (!kept.insert(from->getName()).second) {
                break;
            }
        }
        for (const mx::InterfaceElementPtr& made :
             libraries->getMatchingImplementations(definition->getName())) {
            kept.insert(made->getName());
        }
    }

    mx::DocumentPtr part = mx::createDocument();
    for (const std::string& attribute : libraries->getAttributeNames()) {
        part->setAttribute(attribute, libraries->getAttribute(attribute));
    }
    for (const mx::ElementPtr& child : libraries->getChildren()) {
        // An implementation that names a graph is found as that graph.
        const mx::ImplementationPtr made = child->asA<mx::Implementation>();
        if ((!made && !child->isA<mx::NodeDef>() && !child->isA<mx::NodeGraph>()) ||
            kept.count(child->getName()) != 0 ||
            (made && kept.count(made->getNodeDefString()) != 0)) {
            part->addChildOfCategory(child->getCategory(), child->getName())
                ->copyContentFrom(child);
        }
    }
    return part;
}

/// The MaterialX document of a network, with all of the libraries in it.
///
/// hdMtlx copies the libraries it is given into a document, adds the nodes to
/// that one at a time, and looks something up for each. MaterialX looks up in an
/// index of the whole document, made anew after any change: with all of the
/// libraries that was a quarter of a second a node, and four materials of some
/// tens of nodes took over a minute. So it is given what it looks at, and the
/// document gets the rest after that, in the order it would have had: where
/// several definitions would do, the first is taken.
mx::DocumentPtr DocumentFromNetwork(const HdMaterialNetwork2& network,
                                    const HdMaterialNode2& terminal,
                                    const SdfPath& terminalPath,
                                    const SdfPath& materialPath,
                                    const mx::DocumentPtr& libraries,
                                    HdMtlxTexturePrimvarData* data)
{
    if (const mx::DocumentPtr part = LibraryOf(network, libraries)) {
        const mx::DocumentPtr document = HdMtlxCreateMtlxDocumentFromHdNetwork(
            network, terminal, terminalPath, materialPath, part, data);
        if (document) {
            std::vector<std::string> own;
            bool clash = false;
            for (const mx::ElementPtr& child : document->getChildren()) {
                if (!part->getChild(child->getName())) {
                    own.push_back(child->getName());
                    // The libraries have something else by that name, which
                    // would then be missing.
                    clash = clash || libraries->getChild(child->getName());
                }
            }
            if (!clash) {
                document->importLibrary(libraries);
                const auto last = static_cast<int>(document->getChildren().size()) - 1;
                for (const std::string& name : own) {
                    document->setChildIndex(name, last);
                }
                // From the last on, so that what is before each is all there.
                const std::vector<mx::ElementPtr>& all = libraries->getChildren();
                for (std::size_t i = all.size(); i-- > 0;) {
                    if (part->getChild(all[i]->getName())) {
                        document->setChildIndex(all[i]->getName(),
                                                static_cast<int>(i));
                    }
                }
                return document;
            }
        }
        *data = HdMtlxTexturePrimvarData();
    }
    return HdMtlxCreateMtlxDocumentFromHdNetwork(network, terminal, terminalPath,
                                                 materialPath, libraries, data);
}

/// Drop inputs the node's declaration does not have.
///
/// A stage authored against a newer MaterialX than the one hdClaude links
/// carries inputs that do not exist here -- the OpenPBR playground authors
/// `geometry_opacity` on `open_pbr_surface`, which 1.39.3 does not declare.
/// MaterialX then cannot resolve the node's definition at all, and a single
/// unknown input costs the whole material and, because a material that fails
/// to compile is reported rather than approximated, the whole scene.
///
/// Removing the input renders the material as the rest of its authored values
/// say, which is what every other renderer does with an input it does not
/// recognise. Each one is named in a warning: this is a version mismatch worth
/// knowing about, not something to swallow.
void PruneUndeclaredInputs(const mx::DocumentPtr& document, const std::string& name)
{
    for (const mx::ElementPtr& element : document->traverseTree()) {
        mx::NodePtr node = element ? element->asA<mx::Node>() : nullptr;
        if (!node) {
            continue;
        }
        mx::NodeDefPtr definition = node->getNodeDef();
        if (!definition) {
            // The usual lookup fails *because* of the bad input, so the
            // declaration is found by category and output type instead.
            for (const mx::NodeDefPtr& candidate :
                 document->getMatchingNodeDefs(node->getCategory())) {
                if (candidate->getType() == node->getType()) {
                    definition = candidate;
                    break;
                }
            }
        }
        if (!definition) {
            continue;
        }

        std::vector<std::pair<std::string, std::string>> mismatched;
        for (const mx::InputPtr& input : node->getInputs()) {
            const mx::InputPtr declared =
                definition->getActiveInput(input->getName());
            if (!declared) {
                mismatched.emplace_back(input->getName(), "no such input");
            } else if (declared->getType() != input->getType() &&
                       SameTupleUnderUsdSpelling(node, input->getName(),
                                                 declared->getType(),
                                                 input->getType())) {
                // USD's own shader types spell some inputs differently from
                // MaterialX's definitions of them: `UsdUVTexture`'s `scale` and
                // `bias` are `float4` in USD's specification and `color4` in
                // MaterialX's, and hdMtlx carries the USD spelling across as
                // `vector4`. The values are the same four floats, so the input
                // is given MaterialX's type rather than dropped -- dropping it
                // read every UsdPreviewSurface normal map, authored with a
                // scale of 2 and a bias of -1, without its remap.
                HdClaudeTrace("material %s: node '%s' input '%s' authored %s, "
                              "read as MaterialX's %s",
                              name.c_str(), node->getName().c_str(),
                              input->getName().c_str(), input->getType().c_str(),
                              declared->getType().c_str());
                input->setType(declared->getType());
            } else if (declared->getType() != input->getType()) {
                // A renamed *type* is the other half of the same problem: the
                // playground authors `geometry_opacity` as a colour where
                // 1.39.3 declares a float, and a type that disagrees stops the
                // node from resolving just as surely as a name that does not
                // exist.
                mismatched.emplace_back(
                    input->getName(),
                    "declared " + declared->getType() + ", authored " +
                        input->getType());
            }
        }
        for (const auto& [input, reason] : mismatched) {
            TF_WARN(
                "hdClaude: material %s: node '%s' input '%s' does not match "
                "MaterialX %s (%s); it is dropped and the rest of the node is "
                "shaded as authored",
                name.c_str(), node->getName().c_str(), input.c_str(),
                mx::getVersionString().c_str(), reason.c_str());
            node->removeInput(input);
        }
    }
}

// ---------------------------------------------------------------------------
// Measured reflectance (docs/spectral-rendering.md 6)
// ---------------------------------------------------------------------------

/// A measured reflectance a shader node authors on one of its colour inputs:
/// `inputs:hdclaude:spectrum:<input>:wavelengths` and `...:values`.
struct AuthoredSpectralInput {
    SdfPath node;
    std::string input;
    hdclaude::TabulatedSpectrum spectrum;
};

constexpr const char* kSpectrumPrefix = "hdclaude:spectrum:";

/// The floats a parameter holds, from either precision.
std::vector<float> FloatArray(const VtValue& value)
{
    if (value.IsHolding<VtFloatArray>()) {
        const VtFloatArray& floats = value.UncheckedGet<VtFloatArray>();
        return std::vector<float>(floats.begin(), floats.end());
    }
    if (value.IsHolding<VtDoubleArray>()) {
        const VtDoubleArray& doubles = value.UncheckedGet<VtDoubleArray>();
        return std::vector<float>(doubles.begin(), doubles.end());
    }
    return {};
}

/// Takes every `hdclaude:spectrum:*` parameter off the network's nodes and
/// returns the spectra they author.
///
/// Taken off, not only read, because they are hdClaude's own attributes and
/// no MaterialX node declares them: left in, hdMtlx would carry them into the
/// document and `PruneUndeclaredInputs` would report each as a version
/// mismatch, which it is not. A pair that is malformed -- one half missing, a
/// name that is not `<input>:wavelengths` or `<input>:values`, a table that
/// fails validation -- is reported by name and not used.
std::vector<AuthoredSpectralInput> TakeSpectralInputs(HdMaterialNetwork2* network,
                                                      const SdfPath& material)
{
    std::vector<AuthoredSpectralInput> found;
    const std::string prefix = kSpectrumPrefix;
    for (auto& [path, node] : network->nodes) {
        std::map<std::string, std::pair<std::vector<float>, std::vector<float>>> tables;
        std::map<std::string, std::pair<bool, bool>> authored;
        for (auto it = node.parameters.begin(); it != node.parameters.end();) {
            const std::string name = it->first.GetString();
            if (name.rfind(prefix, 0) != 0) {
                ++it;
                continue;
            }
            const std::string rest = name.substr(prefix.size());
            const std::size_t split = rest.rfind(':');
            const std::string input =
                split == std::string::npos ? std::string() : rest.substr(0, split);
            const std::string half =
                split == std::string::npos ? rest : rest.substr(split + 1);
            if (input.empty() || (half != "wavelengths" && half != "values")) {
                TF_WARN("hdClaude: material <%s>: node <%s> authors '%s', which "
                        "is not hdclaude:spectrum:<input>:wavelengths or "
                        ":values; it is ignored",
                        material.GetText(), path.GetText(), name.c_str());
            } else if (half == "wavelengths") {
                tables[input].first = FloatArray(it->second);
                authored[input].first = true;
            } else {
                tables[input].second = FloatArray(it->second);
                authored[input].second = true;
            }
            it = node.parameters.erase(it);
        }
        for (auto& [input, table] : tables) {
            if (!authored[input].first || !authored[input].second) {
                TF_WARN("hdClaude: material <%s>: node <%s> authors only half of "
                        "hdclaude:spectrum:%s -- both :wavelengths and :values "
                        "are needed -- so the input keeps its colour",
                        material.GetText(), path.GetText(), input.c_str());
                continue;
            }
            hdclaude::TabulatedSpectrum spectrum{std::move(table.first),
                                                 std::move(table.second)};
            const std::string invalid =
                hdclaude::ValidateTabulatedSpectrum(spectrum, true);
            if (!invalid.empty()) {
                TF_WARN("hdClaude: material <%s>: node <%s> input '%s': its "
                        "measured reflectance %s, so it is not used and the "
                        "input keeps its colour",
                        material.GetText(), path.GetText(), input.c_str(),
                        invalid.c_str());
                continue;
            }
            found.push_back({path, input, std::move(spectrum)});
        }
    }
    return found;
}

/// The nodes the material itself authors.
///
/// The document also holds every library MaterialX and hdClaude load, as
/// includes, and those are full of implementation graphs whose nodes have
/// ordinary names -- `standard_surface`'s graph has a `mix` called `diffuse`.
/// A library element carries the file it came from; the material's own do
/// not.
std::vector<mx::NodePtr> AuthoredNodes(const mx::DocumentPtr& document)
{
    std::vector<mx::NodePtr> nodes;
    for (const mx::ElementPtr& element : document->traverseTree()) {
        mx::NodePtr node = element ? element->asA<mx::Node>() : nullptr;
        if (node && node->getActiveSourceUri().empty()) {
            nodes.push_back(node);
        }
    }
    return nodes;
}

/// The node an input takes its value from, through a nodegraph output if
/// that is how it is connected.
mx::NodePtr UpstreamNode(const mx::InputPtr& input)
{
    if (mx::NodePtr node = input->getConnectedNode()) {
        return node;
    }
    if (mx::OutputPtr output = input->getConnectedOutput()) {
        return output->getConnectedNode();
    }
    return nullptr;
}

/// Whether a node's response is linear, channel by channel, in one input.
///
/// The closed list of what is admitted, and every entry is a statement about
/// the node's specification rather than about its implementation:
///
/// - The diffuse lobes scale their whole response by `color`.
/// - `multiply`, `add`, `subtract` and `mix`'s `fg`/`bg` are linear in each
///   operand, per channel, for colours and closures alike -- MaterialX
///   defines `mix` of BSDFs as the same weighted sum. `mix`'s *factor* is
///   not admitted: a colour there would weight the two sides by itself.
/// - `layer` is linear in its `base`, which the top attenuates by a factor
///   that does not depend on it. Not in its `top`: the base sees whatever
///   the top does not reflect, which depends on the top's colour.
/// - `surface` passes its `bsdf` through.
/// - `dot` is the identity.
///
/// Anything else -- a conductor, whose response is a nonlinear function of
/// its colour; a dielectric's tint, which layering reads as albedo; an
/// emission, an opacity, a subsurface walk -- is refused, and the material
/// keeps its RGB.
bool LinearIn(const std::string& category, const std::string& input)
{
    static const std::set<std::pair<std::string, std::string>> admitted = {
        {"oren_nayar_diffuse_bsdf", "color"},
        {"burley_diffuse_bsdf", "color"},
        {"translucent_bsdf", "color"},
        {"multiply", "in1"},
        {"multiply", "in2"},
        {"add", "in1"},
        {"add", "in2"},
        {"subtract", "in1"},
        {"subtract", "in2"},
        {"mix", "fg"},
        {"mix", "bg"},
        {"layer", "base"},
        {"surface", "bsdf"},
        {"dot", "in"},
    };
    return admitted.count({category, input}) != 0;
}

/// Whether the material's response is affine in `node`'s input `input`.
///
/// Walks every path from the input to the material and requires each step to
/// be one `LinearIn` admits, with no node reached by two of them -- a product
/// of two terms that both depend on the input is quadratic in it. The walk
/// ends at the `surfacematerial`. On refusal `why` names the step.
bool AffineInInput(const mx::DocumentPtr& document, const mx::NodePtr& node,
                   const std::string& input, std::string* why)
{
    if (!LinearIn(node->getCategory(), input)) {
        *why = "'" + node->getCategory() + "' is not linear in its '" + input +
               "' input";
        return false;
    }

    const std::vector<mx::NodePtr> nodes = AuthoredNodes(document);

    std::set<mx::NodePtr> dependent{node};
    std::vector<mx::NodePtr> frontier{node};
    while (!frontier.empty()) {
        const mx::NodePtr current = frontier.back();
        frontier.pop_back();
        for (const mx::NodePtr& consumer : nodes) {
            std::vector<std::string> fed;
            std::size_t dependentInputs = 0;
            for (const mx::InputPtr& consumerInput : consumer->getInputs()) {
                const mx::NodePtr upstream = UpstreamNode(consumerInput);
                if (upstream == current) {
                    fed.push_back(consumerInput->getName());
                }
                if (upstream && dependent.count(upstream) != 0) {
                    ++dependentInputs;
                }
            }
            if (fed.empty()) {
                continue;
            }
            if (consumer->getCategory() == "surfacematerial") {
                continue;
            }
            for (const std::string& name : fed) {
                if (!LinearIn(consumer->getCategory(), name)) {
                    *why = "it reaches '" + consumer->getName() + "' (" +
                           consumer->getCategory() + ") through '" + name +
                           "', which is not linear in it";
                    return false;
                }
            }
            if (dependentInputs > 1) {
                *why = "it reaches '" + consumer->getName() + "' (" +
                       consumer->getCategory() +
                       ") through more than one input, so the response is not "
                       "linear in it";
                return false;
            }
            if (dependent.insert(consumer).second) {
                frontier.push_back(consumer);
            }
        }
    }
    return true;
}

/// Connects a spectral input to the `geompropvalue` the shade kernel sets.
///
/// Returns false, and says why, when the input cannot carry a spectrum: it
/// does not exist or is not a colour, it is connected to something (a
/// spectrum is a value, and a texture's texels have none), or the response is
/// not affine in it. On success the authored colour, if any, is checked
/// against the colour the spectrum projects to under D65, and a disagreement
/// is reported -- the spectrum is what is rendered, and the colour is the
/// portable statement of it that every other renderer reads, so the two
/// should say the same thing.
bool RouteSpectralInput(const mx::DocumentPtr& document,
                        const AuthoredSpectralInput& spectral,
                        const hdclaude::Vec3& reference, const std::string& name,
                        std::string* why)
{
    const std::string nodeName = spectral.node.GetName();
    mx::NodePtr node;
    for (const mx::NodePtr& candidate : AuthoredNodes(document)) {
        if (candidate->getName() == nodeName) {
            node = candidate;
            break;
        }
    }
    if (!node) {
        *why = "the node is not part of the surface's graph";
        return false;
    }
    const mx::NodeDefPtr definition = node->getNodeDef();
    const mx::InputPtr declared =
        definition ? definition->getActiveInput(spectral.input) : nullptr;
    if (!declared || declared->getType() != "color3") {
        *why = "'" + node->getCategory() + "' has no color3 input named '" +
               spectral.input + "'";
        return false;
    }
    mx::InputPtr input = node->getInput(spectral.input);
    if (input && (UpstreamNode(input) || input->hasInterfaceName())) {
        *why = "the input is connected, and a spectrum replaces a value";
        return false;
    }
    if (!AffineInInput(document, node, spectral.input, why)) {
        return false;
    }

    if (input && input->hasValue()) {
        const mx::ValuePtr value = input->getValue();
        if (value && value->isA<mx::Color3>()) {
            const mx::Color3 authored = value->asA<mx::Color3>();
            const float difference =
                std::max({std::abs(authored[0] - reference.x),
                          std::abs(authored[1] - reference.y),
                          std::abs(authored[2] - reference.z)});
            if (difference > 2.0e-3f) {
                TF_WARN("hdClaude: material %s: node '%s' input '%s' authors "
                        "(%.4f, %.4f, %.4f), and its measured reflectance "
                        "projects to (%.4f, %.4f, %.4f) under D65; the spectrum "
                        "is rendered, and the colour other renderers read "
                        "disagrees with it",
                        name.c_str(), nodeName.c_str(), spectral.input.c_str(),
                        authored[0], authored[1], authored[2], reference.x,
                        reference.y, reference.z);
            }
        }
    }

    mx::GraphElementPtr parent = node->getParent()->asA<mx::GraphElement>();
    mx::NodePtr reader = parent->addNode(
        "geompropvalue", parent->createValidChildName(hdclaude::kSpectralGeomProp),
        "color3");
    reader->setNodeDefString("ND_geompropvalue_color3");
    reader->setInputValue("geomprop", std::string(hdclaude::kSpectralGeomProp),
                          "string");
    reader->setInputValue("default", mx::Color3(reference.x, reference.y, reference.z));
    if (!input) {
        input = node->addInput(spectral.input, "color3");
    }
    input->removeAttribute(mx::ValueElement::VALUE_ATTRIBUTE);
    input->setConnectedNode(reader);
    return true;
}

/// Tell the generator which UDIM tiles each `filename` input resolves to.
///
/// This has to happen *before* generation, because a UDIM set takes one array
/// slot per tile and the generated handle carries how many. `udimSubstitution`
/// keeps every set found, including the ones of a single tile: such a set does
/// not change the generated code but its path still carries the token and
/// still has to be expanded, or the loader is left to guess which tile was
/// meant.
///
/// Shared by a material's two programs. Each generates separately and numbers
/// its own samplers from zero, and each has to be told about its own images.
void TellGeneratorAboutUdimSets(
    const mx::DocumentPtr& document, const std::string& name,
    const std::map<std::string, std::string>* resolvedTextures,
    mx::ShaderGenerator* generator,
    std::map<std::string, std::vector<int>>* udimSubstitution)
{
    auto* ptGenerator =
        dynamic_cast<hdclaude::PathTracerShaderGenerator*>(generator);
    if (!ptGenerator || !document || !udimSubstitution) {
        return;
    }

    std::map<std::string, std::vector<int>> udim;
    for (const mx::ElementPtr& element : document->traverseTree()) {
        mx::NodePtr node = element ? element->asA<mx::Node>() : nullptr;
        if (!node) {
            continue;
        }
        for (const mx::InputPtr& input : node->getInputs()) {
            if (input->getType() != "filename") {
                continue;
            }
            // Keyed by the uniform name MaterialX will build from the node and
            // input names -- the same join `ResolveTexturePath` matches on, so
            // the two cannot disagree about which image is which.
            const std::string uniform = mx::createValidName(
                node->getName() + "_" + input->getName());
            const mx::InputPtr source = hdclaude::FilenameSource(input);
            std::string path = source ? source->getResolvedValueString() : "";
            if (resolvedTextures) {
                const auto found = resolvedTextures->find(uniform);
                if (found != resolvedTextures->end() && !found->second.empty()) {
                    path = found->second;
                }
            }
            std::vector<int> tiles = ResolveUdimTiles(path);
            if (tiles.empty()) {
                continue;
            }
            HdClaudeTrace("material %s: '%s' is a UDIM set of %zu tiles "
                          "(%d..%d)",
                          name.c_str(), uniform.c_str(), tiles.size(),
                          tiles.front(), tiles.back());
            (*udimSubstitution)[uniform] = tiles;
            if (tiles.size() >= 2) {
                udim[uniform] = std::move(tiles);
            }
        }
    }
    ptGenerator->SetUdimTiles(std::move(udim));
}

/// The images a generated program samples, in the order it assigned them.
///
/// The generator is the authority on that order, so taking it from the
/// generator rather than re-deriving it from the document is what keeps the
/// two from drifting apart.
void CollectTexturePaths(
    const mx::DocumentPtr& document, const std::string& name,
    const std::map<std::string, std::string>* resolvedTextures,
    mx::ShaderGenerator* generator,
    const std::map<std::string, std::vector<int>>& udimSubstitution,
    std::vector<HdClaudeMaterialCompiler::TextureRequest>* texturePaths)
{
    if (!texturePaths) {
        return;
    }
    auto* ptGenerator =
        dynamic_cast<hdclaude::PathTracerShaderGenerator*>(generator);
    if (!ptGenerator) {
        return;
    }

    for (const auto& slot : ptGenerator->TextureOrder()) {
        const std::string& uniform = slot.uniform;
        // The colour space always comes from the document -- it is a property
        // of the <image> node, which the network does not carry -- while the
        // path prefers the network's resolved one and falls back to the
        // document's authored one, which is what a material hdClaude built
        // itself has.
        HdClaudeMaterialCompiler::TextureRequest request =
            ResolveTexturePath(document, uniform);
        // The path MaterialX itself baked, for a uniform the document walk
        // could not tie to an input. It is the authored one, so it stays the
        // last resort behind both resolved answers.
        if (request.path.empty()) {
            request.path = slot.path;
        }
        if (resolvedTextures) {
            const auto found = resolvedTextures->find(uniform);
            if (found != resolvedTextures->end() && !found->second.empty()) {
                request.path = found->second;
            }
        }
        // One slot per tile, in the order the generator assigned them, which
        // is ascending tile number. A set of one tile has no tile on its slot
        // and is substituted from the scan.
        int tile = slot.tile;
        if (tile == 0) {
            const auto single = udimSubstitution.find(uniform);
            if (single != udimSubstitution.end() &&
                single->second.size() == 1) {
                tile = single->second.front();
            }
        }
        request.path = SubstituteUdimTile(request.path, tile);
        if (request.path.empty()) {
            // Not expected: an `<image>` with no file takes no slot, and its
            // handle returns the node's `default` in the shader. Should a slot
            // still arrive without a path, the pool binds a black texel rather
            // than the magenta that marks a file which could not be read.
            HdClaudeTrace("material %s samples '%s', which no asset path "
                          "backs; it reads the image node's default",
                          name.c_str(), uniform.c_str());
        }
        texturePaths->push_back(std::move(request));
    }
}

}  // namespace

mx::ShaderPtr HdClaudeMaterialCompiler::Generate(mx::ShaderGenerator& generator,
                                                const std::string& name,
                                                mx::ElementPtr element,
                                                mx::GenContext& context)
{
    const auto start = std::chrono::steady_clock::now();
    mx::ShaderPtr shader = generator.generate(name, element, context);
    if (_stats) {
        _stats->materialGenerations.fetch_add(1, std::memory_order_relaxed);
        HdClaudeAddMilliseconds(
            _stats->materialGenerationMilliseconds,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start)
                .count());
    }
    return shader;
}

hdclaude::GlslCompileResult HdClaudeMaterialCompiler::CompileSource(
    const std::string& source, const hdclaude::GlslCompileOptions& options)
{
    // glslang runs with the compiler's lock released, when this thread holds
    // it through a CompileLockScope. Generation has to be serialised --
    // MaterialX's generator and the shared library document are not
    // thread-safe -- but the source handed to glslang is a string of this
    // call's own, and glslang compiles one shader per call with nothing shared
    // once the process is initialised. A scene of many materials therefore
    // generates one at a time and compiles on every core.
    std::unique_lock<std::mutex>* held = t_compileLock;
    if (held != nullptr && held->owns_lock()) {
        held->unlock();
    } else {
        held = nullptr;
    }
    hdclaude::GlslCompileResult compiled;
    try {
        compiled = CompileMaterialSource(_compiler, source, options);
    } catch (...) {
        if (held != nullptr) {
            held->lock();
        }
        throw;
    }
    if (held != nullptr) {
        held->lock();
    }
    if (_stats) {
        (compiled.fromCache ? _stats->materialSpirvCacheHits
                            : _stats->materialSpirvCompiles)
            .fetch_add(1, std::memory_order_relaxed);
    }
    return compiled;
}

HdClaudeMaterialCompiler::HdClaudeMaterialCompiler(std::string shadeKernel,
                                                   std::string displaceKernel,
                                                   std::string extendKernel,
                                                   std::string shadowKernel)
    : _shadeKernel(std::move(shadeKernel)),
      _displaceKernel(std::move(displaceKernel)),
      _extendKernel(std::move(extendKernel)),
      _shadowKernel(std::move(shadowKernel))
{
    const mx::FilePath stdlibDir(HDCLAUDE_MATERIALX_STDLIB_DIR);
    const mx::FilePath mtlxDir = ResolveMtlxLibraryDirectory();
    _sourceSearchPath = hdclaude::MaterialXSourceSearchPath(stdlibDir, mtlxDir);
    try {
        _libraries = hdclaude::LoadMaterialXLibraries(stdlibDir, mtlxDir);
    } catch (const std::exception& error) {
        TF_RUNTIME_ERROR("hdClaude: could not load the MaterialX libraries: %s",
                         error.what());
        _libraries = nullptr;
    }
}

hdclaude::CompiledMaterial HdClaudeMaterialCompiler::CompileDocument(
    mx::DocumentPtr document, const std::string& name, std::string* error,
    std::vector<TextureRequest>* texturePaths,
    const std::map<std::string, std::string>* resolvedTextures,
    const SpectralReflectance* spectral, const std::string& label)
{
    // Caller holds _mutex: this touches the shared library document, the
    // generator, and glslang, none of which are thread-safe.
    hdclaude::CompiledMaterial result;
    result.debugName = name;
    // Read before generation, because generation is where MaterialX discards
    // it. The value travels beside the program instead of inside it, and
    // anything the document gets wrong about it is reported rather than
    // guessed at.
    std::vector<std::string> dispersionDiagnostics;
    result.dispersionAbbe =
        hdclaude::AuthoredDispersion(document, &dispersionDiagnostics);
    result.thinWalled =
        hdclaude::AuthoredThinWalled(document, &dispersionDiagnostics);
    // A thin sheet does not refract, so there is no direction for dispersion to
    // spread and nothing for it to do. Said once rather than silently ignored,
    // because an author who set both asked for something the model cannot give.
    if (result.thinWalled && result.dispersionAbbe > 0.0f) {
        dispersionDiagnostics.push_back(
            "authors transmission dispersion on a thin-walled surface, which "
            "does not refract; the dispersion has no effect");
        result.dispersionAbbe = 0.0f;
    }
    for (const std::string& diagnostic : dispersionDiagnostics) {
        TF_WARN("hdClaude: material %s: %s", name.c_str(), diagnostic.c_str());
    }
    for (const std::string& diagnostic : hdclaude::UnknownTransformSpaces(document)) {
        TF_WARN("hdClaude: material %s: %s", name.c_str(), diagnostic.c_str());
    }

    try {
        mx::ShaderGeneratorPtr generator =
            hdclaude::PathTracerShaderGenerator::create();
        mx::GenContext context(generator);
        context.registerSourceCodeSearchPath(_sourceSearchPath);
        // Every authored colour space resolved to linear Rec.709 in the code,
        // which the working space takes from at the spectral boundary. What
        // MaterialX cannot convert is said, not dropped.
        for (const std::string& diagnostic :
             hdclaude::PrepareColorManagement(*generator, context, document)) {
            TF_WARN("hdClaude: material %s: %s", name.c_str(), diagnostic.c_str());
        }
        // Values are baked in rather than driven through a uniform block. The
        // block would be the better long-term answer -- it lets a parameter
        // change avoid a recompile -- but it needs std140 offsets computed from
        // the reflected block, and a wrong offset is a silently wrong material.
        // Recorded in docs/roadmap.md rather than guessed at.
        context.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;

        // Tiles per uniform, kept for the expansion below as well as for the
        // generator: a set of one tile does not change the generated code but
        // still has to have its token expanded before the loader sees it.
        std::map<std::string, std::vector<int>> udimSubstitution;

        // The tiles have to be known *before* generation, because a UDIM set
        // takes one array slot per tile and the generated handle carries how
        // many. Keyed by the uniform name MaterialX will build from the node
        // and input names -- the same join `ResolveTexturePath` matches on, so
        // the two cannot disagree about which image is which.
        TellGeneratorAboutUdimSets(document, name, resolvedTextures,
                                   generator.get(), &udimSubstitution);
        if (spectral != nullptr) {
            if (auto* ptGenerator =
                    dynamic_cast<hdclaude::PathTracerShaderGenerator*>(
                        generator.get())) {
                ptGenerator->SetSpectralReflectance(
                    spectral->spectrum.wavelengths, spectral->spectrum.values,
                    {spectral->reference.x, spectral->reference.y,
                     spectral->reference.z});
            }
        }

        const std::vector<mx::TypedElementPtr> renderable =
            mx::findRenderableElements(document);
        if (renderable.empty()) {
            if (error) *error = "no renderable element in the MaterialX document";
            return result;
        }

        // The document goes out *before* generation, not after it. A material
        // that fails to generate is exactly the one worth reading, and until
        // this moved the dump only ever contained documents that had already
        // succeeded.
        if (const std::string dumpDir = hdclaude::EnvironmentValue("HDCLAUDE_DUMP_SHADERS");
            !dumpDir.empty()) {
            std::error_code code;
            std::filesystem::create_directories(dumpDir, code);
            mx::writeToXmlFile(document, (std::filesystem::path(dumpDir) /
                                          (name + ".mtlx")).string());
        }

        mx::ShaderPtr shader =
            Generate(*generator, name, renderable.front(), context);
        if (!shader) {
            if (error) *error = "MaterialX generated no shader";
            return result;
        }
        if (const auto* pt = dynamic_cast<const hdclaude::PathTracerShaderGenerator*>(
                generator.get())) {
            result.readsTime = pt->ReadsTime();
            result.readsTexcoord = pt->ReadsTexcoord();
            result.primvarReads.assign(pt->PrimvarReads().begin(),
                                       pt->PrimvarReads().end());
        }

        const std::string generated = shader->getSourceCode(mx::Stage::PIXEL);

        // HDCLAUDE_DUMP_SHADERS=<dir> writes every generated material there,
        // before the support checks, so a material that is refused can still
        // be read. Generated code is the one artefact in this pipeline nobody
        // ever sees unless it fails to compile, and by then the compiler
        // message is about a symbol rather than about what was generated.
        if (const std::string dumpDir = hdclaude::EnvironmentValue("HDCLAUDE_DUMP_SHADERS");
            !dumpDir.empty()) {
            std::error_code code;
            std::filesystem::create_directories(dumpDir, code);
            std::ofstream out(std::filesystem::path(dumpDir) /
                              (name + ".comp.glsl"));
            out << generated;
        }

        // The textures this material samples, in the order the generator
        // assigned their array indices. The caller loads them and publishes
        // them at those indices; the generator is the authority on the order,
        // so the two cannot drift apart.
        CollectTexturePaths(document, name, resolvedTextures, generator.get(),
                            udimSubstitution, texturePaths);

        const std::string source = generated + _shadeKernel;

        hdclaude::GlslCompileOptions options;
        options.moduleName = name;
        options.label = label.empty() ? name : label;
        const hdclaude::GlslCompileResult compiled = CompileSource(source, options);
        if (!compiled.ok) {
            if (error) *error = "shader compilation failed: " + compiled.log;
            return result;
        }
        result.spirv = compiled.spirv;
    } catch (const std::exception& exception) {
        if (error) *error = std::string("generation failed: ") + exception.what();
    }
    return result;
}

bool HdClaudeMaterialCompiler::CompileDisplacement(
    mx::DocumentPtr document, const std::string& name,
    hdclaude::CompiledMaterial* material, std::string* error,
    std::vector<TextureRequest>* texturePaths,
    const std::map<std::string, std::string>* resolvedTextures,
    const std::string& label)
{
    // Caller holds _mutex, as for CompileDocument and for the same reasons.
    if (!material) {
        return true;
    }

    // Which terminal, and what its three floats mean. Both are facts about the
    // document that generation erases, so they are read first.
    std::vector<std::string> diagnostics;
    const hdclaude::DisplacementTerminal terminal =
        hdclaude::AuthoredDisplacement(document, &diagnostics);
    for (const std::string& diagnostic : diagnostics) {
        TF_WARN("hdClaude: material %s: %s", name.c_str(), diagnostic.c_str());
    }
    if (!terminal.terminal) {
        // The ordinary case. Most materials do not displace, and saying so is
        // not a diagnostic -- but it is worth tracing, because "this material
        // does not displace" and "this material's displacement did not
        // arrive" look identical from the outside.
        HdClaudeTrace(
            "material %s: the displacement document names no terminal, so "
            "nothing displaces",
            name.c_str());
        return true;
    }

    if (_displaceKernel.empty()) {
        if (error) {
            *error =
                "this build has no displace kernel (shaders/displace.comp.glsl "
                "was not found beside the plugin), so the material's "
                "displacement cannot be compiled";
        }
        return false;
    }

    try {
        mx::ShaderGeneratorPtr generator =
            hdclaude::PathTracerShaderGenerator::create();
        mx::GenContext context(generator);
        context.registerSourceCodeSearchPath(_sourceSearchPath);
        context.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
        // As the surface is generated; anything unconvertible was reported
        // there, from the same declarations.
        hdclaude::PrepareColorManagement(*generator, context, document);

        // Its own scan and its own texture order. The two programs generate
        // separately and each numbers its samplers from zero, so a height map
        // is index 0 of the displacement whatever the surface reads.
        std::map<std::string, std::vector<int>> udimSubstitution;
        TellGeneratorAboutUdimSets(document, name, resolvedTextures,
                                   generator.get(), &udimSubstitution);

        // Generated from the terminal by name. `findRenderableElements`
        // answers with surfaces, and a material that only displaces is not
        // one -- which is precisely the case this exists for.
        mx::ShaderPtr shader =
            Generate(*generator, name + "_displace", terminal.terminal, context);
        if (!shader) {
            if (error) *error = "MaterialX generated no displacement shader";
            return false;
        }
        if (const auto* pt = dynamic_cast<const hdclaude::PathTracerShaderGenerator*>(
                generator.get())) {
            material->displaceReadsTime = pt->ReadsTime();
            material->readsTexcoord = material->readsTexcoord || pt->ReadsTexcoord();
            material->displacePrimvarReads.assign(pt->PrimvarReads().begin(),
                                                  pt->PrimvarReads().end());
            material->readsTime = material->readsTime || pt->ReadsTime();

        }

        const std::string generated = shader->getSourceCode(mx::Stage::PIXEL);
        if (const std::string dumpDir = hdclaude::EnvironmentValue("HDCLAUDE_DUMP_SHADERS");
            !dumpDir.empty()) {
            std::error_code code;
            std::filesystem::create_directories(dumpDir, code);
            std::ofstream out(std::filesystem::path(dumpDir) /
                              (name + "_displace.comp.glsl"));
            out << generated;
        }

        CollectTexturePaths(document, name, resolvedTextures, generator.get(),
                            udimSubstitution, texturePaths);

        hdclaude::GlslCompileOptions options;
        options.moduleName = name + "_displace";
        options.label = label.empty() ? options.moduleName : label;
        const hdclaude::GlslCompileResult compiled =
            CompileSource(generated + _displaceKernel, options);
        if (!compiled.ok) {
            if (error) {
                *error = "displacement compilation failed: " + compiled.log;
            }
            if (texturePaths) {
                texturePaths->clear();
            }
            return false;
        }

        material->displaceSpirv = compiled.spirv;
        material->displacementSpace = terminal.space;
        HdClaudeTrace(
            "material %s: displacement compiled, %zu SPIR-V words, offset read "
            "%s, %zu texture(s)",
            name.c_str(), compiled.spirv.size(),
            terminal.space == hdclaude::DisplacementSpace::Tangent
                ? "in the (dPdu, dPdv, N) frame"
                : "along the normal",
            texturePaths != nullptr ? texturePaths->size() : std::size_t(0));
    } catch (const std::exception& exception) {
        if (error) {
            *error = std::string("displacement generation failed: ") +
                     exception.what();
        }
        if (texturePaths) {
            texturePaths->clear();
        }
        return false;
    }
    return true;
}

namespace {

/// A diffuse surface material in `document`, returning the BSDF's colour input
/// for the caller to set or connect, or null when the nodedefs do not resolve.
///
/// Built as a MaterialX document, not as a special case in the renderer. Even
/// the fallback goes through the one shading path, so there is no second code
/// path to keep correct.
mx::InputPtr AddDiffuseMaterial(const mx::DocumentPtr& document)
{
    mx::NodePtr bsdf = document->addNode("oren_nayar_diffuse_bsdf",
                                         "hdclaudeFallbackBsdf", "BSDF");
    if (!bsdf || !bsdf->getNodeDef()) {
        return nullptr;
    }
    bsdf->addInputFromNodeDef("weight")->setValue(1.0f);
    mx::InputPtr color = bsdf->addInputFromNodeDef("color");
    bsdf->addInputFromNodeDef("roughness")->setValue(0.0f);

    mx::NodePtr surface = document->addNode("surface", "hdclaudeFallbackSurface",
                                            "surfaceshader");
    surface->addInputFromNodeDef("bsdf")->setConnectedNode(bsdf);
    surface->addInputFromNodeDef("opacity")->setValue(1.0f);

    mx::NodePtr material = document->addNode("surfacematerial",
                                             "hdclaudeFallbackMaterial", "material");
    material->addInputFromNodeDef("surfaceshader")->setConnectedNode(surface);
    return color;
}

}  // namespace

const std::vector<HdClaudeMaterialCompiler::DefinitionRead>&
HdClaudeMaterialCompiler::DefinitionReads(const std::string& identifier, int depth)
{
    const auto known = _definitionReads.find(identifier);
    if (known != _definitionReads.end()) {
        return known->second;
    }
    std::vector<DefinitionRead> reads;
    const mx::NodeDefPtr definition = _libraries->getNodeDef(identifier);
    // Bounded, because a definition that contains itself is a broken library
    // and not something to hang on.
    if (definition && depth < 16) {
        const std::string& category = definition->getNodeString();
        const char* const input = category == "geompropvalue" ? "geomprop"
                                  : category == "texcoord" ||
                                          category == "geomcolor"
                                      ? "index"
                                      : nullptr;
        if (input != nullptr) {
            const mx::InputPtr declared = definition->getActiveInput(input);
            reads.push_back({category, definition->getType(), input,
                             declared ? declared->getValueString() : std::string()});
        } else if (const mx::InterfaceElementPtr implementation =
                       definition->getImplementation()) {
            if (const mx::NodeGraphPtr graph = implementation->asA<mx::NodeGraph>()) {
                for (const mx::NodePtr& node : graph->getNodes()) {
                    const mx::NodeDefPtr inner = node->getNodeDef();
                    if (!inner) {
                        continue;
                    }
                    for (DefinitionRead read :
                         DefinitionReads(inner->getName(), depth + 1)) {
                        // What the inner definition takes from its interface is
                        // what this node hands it: a value, or this graph's own
                        // interface.
                        const mx::InputPtr given =
                            read.interfaceName.empty()
                                ? nullptr
                                : node->getInput(read.interfaceName);
                        read.interfaceName.clear();
                        if (given && given->hasInterfaceName()) {
                            read.interfaceName = given->getInterfaceName();
                            const mx::InputPtr declared =
                                definition->getActiveInput(read.interfaceName);
                            if (declared && declared->hasValueString()) {
                                read.value = declared->getValueString();
                            }
                        } else if (given && given->hasValueString()) {
                            read.value = given->getValueString();
                        }
                        reads.push_back(std::move(read));
                    }
                }
            }
        }
    }
    return _definitionReads.emplace(identifier, std::move(reads)).first->second;
}

std::vector<hdclaude::PrimvarRead> HdClaudeMaterialCompiler::PrimvarsRead(
    const HdMaterialNetworkMap& networkMap)
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!Ready()) {
        return {};
    }
    static const std::map<std::string, hdclaude::PrimvarKind> kKinds = {
        {"float", {1, false}},   {"vector2", {2, false}}, {"color3", {3, false}},
        {"vector3", {3, false}}, {"color4", {4, false}},  {"vector4", {4, false}},
        {"integer", {1, true}},  {"boolean", {1, true}},
    };

    std::set<hdclaude::PrimvarRead> found;
    for (const auto& [terminal, network] : networkMap.map) {
        for (const HdMaterialNode& node : network.nodes) {
            const auto translated = UsdNodeTypeTranslations().find(node.identifier);
            const std::string& identifier =
                translated == UsdNodeTypeTranslations().end()
                    ? node.identifier.GetString()
                    : translated->second.GetString();
            if (identifier.rfind("ND_geompropvalueuniform_", 0) == 0) {
                TF_WARN("hdClaude: <%s> picks a file or a string by a primvar "
                        "(geompropvalueuniform), which is not supported",
                        node.path.GetText());
            }
            for (const DefinitionRead& read : DefinitionReads(identifier)) {
                const auto kind = kKinds.find(read.type);
                if (kind == kKinds.end()) {
                    continue;   // a string, which is no primvar of a surface
                }
                std::string value = read.value;
                if (!read.interfaceName.empty()) {
                    const auto authored =
                        node.parameters.find(TfToken(read.interfaceName));
                    if (authored != node.parameters.end()) {
                        const VtValue& given = authored->second;
                        if (given.IsHolding<TfToken>()) {
                            value = given.UncheckedGet<TfToken>().GetString();
                        } else if (given.IsHolding<std::string>()) {
                            value = given.UncheckedGet<std::string>();
                        } else if (given.IsHolding<int>()) {
                            value = std::to_string(given.UncheckedGet<int>());
                        }
                    }
                }
                // As the generator reads each (PathTracerGeomPropValueNode and
                // the two after it).
                if (read.category == "geompropvalue") {
                    if (!value.empty() &&
                        !(value == "st" &&
                          kind->second == hdclaude::PrimvarKind{2, false})) {
                        found.insert({value, kind->second});
                    }
                    continue;
                }
                const std::string set = value.empty() || value == "0" ? "" : value;
                if (read.category == "texcoord") {
                    if (!set.empty() || kind->second.components != 2) {
                        found.insert({"st" + set, kind->second});
                    }
                } else {
                    found.insert({"displayColor" + set, {3, false}});
                    if (kind->second.components == 4) {
                        found.insert({"displayOpacity" + set, {1, false}});
                    }
                }
            }
        }
    }
    return {found.begin(), found.end()};
}

hdclaude::CompiledMaterial HdClaudeMaterialCompiler::CompileDisplayColor(
    const std::string& name)
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!Ready()) {
        return {};
    }

    mx::DocumentPtr document = mx::createDocument();
    document->importLibrary(_libraries);
    mx::InputPtr color = AddDiffuseMaterial(document);
    mx::NodePtr displayColor = document->addNode(
        "geompropvalue", "hdclaudeDisplayColor", "color3");
    if (!color || !displayColor || !displayColor->getNodeDef()) {
        return {};
    }
    displayColor->addInputFromNodeDef("geomprop")->setValueString(
        hdclaude::kPlacementColorGeomProp);
    displayColor->addInputFromNodeDef("default")->setValue(
        mx::Color3(0.5f, 0.5f, 0.5f));
    color->setConnectedNode(displayColor);

    std::string error;
    hdclaude::CompiledMaterial compiled = CompileDocument(
        document, name, &error, nullptr, nullptr, nullptr,
        "displayColor material " + name);
    if (compiled.spirv.empty() && !error.empty()) {
        TF_RUNTIME_ERROR("hdClaude: the displayColor material failed to compile: "
                         "%s",
                         error.c_str());
    }
    return compiled;
}

hdclaude::CompiledMaterial HdClaudeMaterialCompiler::CompileDiffuse(
    const GfVec3f& color, const std::string& name)
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!Ready()) {
        return {};
    }

    mx::DocumentPtr document = mx::createDocument();
    document->importLibrary(_libraries);
    mx::InputPtr input = AddDiffuseMaterial(document);
    if (!input) {
        return {};
    }
    input->setValue(mx::Color3(color[0], color[1], color[2]));

    std::string error;
    hdclaude::CompiledMaterial compiled = CompileDocument(
        document, name, &error, nullptr, nullptr, nullptr,
        "fallback material " + name);
    if (compiled.spirv.empty() && !error.empty()) {
        TF_RUNTIME_ERROR("hdClaude: the fallback material failed to compile: %s",
                         error.c_str());
    }
    return compiled;
}

HdClaudeMaterialCompiler::Result HdClaudeMaterialCompiler::Compile(
    const HdMaterialNetworkMap& networkMap, const SdfPath& path)
{
    // The program is keyed on the network with its files replaced, so every
    // material that differs only in its files shares it; the content key, which
    // decides whether two materials are the *same* material in the snapshot,
    // still covers the files.
    std::vector<std::string> files;
    const HdMaterialNetworkMap program = WithTexturePlaceholders(networkMap, &files);
    const std::string programKey = NetworkContentKey(program, path);
    const std::string contentKey =
        files.empty() ? programKey : NetworkContentKey(networkMap, path);
    const auto reuse = [&](const Result& compiled) {
        Result reused = BindTextureFiles(compiled, files);
        reused.reused = true;
        reused.contentKey = contentKey;
        reused.material.debugName = "hdclaude_" + HdMtlxCreateNameFromPath(path);
        return reused;
    };
    std::promise<Result> promise;
    std::shared_future<Result> pending;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        const auto found = _compiled.find(programKey);
        if (found != _compiled.end()) {
            return reuse(found->second);
        }
        const auto inFlight = _inFlight.find(programKey);
        if (inFlight != _inFlight.end()) {
            pending = inFlight->second;
        } else {
            _inFlight.emplace(programKey, promise.get_future().share());
        }
    }
    if (pending.valid()) {
        // Another thread is compiling this program; its result is this one's,
        // under this material's files. A failure there is a failure here.
        return reuse(pending.get());
    }

    // Compiled outside the cache's lock section: CompileUncached takes the same
    // lock for the generator, and lets it go for glslang.
    Result result;
    try {
        result = CompileUncached(program, path);
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _inFlight.erase(programKey);
        }
        promise.set_exception(std::current_exception());
        throw;
    }
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _compiled.emplace(programKey, result);
        _inFlight.erase(programKey);
    }
    promise.set_value(result);
    result = BindTextureFiles(std::move(result), files);
    result.contentKey = contentKey;
    return result;
}

HdClaudeMaterialCompiler::Result HdClaudeMaterialCompiler::CompileUncached(
    const HdMaterialNetworkMap& networkMap, const SdfPath& path)
{
    Result result;
    const std::string name = "hdclaude_" + HdMtlxCreateNameFromPath(path);

    if (!Ready()) {
        result.fallbackReason = "the MaterialX libraries are not available";
        return result;
    }

    // Taken here rather than around CompileDocument alone: building the
    // MaterialX document reads the shared library document, which is as
    // unsafe to share across threads as the generator is.
    std::unique_lock<std::mutex> lock(_mutex);
    const CompileLockScope scope(&lock);

    // HdMaterialNetwork2 is the form hdMtlx consumes, and converting is a
    // public API rather than something to reimplement.
    bool isVolume = false;
    const HdMaterialNetwork2 network =
        HdConvertToHdMaterialNetwork2(networkMap, &isVolume);

    // --- A volume ------------------------------------------------------------
    //
    // A material whose only terminal is a volume is a *fog volume*: the mesh it
    // is bound to is not a surface but the boundary of a participating medium,
    // invisible and index-matched, and the medium is transported by the
    // integrator through the traversal library rather than shaded
    // (AuthoredVolume, docs/architecture.md). The mesh still needs a program
    // to sit in the material table, and gets the stand-in, which no path ever
    // reaches: a boundary is in no ray's mask but the fog's.
    //
    // A material with a surface *and* a volume describes a surface enclosing
    // a medium. That pairing is not transported yet, and says so; its surface
    // is shaded as authored.
    const bool hasSurface =
        network.terminals.count(HdMaterialTerminalTokens->surface) != 0;
    if (isVolume && !hasSurface) {
        const auto volume = network.terminals.find(HdMaterialTerminalTokens->volume);
        const HdMaterialNetwork2 translated = TranslateUsdNodeTypes(network);
        const auto volumeNode =
            volume == network.terminals.end()
                ? translated.nodes.end()
                : translated.nodes.find(volume->second.upstreamNode);
        if (volumeNode == translated.nodes.end()) {
            result.fallbackReason = "the volume terminal names a missing node";
        } else {
            try {
                HdMtlxTexturePrimvarData mxHdData;
                mx::DocumentPtr document = DocumentFromNetwork(
                    translated, volumeNode->second, volume->second.upstreamNode,
                    path, _libraries, &mxHdData);
                if (!document) {
                    result.fallbackReason =
                        "could not build a MaterialX document for the volume";
                } else {
                    std::map<std::string, std::string> resolved =
                        ResolvedTexturePaths(translated, mxHdData);
                    ConvertUsdRoles(document);
                    ResolvePrimvarReaders(document, name);
                    PruneUndeclaredInputs(document, name);
                    std::vector<std::string> diagnostics;
                    const std::string extracted =
                        hdclaude::AuthoredVolume(document, &resolved, &diagnostics);
                    for (const std::string& diagnostic : diagnostics) {
                        TF_WARN("hdClaude: material <%s>: %s", path.GetText(),
                                diagnostic.c_str());
                    }
                    if (extracted.empty()) {
                        result.fallbackReason =
                            "its volume could not be read" +
                            (diagnostics.empty() ? std::string()
                                                 : ": " + diagnostics.back());
                    } else {
                        lock.unlock();
                        // The boundary is met by the fog walk alone
                        // (kInstanceMaskFog), so no ray ever shades this
                        // colour.
                        result.material = CompileDiffuse(GfVec3f(0.5f, 0.5f, 0.5f),
                                                         name + "_fog_boundary");
                        result.material.volume = extracted;
                        HdClaudeTrace("material <%s>: a fog volume", path.GetText());
                        return result;
                    }
                }
            } catch (const std::exception& error) {
                result.fallbackReason =
                    std::string("could not build a MaterialX document for the "
                                "volume: ") +
                    error.what();
            }
        }
        lock.unlock();
        return result;
    }
    if (isVolume) {
        TF_WARN("hdClaude: material <%s> authors a volume beside its surface; a "
                "surface enclosing a medium is not transported, so only the "
                "surface is rendered",
                path.GetText());
    }

    auto terminal = network.terminals.find(HdMaterialTerminalTokens->surface);
    if (terminal == network.terminals.end()) {
        result.fallbackReason = "the network has no surface terminal";
        lock.unlock();
        return result;
    }

    const SdfPath& terminalPath = terminal->second.upstreamNode;
    auto terminalNode = network.nodes.find(terminalPath);
    if (terminalNode == network.nodes.end()) {
        result.fallbackReason = "the surface terminal names a missing node";
        lock.unlock();
        return result;
    }

    if (!IsMaterialXSurface(terminalNode->second.nodeTypeId)) {
        // The UsdPreviewSurface case, and anything else non-MaterialX. Reported
        // rather than translated: hdClaude contains no extractor for a named
        // surface model, and inventing one here would be exactly the
        // "approximated material" state the architecture rules out.
        result.fallbackReason =
            "'" + terminalNode->second.nodeTypeId.GetString() +
            "' is not a MaterialX surface";
        lock.unlock();
        return result;
    }

    // Hoisted out of the try below because the displacement terminal is built
    // from the same translated network: the two terminals are two graphs of
    // one material, and translating twice could translate them differently.
    HdMaterialNetwork2 translated = TranslateUsdNodeTypes(network);

    // hdClaude's own spectral attributes come off the network before hdMtlx
    // sees it, and go back on as a routing once the document exists.
    std::vector<AuthoredSpectralInput> spectralInputs =
        TakeSpectralInputs(&translated, path);
    if (spectralInputs.size() > 1) {
        // Each spectral input is an evaluation of the material, and two
        // inputs that meet in one lobe are not affine in either alone. One is
        // what the decomposition is exact for; the others are said.
        for (std::size_t i = 1; i < spectralInputs.size(); ++i) {
            TF_WARN("hdClaude: material <%s>: node <%s> input '%s' authors a "
                    "measured reflectance, and hdClaude honours one per "
                    "material; <%s> input '%s' is used and this one keeps its "
                    "colour",
                    path.GetText(), spectralInputs[i].node.GetText(),
                    spectralInputs[i].input.c_str(),
                    spectralInputs[0].node.GetText(),
                    spectralInputs[0].input.c_str());
        }
        spectralInputs.resize(1);
    }
    std::optional<SpectralReflectance> spectral;

    mx::DocumentPtr document;
    std::map<std::string, std::string> resolvedTextures;
    try {
        HdMtlxTexturePrimvarData mxHdData;
        const auto translatedTerminal = translated.nodes.find(terminalPath);
        document = DocumentFromNetwork(
            translated, translatedTerminal->second, terminalPath, path,
            _libraries, &mxHdData);
        resolvedTextures = ResolvedTexturePaths(translated, mxHdData);
        ConvertUsdRoles(document);
        ResolvePrimvarReaders(document, name);
        PruneUndeclaredInputs(document, name);
        if (!spectralInputs.empty()) {
            const AuthoredSpectralInput& authored = spectralInputs.front();
            const hdclaude::Vec3 reference =
                hdclaude::TabulatedReflectanceToLinearSrgb(authored.spectrum);
            std::string why;
            if (RouteSpectralInput(document, authored, reference, name, &why)) {
                spectral = SpectralReflectance{authored.spectrum, reference};
                HdClaudeTrace("material <%s>: <%s> '%s' carries a measured "
                              "reflectance of %zu samples, (%.4f, %.4f, %.4f) "
                              "under D65",
                              path.GetText(), authored.node.GetText(),
                              authored.input.c_str(),
                              authored.spectrum.wavelengths.size(), reference.x,
                              reference.y, reference.z);
            } else {
                TF_WARN("hdClaude: material <%s>: node <%s> input '%s' authors a "
                        "measured reflectance that is not honoured: %s; the "
                        "input keeps its colour",
                        path.GetText(), authored.node.GetText(),
                        authored.input.c_str(), why.c_str());
            }
        }
    } catch (const std::exception& error) {
        result.fallbackReason =
            std::string("could not build a MaterialX document: ") + error.what();
    }

    if (!document) {
        if (result.fallbackReason.empty()) {
            result.fallbackReason = "could not build a MaterialX document";
        }
        lock.unlock();
        return result;
    }

    std::string error;
    result.material = CompileDocument(document, name, &error,
                                      &result.texturePaths, &resolvedTextures,
                                      spectral ? &*spectral : nullptr,
                                      "material " + path.GetString());
    if (result.material.spirv.empty()) {
        // A material that fails to compile names itself, the prim, and the
        // compiler message. It is not silently replaced with something that
        // looks plausible.
        result.fallbackReason = error;
        result.texturePaths.clear();
        TF_RUNTIME_ERROR("hdClaude: material <%s> did not compile: %s",
                         path.GetText(), error.c_str());
        lock.unlock();
        return result;
    }

    // --- The displacement terminal ------------------------------------------
    //
    // A second graph of the same material, with a second program: MaterialX's
    // `displacement` output is a terminal beside `surface`, and hdMtlx builds
    // a document from whichever terminal node it is handed. Attempted only
    // after the surface compiled, because the fallback the surface falls back
    // to has no displacement to attach one to.
    //
    // A displacement that fails does not take the material with it. The
    // surface is still the surface as authored, and the honest consequence is
    // an undisplaced mesh with a message saying so -- not a grey stand-in for
    // shading that was perfectly good.
    const auto displacement =
        network.terminals.find(HdMaterialTerminalTokens->displacement);
    if (displacement == network.terminals.end()) {
        // Traced rather than passed over in silence: a network whose
        // displacement terminal never reached Hydra is indistinguishable, from
        // the image, from a material that does not displace.
        HdClaudeTrace("material <%s>: the network has no displacement terminal",
                      path.GetText());
    }
    if (displacement != network.terminals.end()) {
        const SdfPath& displacementPath = displacement->second.upstreamNode;
        const auto displacementNode = translated.nodes.find(displacementPath);
        if (displacementNode == translated.nodes.end()) {
            result.displacementReason =
                "the displacement terminal names a missing node";
        } else {
            try {
                HdMtlxTexturePrimvarData displaceHdData;
                mx::DocumentPtr displaceDocument =
                    DocumentFromNetwork(
                        translated, displacementNode->second, displacementPath,
                        path, _libraries, &displaceHdData);
                if (!displaceDocument) {
                    result.displacementReason =
                        "could not build a MaterialX document for the "
                        "displacement terminal";
                } else {
                    std::map<std::string, std::string> displaceTextures =
                        ResolvedTexturePaths(translated, displaceHdData);
                    ConvertUsdRoles(displaceDocument);
                    ResolvePrimvarReaders(displaceDocument, name);
                    PruneUndeclaredInputs(displaceDocument, name);

                    std::string displaceError;
                    CompileDisplacement(displaceDocument, name,
                                        &result.material, &displaceError,
                                        &result.displacementTexturePaths,
                                        &displaceTextures,
                                        "displacement " + path.GetString());
                    result.displacementReason = std::move(displaceError);
                }
            } catch (const std::exception& built) {
                result.displacementReason =
                    std::string(
                        "could not build a MaterialX document for the "
                        "displacement terminal: ") +
                    built.what();
            }
        }

        if (!result.displacementReason.empty()) {
            result.displacementTexturePaths.clear();
            TF_WARN(
                "hdClaude: material <%s> authors a displacement that was not "
                "compiled: %s; the mesh is rendered undisplaced",
                path.GetText(), result.displacementReason.c_str());
        }
    }

    // --- The cutout opacity -------------------------------------------------
    //
    // Taken out of the surface last, because taking it flattens the bound
    // shader in the document, and the surface has been generated from the
    // document by now. It is compiled with every other cut-out material's into
    // the traversal kernels when the scene is published (CompileTraversal).
    try {
        std::vector<std::string> diagnostics;
        result.material.cutoutOpacity =
            hdclaude::AuthoredCutoutOpacity(document, &resolvedTextures, &diagnostics);
        for (const std::string& diagnostic : diagnostics) {
            TF_WARN("hdClaude: material <%s>: %s", path.GetText(),
                    diagnostic.c_str());
        }
        if (!result.material.cutoutOpacity.empty()) {
            HdClaudeTrace("material <%s>: cut out", path.GetText());
        }
    } catch (const std::exception& exception) {
        TF_WARN("hdClaude: material <%s>: its opacity could not be read (%s); it "
                "is rendered opaque",
                path.GetText(), exception.what());
    }
    return result;
}

HdClaudeMaterialCompiler::Traversal HdClaudeMaterialCompiler::CompileTraversal(
    const std::vector<hdclaude::CompiledMaterial>& materials)
{
    std::vector<std::pair<std::uint32_t, std::string>> cutout;
    std::vector<std::pair<std::uint32_t, std::string>> volumes;
    std::string key;
    for (std::size_t i = 0; i < materials.size(); ++i) {
        if (!materials[i].cutoutOpacity.empty()) {
            cutout.emplace_back(static_cast<std::uint32_t>(i),
                                materials[i].cutoutOpacity);
            key += std::to_string(i) + "\n" + materials[i].cutoutOpacity + "\n";
        }
        if (!materials[i].volume.empty()) {
            volumes.emplace_back(static_cast<std::uint32_t>(i),
                                 materials[i].volume);
            key += "volume " + std::to_string(i) + "\n" + materials[i].volume + "\n";
        }
    }
    if (cutout.empty() && volumes.empty()) {
        return {};
    }

    std::lock_guard<std::mutex> lock(_mutex);
    if (key == _traversalKey) {
        return _traversal;
    }

    Traversal result;
    const std::string name = "hdclaude_opacity_library";
    const auto buildStart = std::chrono::steady_clock::now();
    if (!Ready() || _extendKernel.empty() || _shadowKernel.empty()) {
        result.error = "the traversal kernels or the MaterialX libraries are "
                       "not available";
    } else {
        try {
            std::string error;
            const hdclaude::OpacityLibrary opacityLibrary =
                hdclaude::OpacityLibraryDocument(cutout, _libraries, &error,
                                                 volumes);
            if (!opacityLibrary.output) {
                throw std::runtime_error(error);
            }
            const mx::DocumentPtr& document = opacityLibrary.document;
            const mx::OutputPtr& output = opacityLibrary.output;

            mx::ShaderGeneratorPtr generator =
                hdclaude::PathTracerShaderGenerator::create();
            mx::GenContext context(generator);
            context.registerSourceCodeSearchPath(_sourceSearchPath);
            context.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
            // As each material's surface is generated, which reported anything
            // unconvertible already.
            hdclaude::PrepareColorManagement(*generator, context, document);

            // Every path in the library was baked resolved when each material's
            // opacity was taken out, so the document is the only authority.
            std::map<std::string, std::vector<int>> udimSubstitution;
            TellGeneratorAboutUdimSets(document, name, nullptr, generator.get(),
                                       &udimSubstitution);

            const std::string dumpDir =
                hdclaude::EnvironmentValue("HDCLAUDE_DUMP_SHADERS");
            if (!dumpDir.empty()) {
                std::error_code code;
                std::filesystem::create_directories(dumpDir, code);
                mx::writeToXmlFile(document, (std::filesystem::path(dumpDir) /
                                              (name + ".mtlx")).string());
            }

            mx::ShaderPtr shader = Generate(*generator, name, output, context);
            if (!shader) {
                throw std::runtime_error("MaterialX generated no opacity library");
            }
            const std::string library = shader->getSourceCode(mx::Stage::PIXEL);
            if (const auto* pt =
                    dynamic_cast<const hdclaude::PathTracerShaderGenerator*>(
                        generator.get())) {
                result.programs.readsTime = pt->ReadsTime();
                result.programs.primvarReads.assign(pt->PrimvarReads().begin(),
                                                    pt->PrimvarReads().end());
            }
            if (!dumpDir.empty()) {
                std::ofstream out(std::filesystem::path(dumpDir) / (name + ".glsl"));
                out << library;
            }

            CollectTexturePaths(document, name, nullptr, generator.get(),
                                udimSubstitution, &result.textures);

            auto compile = [&](const std::string& kernel, const char* module) {
                const std::string source =
                    hdclaude::SpliceOpacityLibrary(kernel, library);
                if (source.empty()) {
                    throw std::runtime_error(std::string(module) +
                                             " has no opacity-library marker");
                }
                hdclaude::GlslCompileOptions options;
                options.moduleName = module;
                options.label = TfStringPrintf(
                    "%s, the traversal library for %zu cut-out and %zu volume "
                    "material(s)",
                    module, cutout.size(), volumes.size());
                const hdclaude::GlslCompileResult compiled =
                    CompileSource(source, options);
                if (!compiled.ok) {
                    throw std::runtime_error(std::string(module) +
                                             " did not compile: " + compiled.log);
                }
                return compiled.spirv;
            };
            result.programs.extendSpirv = compile(_extendKernel, "extend.opacity");
            result.programs.shadowSpirv = compile(_shadowKernel, "shadow.opacity");
            for (const auto& entry : cutout) {
                result.programs.cutoutMaterials.push_back(entry.first);
            }
            for (const auto& entry : volumes) {
                result.programs.volumeMaterials.push_back(entry.first);
            }
            HdClaudeTrace("traversal library: %zu cut-out material(s), %zu "
                          "volume(s), %zu texture(s)",
                          cutout.size(), volumes.size(), result.textures.size());
        } catch (const std::exception& exception) {
            result = Traversal();
            result.error = exception.what();
        }
    }
    if (!result.error.empty()) {
        TF_WARN("hdClaude: the cut-out opacity of %zu material(s) and the "
                "medium of %zu volume(s) could not be compiled into traversal, so "
                "the surfaces are rendered opaque and the volumes not at all: %s",
                cutout.size(), volumes.size(), result.error.c_str());
    }
    if (_stats) {
        _stats->traversalBuilds.fetch_add(1, std::memory_order_relaxed);
        HdClaudeAddMilliseconds(_stats->traversalMilliseconds,
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - buildStart)
                                    .count());
    }
    _traversalKey = key;
    _traversal = result;
    return result;
}

PXR_NAMESPACE_CLOSE_SCOPE
