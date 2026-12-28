// End-to-end proof of the genglsl_pt target: build a MaterialX material,
// generate GLSL for the path-tracing target, and compile it to SPIR-V.
//
// No GPU and no OpenUSD stage are required -- only the MaterialX libraries from
// the OpenUSD distribution. This is the test that says whether the shading
// architecture in docs/materialx-codegen.md actually works.

#include "test_support.h"

#include "hdclaude/gpu/glsl_compiler.h"
#include "hdclaude/gpu/path_tracer.h"
#include "hdclaude/materialx/pathtracer_generator.h"

#include <MaterialXCore/Document.h>
#include <MaterialXFormat/Util.h>
#include <MaterialXFormat/XmlIo.h>
#include <MaterialXGenShader/GenContext.h>
#include <MaterialXGenShader/Shader.h>
#include <MaterialXGenShader/Util.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace mx = MaterialX;
using namespace hdclaude;

namespace {

const char* kStdlibDir = HDCLAUDE_MATERIALX_STDLIB_DIR;
const char* kHdClaudeMtlxDir = HDCLAUDE_MTLX_LIBRARY_DIR;

/// Load the stock MaterialX libraries plus hdClaude's genglsl_pt target.
///
/// Both trees are loaded into one document. The targetdef's `inherit="genglsl"`
/// is what makes every node hdClaude does not override resolve to the stock
/// implementation.
mx::DocumentPtr LoadLibraries() { return LoadDefaultMaterialXLibraries(); }

mx::FileSearchPath SourceSearchPath()
{
    return DefaultMaterialXSourceSearchPath();
}

/// Add a node, reporting rather than crashing when its nodedef does not
/// resolve. An unresolved nodedef makes every later addInputFromNodeDef return
/// null, so without this the first symptom is an access violation with no
/// indication of which node was at fault.
mx::NodePtr AddNode(mx::DocumentPtr doc, const std::string& category,
                    const std::string& name, const std::string& type)
{
    mx::NodePtr node = doc->addNode(category, name, type);
    if (!node || !node->getNodeDef()) {
        std::fprintf(stderr, "  no nodedef resolved for '%s' (type %s)\n",
                     category.c_str(), type.c_str());
        return nullptr;
    }
    return node;
}

/// Add an input from the node's nodedef, reporting a missing one by name.
mx::InputPtr AddInput(mx::NodePtr node, const std::string& input)
{
    if (!node) {
        return nullptr;
    }
    mx::InputPtr port = node->addInputFromNodeDef(input);
    if (!port) {
        std::fprintf(stderr, "  node '%s' has no input '%s'\n",
                     node->getCategory().c_str(), input.c_str());
    }
    return port;
}

template <typename T>
void SetValue(mx::NodePtr node, const std::string& input, const T& value)
{
    if (mx::InputPtr port = AddInput(node, input)) {
        port->setValue(value);
    }
}

void Connect(mx::NodePtr node, const std::string& input, mx::NodePtr source)
{
    if (mx::InputPtr port = AddInput(node, input); port && source) {
        port->setConnectedNode(source);
    }
}

mx::DocumentPtr BuildOverriddenClosureMaterial(mx::DocumentPtr libraries)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr diffuse = AddNode(doc, "oren_nayar_diffuse_bsdf", "ptDiffuse", "BSDF");
    SetValue(diffuse, "weight", 1.0f);
    SetValue(diffuse, "color", mx::Color3(0.8f, 0.6f, 0.4f));
    SetValue(diffuse, "roughness", 0.3f);

    mx::NodePtr metal = AddNode(doc, "conductor_bsdf", "ptMetal", "BSDF");
    SetValue(metal, "weight", 1.0f);
    SetValue(metal, "roughness", mx::Vector2(0.2f, 0.2f));

    // mix: the combinator whose density rule the whole protocol exists for.
    mx::NodePtr mixed = AddNode(doc, "mix", "ptMix", "BSDF");
    Connect(mixed, "fg", metal);
    Connect(mixed, "bg", diffuse);
    SetValue(mixed, "mix", 0.35f);

    // multiply: scales the response, leaves the density alone.
    mx::NodePtr tinted = AddNode(doc, "multiply", "ptTint", "BSDF");
    Connect(tinted, "in1", mixed);
    SetValue(tinted, "in2", mx::Color3(0.9f, 0.9f, 1.0f));

    // layer: selection probability comes from the top layer's throughput.
    mx::NodePtr coat = AddNode(doc, "conductor_bsdf", "ptCoat", "BSDF");
    SetValue(coat, "weight", 0.5f);
    SetValue(coat, "roughness", mx::Vector2(0.05f, 0.05f));

    mx::NodePtr layered = AddNode(doc, "layer", "ptLayer", "BSDF");
    Connect(layered, "top", coat);
    Connect(layered, "base", tinted);

    mx::NodePtr surface = AddNode(doc, "surface", "ptSurface", "surfaceshader");
    Connect(surface, "bsdf", layered);
    SetValue(surface, "opacity", 1.0f);

    mx::NodePtr material = AddNode(doc, "surfacematerial", "ptMaterial", "material");
    Connect(material, "surfaceshader", surface);

    return doc;
}

/// Stands in for the wavefront `shade` kernel: supplies the workgroup size,
/// fills the SurfaceHit and the per-invocation path state, and drives the two
/// passes a scattering event actually performs. Compiling a generated material
/// with this is what proves the ABI is callable, not merely that the text
/// parses.
const char* const kTestKernelHarness = R"(
#ifdef HDCLAUDE_READS_PRIMVARS
// What shaders/primvars.glsl supplies: here, a mesh that has none.
vec4 hdclaude_primvar(uint name, uint components, vec4 fallback) { return fallback; }
int hdclaude_primvar_int(uint name, int fallback) { return fallback; }
#endif
// --- test harness standing in for the wavefront shade kernel ----------------
layout(local_size_x = 64) in;

void main()
{
    // Geometry the kernel would interpolate from the hit record. Assigned
    // through the generated setter, because the SurfaceHit struct holds only
    // the members this particular material reads.
    hdclaude_set_surface_hit(vec3(0.0), vec3(0.0, 0.0, 1.0), vec3(1.0, 0.0, 0.0),
                             vec3(0.0, 1.0, 0.0), vec3(0.0), vec3(0.0, 0.0, 1.0),
                             vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0),
                             vec2(0.5), vec3(0.5), vec3(0.0, 0.0, -1.0));

    // Per-invocation path state the closures read.
    hdclaude_wavelengths = vec4(450.0, 550.0, 600.0, 650.0);
    hdclaude_sample_u = vec3(0.31, 0.62, 0.47);

    vec3 V = normalize(vec3(0.0, 0.4, 1.0));
    vec3 N = vec3(0.0, 0.0, 1.0);
    vec3 P = vec3(0.0);

    // Pass 1: choose a direction.
    ClosureData sampleData =
        ClosureData(CLOSURE_TYPE_PT_SAMPLE, vec3(0.0), V, N, P, 1.0);
    hdclaude_material_shade(sampleData);
    vec3 L = hdclaude_bsdf.sampledL;

    // Pass 2: evaluate f and pdf at that direction.
    ClosureData evalData =
        ClosureData(CLOSURE_TYPE_REFLECTION, L, V, N, P, 1.0);
    hdclaude_material_shade(evalData);

    // Consume every ABI output so nothing is optimised away.
    float keep = hdclaude_bsdf.response.x + hdclaude_bsdf.pdf +
                 hdclaude_bsdf.isDelta + hdclaude_bsdf.guideRoughness +
                 hdclaude_bsdf.guideDiffuse.x + hdclaude_bsdf.guideSpecular.x +
                 hdclaude_bsdf.guideNormal.x + hdclaude_emission.x +
                 hdclaude_opacity + L.x;
    if (keep < -1.0e30)
    {
        hdclaude_opacity = keep;
    }
}
)";

/// Strip `//` comments, so an assertion about generated *code* is not satisfied
/// or defeated by prose in a library file's header.
std::string StripComments(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    for (std::size_t i = 0; i < source.size();) {
        if (source[i] == '/' && i + 1 < source.size() && source[i + 1] == '/') {
            while (i < source.size() && source[i] != '\n') {
                ++i;
            }
        } else {
            out.push_back(source[i++]);
        }
    }
    return out;
}

struct Generated {
    bool ok = false;
    std::string source;
    std::string error;
};

/// Generate from one named element rather than from whatever the document
/// declares renderable.
///
/// `findRenderableElements` answers with surfaces, and a material that only
/// displaces is not one -- which is exactly the case a displacement program is
/// generated for. The compiler names the terminal it wants for the same
/// reason: Hydra hands it a `displacement` terminal by name.
Generated GenerateElement(mx::DocumentPtr doc, mx::TypedElementPtr element,
                          const std::string& name)
{
    Generated result;
    try {
        mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
        mx::GenContext context(generator);
        context.registerSourceCodeSearchPath(SourceSearchPath());
        context.getOptions().hwMaxActiveLightSources = 0;
        PrepareColorManagement(*generator, context, doc);

        mx::ShaderPtr shader = generator->generate(name, element, context);
        if (!shader) {
            result.error = "generator returned no shader";
            return result;
        }
        result.source = shader->getSourceCode(mx::Stage::PIXEL);
        result.ok = !result.source.empty();
        if (!result.ok) {
            result.error = "generated source is empty";
        }
    } catch (const std::exception& error) {
        result.error = error.what();
    }
    return result;
}

Generated GenerateMaterial(mx::DocumentPtr doc, const std::string& name)
{
    Generated result;
    try {
        mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
        mx::GenContext context(generator);
        context.registerSourceCodeSearchPath(SourceSearchPath());
        // As the material compiler does: every colour space resolved to linear
        // Rec.709 in the generated code.
        PrepareColorManagement(*generator, context, doc);

        // No rasteriser lighting. This is not a tuning knob: with light sources
        // enabled, MaterialX emits light node implementations that construct
        // ClosureData themselves, and a path tracer supplies its own light
        // sample. Zero is the only correct value for this target.
        context.getOptions().hwMaxActiveLightSources = 0;

        std::vector<mx::TypedElementPtr> renderable;
        mx::findRenderableElements(doc, renderable);
        if (renderable.empty()) {
            result.error = "no renderable element in the document";
            return result;
        }

        mx::ShaderPtr shader = generator->generate(name, renderable.front(), context);
        if (!shader) {
            result.error = "generator returned no shader";
            return result;
        }
        result.source = shader->getSourceCode(mx::Stage::PIXEL);
        result.ok = !result.source.empty();
        if (!result.ok) {
            result.error = "generated source is empty";
        }
    } catch (const std::exception& error) {
        result.error = error.what();
    }
    return result;
}

void SaveForInspection(const std::string& name, const std::string& source)
{
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("hdclaude-" + name + ".glsl");
    std::ofstream file(path);
    file << source;
    std::printf("  generated source written to %s\n", path.string().c_str());
}

void TestTargetIsRegistered()
{
    mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
    CHECK_EQ(generator->getTarget(), std::string("genglsl_pt"));
}

void TestOverriddenClosuresGenerateAndCompile(const GlslCompiler& compiler)
{
    std::printf("  loading libraries...\n");
    mx::DocumentPtr libraries = LoadLibraries();
    std::printf("  loaded %zu nodedefs\n", libraries->getNodeDefs().size());
    CHECK(libraries->getNodeDefs().size() > 0);

    // The targetdef must have loaded, or every implementation lookup silently
    // falls back to genglsl and the overrides do nothing.
    CHECK(libraries->getChild("genglsl_pt") != nullptr);

    std::printf("  building material...\n");
    mx::DocumentPtr doc = BuildOverriddenClosureMaterial(libraries);
    std::printf("  generating...\n");
    const Generated generated = GenerateMaterial(doc, "hdclaude_pt_closures");

    if (!generated.ok) {
        std::fprintf(stderr, "  generation failed: %s\n", generated.error.c_str());
    }
    CHECK(generated.ok);
    if (!generated.ok) {
        return;
    }

    SaveForInspection("pt_closures", generated.source);

    // The generated code must show the target actually took effect.
    CHECK(generated.source.find("CLOSURE_TYPE_PT_SAMPLE") != std::string::npos);
    CHECK(generated.source.find("hdclaude_material_shade") != std::string::npos);
    CHECK(generated.source.find("hdclaude_bsdf") != std::string::npos);
    CHECK(generated.source.find("float pdf") != std::string::npos);
    CHECK(generated.source.find("sampledL") != std::string::npos);

    // The surface node override must have been used. This is asserted
    // positively, by its own marker, because the failure mode is *silent*: an
    // implementation declaration naming a nodedef that does not resolve makes
    // MaterialX fall back to the stock SurfaceNodeGlsl through target
    // inheritance, and the first version of this test passed while generating
    // a rasteriser light loop.
    CHECK(generated.source.find("hdClaude: evaluate the BSDF against the "
                                "caller's closure data") != std::string::npos);

    // And negatively, by the rasteriser constructs the stock node emits.
    CHECK(generated.source.find("u_lightData") == std::string::npos);
    CHECK(generated.source.find("u_viewPosition") == std::string::npos);
    CHECK(generated.source.find("mx_environment_radiance") == std::string::npos);
    CHECK(generated.source.find("Add environment contribution") == std::string::npos);

    // The caller's closureData must not be shadowed by a locally constructed
    // one: the whole point of the override is that the integrator chooses the
    // closure type, the direction, and the light sample.
    CHECK(generated.source.find("ClosureData closureData = ClosureData(") ==
          std::string::npos);

    // And it must compile -- as the `shade` kernel will actually use it.
    //
    // A generated material is a library, not a standalone shader: it defines
    // the ABI globals and `hdclaude_material_shade`, and the kernel supplies
    // the workgroup size, fills the SurfaceHit, and calls in. Compiling it with
    // that harness is what proves the ABI is callable, rather than only that
    // the text parses.
    const std::string kernel = generated.source + kTestKernelHarness;

    GlslCompileOptions options;
    options.moduleName = "hdclaude_pt_closures";
    const GlslCompileResult compiled = compiler.Compile(kernel, options);
    if (!compiled.ok) {
        std::fprintf(stderr, "  SPIR-V compilation failed:\n%s\n",
                     compiled.log.c_str());
    }
    CHECK(compiled.ok);
    if (compiled.ok) {
        std::printf("  compiled to %zu SPIR-V words\n", compiled.spirv.size());
    }
}

/// A material built from a named surface shader, as a real asset would be.
///
/// hdClaude has no knowledge of these names anywhere in its code: they reach
/// the generator as ordinary nodegraphs, and every closure inside them is one
/// of the 22 overrides. That is the whole claim of
/// docs/architecture.md 1.1, and this is what tests it.
mx::DocumentPtr BuildNamedSurfaceMaterial(mx::DocumentPtr libraries,
                                          const std::string& shaderNode)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr shader = AddNode(doc, shaderNode, "ptShader", "surfaceshader");
    if (!shader) {
        return nullptr;
    }
    mx::NodePtr material = AddNode(doc, "surfacematerial", "ptMaterial", "material");
    Connect(material, "surfaceshader", shader);
    return doc;
}

void TestNamedSurfaceGeneratesAndCompiles(const GlslCompiler& compiler,
                                          mx::DocumentPtr libraries,
                                          const std::string& shaderNode)
{
    std::printf("  --- %s ---\n", shaderNode.c_str());

    mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, shaderNode);
    if (!doc) {
        std::fprintf(stderr, "  %s is not in this MaterialX distribution\n",
                     shaderNode.c_str());
        return;
    }

    const Generated generated = GenerateMaterial(doc, shaderNode);
    if (!generated.ok) {
        std::fprintf(stderr, "  generation failed: %s\n", generated.error.c_str());
    }
    CHECK(generated.ok);
    if (!generated.ok) {
        return;
    }
    SaveForInspection(shaderNode, generated.source);

    // The same structural guarantees as the hand-built graph. A named surface
    // shader is a large nodegraph, so this is where an unconverted closure or a
    // stray rasteriser construct would surface.
    CHECK(generated.source.find("hdclaude_material_shade") != std::string::npos);
    CHECK(generated.source.find("u_lightData") == std::string::npos);
    CHECK(generated.source.find("u_viewPosition") == std::string::npos);
    CHECK(generated.source.find("mx_environment_radiance") == std::string::npos);
    CHECK(generated.source.find("mx_environment_irradiance") == std::string::npos);
    CHECK(generated.source.find("ClosureData closureData = ClosureData(") ==
          std::string::npos);
    // Screen-space derivatives are defined as zero rather than forbidden.
    //
    // The rule has not changed -- a derivative between two lanes of a `shade`
    // dispatch measures nothing, because the lanes are unrelated paths -- but
    // the way it is enforced has. Inherited `genglsl` nodes ask for a filter
    // width (`mx_aastep` is the common one), and a path tracer's filter width
    // at a shading point really is zero: it antialiases by sampling the pixel.
    // Defining the builtins that way lets those nodes generate and evaluate
    // correctly instead of failing to compile. What must never appear is a
    // *use* that the definitions do not cover, and the compile below is what
    // proves there is none.
    const std::string code = StripComments(generated.source);
    CHECK(code.find("#define fwidth") != std::string::npos);
    CHECK(code.find("#define dFdx") != std::string::npos);
    CHECK(code.find("#define dFdy") != std::string::npos);

    const std::string kernel = generated.source + kTestKernelHarness;

    GlslCompileOptions options;
    options.moduleName = shaderNode;
    const GlslCompileResult compiled = compiler.Compile(kernel, options);
    if (!compiled.ok) {
        std::fprintf(stderr, "  SPIR-V compilation failed:\n%s\n",
                     compiled.log.c_str());
    }
    CHECK(compiled.ok);
    if (compiled.ok) {
        std::printf("  compiled to %zu SPIR-V words\n", compiled.spirv.size());
    }
}

/// The hex-tiled image nodes generate and compile.
///
/// MaterialX 1.39.4 added `hextiledimage` and `hextilednormalmap`, whose stock
/// GLSL samples a `sampler2D` of its own. In this target a filename is an
/// `HdclaudeTexture` handle, so without hdClaude's overrides the generated call
/// does not match the stock function -- "no matching overloaded function found
/// for mx_hextiledimage_color3", as the Stirling car paint reported. Both
/// types of `hextiledimage` and the normal map are routed into one surface, so
/// each override is generated and compiled. Against a MaterialX that does not
/// declare them (1.39.3) there is nothing to test, and that is said rather than
/// passed silently.
void TestHexTiledImagesGenerateAndCompile(const GlslCompiler& compiler,
                                          mx::DocumentPtr libraries)
{
    std::printf("  --- hex-tiled images ---\n");

    if (!libraries->getNodeDef("ND_hextiledimage_color3")) {
        std::printf("  hextiledimage is not in this MaterialX distribution; "
                    "nothing to override\n");
        return;
    }

    mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, "standard_surface");
    CHECK(doc != nullptr);
    if (!doc) {
        return;
    }
    mx::NodePtr shader = doc->getNode("ptShader");

    mx::NodePtr color = AddNode(doc, "hextiledimage", "sand", "color3");
    color->setNodeDefString("ND_hextiledimage_color3");
    AddInput(color, "file")->setValueString("sand.png");
    SetValue(color, "tiling", mx::Vector2(15.0f, 15.0f));
    Connect(shader, "base_color", color);

    mx::NodePtr rgba = AddNode(doc, "hextiledimage", "scratches", "color4");
    rgba->setNodeDefString("ND_hextiledimage_color4");
    AddInput(rgba, "file")->setValueString("scratches.png");
    mx::NodePtr rgb = AddNode(doc, "convert", "scratchesRgb", "color3");
    rgb->setNodeDefString("ND_convert_color4_color3");
    Connect(rgb, "in", rgba);
    Connect(shader, "specular_color", rgb);

    mx::NodePtr normal = AddNode(doc, "hextilednormalmap", "bumps", "vector3");
    normal->setNodeDefString("ND_hextilednormalmap_vector3");
    AddInput(normal, "file")->setValueString("bumps.png");
    Connect(shader, "normal", normal);

    const Generated generated = GenerateMaterial(doc, "hextiled");
    if (!generated.ok) {
        std::fprintf(stderr, "  generation failed: %s\n", generated.error.c_str());
    }
    CHECK(generated.ok);
    if (!generated.ok) {
        return;
    }
    SaveForInspection("hextiled", generated.source);

    // hdClaude's bodies, not the stock ones: those take a sampler2D.
    const std::string code = StripComments(generated.source);
    CHECK(code.find("hdclaude_hextile_coord") != std::string::npos);
    const auto takesHandle = [&code](const std::string& function) {
        const std::size_t at = code.find("void " + function + "(");
        if (at == std::string::npos) {
            return false;
        }
        const std::size_t close = code.find(')', at);
        return code.substr(at, close - at).find("HdclaudeTexture") !=
               std::string::npos;
    };
    CHECK(takesHandle("mx_hextiledimage_color3"));
    CHECK(takesHandle("mx_hextiledimage_color4"));
    CHECK(takesHandle("mx_hextilednormalmap_vector3"));
    CHECK(code.find("textureGrad") == std::string::npos);

    GlslCompileOptions options;
    options.moduleName = "hextiled";
    const GlslCompileResult compiled =
        compiler.Compile(generated.source + kTestKernelHarness, options);
    if (!compiled.ok) {
        std::fprintf(stderr, "  SPIR-V compilation failed:\n%s\n",
                     compiled.log.c_str());
    }
    CHECK(compiled.ok);
    if (compiled.ok) {
        std::printf("  compiled to %zu SPIR-V words\n", compiled.spirv.size());
    }
}

/// Authored colour spaces are converted in the generated code, and textures
/// are decoded once.
///
/// MaterialX resolves every declared colour space to linear Rec.709 through
/// its own colour library, which the generator registers with linear Rec.709
/// as the target. A texture is the exception that needs care: hdClaude decodes
/// an sRGB curve in the sampler, so an `srgb_texture` image must reach
/// MaterialX as `lin_rec709` -- converting it again would darken it twice --
/// while a `g22_rec709` image is read raw and converted by MaterialX exactly.
/// A name MaterialX does not define is reported and removed rather than left
/// to be skipped quietly; and a document whose working space is ACEScg has its
/// untagged *values* converted from ACEScg, but not its untagged *files*,
/// whose encoding the document's working space does not describe.
void TestColorSpacesAreResolved(const GlslCompiler& compiler, mx::DocumentPtr libraries)
{
    std::printf("  --- colour spaces ---\n");

    mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, "standard_surface");
    CHECK(doc != nullptr);
    if (!doc) {
        return;
    }
    mx::NodePtr shader = doc->getNode("ptShader");

    // A value authored in ACEScg.
    SetValue(shader, "base_color", mx::Color3(0.10f, 0.50f, 0.08f));
    shader->getInput("base_color")->setColorSpace("acescg");
    // A value in a space MaterialX does not define.
    SetValue(shader, "specular_color", mx::Color3(1.0f, 1.0f, 1.0f));
    shader->getInput("specular_color")->setColorSpace("ACES - ACEScg");

    // An sRGB texture, decoded by the sampler.
    mx::NodePtr srgb = AddNode(doc, "image", "albedoMap", "color3");
    srgb->setNodeDefString("ND_image_color3");
    AddInput(srgb, "file")->setValueString("albedo.png");
    srgb->getInput("file")->setColorSpace("srgb_texture");
    Connect(shader, "subsurface_color", srgb);
    // A gamma 2.2 texture, read raw and converted by MaterialX.
    mx::NodePtr gamma = AddNode(doc, "image", "coatMap", "color3");
    gamma->setNodeDefString("ND_image_color3");
    AddInput(gamma, "file")->setValueString("coat.png");
    gamma->getInput("file")->setColorSpace("g22_rec709");
    Connect(shader, "coat_color", gamma);

    mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
    mx::GenContext context(generator);
    const std::vector<std::string> diagnostics =
        PrepareColorManagement(*generator, context, doc);
    CHECK_EQ(diagnostics.size(), std::size_t(1));
    for (const std::string& diagnostic : diagnostics) {
        std::printf("  reported: %s\n", diagnostic.c_str());
        CHECK(diagnostic.find("ACES - ACEScg") != std::string::npos);
    }
    CHECK(!shader->getInput("specular_color")->hasColorSpace());
    // Idempotent: a second generation of the same document reports nothing new
    // and decides nothing differently.
    CHECK(PrepareColorManagement(*generator, context, doc).empty());

    // The decode the loader is told, and the space MaterialX is told.
    CHECK(srgb->getInput("file")->getColorSpace() == "lin_rec709");
    CHECK(AuthoredImageColorSpace(srgb, srgb->getInput("file")) == "srgb_texture");
    CHECK(DecideImageColorSpace("srgb_texture", true).decode == ImageDecode::Srgb);
    CHECK(gamma->getInput("file")->getColorSpace() == "g22_rec709");
    CHECK(DecideImageColorSpace("g22_rec709", true).decode == ImageDecode::Raw);
    CHECK(DecideImageColorSpace("", true).decode == ImageDecode::Auto);
    CHECK(DecideImageColorSpace("", false).decode == ImageDecode::Raw);
    CHECK(DecideImageColorSpace("sRGB", false).decode == ImageDecode::Srgb);
    CHECK(DecideImageColorSpace("srgb_displayp3", true).materialxSource == "lin_displayp3");

    const Generated generated = GenerateMaterial(doc, "colourSpaces");
    if (!generated.ok) {
        std::fprintf(stderr, "  generation failed: %s\n", generated.error.c_str());
    }
    CHECK(generated.ok);
    if (!generated.ok) {
        return;
    }
    SaveForInspection("colourSpaces", generated.source);
    const std::string code = StripComments(generated.source);
    CHECK(code.find("acescg_to_lin_rec709") != std::string::npos);
    CHECK(code.find("g22_rec709_to_lin_rec709") != std::string::npos);
    CHECK(code.find("srgb_texture_to_lin_rec709") == std::string::npos);

    GlslCompileOptions options;
    options.moduleName = "colourSpaces";
    const GlslCompileResult compiled =
        compiler.Compile(generated.source + kTestKernelHarness, options);
    if (!compiled.ok) {
        std::fprintf(stderr, "  SPIR-V compilation failed:\n%s\n", compiled.log.c_str());
    }
    CHECK(compiled.ok);

    // A document whose working space is ACEScg: values that declare nothing
    // are in it, files that declare nothing are not.
    mx::DocumentPtr aces = BuildNamedSurfaceMaterial(libraries, "standard_surface");
    aces->setColorSpace("acescg");
    mx::NodePtr acesShader = aces->getNode("ptShader");
    SetValue(acesShader, "base_color", mx::Color3(0.2f, 0.4f, 0.6f));
    mx::NodePtr untagged = AddNode(aces, "image", "plainMap", "color3");
    untagged->setNodeDefString("ND_image_color3");
    AddInput(untagged, "file")->setValueString("plain.png");
    Connect(acesShader, "coat_color", untagged);
    const Generated acesGenerated = GenerateMaterial(aces, "acesDocument");
    CHECK(acesGenerated.ok);
    CHECK(untagged->getInput("file")->getColorSpace() == "lin_rec709");
    CHECK(StripComments(acesGenerated.source).find("acescg_to_lin_rec709") !=
          std::string::npos);

    // OpenUSD's names, as UsdImaging hands them on from UsdColorSpaceAPI:
    // translated to MaterialX's on every MaterialX hdClaude builds against,
    // where 1.39.3 alone would call `lin_ap1_scene` unknown.
    mx::DocumentPtr usd = BuildNamedSurfaceMaterial(libraries, "standard_surface");
    mx::NodePtr usdShader = usd->getNode("ptShader");
    SetValue(usdShader, "base_color", mx::Color3(0.10f, 0.50f, 0.08f));
    usdShader->getInput("base_color")->setColorSpace("lin_ap1_scene");
    SetValue(usdShader, "specular_color", mx::Color3(0.5f, 0.5f, 0.5f));
    usdShader->getInput("specular_color")->setColorSpace("data");
    SetValue(usdShader, "coat_color", mx::Color3(0.5f, 0.5f, 0.5f));
    usdShader->getInput("coat_color")->setColorSpace("unknown");
    mx::ShaderGeneratorPtr usdGenerator = PathTracerShaderGenerator::create();
    mx::GenContext usdContext(usdGenerator);
    CHECK(PrepareColorManagement(*usdGenerator, usdContext, usd).empty());
    CHECK(usdShader->getInput("base_color")->getColorSpace() == "acescg");
    CHECK(usdShader->getInput("specular_color")->getColorSpace() == "lin_rec709");
    CHECK(!usdShader->getInput("coat_color")->hasColorSpace());
    const Generated usdGenerated = GenerateMaterial(usd, "usdNames");
    CHECK(usdGenerated.ok);
    CHECK(StripComments(usdGenerated.source).find("acescg_to_lin_rec709") !=
          std::string::npos);
    CHECK(DecideImageColorSpace("srgb_rec709_scene", true).decode == ImageDecode::Srgb);
    CHECK(DecideImageColorSpace("srgb_ap1_scene", true).materialxSource == "acescg");
    CHECK(DecideImageColorSpace("data", true).decode == ImageDecode::Raw);
    CHECK(DecideImageColorSpace("lin_ap1_scene", true).materialxSource == "acescg");
}

/// What the document says about dispersion, and what it must not say.
///
/// The reason this is read from the document at all is that MaterialX drops it:
/// `open_pbr_surface` declares `transmission_dispersion_scale` and
/// `transmission_dispersion_abbe_number`, threads both into the generated
/// function's signature, and reads neither, and `ND_dielectric_bsdf` has no
/// input to receive them. The first assertion below is that claim itself, made
/// against the generated code rather than against a reading of the library, so
/// that a MaterialX release which starts honouring dispersion is a test failure
/// here rather than a renderer that silently applies it twice.
///
/// The rest is the reader. The cases that matter are the ones that must return
/// *nothing*: an untouched surface, and one whose scale is zero. Every material
/// in every scene is one of those, so a reader that answered anything else
/// would make every path in the gallery four times noisier for no effect at
/// all.
void TestDispersionIsReadFromTheDocument(mx::DocumentPtr libraries)
{
    std::printf("  --- dispersion ---\n");

    // 1. MaterialX still discards it.
    {
        mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, "open_pbr_surface");
        CHECK(doc != nullptr);
        if (!doc) {
            return;
        }
        const Generated generated = GenerateMaterial(doc, "open_pbr_dispersion");
        CHECK(generated.ok);
        if (generated.ok) {
            const std::string code = StripComments(generated.source);
            // Declared and threaded through the signature...
            CHECK(code.find("transmission_dispersion_abbe_number") !=
                  std::string::npos);
            // ...and never given to the closure that would need it. Every
            // dielectric_bsdf call in the generated body takes the same fixed
            // argument list, and no dispersion argument exists to appear in it.
            CHECK(code.find("mx_dielectric_bsdf") != std::string::npos);
            const std::size_t call = code.find("mx_dielectric_bsdf(");
            const std::size_t abbe = code.find("transmission_dispersion_abbe_number",
                                               call);
            const std::size_t end = code.find(')', call);
            CHECK(call == std::string::npos || abbe == std::string::npos ||
                  abbe > end);
        }
    }

    struct Case {
        float scale;
        float abbe;
        bool author;
        float expected;
        const char* name;
    };
    const Case cases[] = {
        // The two that every existing scene is: nothing authored at all, and a
        // scale of zero. Both must be no dispersion.
        {0.0f, 0.0f, false, 0.0f, "unauthored"},
        {0.0f, 40.0f, true, 0.0f, "scale zero"},
        // Full scale is the Abbe number as authored.
        {1.0f, 40.0f, true, 40.0f, "full scale"},
        // And a partial scale halves the dispersive power `1 / V`, which is the
        // reciprocal of the number, not the number. Reading this backwards
        // gives a glass ten times too dispersive and looks like a working
        // feature.
        {0.5f, 40.0f, true, 80.0f, "half scale"},
    };

    for (const Case& probe : cases) {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr shader = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
        CHECK(shader != nullptr);
        if (!shader) {
            continue;
        }
        if (probe.author) {
            SetValue(shader, "transmission_dispersion_scale", probe.scale);
            SetValue(shader, "transmission_dispersion_abbe_number", probe.abbe);
        }
        mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
        Connect(material, "surfaceshader", shader);

        std::vector<std::string> diagnostics;
        const float read = hdclaude::AuthoredDispersion(doc, &diagnostics);
        std::printf("  dispersion %s: Abbe %g (expected %g)\n", probe.name,
                    double(read), double(probe.expected));
        CHECK_NEAR(read, probe.expected, 1.0e-4);
        CHECK(diagnostics.empty());
    }

    // A connected input is reported, not sampled from somewhere arbitrary. A
    // per-material number cannot honour a value that varies over the surface,
    // and an index of refraction taken from the wrong texel is worse than none.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr constant = AddNode(doc, "constant", "c", "float");
        SetValue(constant, "value", 40.0f);
        mx::NodePtr shader = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
        SetValue(shader, "transmission_dispersion_scale", 1.0f);
        Connect(shader, "transmission_dispersion_abbe_number", constant);
        mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
        Connect(material, "surfaceshader", shader);

        std::vector<std::string> diagnostics;
        const float read = hdclaude::AuthoredDispersion(doc, &diagnostics);
        CHECK_NEAR(read, 0.0, 1.0e-6);
        CHECK(!diagnostics.empty());
        if (!diagnostics.empty()) {
            std::printf("  dispersion connected: %s\n",
                        diagnostics.front().c_str());
        }
    }
}

/// The thin-walled flag is read from the document, under both surface models'
/// names, and a connected flag is reported rather than guessed.
void TestThinWalledIsReadFromTheDocument(mx::DocumentPtr libraries)
{
    struct Case {
        const char* category;
        const char* input;
        bool author;
        bool value;
        bool expected;
        const char* name;
    };
    const Case cases[] = {
        {"open_pbr_surface", "geometry_thin_walled", false, false, false,
         "open_pbr default"},
        {"open_pbr_surface", "geometry_thin_walled", true, true, true,
         "open_pbr thin"},
        {"standard_surface", "thin_walled", false, false, false,
         "standard_surface default"},
        {"standard_surface", "thin_walled", true, true, true,
         "standard_surface thin"},
        // The PBR library's own node, where the specification defines it.
        {"surface", "thin_walled", false, false, false, "surface default"},
        {"surface", "thin_walled", true, true, true, "surface thin"},
    };

    for (const Case& probe : cases) {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr shader = AddNode(doc, probe.category, "s", "surfaceshader");
        CHECK(shader != nullptr);
        if (!shader) {
            continue;
        }
        if (probe.author) {
            SetValue(shader, probe.input, probe.value);
        }
        mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
        Connect(material, "surfaceshader", shader);

        std::vector<std::string> diagnostics;
        const bool read = hdclaude::AuthoredThinWalled(doc, &diagnostics);
        std::printf("  thin-walled %s: %s (expected %s)\n", probe.name,
                    read ? "yes" : "no", probe.expected ? "yes" : "no");
        CHECK(read == probe.expected);
        CHECK(diagnostics.empty());
    }

    // Connected: a per-material flag cannot honour a value that varies, so it
    // is reported and the surface renders as not thin-walled.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr constant = AddNode(doc, "constant", "c", "boolean");
        SetValue(constant, "value", true);
        mx::NodePtr shader = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
        Connect(shader, "geometry_thin_walled", constant);
        mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
        Connect(material, "surfaceshader", shader);

        std::vector<std::string> diagnostics;
        CHECK(!hdclaude::AuthoredThinWalled(doc, &diagnostics));
        CHECK(!diagnostics.empty());
        if (!diagnostics.empty()) {
            std::printf("  thin-walled connected: %s\n", diagnostics.front().c_str());
        }
    }
}

/// Add one of MaterialX's two displacement constructors, named explicitly.
///
/// `ND_displacement_float` and `ND_displacement_vector3` share the category
/// `displacement` and the output type `displacementshader`, so adding one by
/// category would leave which of them resolved up to the order the library
/// happens to be in. Naming the nodedef is the whole point of these cases.
mx::NodePtr AddDisplacement(mx::DocumentPtr doc, const std::string& nodeDef,
                            const std::string& name)
{
    const mx::NodeDefPtr definition = doc->getNodeDef(nodeDef);
    if (!definition) {
        std::fprintf(stderr, "  no nodedef '%s' in the libraries\n",
                     nodeDef.c_str());
        return nullptr;
    }
    return doc->addNodeInstance(definition, name);
}

/// A material whose displacement terminal is `terminal`, or no terminal at all.
mx::NodePtr AddDisplacingMaterial(mx::DocumentPtr doc, const std::string& name,
                                  mx::NodePtr terminal)
{
    mx::NodePtr material = AddNode(doc, "surfacematerial", name, "material");
    if (material && terminal) {
        Connect(material, "displacementshader", terminal);
    }
    return material;
}

/// Which displacement a document authors, and in which frame, is read from the
/// document -- because generation erases the difference.
///
/// MaterialX's two constructors emit the same two lines from the same struct
/// and mean different things by them: a float is a "scalar displacement amount
/// along the surface normal direction", a vector3 is a "vector displacement in
/// (dPdu, dPdv, N) tangent/normal space". Nothing in the generated program says
/// which was compiled, so the host has to have read it.
/// A transform node's spaces: the ones the generator has a matrix for pass
/// unreported, and any other name is reported once, wherever it appears first.
void TestUnknownTransformSpacesAreReported(mx::DocumentPtr libraries)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    const auto transform = [&](const char* category, const char* name,
                               const std::string& from, const std::string& to) {
        mx::NodePtr node = AddNode(doc, category, name, "vector3");
        SetValue(node, "fromspace", from);
        SetValue(node, "tospace", to);
    };
    transform("transformpoint", "known1", "model", "world");
    transform("transformvector", "known2", "world", "camera");
    transform("transformnormal", "known3", "camera", "object");
    transform("transformpoint", "unknown1", "screen", "world");
    transform("transformvector", "unknown2", "object", "screen");
    transform("transformnormal", "unknown3", "world", "eye");

    const std::vector<std::string> diagnostics =
        hdclaude::UnknownTransformSpaces(doc);
    for (const std::string& diagnostic : diagnostics) {
        std::printf("  transform spaces: %s\n", diagnostic.c_str());
    }
    CHECK_EQ(diagnostics.size(), std::size_t(2));
    if (diagnostics.size() == 2) {
        CHECK(diagnostics[0].find("'screen'") != std::string::npos);
        CHECK(diagnostics[0].find("unknown1") != std::string::npos);
        CHECK(diagnostics[1].find("'eye'") != std::string::npos);
    }
}

/// `time` divides the frame by its `fps` wherever the library writes it as a
/// graph, which 1.39.3 does with the divisor missing (RepairTimeNode).
void TestTimeNodeHasItsDivisor(mx::DocumentPtr libraries)
{
    mx::NodeGraphPtr graph = libraries->getNodeGraph("NG_time_float_genglsl");
    if (!graph) {
        std::printf("  time node: not a graph in this MaterialX\n");
        return;
    }
    mx::NodePtr divide = graph->getNode("time");
    CHECK(divide != nullptr);
    if (!divide) {
        return;
    }
    mx::InputPtr frame = divide->getInput("in1");
    mx::InputPtr rate = divide->getInput("in2");
    CHECK(frame && frame->getNodeName() == "frame");
    CHECK(rate && rate->getInterfaceName() == "fps");
}

/// The shading models resolve to their reference graphs, not to the ones
/// 1.39.4 writes for a rasteriser (RemoveRasteriserGraphs).
void TestShadingModelsUseTheReferenceGraphs(mx::DocumentPtr libraries)
{
    for (const char* name : {"ND_open_pbr_surface_surfaceshader",
                             "ND_standard_surface_surfaceshader",
                             "ND_gltf_pbr_surfaceshader"}) {
        mx::NodeDefPtr definition = libraries->getNodeDef(name);
        CHECK(definition != nullptr);
        if (!definition) {
            continue;
        }
        mx::InterfaceElementPtr graph =
            definition->getImplementation("genglsl_pt");
        CHECK(graph != nullptr);
        if (graph) {
            std::printf("  %s: %s\n", name, graph->getName().c_str());
            CHECK(!mx::stringEndsWith(graph->getName(), "_optim"));
        }
    }
}

void TestDisplacementIsReadFromTheDocument(mx::DocumentPtr libraries)
{
    struct Case {
        const char* nodeDef;
        hdclaude::DisplacementSpace expected;
        const char* name;
    };
    const Case cases[] = {
        {"ND_displacement_float", hdclaude::DisplacementSpace::AlongNormal,
         "float constructor"},
        {"ND_displacement_vector3", hdclaude::DisplacementSpace::Tangent,
         "vector3 constructor"},
    };

    for (const Case& probe : cases) {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr displacement = AddDisplacement(doc, probe.nodeDef, "d");
        CHECK(displacement != nullptr);
        if (!displacement) {
            continue;
        }
        AddDisplacingMaterial(doc, "m", displacement);

        std::vector<std::string> diagnostics;
        const hdclaude::DisplacementTerminal read =
            hdclaude::AuthoredDisplacement(doc, &diagnostics);
        std::printf("  displacement %s: %s\n", probe.name,
                    read.space == hdclaude::DisplacementSpace::Tangent
                        ? "tangent frame"
                        : "along the normal");
        CHECK(read.terminal != nullptr);
        CHECK(read.terminal == displacement);
        CHECK(read.space == probe.expected);
        CHECK(diagnostics.empty());
    }

    // A material that only shades has no displacement terminal, and that is an
    // ordinary answer rather than a diagnostic: most materials do not displace.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr shader = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
        mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
        Connect(material, "surfaceshader", shader);

        std::vector<std::string> diagnostics;
        const hdclaude::DisplacementTerminal read =
            hdclaude::AuthoredDisplacement(doc, &diagnostics);
        CHECK(read.terminal == nullptr);
        CHECK(diagnostics.empty());
    }

    // A displacement node no material connects is not a terminal. It is an
    // unreferenced node like any other, and generating from it would displace
    // a mesh whose material never asked to be displaced.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        CHECK(AddDisplacement(doc, "ND_displacement_vector3", "d") != nullptr);
        AddDisplacingMaterial(doc, "m", nullptr);

        std::vector<std::string> diagnostics;
        const hdclaude::DisplacementTerminal read =
            hdclaude::AuthoredDisplacement(doc, &diagnostics);
        CHECK(read.terminal == nullptr);
        CHECK(diagnostics.empty());
    }

    // A `dot` is defined as a no-op routing point, so the constructor behind
    // one is still the constructor. Node editors emit these freely.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr displacement =
            AddDisplacement(doc, "ND_displacement_vector3", "d");
        mx::NodePtr dot = AddDisplacement(doc, "ND_dot_displacementshader", "r");
        CHECK(displacement != nullptr);
        CHECK(dot != nullptr);
        if (!displacement || !dot) {
            return;
        }
        Connect(dot, "in", displacement);
        AddDisplacingMaterial(doc, "m", dot);

        std::vector<std::string> diagnostics;
        const hdclaude::DisplacementTerminal read =
            hdclaude::AuthoredDisplacement(doc, &diagnostics);
        CHECK(read.terminal == dot);
        CHECK(read.space == hdclaude::DisplacementSpace::Tangent);
        CHECK(diagnostics.empty());
    }

    // `mix` of two displacements is a legal terminal that is not a
    // constructor, and MaterialX gives no answer for what frame the result is
    // in -- a scalar along the normal blended with a vector in the tangent
    // frame has no single meaning. Reported rather than settled by a guess.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr along = AddDisplacement(doc, "ND_displacement_float", "a");
        mx::NodePtr tangent =
            AddDisplacement(doc, "ND_displacement_vector3", "b");
        mx::NodePtr mix = AddDisplacement(doc, "ND_mix_displacementshader", "x");
        CHECK(along != nullptr);
        CHECK(tangent != nullptr);
        CHECK(mix != nullptr);
        if (!along || !tangent || !mix) {
            return;
        }
        Connect(mix, "fg", along);
        Connect(mix, "bg", tangent);
        AddDisplacingMaterial(doc, "m", mix);

        std::vector<std::string> diagnostics;
        const hdclaude::DisplacementTerminal read =
            hdclaude::AuthoredDisplacement(doc, &diagnostics);
        CHECK(read.terminal == mix);
        CHECK(read.space == hdclaude::DisplacementSpace::AlongNormal);
        CHECK(!diagnostics.empty());
        if (!diagnostics.empty()) {
            std::printf("  displacement mix: %s\n", diagnostics.front().c_str());
        }
    }

    // Two materials that displace differently. One program is compiled per
    // material network, so the second cannot be honoured, and saying so is the
    // only useful thing to do with it.
    {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(libraries);
        mx::NodePtr first = AddDisplacement(doc, "ND_displacement_float", "a");
        mx::NodePtr second =
            AddDisplacement(doc, "ND_displacement_vector3", "b");
        CHECK(first != nullptr);
        CHECK(second != nullptr);
        if (!first || !second) {
            return;
        }
        AddDisplacingMaterial(doc, "m1", first);
        AddDisplacingMaterial(doc, "m2", second);

        std::vector<std::string> diagnostics;
        const hdclaude::DisplacementTerminal read =
            hdclaude::AuthoredDisplacement(doc, &diagnostics);
        CHECK(read.terminal == first);
        CHECK(read.space == hdclaude::DisplacementSpace::AlongNormal);
        CHECK(!diagnostics.empty());
        if (!diagnostics.empty()) {
            std::printf("  displacement disagreement: %s\n",
                        diagnostics.front().c_str());
        }
    }
}

}  // namespace

/// A displacement terminal generates its own program, and it compiles.
///
/// MaterialX's `displacement` output is a separate terminal from `surface`
/// with its own graph, so a displacing material generates twice. The graph
/// terminates in a `displacementshader` rather than a `surfaceshader`, which
/// is what the generator keys on: the constructor is classified as a shader
/// node exactly as `surface` is, and only its output type tells them apart.
///
/// What this asserts is that the second program exists, names the displacement
/// entry point rather than the shading one, writes the struct, and is valid
/// GLSL. Whether the *number* it computes is right is a question for a render,
/// and a sphere of known radius answers it there.
void TestDisplacementGeneratesItsOwnProgram(const GlslCompiler& compiler,
                                            mx::DocumentPtr libraries)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    // A height that varies over the surface rather than a constant, so the
    // pattern nodes that feed a displacement are generated too -- a constant
    // would fold away and prove nothing about the graph being walked.
    mx::NodePtr texcoord = AddNode(doc, "texcoord", "dTex", "vector2");
    mx::NodePtr height = AddNode(doc, "extract", "dHeight", "float");
    CHECK(texcoord && height);
    if (!texcoord || !height) {
        return;
    }
    height->addInputFromNodeDef("in")->setNodeName(texcoord->getName());
    height->addInputFromNodeDef("index")->setValue(0);

    mx::NodePtr displacement =
        AddNode(doc, "displacement", "dDisp", "displacementshader");
    CHECK(displacement != nullptr);
    if (!displacement) {
        return;
    }
    displacement->addInputFromNodeDef("displacement")
        ->setNodeName(height->getName());
    displacement->addInputFromNodeDef("scale")->setValue(0.25f);

    mx::NodePtr material = AddNode(doc, "surfacematerial", "dMat", "material");
    CHECK(material != nullptr);
    if (!material) {
        return;
    }
    material->addInputFromNodeDef("displacementshader")
        ->setNodeName(displacement->getName());

    // Found the way the material compiler finds it, rather than named here:
    // the terminal and the space that says how to read its offset are one
    // answer about the document, and generating from a node the reader did not
    // pick would let the two drift apart.
    std::vector<std::string> diagnostics;
    const hdclaude::DisplacementTerminal terminal =
        hdclaude::AuthoredDisplacement(doc, &diagnostics);
    CHECK(terminal.terminal == displacement);
    CHECK(terminal.space == hdclaude::DisplacementSpace::AlongNormal);
    CHECK(diagnostics.empty());
    if (!terminal.terminal) {
        return;
    }

    const Generated generated =
        GenerateElement(doc, terminal.terminal, "hdclaude_displacement");
    if (!generated.ok) {
        std::fprintf(stderr, "  displacement: %s\n", generated.error.c_str());
    }
    CHECK(generated.ok);
    if (!generated.ok) {
        return;
    }

    CHECK(generated.source.find(kMaterialDisplaceEntryPoint) !=
          std::string::npos);
    CHECK(generated.source.find("hdclaude_displacement =") != std::string::npos);
    // And *not* the shading entry point: a displacement graph has no closures
    // to sample, so a program that declared one would be generating a surface
    // it was not asked for.
    CHECK(generated.source.find(std::string(kMaterialShadeEntryPoint) + "(") ==
          std::string::npos);

    // The displacement entry point takes no parameters and needs no path
    // state, so the harness is a bare dispatch that calls it -- which is also
    // what the displace kernel will do over a vertex buffer.
    const std::string kernel = generated.source + R"(
layout(local_size_x = 64) in;

void main()
{
    hdclaude_set_surface_hit(vec3(0.0), vec3(0.0, 0.0, 1.0), vec3(1.0, 0.0, 0.0),
                             vec3(0.0, 1.0, 0.0), vec3(0.0), vec3(0.0, 0.0, 1.0),
                             vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0),
                             vec2(0.5), vec3(0.5), vec3(0.0, 0.0, -1.0));

    hdclaude_material_displace();

    // Consume the result so nothing is optimised away.
    if (hdclaude_displacement.offset.x * hdclaude_displacement.scale < -1.0e30)
    {
        hdclaude_opacity = 0.0;
    }
}
)";

    GlslCompileOptions options;
    options.moduleName = "hdclaude_displacement";
    const GlslCompileResult compiled = compiler.Compile(kernel, options);
    if (!compiled.ok) {
        std::fprintf(stderr, "  displacement compile: %s\n",
                     compiled.log.c_str());
        SaveForInspection("displacement", generated.source);
    }
    CHECK(compiled.ok);
    std::printf("  displacement program: %zu bytes of GLSL, %zu SPIR-V words\n",
                generated.source.size(), compiled.spirv.size());
}

/// Images whose `file` is routed rather than set, and where their paths are.
///
/// An asset that exposes its textures on the material's interface reaches each
/// <image> through `dot` nodes, so the image's own `file` holds no path.
/// MaterialX elides the `dot` and names the sampler after the image; hdClaude
/// looked for the path on the image's own input, found none, and shaded the
/// image as if no file had been authored -- black, and silently.
///
/// The first half pins MaterialX's behaviour, so a release that stops eliding
/// `dot` is a failure here rather than textures that go missing again. The
/// second is the walk hdClaude makes to find the path the sampler was baked
/// with: a chain of two dots, a dot behind a nodegraph interface input, and a
/// file set directly, which must be returned as itself.
void TestRoutedImagesNameTheirSamplerAfterTheImage(mx::DocumentPtr libraries)
{
    std::printf("  --- routed image files ---\n");

    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr direct = AddNode(doc, "image", "directImage", "color3");
    SetValue(direct, "file", std::string("/textures/direct.tif"));
    if (mx::InputPtr file = direct ? direct->getInput("file") : nullptr) {
        file->setType("filename");
    }

    mx::NodePtr firstDot = AddNode(doc, "dot", "firstDot", "filename");
    if (mx::InputPtr in = AddInput(firstDot, "in")) {
        in->setValueString("/textures/chained.tif");
    }
    mx::NodePtr secondDot = AddNode(doc, "dot", "secondDot", "filename");
    Connect(secondDot, "in", firstDot);
    mx::NodePtr chained = AddNode(doc, "image", "chainedImage", "color3");
    Connect(chained, "file", secondDot);

    // The material-interface case: the path is an input of the nodegraph, and
    // a dot inside it reads that input by interface name.
    mx::NodeGraphPtr graph = doc->addNodeGraph("routedGraph");
    graph->addInput("base_color_file", "filename")
        ->setValueString("/textures/interface.tif");
    mx::NodePtr graphDot = graph->addNode("dot", "graphDot", "filename");
    graphDot->addInput("in", "filename")->setInterfaceName("base_color_file");
    mx::NodePtr graphImage = graph->addNode("image", "graphImage", "color3");
    graphImage->addInput("file", "filename")->setConnectedNode(graphDot);
    mx::OutputPtr graphOut = graph->addOutput("out", "color3");
    graphOut->setConnectedNode(graphImage);

    // "A value, or a map": no file, and the value in `default`. MaterialX
    // defines such an image as returning its default, and the second reaches
    // an empty file through a dot, as a material input left unset does.
    mx::NodePtr unfiled = AddNode(doc, "image", "unfiledImage", "color3");
    SetValue(unfiled, "default", mx::Color3(1.0f, 1.0f, 1.0f));
    mx::NodePtr emptyDot = AddNode(doc, "dot", "emptyDot", "filename");
    if (mx::InputPtr in = AddInput(emptyDot, "in")) {
        in->setValueString("");
    }
    mx::NodePtr emptyRouted = AddNode(doc, "image", "emptyRoutedImage", "color3");
    SetValue(emptyRouted, "default", mx::Color3(1.0f, 1.0f, 1.0f));
    Connect(emptyRouted, "file", emptyDot);
    mx::NodePtr tints = AddNode(doc, "multiply", "routedTints", "color3");
    Connect(tints, "in1", unfiled);
    Connect(tints, "in2", emptyRouted);

    mx::NodePtr filed = AddNode(doc, "add", "routedFiled", "color3");
    Connect(filed, "in1", direct);
    Connect(filed, "in2", chained);
    mx::NodePtr sum = AddNode(doc, "multiply", "routedSum", "color3");
    Connect(sum, "in1", filed);
    Connect(sum, "in2", tints);
    mx::NodePtr total = AddNode(doc, "add", "routedTotal", "color3");
    Connect(total, "in1", sum);
    if (mx::InputPtr in2 = AddInput(total, "in2")) {
        in2->setConnectedOutput(graphOut);
    }
    mx::NodePtr shader =
        AddNode(doc, "standard_surface", "routedShader", "surfaceshader");
    Connect(shader, "base_color", total);
    mx::NodePtr material =
        AddNode(doc, "surfacematerial", "routedMaterial", "material");
    Connect(material, "surfaceshader", shader);

    std::string invalid;
    CHECK(doc->validate(&invalid));
    if (!invalid.empty()) {
        std::fprintf(stderr, "  %s\n", invalid.c_str());
    }

    std::vector<std::string> uniforms;
    std::string source;
    try {
        mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
        mx::GenContext context(generator);
        context.registerSourceCodeSearchPath(SourceSearchPath());
        context.getOptions().hwMaxActiveLightSources = 0;
        context.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
        mx::ShaderPtr generated = generator->generate("routed", shader, context);
        source = generated ? generated->getSourceCode(mx::Stage::PIXEL) : "";
        const auto* pathTracer =
            static_cast<const PathTracerShaderGenerator*>(generator.get());
        for (const auto& slot : pathTracer->TextureOrder()) {
            uniforms.push_back(slot.uniform);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "  generation failed: %s\n", error.what());
    }

    const auto samples = [&](const std::string& uniform) {
        return std::find(uniforms.begin(), uniforms.end(), uniform) !=
               uniforms.end();
    };
    CHECK_EQ(uniforms.size(), std::size_t(3));
    CHECK(samples("directImage_file"));
    CHECK(samples("chainedImage_file"));
    CHECK(samples("graphImage_file"));

    // The two images with no file take no slot, and their handles say there is
    // no image, which is what makes them return their default.
    CHECK(!samples("unfiledImage_file"));
    CHECK(!samples("emptyRoutedImage_file"));
    CHECK(source.find("#define unfiledImage_file HdclaudeTexture(0, 0, 0)") !=
          std::string::npos);
    CHECK(source.find("#define emptyRoutedImage_file HdclaudeTexture(0, 0, 0)") !=
          std::string::npos);
    CHECK(source.find("if (handle.tileCount == 0)") != std::string::npos);
    for (const std::string& uniform : uniforms) {
        std::printf("  sampler %s\n", uniform.c_str());
    }

    const auto pathBehind = [](const mx::NodePtr& image) {
        const mx::InputPtr source =
            image ? FilenameSource(image->getInput("file")) : nullptr;
        return source ? source->getValueString() : std::string("<none>");
    };
    CHECK_EQ(pathBehind(direct), std::string("/textures/direct.tif"));
    CHECK_EQ(pathBehind(chained), std::string("/textures/chained.tif"));
    CHECK_EQ(pathBehind(graphImage), std::string("/textures/interface.tif"));

    // A file computed by a node that is not a routing point has no path in the
    // document to find, and says so rather than returning the image's own
    // empty input.
    mx::NodePtr computed = AddNode(doc, "image", "computedImage", "color3");
    mx::NodePtr computing =
        AddNode(doc, "geompropvalueuniform", "computing", "filename");
    if (computed && computing) {
        Connect(computed, "file", computing);
        CHECK(FilenameSource(computed->getInput("file")) == nullptr);
    }
}

/// A surface material of `shaderNode` with `opacityInput` set to `value`, or
/// left unauthored when `value` is negative.
template <typename T>
mx::DocumentPtr BuildOpacityMaterial(mx::DocumentPtr libraries,
                                     const std::string& shaderNode,
                                     const std::string& opacityInput,
                                     const T& value, bool author)
{
    mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, shaderNode);
    if (doc && author) {
        SetValue(doc->getNode("ptShader"), opacityInput, value);
    }
    return doc;
}

/// The float a folded opacity carries, or -1 when it is not a constant.
float FoldedOpacity(const std::string& extracted)
{
    if (extracted.empty()) {
        return -1.0f;
    }
    mx::DocumentPtr doc = mx::createDocument();
    mx::readFromXmlString(doc, extracted);
    const mx::NodeGraphPtr graph = doc->getNodeGraph("hdclaude_opacity");
    const mx::NodePtr folded = graph ? graph->getNode("folded") : nullptr;
    const mx::InputPtr value = folded ? folded->getInput("value") : nullptr;
    return value ? value->getValue()->asA<float>() : -1.0f;
}

/// What is taken out of a material as its cutout opacity.
///
/// The cases that must come back *empty* are the important ones: every surface
/// in every scene is one of them, and an opaque surface marked cut out makes
/// traversal hand each of its triangles to the kernel. A `UsdPreviewSurface`
/// with nothing authored is the sharpest of these -- its own nodegraph still
/// computes `opacity >= opacityThreshold ? 1 : 0` -- and an asset like Intel
/// Sponza has 137 of them.
void TestCutoutOpacityIsReadFromTheDocument(mx::DocumentPtr libraries)
{
    std::printf("  --- cutout opacity ---\n");

    // Unauthored, on each named surface: opaque.
    for (const char* shader : {"standard_surface", "open_pbr_surface",
                               "UsdPreviewSurface", "gltf_pbr"}) {
        mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, shader);
        if (!doc) {
            continue;
        }
        std::vector<std::string> diagnostics;
        const std::string extracted = AuthoredCutoutOpacity(doc, nullptr, &diagnostics);
        std::printf("  %s, nothing authored: %s\n", shader,
                    extracted.empty() ? "opaque" : "cut out");
        CHECK(extracted.empty());
        CHECK(diagnostics.empty());
    }

    // Constants fold, through each surface's own graph.
    {
        mx::DocumentPtr doc = BuildOpacityMaterial(
            libraries, "standard_surface", "opacity", mx::Color3(0.3f, 0.3f, 0.3f), true);
        const float folded = FoldedOpacity(AuthoredCutoutOpacity(doc));
        std::printf("  standard_surface opacity 0.3: folded %.4f\n", folded);
        CHECK_NEAR(folded, 0.3, 1.0e-5);
    }
    {
        mx::DocumentPtr doc = BuildOpacityMaterial(
            libraries, "open_pbr_surface", "geometry_opacity", 0.4f, true);
        const float folded = FoldedOpacity(AuthoredCutoutOpacity(doc));
        std::printf("  open_pbr_surface geometry_opacity 0.4: folded %.4f\n", folded);
        CHECK_NEAR(folded, 0.4, 1.0e-6);
    }
    {
        // UsdPreviewSurface below its threshold is absent, and at or above it
        // present -- and with no threshold, an opacity below one is the
        // surface's *transmission* in MaterialX's graph, not its presence.
        mx::DocumentPtr below = BuildOpacityMaterial(
            libraries, "UsdPreviewSurface", "opacity", 0.3f, true);
        SetValue(below->getNode("ptShader"), "opacityThreshold", 0.5f);
        CHECK_NEAR(FoldedOpacity(AuthoredCutoutOpacity(below)), 0.0, 1.0e-6);

        mx::DocumentPtr above = BuildOpacityMaterial(
            libraries, "UsdPreviewSurface", "opacity", 0.7f, true);
        SetValue(above->getNode("ptShader"), "opacityThreshold", 0.5f);
        CHECK(AuthoredCutoutOpacity(above).empty());

        mx::DocumentPtr transmissive = BuildOpacityMaterial(
            libraries, "UsdPreviewSurface", "opacity", 0.3f, true);
        CHECK(AuthoredCutoutOpacity(transmissive).empty());
    }
    {
        mx::DocumentPtr doc = BuildOpacityMaterial(
            libraries, "standard_surface", "opacity", mx::Color3(1.0f, 1.0f, 1.0f), true);
        CHECK(AuthoredCutoutOpacity(doc).empty());
    }

    // A texture does not fold. The graph is copied, and the path is baked
    // resolved: from the map Hydra supplies when it has one for the image's
    // uniform, and from the document's `fileprefix` when it does not.
    {
        mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, "UsdPreviewSurface");
        mx::NodeGraphPtr graph = doc->addNodeGraph("NG_leaf");
        graph->setFilePrefix("/assets/leaf/");
        mx::NodePtr image = graph->addNode("image", "mask", "float");
        image->setNodeDefString("ND_image_float");
        image->addInput("file", "filename")->setValueString("mask.png");
        mx::NodePtr other = graph->addNode("image", "other", "float");
        other->setNodeDefString("ND_image_float");
        other->addInput("file", "filename")->setValueString("other.png");
        mx::NodePtr product = graph->addNode("multiply", "product", "float");
        product->addInput("in1", "float")->setConnectedNode(image);
        product->addInput("in2", "float")->setConnectedNode(other);
        graph->addOutput("out", "float")->setConnectedNode(product);

        mx::NodePtr shader = doc->getNode("ptShader");
        mx::InputPtr opacity = AddInput(shader, "opacity");
        opacity->setNodeGraphString("NG_leaf");
        opacity->setOutputString("out");
        SetValue(shader, "opacityThreshold", 0.5f);

        const std::map<std::string, std::string> resolved = {
            {"mask_file", "/resolved/mask.png"}};
        std::vector<std::string> diagnostics;
        const std::string extracted = AuthoredCutoutOpacity(doc, &resolved, &diagnostics);
        CHECK(!extracted.empty());
        CHECK(diagnostics.empty());
        CHECK(FoldedOpacity(extracted) < 0.0f);
        CHECK(extracted.find("/resolved/mask.png") != std::string::npos);
        CHECK(extracted.find("/assets/leaf/other.png") != std::string::npos);
        CHECK(extracted.find("ifgreatereq") != std::string::npos);
        // The shading graph is not part of it.
        CHECK(extracted.find("BSDF") == std::string::npos);
    }
}

/// The library generates once for every cut-out material, and splices into
/// both traversal kernels so that each compiles.
void TestOpacityLibraryCompilesIntoTraversal(const GlslCompiler& compiler,
                                             mx::DocumentPtr libraries)
{
    std::printf("  --- opacity library ---\n");

    std::vector<std::pair<std::uint32_t, std::string>> cutout;
    {
        mx::DocumentPtr doc = BuildOpacityMaterial(
            libraries, "standard_surface", "opacity", mx::Color3(0.5f, 0.5f, 0.5f), true);
        cutout.emplace_back(3u, AuthoredCutoutOpacity(doc));
    }
    for (const std::uint32_t index : {5u, 9u}) {
        // Two materials whose graphs have the same node names, which the
        // library has to keep apart.
        mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, "UsdPreviewSurface");
        mx::NodePtr uv = AddNode(doc, "texcoord", "uv", "vector2");
        mx::NodePtr image = doc->addNode("image", "mask", "float");
        image->setNodeDefString("ND_image_float");
        image->addInput("file", "filename")->setValueString("mask.png");
        image->addInput("texcoord", "vector2")->setConnectedNode(uv);
        mx::NodePtr shader = doc->getNode("ptShader");
        Connect(shader, "opacity", image);
        SetValue(shader, "opacityThreshold", 0.5f);
        cutout.emplace_back(index, AuthoredCutoutOpacity(doc));
    }
    {
        // An opacity that reads a space transform, so the kernels have to set
        // the matrices it uses at a candidate hit (hdclaude_set_spaces).
        mx::DocumentPtr doc = BuildNamedSurfaceMaterial(libraries, "UsdPreviewSurface");
        mx::NodePtr position = AddNode(doc, "position", "p", "vector3");
        SetValue(position, "space", std::string("world"));
        mx::NodePtr toCamera = AddNode(doc, "transformpoint", "toCamera", "vector3");
        SetValue(toCamera, "fromspace", std::string("world"));
        SetValue(toCamera, "tospace", std::string("camera"));
        Connect(toCamera, "in", position);
        mx::NodePtr depth = AddNode(doc, "extract", "depth", "float");
        Connect(depth, "in", toCamera);
        SetValue(depth, "index", 2);
        mx::NodePtr shader = doc->getNode("ptShader");
        Connect(shader, "opacity", depth);
        SetValue(shader, "opacityThreshold", 0.5f);
        cutout.emplace_back(11u, AuthoredCutoutOpacity(doc));
    }
    for (const auto& entry : cutout) {
        CHECK(!entry.second.empty());
    }

    std::string error;
    const OpacityLibrary opacityLibrary =
        OpacityLibraryDocument(cutout, libraries, &error);
    const mx::OutputPtr& output = opacityLibrary.output;
    CHECK(output != nullptr);
    if (!output) {
        std::fprintf(stderr, "  %s\n", error.c_str());
        return;
    }

    std::string library;
    try {
        mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
        mx::GenContext context(generator);
        context.registerSourceCodeSearchPath(SourceSearchPath());
        context.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
        library = generator->generate("opacity_library", output, context)
                      ->getSourceCode(mx::Stage::PIXEL);
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "  generation failed: %s\n", exception.what());
    }
    CHECK(!library.empty());
    if (library.empty()) {
        return;
    }
    SaveForInspection("opacity_library", library);

    const std::string code = StripComments(library);
    CHECK(code.find("#version") == std::string::npos);
    CHECK(code.find("hdclaude_material_opacity(uint material)") != std::string::npos);
    CHECK(code.find("hdclaude_material_cutout(uint material)") != std::string::npos);
    for (const char* label : {"case 3u:", "case 5u:", "case 9u:", "case 11u:"}) {
        CHECK(code.find(label) != std::string::npos);
    }
    CHECK(code.find("#define HDCLAUDE_READS_SPACES") != std::string::npos);
    CHECK(code.find("hdclaude_world_to_camera") != std::string::npos);
    // The nodes that join the roots exist only to be generated from.
    CHECK(code.find("hdclaude_opacity_sum") == std::string::npos);

    const std::filesystem::path directory(HDCLAUDE_SHADER_DIR);
    for (const char* kernel : {"extend.comp.glsl", "shadow.comp.glsl"}) {
        const std::string source =
            SpliceOpacityLibrary(LoadKernel(directory, kernel), library);
        CHECK(!source.empty());
        GlslCompileOptions options;
        options.moduleName = kernel;
        const GlslCompileResult compiled = compiler.Compile(source, options);
        if (!compiled.ok) {
            std::fprintf(stderr, "  %s with the library did not compile:\n%s\n",
                         kernel, compiled.log.c_str());
        }
        CHECK(compiled.ok);
        if (compiled.ok) {
            std::printf("  %s with the library: %zu SPIR-V words\n", kernel,
                        compiled.spirv.size());
        }
    }
}

int main()
{
    // Unbuffered: a crash inside MaterialX would otherwise discard every
    // progress line and leave nothing to locate it with.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    std::printf("hdClaudeMaterialXTests\n");
    std::printf("  stdlib ......... %s\n", kStdlibDir);
    std::printf("  hdClaude mtlx .. %s\n", kHdClaudeMtlxDir);

    const GlslCompiler compiler;

    TestTargetIsRegistered();
    TestOverriddenClosuresGenerateAndCompile(compiler);

    // The override set is complete, so real authored surface shaders must now
    // generate and compile. hdClaude contains no knowledge of these names:
    // they arrive as ordinary nodegraphs over the 22 overridden closures.
    mx::DocumentPtr libraries = LoadLibraries();
    TestNamedSurfaceGeneratesAndCompiles(compiler, libraries, "standard_surface");
    TestNamedSurfaceGeneratesAndCompiles(compiler, libraries, "open_pbr_surface");
    TestDispersionIsReadFromTheDocument(libraries);
    TestThinWalledIsReadFromTheDocument(libraries);
    TestUnknownTransformSpacesAreReported(libraries);
    TestTimeNodeHasItsDivisor(libraries);
    TestShadingModelsUseTheReferenceGraphs(libraries);
    TestDisplacementIsReadFromTheDocument(libraries);
    TestDisplacementGeneratesItsOwnProgram(compiler, libraries);
    TestRoutedImagesNameTheirSamplerAfterTheImage(libraries);
    TestHexTiledImagesGenerateAndCompile(compiler, libraries);
    TestColorSpacesAreResolved(compiler, libraries);
    TestCutoutOpacityIsReadFromTheDocument(libraries);
    TestOpacityLibraryCompilesIntoTraversal(compiler, libraries);

    return hdclaude_test::Summarize("hdClaudeMaterialXTests");
}
