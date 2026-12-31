// The first images.
//
// A MaterialX material, generated through genglsl_pt and joined to the shade
// kernel, shading real geometry through the wavefront integrator. Scenes are
// built in C++ rather than read from USD: geometry reaches the backend only
// through the Scene struct the Hydra adapter will fill, and a stage here would
// make a failure ambiguous between the two.
//
// The assertions are about light transport, not about pixel values: a lit
// surface is brighter than an unlit one, a shadowed region is darker than its
// surroundings, a red surface is red. Those hold for any correct renderer and
// none of them holds for a renderer that is merely producing output.

#include "test_support.h"

#include "hdclaude/gpu/displacement.h"
#include "hdclaude/gpu/glsl_compiler.h"
#include "hdclaude/gpu/vertex_frames.h"
#include "hdclaude/core/spectrum.h"
#include "hdclaude/core/downsample.h"
#include "hdclaude/core/image_metrics.h"
#include "hdclaude/gpu/path_tracer.h"
#include "hdclaude/gpu/scene.h"
#include "hdclaude/gpu/vulkan_context.h"
#include "hdclaude/materialx/pathtracer_generator.h"

#include <MaterialXCore/Document.h>
#include <MaterialXGenShader/GenContext.h>
#include <MaterialXGenShader/GenOptions.h>
#include <MaterialXGenShader/Shader.h>
#include <MaterialXGenShader/Util.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace mx = MaterialX;
using namespace hdclaude;

namespace {

constexpr std::uint32_t kWidth = 128;
constexpr std::uint32_t kHeight = 128;

/// Octaves of fractal noise in the deliberately expensive material used to
/// measure per-material dispatch. Large enough to dominate a shading dispatch,
/// small enough that generating and compiling it stays quick.
constexpr int kHeavyOctaves = 32;

/// Resolution of the timed scene. Larger than the assertion scenes because a
/// measurement of shading has to be big enough that shading is what it
/// measures.
constexpr std::uint32_t kTimingSize = 512;

mx::NodePtr AddNode(mx::DocumentPtr doc, const std::string& category,
                    const std::string& name, const std::string& type)
{
    mx::NodePtr node = doc->addNode(category, name, type);
    if (!node || !node->getNodeDef()) {
        std::fprintf(stderr, "  no nodedef for '%s'\n", category.c_str());
        return nullptr;
    }
    return node;
}

template <typename T>
void SetValue(mx::NodePtr node, const std::string& input, const T& value)
{
    if (!node) return;
    if (mx::InputPtr port = node->addInputFromNodeDef(input)) port->setValue(value);
}

void Connect(mx::NodePtr node, const std::string& input, mx::NodePtr source)
{
    if (!node || !source) return;
    if (mx::InputPtr port = node->addInputFromNodeDef(input)) {
        port->setConnectedNode(source);
    }
}

/// Generate and compile the one renderable element of `doc`.
CompiledMaterial CompileMaterial(
    mx::DocumentPtr doc, const GlslCompiler& compiler,
    const std::string& shadeKernel, const std::string& name,
    const std::map<std::string, std::vector<int>>& udimTiles = {})
{
    mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
    // Which tiles a UDIM set has is the caller's to know -- in the delegate it
    // comes from the asset resolver -- and it has to be told before generation,
    // because it decides how many array slots the set takes.
    if (auto* pt = dynamic_cast<PathTracerShaderGenerator*>(generator.get())) {
        pt->SetUdimTiles(udimTiles);
    }
    mx::GenContext genContext(generator);
    genContext.registerSourceCodeSearchPath(DefaultMaterialXSourceSearchPath());
    genContext.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;

    std::vector<mx::TypedElementPtr> renderable;
    mx::findRenderableElements(doc, renderable);

    if (renderable.empty()) {
        std::fprintf(stderr, "  no renderable element for %s\n", name.c_str());
        return CompiledMaterial{};
    }
    mx::ShaderPtr shader = generator->generate(name, renderable.front(), genContext);
    const std::string source = shader->getSourceCode(mx::Stage::PIXEL) + shadeKernel;

    // HDCLAUDE_DUMP_SHADERS=<dir> writes what was generated, the same facility
    // the Hydra compiler has. Generated code is the one artefact in this
    // pipeline nobody ever reads unless it fails to compile, and a material
    // that compiles cleanly and renders wrongly is exactly the case where it is
    // the only place the answer can be.
    if (const char* dumpDir = std::getenv("HDCLAUDE_DUMP_SHADERS")) {
        std::error_code code;
        std::filesystem::create_directories(dumpDir, code);
        std::ofstream out(std::filesystem::path(dumpDir) / (name + ".comp.glsl"));
        out << shader->getSourceCode(mx::Stage::PIXEL);
    }

    GlslCompileOptions options;
    options.moduleName = name;
    const GlslCompileResult compiled = compiler.Compile(source, options);
    if (!compiled.ok) {
        std::fprintf(stderr, "  material %s failed:\n%s\n", name.c_str(),
                     compiled.log.c_str());
    }
    CompiledMaterial material{compiled.spirv, name};
    // The same read the Hydra material compiler performs, for the same reason:
    // MaterialX drops dispersion during generation, so it has to be taken from
    // the document and carried beside the program. Done here rather than in
    // each test that needs it, so a test authoring the OpenPBR inputs exercises
    // the whole chain rather than a value set by hand.
    material.dispersionAbbe = AuthoredDispersion(doc);
    material.thinWalled = AuthoredThinWalled(doc);
    // Last, because it flattens the bound shader in the document.
    material.cutoutOpacity = AuthoredCutoutOpacity(doc);
    if (const auto* pt =
            dynamic_cast<const PathTracerShaderGenerator*>(generator.get())) {
        material.readsTexcoord = pt->ReadsTexcoord();
        material.primvarReads.assign(pt->PrimvarReads().begin(),
                                     pt->PrimvarReads().end());
    }
    return material;
}

/// A material that emits primvar "tint", or (0, 0, 1) where there is none.
CompiledMaterial MakePrimvarEmitter(mx::DocumentPtr libraries,
                                    const GlslCompiler& compiler,
                                    const std::string& shadeKernel,
                                    const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    mx::NodePtr read = AddNode(doc, "geompropvalue", "read", "color3");
    SetValue(read, "geomprop", std::string("tint"));
    SetValue(read, "default", mx::Color3(0.0f, 0.0f, 1.0f));
    mx::NodePtr edf = AddNode(doc, "uniform_edf", "e", "EDF");
    Connect(edf, "color", read);
    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "edf", edf);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);
    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A diffuse material that also displaces, by a constant along the normal.
///
/// Both of a material's programs from one document, which is how an authored
/// one arrives: MaterialX's `displacement` output is a terminal beside
/// `surface` on the same `surfacematerial`, and the two are generated
/// separately from it.
CompiledMaterial MakeDisplacingMaterial(mx::DocumentPtr libraries,
                                        const GlslCompiler& compiler,
                                        const std::string& shadeKernel,
                                        const std::string& displaceKernel,
                                        const mx::Color3& colour, float height,
                                        const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "b", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "color", colour);
    SetValue(bsdf, "roughness", 0.0f);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);

    const mx::NodeDefPtr definition = doc->getNodeDef("ND_displacement_float");
    CHECK(definition != nullptr);
    if (!definition) {
        return CompiledMaterial{};
    }
    mx::NodePtr displacement = doc->addNodeInstance(definition, "d");
    SetValue(displacement, "displacement", height);
    SetValue(displacement, "scale", 1.0f);

    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);
    Connect(material, "displacementshader", displacement);

    CompiledMaterial compiled = CompileMaterial(doc, compiler, shadeKernel, name);

    // The second program, from the terminal the document names. The material
    // compiler in the Hydra layer does exactly this from the network's own
    // `displacement` terminal.
    const DisplacementTerminal terminal = AuthoredDisplacement(doc);
    CHECK(terminal.terminal != nullptr);
    if (!terminal.terminal) {
        return compiled;
    }

    mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
    mx::GenContext genContext(generator);
    genContext.registerSourceCodeSearchPath(DefaultMaterialXSourceSearchPath());
    genContext.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
    mx::ShaderPtr shader =
        generator->generate(name + "_displace", terminal.terminal, genContext);
    CHECK(shader != nullptr);
    if (!shader) {
        return compiled;
    }

    GlslCompileOptions options;
    options.moduleName = name + "_displace";
    const GlslCompileResult built = compiler.Compile(
        shader->getSourceCode(mx::Stage::PIXEL) + displaceKernel, options);
    if (!built.ok) {
        std::fprintf(stderr, "  displacement %s failed:\n%s\n", name.c_str(),
                     built.log.c_str());
    }
    CHECK(built.ok);
    compiled.displaceSpirv = built.spirv;
    compiled.displacementSpace = terminal.space;
    return compiled;
}

/// Generate a diffuse material of the given colour and compile it with the
/// shade kernel into a shading pipeline.
///
/// `noiseOctaves` inflates the pattern graph in front of the colour without
/// changing what the material looks like from a distance: each octave is a
/// 3D fractal noise mixed towards the base colour by a vanishing weight. It is
/// how the scaling claim behind the per-material dispatch is measured -- a big
/// graph on one object must cost that object and not the frame.
CompiledMaterial MakeDiffuseMaterial(mx::DocumentPtr libraries,
                                     const GlslCompiler& compiler,
                                     const std::string& shadeKernel,
                                     const mx::Color3& colour,
                                     const std::string& name,
                                     int noiseOctaves = 0)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr tint;
    for (int octave = 0; octave < noiseOctaves; ++octave) {
        const std::string suffix = std::to_string(octave);
        mx::NodePtr noise = AddNode(doc, "fractal3d", "n" + suffix, "color3");
        SetValue(noise, "amplitude", mx::Vector3(1.0f, 1.0f, 1.0f));
        SetValue(noise, "octaves", 4);
        SetValue(noise, "lacunarity", 2.0f + 0.01f * float(octave));

        mx::NodePtr mixer = AddNode(doc, "mix", "x" + suffix, "color3");
        Connect(mixer, "fg", noise);
        if (tint) {
            Connect(mixer, "bg", tint);
        } else {
            SetValue(mixer, "bg", colour);
        }
        // Small enough that the graph cannot change the image, large enough
        // that no generator is entitled to fold it away.
        SetValue(mixer, "mix", 1.0e-6f);
        tint = mixer;
    }

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "color", colour);
    SetValue(bsdf, "roughness", 0.0f);
    if (tint) {
        Connect(bsdf, "color", tint);
    }

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A surface that emits `radiance` and reflects nothing.
CompiledMaterial MakeEmitter(mx::DocumentPtr libraries,
                             const GlslCompiler& compiler,
                             const std::string& shadeKernel, float radiance,
                             const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    mx::NodePtr edf = AddNode(doc, "uniform_edf", "e", "EDF");
    SetValue(edf, "color", mx::Color3(radiance, radiance, radiance));
    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "edf", edf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);
    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A transmissive dielectric with an absorbing interior, for Beer-Lambert.
///
/// `layer(top: dielectric_bsdf, base: anisotropic_vdf)` is how MaterialX says
/// "this surface encloses a medium". The volume node publishes a coefficient and
/// evaluates to nothing at the surface itself, because absorption happens along
/// the flight *between* surfaces and there is no distance to integrate over at a
/// point.
/// The same quad wound the other way, so a pair of them encloses a volume.
MeshPrototype MakeQuadFacingBack()
{
    MeshPrototype prototype;
    prototype.debugName = "quad.back";
    prototype.positions = {-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0};
    prototype.indices = {0, 2, 1, 0, 3, 2};
    prototype.normals = {0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1};
    return prototype;
}

/// `layer(dielectric reflection, dielectric transmission)` by hand.
///
/// Exactly what `open_pbr_surface` builds around its specular lobe, and nothing
/// else. Standing between the bare closure and the whole OpenPBR graph, it says
/// which of the two owns an energy error the furnace finds.
CompiledMaterial MakeLayeredDielectric(mx::DocumentPtr libraries,
                                       const GlslCompiler& compiler,
                                       const std::string& shadeKernel,
                                       float ior,
                                       const std::string& name,
                                       float roughness = 0.0f)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr reflection = AddNode(doc, "dielectric_bsdf", "dr", "BSDF");
    SetValue(reflection, "weight", 1.0f);
    SetValue(reflection, "ior", ior);
    SetValue(reflection, "roughness", mx::Vector2(roughness, roughness));
    reflection->setInputValue("scatter_mode", std::string("R"), "string");

    mx::NodePtr transmission = AddNode(doc, "dielectric_bsdf", "dt", "BSDF");
    SetValue(transmission, "weight", 1.0f);
    SetValue(transmission, "ior", ior);
    SetValue(transmission, "roughness", mx::Vector2(roughness, roughness));
    transmission->setInputValue("scatter_mode", std::string("T"), "string");

    mx::NodePtr layered = AddNode(doc, "layer", "ly", "BSDF");
    Connect(layered, "top", reflection);
    Connect(layered, "base", transmission);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", layered);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A thin-walled `open_pbr_surface` glass, with a transmission depth.
///
/// The depth is there to be ignored. MaterialX 1.39.3's graph attaches an
/// interior volume whenever `transmission_depth` is positive, thin-walled or
/// not; OpenPBR says a thin-walled surface has no interior. A tinted colour with
/// a depth would absorb inside a volume, so reading exactly the clear sheet's
/// transmission is what says there is none.
CompiledMaterial MakeThinWalledGlass(mx::DocumentPtr libraries,
                                     const GlslCompiler& compiler,
                                     const std::string& shadeKernel,
                                     float ior, bool thinWalled,
                                     const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr surface = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
    SetValue(surface, "base_weight", 0.0f);
    SetValue(surface, "specular_roughness", 0.0f);
    SetValue(surface, "specular_ior", ior);
    SetValue(surface, "transmission_weight", 1.0f);
    SetValue(surface, "transmission_color", mx::Color3(0.5f, 0.5f, 0.5f));
    SetValue(surface, "transmission_depth", 0.5f);
    SetValue(surface, "geometry_thin_walled", thinWalled);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A thin-walled `open_pbr_surface` with whatever else the caller sets.
///
/// The OpenPBR Playground's thin-walled materials are not bare sheets: its
/// paint spill is thin-walled *with subsurface*, its MeetMat thin-walled with an
/// anisotropic coat, its bottle thin-walled with a thin film and an anisotropic
/// specular. A sheet on its own was the only thing measured when thin-walled
/// mode was built, and a sheet on its own is exactly what stayed correct.
CompiledMaterial MakeThinWalledSurface(
    mx::DocumentPtr libraries, const GlslCompiler& compiler,
    const std::string& shadeKernel, const std::string& name,
    const std::vector<std::pair<std::string, float>>& inputs,
    bool thinWalled = true)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr surface = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
    SetValue(surface, "geometry_thin_walled", thinWalled);
    // White everywhere a colour would otherwise absorb: OpenPBR's own defaults
    // include a base colour of 0.8, and a furnace measures what the *transport*
    // keeps, not what the asset's palette does.
    for (const char* colour : {"base_color", "specular_color", "coat_color",
                               "subsurface_color", "transmission_color",
                               "fuzz_color"}) {
        SetValue(surface, colour, mx::Color3(1.0f, 1.0f, 1.0f));
    }
    for (const auto& [input, value] : inputs) {
        SetValue(surface, input, value);
    }
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);
    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// Instantiate a *named* nodedef, rather than letting the category pick one.
///
/// `layer` is two nodedefs with the same category and the same output type:
/// `ND_layer_bsdf`, whose base is a BSDF, and `ND_layer_vdf`, whose base is a
/// VDF. Adding one by category resolves to the first, and connecting a VDF to
/// a base input declared BSDF then produces a graph that generates, compiles,
/// and silently layers the surface over a null closure -- a slab enclosing a
/// vacuum read 0.8095 against one before this existed. The name is the only
/// way to say which of the two is meant.
mx::NodePtr AddNodeOfDef(mx::DocumentPtr doc, const std::string& nodeDef,
                         const std::string& name)
{
    mx::NodeDefPtr definition = doc->getNodeDef(nodeDef);
    if (!definition) {
        std::fprintf(stderr, "  no nodedef '%s'\n", nodeDef.c_str());
        return nullptr;
    }
    return doc->addNodeInstance(definition, name);
}

/// A slab whose interior scatters, with the coefficients authored directly.
///
/// The structure is the one `open_pbr_surface` generates for a transmissive
/// material, built by hand: a reflection lobe layered over a transmission lobe
/// that in turn carries the volume, which is
/// `layer(R, layer_vdf(T, anisotropic_vdf))`. Going through it by hand rather
/// than through OpenPBR is the point -- OpenPBR derives its coefficients from a
/// colour and a depth, so a test written against it cannot state the medium it
/// is testing, and an earlier attempt at spectral scattering was reverted
/// against a measurement taken that way.
///
/// Neither the interface nor the layering is the thing under test. The same
/// graph without the volume is `MakeLayeredDielectric`, gated on its own at
/// 0.9953, so whatever this slab reads that the layered dielectric does not
/// belongs to the interior.
CompiledMaterial MakeScatteringMedium(mx::DocumentPtr libraries,
                                      const GlslCompiler& compiler,
                                      const std::string& shadeKernel,
                                      const mx::Vector3& absorption,
                                      const mx::Vector3& scattering,
                                      float anisotropy,
                                      const std::string& name,
                                      float ior = 1.5f,
                                      float roughness = 0.0f)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr reflection = AddNode(doc, "dielectric_bsdf", "dr", "BSDF");
    SetValue(reflection, "weight", 1.0f);
    SetValue(reflection, "ior", ior);
    SetValue(reflection, "roughness", mx::Vector2(roughness, roughness));
    reflection->setInputValue("scatter_mode", std::string("R"), "string");

    mx::NodePtr transmission = AddNode(doc, "dielectric_bsdf", "dt", "BSDF");
    SetValue(transmission, "weight", 1.0f);
    SetValue(transmission, "ior", ior);
    SetValue(transmission, "roughness", mx::Vector2(roughness, roughness));
    transmission->setInputValue("scatter_mode", std::string("T"), "string");

    mx::NodePtr volume = AddNode(doc, "anisotropic_vdf", "vd", "VDF");
    // vector3, not color3: these are coefficients per unit distance and the
    // nodedef says so. Authoring them as a colour would put a medium's
    // parameters through a colour pipeline they are not colours in.
    SetValue(volume, "absorption", absorption);
    SetValue(volume, "scattering", scattering);
    SetValue(volume, "anisotropy", anisotropy);

    mx::NodePtr interior = AddNodeOfDef(doc, "ND_layer_vdf", "lv");
    Connect(interior, "top", transmission);
    Connect(interior, "base", volume);

    mx::NodePtr layered = AddNodeOfDef(doc, "ND_layer_bsdf", "ly");
    Connect(layered, "top", reflection);
    Connect(layered, "base", interior);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", layered);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A subsurface material, for the conservation and colour gates the transport
/// needs.
///
/// `subsurface_bsdf` with unit albedo absorbs nothing whatever it does with the
/// light -- reflect it as a Lambertian, or carry it through a random walk and
/// out somewhere else -- so a closed body of it in a uniform environment must
/// render one either way. With an albedo below one the same furnace measures
/// something else entirely: the colour that comes back out, which is the
/// quantity van de Hulst's inversion exists to make equal to the authored one.
CompiledMaterial MakeSubsurfaceMaterial(mx::DocumentPtr libraries,
                                        const GlslCompiler& compiler,
                                        const std::string& shadeKernel,
                                        const mx::Color3& radius,
                                        const std::string& name,
                                        const mx::Color3& colour =
                                            mx::Color3(1.0f, 1.0f, 1.0f),
                                        float anisotropy = 0.0f)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr bsdf = AddNode(doc, "subsurface_bsdf", "ss", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "color", colour);
    SetValue(bsdf, "radius", radius);   // color3 in the nodedef, not vector3
    SetValue(bsdf, "anisotropy", anisotropy);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

CompiledMaterial MakeAbsorbingMaterial(mx::DocumentPtr libraries,
                                       const GlslCompiler& compiler,
                                       const std::string& shadeKernel,
                                       float ior,
                                       const mx::Color3& transmissionColour,
                                       float depth,
                                       const std::string& name,
                                       const mx::Color3& scatter =
                                           mx::Color3(0.0f, 0.0f, 0.0f),
                                       float anisotropy = 0.0f,
                                       float dispersionScale = 0.0f,
                                       float abbeNumber = 20.0f,
                                       // Dense and strongly coloured, and
                                       // never selected: see the note at the
                                       // call to SetValue below.
                                       const mx::Color3& subsurfaceRadius =
                                           mx::Color3(0.02f, 0.005f, 0.01f),
                                       const mx::Color3& subsurfaceColour =
                                           mx::Color3(0.9f, 0.1f, 0.4f))
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    // Built as `open_pbr_surface` rather than by wiring `anisotropic_vdf` under
    // a `layer` by hand, because this is the route a real asset takes: OpenPBR
    // is what decides that a transmissive material with a depth carries its
    // colour in the volume instead of on the surface, and it derives the
    // coefficient itself as -log(colour) / depth.
    mx::NodePtr surface = AddNode(doc, "open_pbr_surface", "s", "surfaceshader");
    SetValue(surface, "base_weight", 0.0f);
    SetValue(surface, "specular_roughness", 0.0f);
    SetValue(surface, "specular_ior", ior);
    SetValue(surface, "transmission_weight", 1.0f);
    SetValue(surface, "transmission_color", transmissionColour);
    SetValue(surface, "transmission_depth", depth);
    SetValue(surface, "transmission_scatter", scatter);
    SetValue(surface, "transmission_scatter_anisotropy", anisotropy);
    // Authored on the surface node, which is the only place they can be. The
    // generated program will accept both and read neither, which is why they
    // have to be read back off the document instead.
    SetValue(surface, "transmission_dispersion_scale", dispersionScale);
    SetValue(surface, "transmission_dispersion_abbe_number", abbeNumber);
    // Zero weight, and a subsurface that would be visible if the weight were
    // ever ignored. `open_pbr_surface` instantiates `subsurface_bsdf`
    // unconditionally and gates it with a `mix` on this weight, so these two
    // inputs reach a closure that publishes a medium for every OpenPBR material
    // in the scene. They are authored here, rather than left at their defaults,
    // so that the furnaces below fail if a transmissive surface ever enters the
    // subsurface interior instead of its own.
    SetValue(surface, "subsurface_weight", 0.0f);
    SetValue(surface, "subsurface_color", subsurfaceColour);
    SetValue(surface, "subsurface_radius", 1.0f);
    SetValue(surface, "subsurface_radius_scale", subsurfaceRadius);
    SetValue(surface, "coat_weight", 0.0f);
    SetValue(surface, "fuzz_weight", 0.0f);

    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A smooth dielectric that only reflects, for measuring Fresnel directly.
///
/// `dielectric_bsdf` with zero roughness and the default "R" scatter mode: no
/// diffuse underneath, no transmission, nothing but the Fresnel curve. Under a
/// uniform environment that makes the rendered value *be* the reflectance at
/// the viewing angle, which is the one number a glass material is right or
/// wrong by.
CompiledMaterial MakeDielectricMaterial(mx::DocumentPtr libraries,
                                        const GlslCompiler& compiler,
                                        const std::string& shadeKernel,
                                        float ior,
                                        const std::string& name,
                                        float roughness = 0.0f,
                                        const std::string& scatterMode = "R")
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr bsdf = AddNode(doc, "dielectric_bsdf", "di", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "ior", ior);
    SetValue(bsdf, "roughness", mx::Vector2(roughness, roughness));
    bsdf->setInputValue("scatter_mode", scatterMode, "string");

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// Glass by an artistic Fresnel: `generalized_schlick_bsdf` in its RT mode.
///
/// Four per cent at normal incidence, from which the closure recovers an index
/// of 1.5 to bend by.
CompiledMaterial MakeSchlickGlass(mx::DocumentPtr libraries,
                                  const GlslCompiler& compiler,
                                  const std::string& shadeKernel,
                                  const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr bsdf = AddNode(doc, "generalized_schlick_bsdf", "gs", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "color0", mx::Color3(0.04f, 0.04f, 0.04f));
    SetValue(bsdf, "color82", mx::Color3(1.0f, 1.0f, 1.0f));
    SetValue(bsdf, "color90", mx::Color3(1.0f, 1.0f, 1.0f));
    SetValue(bsdf, "roughness", mx::Vector2(0.0f, 0.0f));
    bsdf->setInputValue("scatter_mode", std::string("RT"), "string");

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A material whose colour *is* its texture coordinate.
///
/// Every image node reads through `texcoord`, so this asks the one question
/// that matters about UVs without needing an image on disk: does the value the
/// kernel interpolated reach the material at all, and the right way round.
CompiledMaterial MakeTexcoordMaterial(mx::DocumentPtr libraries,
                                      const GlslCompiler& compiler,
                                      const std::string& shadeKernel,
                                      const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr uv = AddNode(doc, "texcoord", "uv", "vector2");

    // The nodedef is named rather than inferred: `convert` is overloaded on its
    // input type, and a node created before its input is connected resolves to
    // the float overload and then fails to generate.
    mx::NodePtr colour = doc->addNode("convert", "c", "color3");
    colour->setNodeDefString("ND_convert_vector2_color3");
    if (mx::InputPtr in = colour->addInput("in", "vector2")) {
        in->setConnectedNode(uv);
    }

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "roughness", 0.0f);
    Connect(bsdf, "color", colour);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A material whose albedo is its own world-space tangent.
///
/// The tangent is not a value a material invents: it is the direction the
/// surface moves in as `u` increases, so it belongs to the *parameterisation*
/// and the kernel has to solve it from the triangle. Making it the albedo is
/// the only way to see it from a rendered image.
CompiledMaterial MakeTangentMaterial(mx::DocumentPtr libraries,
                                     const GlslCompiler& compiler,
                                     const std::string& shadeKernel,
                                     const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr tangent = AddNode(doc, "tangent", "t", "vector3");
    SetValue(tangent, "space", std::string("world"));

    // Named rather than inferred, for the reason MakeTexcoordMaterial gives:
    // `convert` is overloaded on its input type and resolves to the wrong
    // overload before the input is connected.
    mx::NodePtr colour = doc->addNode("convert", "c", "color3");
    colour->setNodeDefString("ND_convert_vector3_color3");
    if (mx::InputPtr in = colour->addInput("in", "vector3")) {
        in->setConnectedNode(tangent);
    }

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "roughness", 0.0f);
    Connect(bsdf, "color", colour);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A material whose albedo is its own world-space shading normal.
///
/// The only way to read back what the kernel interpolated. Every other view of
/// a normal is filtered through a lighting response, which hides a normal that
/// is merely the *wrong* one as long as it still faces the light.
CompiledMaterial MakeNormalMaterial(mx::DocumentPtr libraries,
                                    const GlslCompiler& compiler,
                                    const std::string& shadeKernel,
                                    const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr normal = AddNode(doc, "normal", "n", "vector3");
    SetValue(normal, "space", std::string("world"));

    mx::NodePtr colour = doc->addNode("convert", "c", "color3");
    colour->setNodeDefString("ND_convert_vector3_color3");
    if (mx::InputPtr in = colour->addInput("in", "vector3")) {
        in->setConnectedNode(normal);
    }

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "roughness", 0.0f);
    Connect(bsdf, "color", colour);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// What a space-probe material transforms, and how it reads the answer.
struct SpaceProbe {
    std::string transform;      // transformpoint, transformvector, transformnormal
    std::string fromSpace;
    std::string toSpace;
    // The geometry node the transform reads -- `position` or `normal` -- in
    // `sourceSpace`; empty for the constant `constant` instead.
    std::string source;
    std::string sourceSpace;
    mx::Vector3 constant;
    int component = 0;          // which component of the result is read
    float threshold = 0.0f;
    bool redAbove = true;       // red when the component is above the threshold
};

/// A material whose albedo says which side of a threshold one component of a
/// MaterialX space transform lands on: red on the side `probe` expects, green
/// on the other.
///
/// A switch rather than the value itself because an albedo cannot carry a
/// negative coordinate, and because each probe is placed so that the identity
/// -- what a transform comes out as when its matrix never arrives -- lands on
/// the green side.
CompiledMaterial MakeSpaceProbeMaterial(mx::DocumentPtr libraries,
                                        const GlslCompiler& compiler,
                                        const std::string& shadeKernel,
                                        const SpaceProbe& probe,
                                        const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr transform = AddNode(doc, probe.transform, "t", "vector3");
    SetValue(transform, "fromspace", probe.fromSpace);
    SetValue(transform, "tospace", probe.toSpace);
    if (probe.source.empty()) {
        SetValue(transform, "in", probe.constant);
    } else {
        mx::NodePtr source = AddNode(doc, probe.source, "g", "vector3");
        SetValue(source, "space", probe.sourceSpace);
        Connect(transform, "in", source);
    }

    mx::NodePtr component = AddNode(doc, "extract", "e", "float");
    Connect(component, "in", transform);
    SetValue(component, "index", probe.component);

    // ifgreater: value1 > value2 ? in1 : in2.
    mx::NodePtr colour = AddNode(doc, "ifgreater", "c", "color3");
    if (probe.redAbove) {
        Connect(colour, "value1", component);
        SetValue(colour, "value2", probe.threshold);
    } else {
        SetValue(colour, "value1", probe.threshold);
        Connect(colour, "value2", component);
    }
    SetValue(colour, "in1", mx::Color3(0.8f, 0.1f, 0.1f));
    SetValue(colour, "in2", mx::Color3(0.1f, 0.8f, 0.1f));

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "roughness", 0.0f);
    Connect(bsdf, "color", colour);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A material whose albedo is a sampled image.
///
/// The file name is never opened: the test publishes the decoded image straight
/// into the scene's texture pool and points the material's one slot at it, so
/// this asks about the renderer's sampling convention without involving an
/// image decoder or a file on disk.
CompiledMaterial MakeImageMaterial(mx::DocumentPtr libraries,
                                   const GlslCompiler& compiler,
                                   const std::string& shadeKernel,
                                   const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr uv = AddNode(doc, "texcoord", "uv", "vector2");

    mx::NodePtr image = doc->addNode("image", "orientation", "color3");
    image->setNodeDefString("ND_image_color3");
    if (mx::InputPtr file = image->addInput("file", "filename")) {
        file->setValueString("orientation.png");
    }
    if (mx::InputPtr texcoord = image->addInput("texcoord", "vector2")) {
        texcoord->setConnectedNode(uv);
    }

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "roughness", 0.0f);
    Connect(bsdf, "color", image);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    CompiledMaterial compiled = CompileMaterial(doc, compiler, shadeKernel, name);
    // One image, at pool slot 0.
    compiled.textureSlots = {0};
    return compiled;
}

/// The traversal kernels for the cut-out materials among `materials`, built
/// the way the Hydra material compiler builds them (CompileTraversal), with the
/// library's images at `textureSlots` in the pool.
TraversalPrograms CompileTraversal(const std::vector<CompiledMaterial>& materials,
                                   mx::DocumentPtr libraries,
                                   const GlslCompiler& compiler,
                                   const PathTracer& tracer,
                                   std::vector<std::uint32_t> textureSlots = {})
{
    TraversalPrograms programs;
    std::vector<std::pair<std::uint32_t, std::string>> cutout;
    for (std::size_t i = 0; i < materials.size(); ++i) {
        if (!materials[i].cutoutOpacity.empty()) {
            cutout.emplace_back(static_cast<std::uint32_t>(i),
                                materials[i].cutoutOpacity);
        }
    }
    if (cutout.empty()) {
        return programs;
    }

    std::string error;
    const OpacityLibrary opacityLibrary =
        OpacityLibraryDocument(cutout, libraries, &error);
    const mx::OutputPtr& output = opacityLibrary.output;
    if (!output) {
        std::fprintf(stderr, "  opacity library: %s\n", error.c_str());
        return programs;
    }
    mx::ShaderGeneratorPtr generator = PathTracerShaderGenerator::create();
    mx::GenContext genContext(generator);
    genContext.registerSourceCodeSearchPath(DefaultMaterialXSourceSearchPath());
    genContext.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
    const mx::ShaderPtr shader =
        generator->generate("opacity_library", output, genContext);
    const std::string library = shader->getSourceCode(mx::Stage::PIXEL);

    auto compile = [&](const std::string& kernel, const char* name) {
        GlslCompileOptions options;
        options.moduleName = name;
        const GlslCompileResult compiled =
            compiler.Compile(SpliceOpacityLibrary(kernel, library), options);
        if (!compiled.ok) {
            std::fprintf(stderr, "  %s failed:\n%s\n", name, compiled.log.c_str());
        }
        return compiled.spirv;
    };
    programs.extendSpirv = compile(tracer.ExtendKernelSource(), "extend.opacity");
    programs.shadowSpirv = compile(tracer.ShadowKernelSource(), "shadow.opacity");
    programs.textureSlots = std::move(textureSlots);
    for (const auto& entry : cutout) {
        programs.cutoutMaterials.push_back(entry.first);
    }
    return programs;
}

/// A grey `standard_surface` with a constant opacity.
///
/// `standard_surface` takes its opacity as a colour and reduces it to a float
/// through `luminance` and `extract` inside its own graph, so a constant one
/// is folded to a value on the host (AuthoredCutoutOpacity) and reaches the
/// library as a constant.
CompiledMaterial MakeStandardSurfaceWithOpacity(mx::DocumentPtr libraries,
                                                const GlslCompiler& compiler,
                                                const std::string& shadeKernel,
                                                float opacity,
                                                const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    mx::NodePtr shader = AddNode(doc, "standard_surface", "ss", "surfaceshader");
    SetValue(shader, "base", 1.0f);
    SetValue(shader, "base_color", mx::Color3(0.6f, 0.6f, 0.6f));
    SetValue(shader, "specular", 0.0f);
    SetValue(shader, "opacity", mx::Color3(opacity, opacity, opacity));
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", shader);
    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A grey `open_pbr_surface` with a constant `geometry_opacity`, which OpenPBR
/// defines as the surface's presence.
CompiledMaterial MakeOpenPbrWithOpacity(mx::DocumentPtr libraries,
                                        const GlslCompiler& compiler,
                                        const std::string& shadeKernel,
                                        float opacity, const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    mx::NodePtr shader = AddNode(doc, "open_pbr_surface", "op", "surfaceshader");
    SetValue(shader, "base_color", mx::Color3(0.8f, 0.8f, 0.8f));
    SetValue(shader, "specular_weight", 0.0f);
    SetValue(shader, "geometry_opacity", opacity);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", shader);
    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// A grey `UsdPreviewSurface` whose opacity is the red channel of image
/// "mask", cut at `opacityThreshold` 0.5 -- the leaf-card idiom.
///
/// With `masked` false the image is not connected and the opacity is one, for
/// the opaque reference the masked one is compared with.
CompiledMaterial MakeMaskedPreviewSurface(mx::DocumentPtr libraries,
                                          const GlslCompiler& compiler,
                                          const std::string& shadeKernel,
                                          bool masked, const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    mx::NodePtr shader = AddNode(doc, "UsdPreviewSurface", "ups", "surfaceshader");
    SetValue(shader, "diffuseColor", mx::Color3(0.6f, 0.6f, 0.6f));
    SetValue(shader, "roughness", 1.0f);
    SetValue(shader, "opacityThreshold", 0.5f);
    if (masked) {
        mx::NodePtr uv = AddNode(doc, "texcoord", "uv", "vector2");
        mx::NodePtr image = doc->addNode("image", "mask", "float");
        image->setNodeDefString("ND_image_float");
        if (mx::InputPtr file = image->addInput("file", "filename")) {
            file->setValueString("mask.png");
        }
        if (mx::InputPtr texcoord = image->addInput("texcoord", "vector2")) {
            texcoord->setConnectedNode(uv);
        }
        Connect(shader, "opacity", image);
    }
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", shader);
    CompiledMaterial compiled = CompileMaterial(doc, compiler, shadeKernel, name);
    if (masked) {
        compiled.textureSlots = {0};
    }
    return compiled;
}

/// White diffuse transmission and nothing else: `translucent_bsdf`.
CompiledMaterial MakeTranslucentMaterial(mx::DocumentPtr libraries,
                                         const GlslCompiler& compiler,
                                         const std::string& shadeKernel,
                                         const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);
    mx::NodePtr bsdf = AddNode(doc, "translucent_bsdf", "t", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "color", mx::Color3(1.0f, 1.0f, 1.0f));
    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);
    return CompileMaterial(doc, compiler, shadeKernel, name);
}

/// Two texels across: black on the left, white on the right.
TextureImage MakeHalfMask()
{
    TextureImage image;
    image.width = 2;
    image.height = 1;
    image.debugName = "mask";
    image.texels = {0, 0, 0, 255, 255, 255, 255, 255};
    return image;
}

/// A material whose one image is a UDIM set of three tiles.
///
/// The tiles are 1001, 1002 and 1012: right of the first and above it, with
/// 1011 deliberately absent so the set is neither contiguous nor a full
/// rectangle. Real sets are not: ALab's turntable ships 1001 to 1007 and then
/// 1013, and a lookup that assumed `first + offset` would pass on a contiguous
/// set and fail on that one.
CompiledMaterial MakeUdimMaterial(mx::DocumentPtr libraries,
                                  const GlslCompiler& compiler,
                                  const std::string& shadeKernel,
                                  const std::string& name)
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(libraries);

    mx::NodePtr uv = AddNode(doc, "texcoord", "uv", "vector2");

    mx::NodePtr image = doc->addNode("image", "tiles", "color3");
    image->setNodeDefString("ND_image_color3");
    if (mx::InputPtr file = image->addInput("file", "filename")) {
        file->setValueString("tiles.<UDIM>.png");
    }
    if (mx::InputPtr texcoord = image->addInput("texcoord", "vector2")) {
        texcoord->setConnectedNode(uv);
    }
    // The value a sample outside the set reads. Distinct from every tile, so
    // the test can tell "no tile there" from "the wrong tile".
    if (mx::InputPtr fallback = image->addInput("default", "color3")) {
        fallback->setValueString("0.0, 0.0, 0.0");
    }

    mx::NodePtr bsdf = AddNode(doc, "oren_nayar_diffuse_bsdf", "d", "BSDF");
    SetValue(bsdf, "weight", 1.0f);
    SetValue(bsdf, "roughness", 0.0f);
    Connect(bsdf, "color", image);

    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
    Connect(surface, "bsdf", bsdf);
    SetValue(surface, "opacity", 1.0f);
    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
    Connect(material, "surfaceshader", surface);

    CompiledMaterial compiled = CompileMaterial(
        doc, compiler, shadeKernel, name,
        {{"tiles_file", std::vector<int>{1001, 1002, 1012}}});
    // Three tiles, at pool slots 0, 1 and 2, in ascending tile order -- which
    // is the order the generator assigned them.
    compiled.textureSlots = {0, 1, 2};
    return compiled;
}

/// One colour, with its first texel column black.
///
/// Solid would be the obvious thing and would test nothing at a seam: a filter
/// that wraps off the right edge of a solid tile comes back with the same
/// colour it left. The dark column is what makes a wrap visible -- a fetch near
/// the *right* edge that reaches past it returns a blend with this column
/// instead of the tile's colour, and the difference is half the brightness.
TextureImage MakeTileTexture(std::uint8_t r, std::uint8_t g, std::uint8_t b,
                             const char* name)
{
    // Four texels across, deliberately coarse. The band a wrap corrupts is one
    // texel wide, and at this frame's resolution a tile is about twenty pixels,
    // so an eight-texel tile puts the whole artefact inside two pixels and a
    // finer one hides it completely. Four texels makes it measurable.
    constexpr std::uint32_t kSize = 4;
    TextureImage image;
    image.width = kSize;
    image.height = kSize;
    image.debugName = name;
    image.texels.assign(static_cast<std::size_t>(kSize) * kSize * 4, 255);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kSize + x) * 4;
            const bool dark = (x == 0);
            image.texels[i + 0] = dark ? 0 : r;
            image.texels[i + 1] = dark ? 0 : g;
            image.texels[i + 2] = dark ? 0 : b;
        }
    }
    return image;
}

/// An image in four solid quadrants, in the renderer's own row order: row 0 is
/// v = 0.
///
///     v = 1   blue    white
///     v = 0   red     green
///             u = 0   u = 1
///
/// Sized well above 2x2 on purpose. Four texels would be filtered into one
/// smooth gradient by the linear sampler and no point on the surface would
/// carry a single quadrant's colour; solid blocks make the middle of each
/// quadrant exact.
TextureImage MakeOrientationTexture()
{
    constexpr std::uint32_t kSize = 64;
    TextureImage image;
    image.width = kSize;
    image.height = kSize;
    image.debugName = "orientation";
    image.texels.resize(static_cast<std::size_t>(kSize) * kSize * 4);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const bool right = x >= kSize / 2;
            const bool top = y >= kSize / 2;
            const std::size_t i = (static_cast<std::size_t>(y) * kSize + x) * 4;
            image.texels[i + 0] = (!top && !right) || (top && right) ? 255 : 0;
            image.texels[i + 1] = (!top && right) || (top && right) ? 255 : 0;
            image.texels[i + 2] = (top && !right) || (top && right) ? 255 : 0;
            image.texels[i + 3] = 255;
        }
    }
    return image;
}

/// A half-float latitude-longitude dome, `lit(u, v)` deciding each texel.
///
/// Half-float on purpose: it is the format an HDRI arrives in, and the only one
/// that can carry a dome's real range. The two values used here -- 1.0 and 0.0
/// -- are exactly representable, so the test needs no float-to-half conversion
/// of its own and cannot be wrong about one.
template <typename Lit>
TextureImage MakeDome(std::uint32_t width, std::uint32_t height, Lit lit)
{
    constexpr std::uint16_t kOne = 0x3c00;   // 1.0h
    constexpr std::uint16_t kZero = 0x0000;

    TextureImage dome;
    dome.width = width;
    dome.height = height;
    dome.format = TexelFormat::Rgba16Sfloat;
    dome.debugName = "dome";
    dome.texels.assign(static_cast<std::size_t>(width) * height * 8, 0);

    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / float(width);
            const float v = (static_cast<float>(y) + 0.5f) / float(height);
            const std::uint16_t value = lit(u, v) ? kOne : kZero;
            const std::size_t texel =
                (static_cast<std::size_t>(y) * width + x) * 4;
            for (int c = 0; c < 3; ++c) {
                std::memcpy(dome.texels.data() + (texel + c) * 2, &value,
                            sizeof(value));
            }
            std::memcpy(dome.texels.data() + (texel + 3) * 2, &kOne,
                        sizeof(kOne));
        }
    }
    return dome;
}

MeshPrototype MakeQuad()
{
    MeshPrototype prototype;
    prototype.debugName = "quad";
    prototype.positions = {-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, 1, 0};
    prototype.indices = {0, 1, 2, 0, 2, 3};
    prototype.normals = {0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1};
    return prototype;
}

/// A closed sphere of unit radius, for a furnace that probes every angle.
///
/// The two flat quads the other furnaces use only ever present a surface at the
/// angles the camera happens to look through it at, which for a delta
/// refraction is one angle per pixel and never a steep one. A sphere presents
/// every angle of incidence at once, including everything past the critical
/// angle, and it is closed, so a path inside it cannot leave by the side and
/// take the environment early. Both of those are needed to see an energy error
/// that is zero at normal incidence and grows away from it.
MeshPrototype MakeSphere(int rings = 48, int segments = 96)
{
    MeshPrototype prototype;
    prototype.debugName = "sphere";
    constexpr double kPi = 3.14159265358979323846;
    for (int ring = 0; ring <= rings; ++ring) {
        const double theta = kPi * double(ring) / double(rings);
        for (int segment = 0; segment <= segments; ++segment) {
            const double phi = 2.0 * kPi * double(segment) / double(segments);
            const auto x = static_cast<float>(std::sin(theta) * std::cos(phi));
            const auto y = static_cast<float>(std::cos(theta));
            const auto z = static_cast<float>(std::sin(theta) * std::sin(phi));
            prototype.positions.insert(prototype.positions.end(), {x, y, z});
            prototype.normals.insert(prototype.normals.end(), {x, y, z});
        }
    }
    const int stride = segments + 1;
    for (int ring = 0; ring < rings; ++ring) {
        for (int segment = 0; segment < segments; ++segment) {
            const auto a = static_cast<std::uint32_t>(ring * stride + segment);
            const auto b = static_cast<std::uint32_t>(a + stride);
            // Wound so the *geometric* normal faces out. Authored normals are
            // not enough: which side of an interface a transmission crosses is
            // decided from the geometric normal, so an inside-out sphere shades
            // plausibly -- the closures read the shading normal and never
            // notice -- while every path that leaves it is recorded as
            // *entering* the medium it just left. Half the interior walks then
            // run outside the sphere with no boundary ahead of them at all.
            prototype.indices.insert(prototype.indices.end(),
                                     {a, a + 1u, b, a + 1u, b + 1u, b});
        }
    }
    return prototype;
}

/// Faces of the cube [-1, 1]^3, wound so each geometric normal faces out.
///
/// `faces` is a mask over +X, -X, +Y, -Y, +Z, -Z in that order (bit 0 is +X),
/// so a closed box is 0x3F and its lid alone 0x04: a body of water can then
/// be built the way a tiled ocean is, out of pieces that only close together.
MeshPrototype MakeBoxFaces(unsigned faces, const char* name)
{
    MeshPrototype prototype;
    prototype.debugName = name;
    for (int face = 0; face < 6; ++face) {
        if ((faces & (1u << face)) == 0u) {
            continue;
        }
        const int axis = face / 2;
        const float sign = (face % 2) == 0 ? 1.0f : -1.0f;
        // The two in-plane axes, ordered so that u x v is the outward normal.
        const int a = (axis + 1) % 3;
        const int b = (axis + 2) % 3;
        const auto base = static_cast<std::uint32_t>(prototype.positions.size() / 3);
        const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (const auto& corner : corners) {
            float p[3] = {0, 0, 0};
            float n[3] = {0, 0, 0};
            p[axis] = sign;
            p[a] = corner[0];
            p[b] = corner[1] * sign;
            n[axis] = sign;
            prototype.positions.insert(prototype.positions.end(), {p[0], p[1], p[2]});
            prototype.normals.insert(prototype.normals.end(), {n[0], n[1], n[2]});
        }
        prototype.indices.insert(prototype.indices.end(),
                                 {base, base + 1u, base + 2u, base, base + 2u, base + 3u});
    }
    return prototype;
}

/// A camera at `eye` looking along `forward`, USD convention: it looks down
/// its own -Z, so that column is -forward.
RenderCamera LookAlong(const float eye[3], const float forward[3], float tanHalfFov)
{
    const auto normalise = [](float v[3]) {
        const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (int i = 0; i < 3; ++i) {
            v[i] /= length;
        }
    };
    float z[3] = {-forward[0], -forward[1], -forward[2]};
    normalise(z);
    // x = up x z with up = +Y, unless the view is straight up or down.
    float up[3] = {0.0f, 1.0f, 0.0f};
    if (std::abs(z[1]) > 0.99f) {
        up[1] = 0.0f;
        up[2] = 1.0f;
    }
    float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2],
                  up[0] * z[1] - up[1] * z[0]};
    normalise(x);
    const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2],
                        z[0] * x[1] - z[1] * x[0]};
    RenderCamera camera;
    for (int i = 0; i < 3; ++i) {
        camera.cameraToWorld[0 + i] = x[i];
        camera.cameraToWorld[4 + i] = y[i];
        camera.cameraToWorld[8 + i] = z[i];
        camera.cameraToWorld[12 + i] = eye[i];
    }
    camera.tanHalfFov = tanHalfFov;
    camera.aspect = 1.0f;
    return camera;
}

Transform3x4 Transform(float sx, float sy, float sz, float tx, float ty, float tz)
{
    Transform3x4 t;
    t.m[0] = sx;  t.m[3] = tx;
    t.m[5] = sy;  t.m[7] = ty;
    t.m[10] = sz; t.m[11] = tz;
    return t;
}

/// The settings of every test but the caustics' own: camera paths alone, which is
/// what these measure. Photons from a lamp would deliver part of it, and they are
/// slow in pictures this small, which trace them a few at a time.
struct PathSettings : RenderSettings {
    PathSettings() { causticLamps = false; }
};

/// Camera looking down -Z from +Z, USD convention.
RenderCamera LookDownZ(float distance)
{
    RenderCamera camera;
    // Column-major identity with a translation in the last column.
    camera.cameraToWorld[12] = 0.0f;
    camera.cameraToWorld[13] = 0.0f;
    camera.cameraToWorld[14] = distance;
    camera.tanHalfFov = 0.5f;
    camera.aspect = 1.0f;
    return camera;
}

/// A camera at `distance` down +Z, with a projection the depth guide can be
/// checked against in closed form.
///
/// `worldToClip` is what the depth AOV is defined in terms of, so a test that
/// leaves it at the identity is not testing depth at all. This builds the same
/// composition the Hydra layer does -- the view matrix times a standard
/// perspective projection with a [-1, 1] clip range -- so the depth of a plane
/// at a known distance can be predicted rather than merely eyeballed.
RenderCamera LookDownZWithClip(float distance, float nearPlane, float farPlane)
{
    RenderCamera camera = LookDownZ(distance);

    // Column-major, as GLSL reads it. The view matrix is the inverse of a pure
    // translation down +Z, so it translates by -distance; the projection is the
    // textbook one, negating and scaling z into [-1, 1].
    const float f = 1.0f / camera.tanHalfFov;
    const float range = nearPlane - farPlane;
    float clip[16] = {0};
    clip[0] = f / camera.aspect;             // column 0, row 0
    clip[5] = f;                             // column 1, row 1
    clip[10] = (farPlane + nearPlane) / range;
    clip[11] = -1.0f;                        // column 2, row 3: w = -z_view
    clip[14] = 2.0f * farPlane * nearPlane / range;
    // The view translation folded in: z_view = z_world - distance.
    clip[14] += clip[10] * -distance;
    clip[15] = distance;                     // w picks up -(z - distance)
    std::memcpy(camera.worldToClip, clip, sizeof(clip));
    return camera;
}

/// The depth the guide should report for a plane at `z` in world space.
double ExpectedNdcDepth(float z, float distance, float nearPlane, float farPlane)
{
    const double viewZ = static_cast<double>(z) - distance;   // negative, ahead
    const double range = nearPlane - farPlane;
    const double clipZ =
        (farPlane + nearPlane) / range * viewZ + 2.0 * farPlane * nearPlane / range;
    const double clipW = -viewZ;
    return (clipZ / clipW + 1.0) * 0.5;
}

struct Pixel { float r, g, b; };

Pixel At(const std::vector<float>& image, float u, float v)
{
    const auto x = static_cast<std::uint32_t>(u * (kWidth - 1));
    const auto y = static_cast<std::uint32_t>(v * (kHeight - 1));
    const std::size_t i = (static_cast<std::size_t>(y) * kWidth + x) * 4;
    return {image[i], image[i + 1], image[i + 2]};
}

/// The mean of a square window, for assertions about *colour*.
///
/// Spectral transport has chromatic noise where RGB transport has none: a
/// pixel's colour comes from four wavelengths drawn at random, so a grey
/// surface renders a slightly different grey in every pixel and converges only
/// in the mean. A single-pixel read of a colour ratio is therefore measuring
/// the sampler as much as the renderer. Averaging a window costs nothing here,
/// because every test that uses one asks about a region that is uniform by
/// construction.
Pixel Window(const std::vector<float>& image, float u, float v, int halfWidth)
{
    const auto cx = static_cast<int>(u * (kWidth - 1));
    const auto cy = static_cast<int>(v * (kHeight - 1));
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    int count = 0;
    for (int y = cy - halfWidth; y <= cy + halfWidth; ++y) {
        for (int x = cx - halfWidth; x <= cx + halfWidth; ++x) {
            if (x < 0 || y < 0 || x >= static_cast<int>(kWidth) ||
                y >= static_cast<int>(kHeight)) {
                continue;
            }
            const std::size_t i =
                (static_cast<std::size_t>(y) * kWidth + x) * 4;
            r += image[i];
            g += image[i + 1];
            b += image[i + 2];
            ++count;
        }
    }
    if (count == 0) {
        return {};
    }
    return {static_cast<float>(r / count), static_cast<float>(g / count),
            static_cast<float>(b / count)};
}

float Luminance(const Pixel& p)
{
    return 0.2126f * p.r + 0.7152f * p.g + 0.0722f * p.b;
}

/// Write a PPM so a failure can be looked at rather than only read about.
void SavePpm(const std::vector<float>& image, const std::string& name)
{
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("hdclaude-" + name + ".ppm");
    std::ofstream file(path, std::ios::binary);
    file << "P6\n" << kWidth << " " << kHeight << "\n255\n";
    // PPM stores its top row first and the renderer's row 0 is the bottom, so
    // the rows go out in reverse. Without this the debug images are upside
    // down while the renderer is right, which is a confusing way to hunt a bug.
    for (std::size_t row = 0; row < kHeight; ++row) {
      const std::size_t y = kHeight - 1 - row;
      for (std::size_t x = 0; x < kWidth; ++x) {
        const std::size_t i = y * kWidth + x;
        for (int c = 0; c < 3; ++c) {
            const float linear = image[i * 4 + static_cast<std::size_t>(c)];
            // sRGB encode for viewing only; the renderer's output is linear.
            const float encoded =
                linear <= 0.0031308f
                    ? linear * 12.92f
                    : 1.055f * std::pow(std::max(linear, 0.0f), 1.0f / 2.4f) - 0.055f;
            const auto byte = static_cast<unsigned char>(
                std::min(255.0f, std::max(0.0f, encoded * 255.0f + 0.5f)));
            file.put(static_cast<char>(byte));
        }
      }
    }
    std::printf("  wrote %s\n", path.string().c_str());
}

/// Whether to run a section: all of them, or with `HDCLAUDE_RENDER_TESTS` set the
/// ones whose title has that text in it. For working on one of them; the whole
/// file takes minutes. What several sections share is always set up.
bool Selected(const char* title)
{
    static const char* const only = std::getenv("HDCLAUDE_RENDER_TESTS");
    return only == nullptr || std::strstr(title, only) != nullptr;
}

}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::printf("hdClaudeRenderTests\n");
    if (const char* only = std::getenv("HDCLAUDE_RENDER_TESTS")) {
        std::printf("  NOT THE WHOLE TEST: only sections named like \"%s\"\n", only);
    }

    // NGX names instance and device extensions it will not initialise without,
    // and they have to be enabled when the instance and the device are created
    // -- which is why this is a construction-time thing and cannot be arranged
    // later by whatever decides to reconstruct a frame. Without it the backend
    // reports that the *device* cannot run DLSS, which is both untrue and
    // unfixable from where it is read.
    //
    // Safe to install unconditionally: with no SDK it names nothing, and the
    // context only enables extensions a device actually has, so a machine that
    // will never run DLSS is unaffected.
    const NgxRequirementProvider ngxProvider;

    std::unique_ptr<VulkanContext> context;
    try {
        VulkanContextOptions options;
        options.enableValidation = true;
        options.requirementProviders.push_back(&ngxProvider);
        context = std::make_unique<VulkanContext>(options);
    } catch (const VulkanError& error) {
        std::printf("SKIP: no usable Vulkan device (%s)\n", error.what());
        return hdclaude_test::kSkipReturnCode;
    }
    if (!context->ValidationEnabled()) {
        std::fprintf(stderr, "FAIL: validation layer unavailable\n");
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
    try {
        VulkanAllocator allocator(*context);
        std::printf("  building path tracer (shaders: %s)\n", HDCLAUDE_SHADER_DIR);
        PathTracer tracer(*context, allocator, HDCLAUDE_SHADER_DIR);
        std::printf("  kernels compiled\n");
        mx::DocumentPtr libraries = LoadDefaultMaterialXLibraries();

        std::vector<CompiledMaterial> materials;
        materials.push_back(MakeDiffuseMaterial(libraries, compiler,
                                                tracer.ShadeKernelSource(),
                                                mx::Color3(0.8f, 0.8f, 0.8f),
                                                "white"));
        materials.push_back(MakeDiffuseMaterial(libraries, compiler,
                                                tracer.ShadeKernelSource(),
                                                mx::Color3(0.8f, 0.1f, 0.1f),
                                                "red"));
        for (const CompiledMaterial& material : materials) {
            CHECK(!material.spirv.empty());
        }
        if (materials[0].spirv.empty()) {
            return hdclaude_test::Summarize("hdClaudeRenderTests");
        }

        PathSettings settings;
        // Lights are probed through their geometry here, and read through a
        // mirror in several of these; the render default is off.
        settings.lightGeometry = true;
        settings.samplesPerPixel = 32;
        settings.maxBounces = 3;

        // --- A lit quad ------------------------------------------------------
        if (Selected("A lit quad")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, materials);

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            SavePpm(image, "lit-quad");

            const Pixel centre = At(image, 0.5f, 0.5f);
            const Pixel corner = At(image, 0.02f, 0.02f);

            std::printf("  quad centre  %.4f %.4f %.4f\n", centre.r, centre.g,
                        centre.b);
            std::printf("  background   %.4f %.4f %.4f\n", corner.r, corner.g,
                        corner.b);

            // The surface is lit, so it is brighter than the sky behind it.
            CHECK(Luminance(centre) > Luminance(corner));
            // And it is finite and positive: a NaN or a negative would survive
            // an eyeball check of a tone-mapped image.
            CHECK(std::isfinite(centre.r) && centre.r > 0.0f);
            CHECK(std::isfinite(centre.g) && centre.g > 0.0f);
            CHECK(std::isfinite(centre.b) && centre.b > 0.0f);
            // A grey material under a warm sun stays near-neutral.
            CHECK_NEAR(centre.r / centre.g, 1.0, 0.25);
        }

        // --- A sample that is not finite --------------------------------------
        //
        // Two rect lights side by side, seen directly, one of them with an
        // infinite radiance. The film counts the samples that met it and leaves
        // them out, so the pixels the two share are the mean of the samples that
        // met the other, and nothing in the image is NaN.
        if (Selected("A sample that is not finite")) {
            Scene lights;
            for (int side = 0; side < 2; ++side) {
                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[0] = side == 0 ? -8.0f : 8.0f;
                rect.position[2] = 1.0f;
                rect.direction[2] = 1.0f;
                rect.uAxis[0] = 8.0f;
                rect.vAxis[1] = 8.0f;
                rect.area = 16.0f * 16.0f;
                for (float& channel : rect.radiance) {
                    channel = side == 0 ? 0.5f
                                        : std::numeric_limits<float>::infinity();
                }
                lights.lights.push_back(rect);
            }
            tracer.SetScene(lights, materials);
            const std::uint64_t before = tracer.NonFiniteSamples();
            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            const std::uint64_t left = tracer.NonFiniteSamples() - before;
            std::size_t broken = 0;
            for (const float value : image) {
                broken += !std::isfinite(value);
            }
            const Pixel good = Window(image, 0.25f, 0.5f, 8);
            const Pixel bad = Window(image, 0.75f, 0.5f, 8);
            // The column where the lights meet, whichever of the middle two has
            // samples of both.
            const Pixel seam = Window(image, 0.5f, 0.5f, 1);
            std::printf("  left out %llu samples; %zu values not finite; %.4f "
                        "beside %.4f, %.4f where they meet\n",
                        static_cast<unsigned long long>(left), broken, good.g,
                        bad.g, seam.g);
            CHECK_EQ(broken, std::size_t(0));
            CHECK_NEAR(static_cast<double>(left),
                       0.5 * kWidth * kHeight * settings.samplesPerPixel,
                       0.02 * kWidth * kHeight * settings.samplesPerPixel);
            CHECK_NEAR(good.g, 0.5, 0.02);
            CHECK_EQ(bad.g, 0.0f);

            // And a scene with nothing wrong in it counts none.
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, materials);
            const std::uint64_t clean = tracer.NonFiniteSamples();
            tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            CHECK_EQ(tracer.NonFiniteSamples(), clean);
        }

        // --- Guides are read back when they are asked for ----------------------
        if (Selected("Guides are read back when they are asked for")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, materials);
            FrameDescription description;
            description.width = kWidth;
            description.height = kHeight;
            description.camera = LookDownZWithClip(4.0f, 1.0f, 100.0f);
            description.settings = settings;
            description.settings.samplesPerPixel = 1;
            const FrameResult whole =
                tracer.EndFrame(tracer.BeginFrame(description));

            description.settings.guides = {false, false, false, false, false};
            FrameResult bare = tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(bare.Valid());
            CHECK(bare.depth.empty() && bare.motion.empty() && bare.pick.empty() &&
                  bare.normalRoughness.empty() && bare.diffuseAlbedo.empty() &&
                  bare.specularAlbedo.empty() && bare.specularHitDistance.empty());

            // The device still has them, and they are the same ones: the frame
            // before was of the same samples.
            CHECK(tracer.FetchGuides(GuideReads{}, &bare));
            CHECK(!whole.depth.empty() && bare.depth == whole.depth);
            CHECK(!whole.pick.empty() && bare.pick == whole.pick);
            CHECK(!whole.normalRoughness.empty() &&
                  bare.normalRoughness == whole.normalRoughness);
            CHECK(bare.specularHitDistance == whole.specularHitDistance);

            // Until another frame is begun.
            FrameResult older = bare;
            tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(!tracer.FetchGuides(GuideReads{}, &older));
        }

        // --- A frame traced at a part of its size -------------------------------
        if (Selected("A downsampled frame is shown whole and leaves nothing behind")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, materials);
            FrameDescription description;
            description.width = kWidth;
            description.height = kHeight;
            description.camera = LookDownZWithClip(4.0f, 1.0f, 100.0f);
            description.settings = settings;
            description.settings.samplesPerPixel = 2;
            const FrameResult whole =
                tracer.EndFrame(tracer.BeginFrame(description));
            const std::uint64_t held = allocator.DeviceLocalBytesUsed();

            // Three does not divide the frame, and its picture is not shifted
            // for it: a hit is where the whole frame has one, away from edges.
            for (const std::uint32_t factor : {2u, 3u, 16u}) {
                description.downsample = factor;
                const FrameResult part =
                    tracer.EndFrame(tracer.BeginFrame(description));
                CHECK(part.Valid() && part.accumulationReset);
                CHECK_EQ(part.width, kWidth);
                CHECK_EQ(part.height, kHeight);
                CHECK_EQ(part.renderWidth, (kWidth + factor - 1) / factor);
                CHECK_EQ(part.renderHeight, (kHeight + factor - 1) / factor);
                CHECK_EQ(part.image.size(), whole.image.size());
                CHECK_EQ(part.depth.size(),
                         std::size_t(part.renderWidth) * part.renderHeight);
                CHECK_EQ(tracer.LastTracedPixels(),
                         std::uint64_t(part.renderWidth) * part.renderHeight);
                const std::vector<float> depth = hdclaude::UpsampleNearest(
                    part.depth, 1, part.renderWidth, part.renderHeight, kWidth,
                    kHeight);
                std::size_t disagree = 0;
                std::size_t hits = 0;
                for (std::size_t i = 0; i < depth.size(); ++i) {
                    hits += whole.depth[i] < 1.0f ? 1 : 0;
                    disagree += (depth[i] < 1.0f) != (whole.depth[i] < 1.0f) ? 1 : 0;
                }
                // An edge is off by one traced pixel at most, on each side.
                CHECK(hits > 0);
                CHECK(disagree <= std::size_t(4) * factor * std::max(kWidth, kHeight));
                std::printf("  one pixel in %u: %zu of %zu pixels hit, %zu at the "
                            "edge disagree\n",
                            factor, hits, depth.size(), disagree);

                // The room for the whole frame was kept, so going from one to
                // the other allocates nothing.
                CHECK_EQ(allocator.DeviceLocalBytesUsed(), held);

                // And the frame after it is the one there would have been,
                // though its caller did not ask for the film to be cleared.
                description.downsample = 1;
                description.settings.resetAccumulation = false;
                const FrameResult after =
                    tracer.EndFrame(tracer.BeginFrame(description));
                CHECK(after.accumulationReset);
                CHECK(after.image == whole.image);
                CHECK(after.depth == whole.depth);
                CHECK(after.pick == whole.pick);
                description.settings.resetAccumulation = true;
            }

            // An interactive frame's extents are its backend's to choose.
            description.mode = hdclaude::RenderMode::Interactive;
            description.downsample = 4;
            const FrameResult interactive =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK_EQ(interactive.renderWidth, kWidth);
        }

        // --- Working colour space ---------------------------------------------
        //
        // The working space changes the film's primaries and nothing about the
        // transport of a colour inside Rec.709, which still upsamples through
        // the Rec.709 table. So the lit red quad, rendered in ACEScg and
        // converted back to Rec.709, must be the Rec.709 render to within the
        // rounding of a matrix product: the sampler is deterministic, so the
        // two renders trace the same paths.
        //
        // And it changes what happens to a colour *outside* Rec.709. An
        // emitter authored in ACEScg outside Rec.709 arrives with a negative
        // Rec.709 component; in lin_rec709 it is clipped before it becomes a
        // spectrum, and in acescg it goes through the ACEScg table whole. Seen
        // directly, its colour must come back closer to what was authored --
        // measured in XYZ, which is independent of either space.
        if (Selected("Working colour space")) {
            const WorkingColorSpace* acescg = FindWorkingColorSpace("acescg");
            CHECK(acescg != nullptr);

            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 1, true});
            tracer.SetScene(scene, materials);

            RenderSettings rec709 = settings;
            rec709.workingColorSpace = "lin_rec709";
            RenderSettings aces = settings;
            aces.workingColorSpace = "acescg";
            const std::vector<float> narrow =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), rec709);
            const std::vector<float> wide =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), aces);
            double worst = 0.0;
            double scale = 0.0;
            for (std::size_t i = 0; i + 3 < narrow.size(); i += 4) {
                const Vec3 back = acescg->toLinearRec709 *
                                  Vec3{wide[i], wide[i + 1], wide[i + 2]};
                worst = std::max({worst, std::fabs(double(back.x) - narrow[i]),
                                  std::fabs(double(back.y) - narrow[i + 1]),
                                  std::fabs(double(back.z) - narrow[i + 2])});
                scale = std::max({scale, double(narrow[i]), double(narrow[i + 1]),
                                  double(narrow[i + 2])});
            }
            std::printf("  acescg render back in lin_rec709: worst difference %.2e "
                        "of a peak of %.3f\n",
                        worst, scale);
            CHECK(worst < 1.0e-4 * std::max(scale, 1.0));

            // An emitter seen directly: a rect light facing the camera and
            // filling the frame, in a colour outside Rec.709.
            const Vec3 authored{0.12f, 0.45f, 0.10f};  // ACEScg
            const Vec3 target = acescg->toXyz * authored;
            const Vec3 radiance = acescg->toLinearRec709 * authored;
            Scene lit;
            Light rect;
            rect.type = static_cast<std::uint32_t>(LightType::Rect);
            rect.position[2] = 1.0f;
            rect.direction[2] = 1.0f;
            rect.uAxis[0] = 8.0f;
            rect.vAxis[1] = 8.0f;
            rect.area = 16.0f * 16.0f;
            rect.radiance[0] = radiance.x;
            rect.radiance[1] = radiance.y;
            rect.radiance[2] = radiance.z;
            lit.lights.push_back(rect);
            tracer.SetScene(lit, materials);

            RenderSettings seen = settings;
            seen.samplesPerPixel = 64;
            for (float& channel : seen.environmentColor) {
                channel = 0.0f;
            }
            seen.workingColorSpace = "lin_rec709";
            const Pixel clipped =
                Window(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), seen), 0.5f,
                       0.5f, 24);
            seen.workingColorSpace = "acescg";
            const Pixel whole =
                Window(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), seen), 0.5f,
                       0.5f, 24);
            const double viaRec709 = DeltaE2000(
                XyzToLab(target),
                XyzToLab(LinearSrgbToXyz({clipped.r, clipped.g, clipped.b})));
            const double viaAces = DeltaE2000(
                XyzToLab(target),
                XyzToLab(acescg->toXyz * Vec3{whole.r, whole.g, whole.b}));
            std::printf("  ACEScg emitter outside Rec.709: dE2000 %.2f in acescg, "
                        "%.2f in lin_rec709\n",
                        viaAces, viaRec709);
            CHECK(viaAces < 2.0);
            CHECK(viaRec709 > 2.0 * viaAces);
        }

        // --- Retroreflection (MaterialX 1.39.5) ---------------------------------
        //
        // What the closure validation cannot see: *where* the lobe points. A
        // glossy conductor card turned 45 degrees about Y, a small light just
        // above the camera. An ordinary reflection sends the light off to the
        // side, so the card is dark; a retroreflective one sends it back where
        // it came from, which is the camera, so the card is bright.
        if (Selected("Retroreflection (MaterialX 1.39.5)")) {
            mx::DocumentPtr probe = mx::createDocument();
            probe->importLibrary(libraries);
            const mx::NodeDefPtr conductorDef = probe->getNodeDef("ND_conductor_bsdf");
            if (!conductorDef || !conductorDef->getActiveInput("retroreflective")) {
                std::printf("  retroreflection: not in this MaterialX; skipped\n");
            } else {
                const auto metal = [&](bool retroreflective, const std::string& name) {
                    mx::DocumentPtr doc = mx::createDocument();
                    doc->importLibrary(libraries);
                    mx::NodePtr bsdf = AddNode(doc, "conductor_bsdf", "c", "BSDF");
                    SetValue(bsdf, "weight", 1.0f);
                    SetValue(bsdf, "roughness", mx::Vector2(0.15f, 0.15f));
                    SetValue(bsdf, "retroreflective", retroreflective);
                    mx::NodePtr surface = AddNode(doc, "surface", "s", "surfaceshader");
                    Connect(surface, "bsdf", bsdf);
                    SetValue(surface, "opacity", 1.0f);
                    mx::NodePtr material = AddNode(doc, "surfacematerial", "m", "material");
                    Connect(material, "surfaceshader", surface);
                    return CompileMaterial(doc, compiler, tracer.ShadeKernelSource(), name);
                };
                const std::vector<CompiledMaterial> metals = {
                    metal(false, "metal.mirror"), metal(true, "metal.retro")};
                CHECK(!metals[0].spirv.empty() && !metals[1].spirv.empty());

                const float quarter = 0.25f * 3.14159265f;
                Transform3x4 turned;
                turned.m[0] = std::cos(quarter);   turned.m[2] = std::sin(quarter);
                turned.m[8] = -std::sin(quarter);  turned.m[10] = std::cos(quarter);

                Light lamp;
                lamp.type = static_cast<std::uint32_t>(LightType::Rect);
                lamp.position[1] = 0.25f;
                lamp.position[2] = 3.6f;
                lamp.direction[2] = -1.0f;
                lamp.uAxis[0] = 0.1f;
                lamp.vAxis[1] = 0.1f;
                lamp.area = 0.2f * 0.2f;
                for (float& channel : lamp.radiance) {
                    channel = 2000.0f;
                }

                RenderSettings dark = settings;
                dark.samplesPerPixel = 64;
                for (int i = 0; i < 3; ++i) {
                    dark.environmentColor[i] = 0.0f;
                    dark.sunRadiance[i] = 0.0f;
                }
                float centre[2] = {0.0f, 0.0f};
                for (std::uint32_t which = 0; which < 2; ++which) {
                    Scene scene;
                    scene.prototypes.push_back(MakeQuad());
                    scene.instances.push_back({0, turned, which, true});
                    scene.lights.push_back(lamp);
                    tracer.SetScene(scene, metals);
                    const Pixel p = Window(
                        tracer.Render(kWidth, kHeight, LookDownZ(4.0f), dark), 0.5f,
                        0.5f, 6);
                    centre[which] = Luminance(p);
                }
                std::printf("  retroreflection: card centre %.4f ordinary, %.4f "
                            "retroreflective\n",
                            centre[0], centre[1]);
                CHECK(std::isfinite(centre[0]) && std::isfinite(centre[1]));
                CHECK(centre[1] > 10.0f * std::max(centre[0], 1.0e-4f));
            }
        }

        // --- No lights: facing ratio -------------------------------------------
        //
        // A scene with no light and no dome, shaded by facing ratio rather than
        // lit by the stand-in sun and sky. The quad faces the camera head on,
        // so its centre is its albedo. Not exactly in any one sample: the path
        // ends at the surface, but it carries four random wavelengths, so a
        // pixel's colour converges as any other does. The background is the
        // colour asked for, and a red quad stays red, which a grey of the
        // albedo's luminance would not.
        //
        // Then the same scene with one light in it, which takes the fallback
        // away: the background is the black environment again, not the grey.
        if (Selected("No lights: facing ratio")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, materials);

            RenderSettings unlit = settings;
            unlit.fallbackLighting = RenderSettings::FallbackLighting::FacingRatio;
            unlit.samplesPerPixel = 64;
            for (int i = 0; i < 3; ++i) {
                unlit.environmentColor[i] = 0.0f;
                unlit.fallbackBackground[i] = 0.05f;
            }

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), unlit);
            SavePpm(image, "facing-ratio-quad");
            const Pixel centre = Window(image, 0.5f, 0.5f, 8);
            const Pixel corner = Window(image, 0.04f, 0.04f, 3);
            std::printf("  facing ratio: quad %.4f %.4f %.4f, background %.4f "
                        "(expected 0.80, 0.05)\n",
                        centre.r, centre.g, centre.b, corner.g);
            CHECK_NEAR(centre.r, 0.8, 0.02);
            CHECK_NEAR(centre.g, 0.8, 0.02);
            CHECK_NEAR(centre.b, 0.8, 0.02);
            CHECK_NEAR(corner.r, 0.05, 0.004);
            CHECK_NEAR(corner.g, 0.05, 0.004);
            CHECK_NEAR(corner.b, 0.05, 0.004);

            scene.instances[0].material = 1;
            tracer.SetScene(scene, materials);
            const Pixel red =
                Window(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), unlit),
                       0.5f, 0.5f, 8);
            std::printf("  facing ratio, red: %.4f %.4f %.4f (expected 0.80 "
                        "0.10 0.10)\n",
                        red.r, red.g, red.b);
            CHECK_NEAR(red.r, 0.8, 0.03);
            CHECK_NEAR(red.g, 0.1, 0.03);
            CHECK_NEAR(red.b, 0.1, 0.03);

            Light rect;
            rect.type = static_cast<std::uint32_t>(LightType::Rect);
            rect.position[2] = 2.0f;
            rect.direction[2] = -1.0f;
            rect.uAxis[0] = 0.5f;
            rect.vAxis[1] = 0.5f;
            rect.area = 1.0f;
            rect.radiance[0] = rect.radiance[1] = rect.radiance[2] = 1.0f;
            scene.lights.push_back(rect);
            tracer.SetScene(scene, materials);
            const Pixel lit = At(
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), unlit), 0.02f, 0.02f);
            std::printf("  with a light, background %.4f (expected 0)\n", lit.g);
            CHECK(lit.g < 0.005f);
        }

        // --- The instance array reads the same from either memory ------------
        //
        // Scene::hostInstanceData moves the top-level instance array to system
        // memory, where shading reads each hit's transform across the bus. The
        // bytes are the same, so the picture must be the same to the bit. A
        // turned, unevenly scaled placement makes the transform matter, and a
        // placement naming a prototype that does not exist sits between the
        // others: it is an inactive entry in the instance array, and the red
        // placement after it is only red if indices still line up past it.
        if (Selected("The instance array reads the same from either memory")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            Transform3x4 turned = Transform(1.0f, 1.0f, 1.0f, 1.4f, 0.0f, 0.0f);
            // A quarter turn about z of a quad scaled 0.5 by 0.3.
            const float rows[12] = {0.0f, -0.3f, 0.0f, 1.4f,
                                    0.5f, 0.0f,  0.0f, 0.0f,
                                    0.0f, 0.0f,  1.0f, 0.0f};
            std::memcpy(turned.m, rows, sizeof(rows));
            scene.instances.push_back(
                {0, Transform(0.4f, 0.4f, 1.0f, -1.4f, 0.0f, 0.0f), 0, true});
            scene.instances.push_back({0, turned, 1, true});
            scene.instances.push_back(
                {7, Transform(1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f), 0, true});
            scene.instances.push_back(
                {0, Transform(0.4f, 0.4f, 1.0f, 0.0f, 0.0f, 0.0f), 1, true});

            scene.hostInstanceData = false;
            tracer.SetScene(scene, materials);
            const std::vector<float> device =
                tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
            scene.hostInstanceData = true;
            tracer.SetScene(scene, materials);
            const std::vector<float> host =
                tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
            SavePpm(host, "host-instance-data");

            CHECK(device.size() == host.size());
            CHECK(std::memcmp(device.data(), host.data(),
                              device.size() * sizeof(float)) == 0);

            const Pixel centre = At(host, 0.5f, 0.5f);
            const Pixel left = At(host, 0.19f, 0.5f);
            std::printf("  past the inactive entry %.4f %.4f %.4f\n", centre.r,
                        centre.g, centre.b);
            CHECK(centre.r > centre.g * 2.0f);
            CHECK(left.g > left.r * 0.5f);

            // The same placements through several top-level structures: one
            // placement a chunk, and three, so the last chunk is short and the
            // inactive entry sits at a chunk's edge. Each ray is traced
            // through every chunk keeping the nearest hit, and a placement's
            // index is its chunk's base plus its index within it, so the
            // picture must not move.
            for (const std::uint32_t chunk : {1u, 3u}) {
                scene.tlasChunkSize = chunk;
                tracer.SetScene(scene, materials);
                const std::vector<float> chunked =
                    tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
                std::printf("  chunks of %u: %s\n", chunk,
                            std::memcmp(chunked.data(), host.data(),
                                        host.size() * sizeof(float)) == 0
                                ? "identical"
                                : "DIFFERENT");
                CHECK(chunked.size() == host.size());
                CHECK(std::memcmp(chunked.data(), host.data(),
                                  host.size() * sizeof(float)) == 0);
            }
        }

        // --- 16-bit and 32-bit indices shade the same triangles ---------------
        //
        // A mesh of at most 65,536 vertices is stored with 16-bit indices, two
        // to a word, and read back by halves in surface_point.glsl; a larger
        // one keeps 32-bit indices. The same quad with 70,000 unused vertices
        // appended crosses the line without changing a triangle, so the two
        // must render to the bit.
        if (Selected("16-bit and 32-bit indices shade the same triangles")) {
            Scene narrow;
            narrow.prototypes.push_back(MakeQuad());
            narrow.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(narrow, materials);
            const std::vector<float> sixteen =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);

            Scene wide = narrow;
            MeshPrototype& padded = wide.prototypes[0];
            const std::size_t extra = 70000;
            const bool hasNormals = !padded.normals.empty();
            const bool hasUvs = !padded.uvs.empty() && !padded.uvsPerCorner;
            for (std::size_t i = 0; i < extra; ++i) {
                padded.positions.insert(padded.positions.end(), {0.0f, 0.0f, -50.0f});
                if (hasNormals) {
                    padded.normals.insert(padded.normals.end(), {0.0f, 0.0f, 1.0f});
                }
                if (hasUvs) {
                    padded.uvs.insert(padded.uvs.end(), {0.0f, 0.0f});
                }
            }
            CHECK(padded.VertexCount() > 65536);
            tracer.SetScene(wide, materials);
            const std::vector<float> thirtyTwo =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);

            CHECK(sixteen.size() == thirtyTwo.size());
            CHECK(std::memcmp(sixteen.data(), thirtyTwo.data(),
                              sixteen.size() * sizeof(float)) == 0);
            const Pixel centre = At(thirtyTwo, 0.5f, 0.5f);
            CHECK(Luminance(centre) > 0.0f);
        }

        // --- Material identity is per instance -------------------------------
        if (Selected("Material identity is per instance")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back(
                {0, Transform(0.8f, 0.8f, 1.0f, -1.0f, 0.0f, 0.0f), 0, true});
            scene.instances.push_back(
                {0, Transform(0.8f, 0.8f, 1.0f, 1.0f, 0.0f, 0.0f), 1, true});
            tracer.SetScene(scene, materials);

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
            SavePpm(image, "two-materials");

            const Pixel left = At(image, 0.28f, 0.5f);
            const Pixel right = At(image, 0.72f, 0.5f);
            std::printf("  left (white) %.4f %.4f %.4f\n", left.r, left.g, left.b);
            std::printf("  right (red)  %.4f %.4f %.4f\n", right.r, right.g,
                        right.b);

            // Two instances of one prototype, two materials. Each shade
            // pipeline must claim only its own instances, so the red one is
            // red and the white one is not.
            CHECK(right.r > right.g * 2.0f);
            CHECK_NEAR(left.r / left.g, 1.0, 0.25);
        }

        // --- The material sort covers each material's paths and no others ----
        //
        // The claim the per-material dispatch rests on: a shading pipeline is
        // dispatched over the paths that hit *its* material, not over the
        // frame. That is invisible in an image -- dispatching every pipeline
        // over every path and discarding the misfits produces the same picture
        // at several times the cost -- so it is asserted against the counts the
        // sort wrote, which is also the only place those GPU-written counters
        // are ever read.
        //
        // One sample and one bounce, so the counts left on the device describe
        // the camera rays and nothing else.
        if (Selected("The material sort covers each material's paths and no others")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back(
                {0, Transform(0.8f, 0.8f, 1.0f, -1.0f, 0.0f, 0.0f), 0, true});
            scene.instances.push_back(
                {0, Transform(0.8f, 0.8f, 1.0f, 1.0f, 0.0f, 0.0f), 1, true});
            tracer.SetScene(scene, materials);

            PathSettings single;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            single.lightGeometry = true;
            single.samplesPerPixel = 1;
            single.maxBounces = 1;
            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(6.0f), single);
            const std::vector<std::uint32_t> counts = tracer.MaterialCounts();

            // The same frame with the geometry moved behind the camera, which
            // makes every pixel a background pixel.
            //
            // Comparing against the environment constant no longer works: with
            // spectral transport a background pixel is a four-wavelength
            // estimate of the environment's spectrum, so it lands near the
            // authored colour rather than exactly on it and every pixel differs
            // from it. But the sampler is seeded from the pixel, the sample
            // index and the bounce and from nothing else, so a pixel that only
            // ever saw the environment draws the same packet in both renders
            // and comes back bit-identical. A pixel that hit a quad does not.
            Scene empty = scene;
            empty.instances[0].transform =
                Transform(0.8f, 0.8f, 1.0f, -1.0f, 0.0f, 1000.0f);
            empty.instances[1].transform =
                Transform(0.8f, 0.8f, 1.0f, 1.0f, 0.0f, 1000.0f);
            tracer.SetScene(empty, materials);
            const std::vector<float> background =
                tracer.Render(kWidth, kHeight, LookDownZ(6.0f), single);
            CHECK_EQ(counts.size(), std::size_t(2));
            if (counts.size() == 2) {
                // Every pixel that is not the untouched background hit one of
                // the two quads, so the groups must account for exactly those
                // and no more. A background pixel carries the environment
                // constant unchanged, which no lit surface in this scene
                // produces.
                std::size_t hits = 0;
                for (std::size_t i = 0; i < kWidth * kHeight; ++i) {
                    if (image[i * 4] != background[i * 4] ||
                        image[i * 4 + 1] != background[i * 4 + 1] ||
                        image[i * 4 + 2] != background[i * 4 + 2]) {
                        ++hits;
                    }
                }
                std::printf("  sorted %u + %u paths, %zu shaded pixels\n",
                            counts[0], counts[1], hits);

                CHECK_EQ(std::size_t(counts[0]) + counts[1], hits);
                CHECK(counts[0] > 0);
                CHECK(counts[1] > 0);
                // Two congruent quads placed symmetrically, so neither group
                // may have swallowed the other's paths.
                CHECK_NEAR(double(counts[0]) / double(counts[1]), 1.0, 0.05);
            }
        }

        // --- Per-material dispatch scales with the object, not the frame -----
        //
        // The phase 5 gate. A large pattern graph on one object must change
        // that object's shading cost and not the frame's, which is the whole
        // reason the integrator is wavefront. The same two-quad scene is timed
        // three ways: neither quad heavy, one heavy, both heavy. If shading is
        // per material, the one-heavy frame costs about half of what the
        // both-heavy frame adds; if every pipeline ran over every path it would
        // cost nearly all of it.
        if (Selected("Per-material dispatch scales with the object, not the frame")) {
            const CompiledMaterial heavyWhite = MakeDiffuseMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Color3(0.8f, 0.8f, 0.8f), "white_heavy", kHeavyOctaves);
            const CompiledMaterial heavyRed = MakeDiffuseMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Color3(0.8f, 0.1f, 0.1f), "red_heavy", kHeavyOctaves);
            CHECK(!heavyWhite.spirv.empty());
            CHECK(!heavyRed.spirv.empty());

            // Two quads filling the frame between them, at a resolution and a
            // sample count chosen so that shading dominates. At the 128-pixel
            // size the other assertions use, a frame is almost entirely queue
            // submission and the shading difference disappears into it -- which
            // is a statement about how small those scenes are, not about the
            // dispatch.
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back(
                {0, Transform(1.0f, 2.0f, 1.0f, -1.0f, 0.0f, 0.0f), 0, true});
            scene.instances.push_back(
                {0, Transform(1.0f, 2.0f, 1.0f, 1.0f, 0.0f, 0.0f), 1, true});

            PathSettings timed;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            timed.lightGeometry = true;
            timed.samplesPerPixel = 8;
            timed.maxBounces = 1;

            // The fastest of a few runs, after a warm-up frame: a slow one
            // measures the machine, a fast one measures the renderer. The
            // warm-up matters more than it looks -- the driver finishes
            // compiling a pipeline the first time it is dispatched, and a
            // 32-octave program takes tens of milliseconds to do that, which
            // is enough to swamp the shading this is measuring.
            auto timeScene = [&](const std::vector<CompiledMaterial>& set) {
                tracer.SetScene(scene, set);
                tracer.Render(kTimingSize, kTimingSize, LookDownZ(2.2f), timed);

                double best = 1.0e30;
                for (int run = 0; run < 5; ++run) {
                    const auto start = std::chrono::steady_clock::now();
                    tracer.Render(kTimingSize, kTimingSize, LookDownZ(2.2f), timed);
                    const std::chrono::duration<double, std::milli> elapsed =
                        std::chrono::steady_clock::now() - start;
                    best = std::min(best, elapsed.count());
                }
                return best;
            };

            // The baseline is measured at both ends and the faster taken. It is
            // the term the ratio below is most sensitive to -- it appears in the
            // numerator and the denominator -- and it is also the first thing
            // timed, so it carries whatever the GPU had not finished settling
            // into: clocks still ramping, a driver still compiling, a cache
            // still cold. A single warm-up render does not always clear that,
            // and when it does not the baseline reads slow, `added` collapses,
            // and the ratio explodes. This test failed twice on that and passed
            // on re-run both times, which is the signature.
            const double neitherFirst = timeScene({materials[0], materials[1]});
            const double one = timeScene({materials[0], heavyRed});
            const double both = timeScene({heavyWhite, heavyRed});
            const double neitherLast = timeScene({materials[0], materials[1]});
            const double neither = std::min(neitherFirst, neitherLast);

            std::printf("  shading %d-octave graph: none %.1f ms, one %.1f ms, "
                        "both %.1f ms\n",
                        kHeavyOctaves, neither, one, both);

            // Both quads carry the same number of paths, so one heavy material
            // should account for about half the added cost. The bound is loose
            // because this is a wall clock on a boosting GPU; what it has to
            // separate is half from all, and the pre-sort renderer sat at all.
            const double added = both - neither;
            CHECK(added > 0.0);
            if (added > 0.0) {
                const double share = (one - neither) / added;
                std::printf("  one heavy material costs %.2f of both\n", share);
                CHECK(share < 0.75);
            }
        }

        // --- Texture coordinates reach the material --------------------------
        //
        // A material whose albedo is its own UV, on a quad with authored UVs.
        // The image must brighten in red from left to right and in green from
        // bottom to top, which is what says the kernel's interpolated
        // coordinate arrived, in the right channel and the right orientation.
        //
        // Every image node in MaterialX reads through `texcoord`, so this is
        // the assertion standing behind every textured material.
        if (Selected("Texture coordinates reach the material")) {
            const CompiledMaterial uvMaterial = MakeTexcoordMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), "texcoord");
            CHECK(!uvMaterial.spirv.empty());

            MeshPrototype quad = MakeQuad();
            quad.uvs = {0, 0, 1, 0, 1, 1, 0, 1};

            Scene scene;
            scene.prototypes.push_back(quad);
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, {uvMaterial});

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            SavePpm(image, "texcoord");

            const Pixel left = At(image, 0.3f, 0.5f);
            const Pixel right = At(image, 0.7f, 0.5f);
            const Pixel bottom = At(image, 0.5f, 0.3f);
            const Pixel top = At(image, 0.5f, 0.7f);
            std::printf("  uv left %.4f right %.4f, bottom %.4f top %.4f\n",
                        left.r, right.r, bottom.g, top.g);

            CHECK(right.r > left.r * 1.5f);
            CHECK(top.g > bottom.g * 1.5f);
        }

        // --- Primvars reach the material that names them ---------------------
        //
        // A quad emitting a primvar, once for each layout a prototype can hold
        // it in, a prototype without it, one that has it under another type,
        // and one whose values are too many to be packed with the others.
        if (Selected("Primvars reach the material that names them")) {
            const CompiledMaterial emitter = MakePrimvarEmitter(
                libraries, compiler, tracer.ShadeKernelSource(), "primvar");
            CHECK(!emitter.spirv.empty());
            CHECK_EQ(emitter.primvarReads.size(), std::size_t(1));
            CHECK(!emitter.readsTexcoord);

            const auto bits = [](std::initializer_list<float> values) {
                std::vector<std::uint32_t> out(values.size());
                std::memcpy(out.data(), values.begin(),
                            values.size() * sizeof(float));
                return out;
            };
            const auto draw = [&](const MeshPrimvar* primvar) {
                MeshPrototype quad = MakeQuad();
                if (primvar != nullptr) {
                    quad.primvars.push_back(*primvar);
                }
                Scene scene;
                // One of something else first, so that a placement counted from
                // the scene's start and not the prototype's shows.
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(quad);
                scene.instances.push_back(
                    {0, Transform(0.1f, 0.1f, 1.0f, 50.0f, 0.0f, 0.0f), 0, true});
                scene.instances.push_back(
                    {1, Transform(1.0f, 2.0f, 1.0f, -1.0f, 0.0f, 0.0f), 0, true});
                scene.instances.push_back(
                    {1, Transform(1.0f, 2.0f, 1.0f, 1.0f, 0.0f, 0.0f), 0, true});
                tracer.SetScene(scene, {emitter});
                return tracer.Render(kWidth, kHeight, LookDownZ(2.2f), settings);
            };
            // The lower-right triangle and the upper-left of the first quad, and
            // the same of the second.
            const auto check = [&](const char* what, const MeshPrimvar* primvar,
                                   const std::array<std::array<float, 3>, 4>& want) {
                const std::vector<float> image = draw(primvar);
                const float at[4][2] = {{0.45f, 0.25f}, {0.05f, 0.75f},
                                        {0.95f, 0.25f}, {0.55f, 0.75f}};
                for (int i = 0; i < 4; ++i) {
                    const Pixel pixel = Window(image, at[i][0], at[i][1], 3);
                    const bool ok = std::abs(pixel.r - want[i][0]) < 0.02f &&
                                    std::abs(pixel.g - want[i][1]) < 0.02f &&
                                    std::abs(pixel.b - want[i][2]) < 0.02f;
                    if (!ok) {
                        std::fprintf(stderr,
                                     "  primvar %s at %d: %.3f %.3f %.3f, "
                                     "should be %.3f %.3f %.3f\n",
                                     what, i, pixel.r, pixel.g, pixel.b,
                                     want[i][0], want[i][1], want[i][2]);
                    }
                    CHECK(ok);
                }
            };
            using Colour = std::array<float, 3>;
            // A pixel's colour is of a few wavelengths a sample.
            const PathSettings shared = settings;
            settings.samplesPerPixel = 512;
            settings.maxBounces = 1;
            const Colour none = {0.0f, 0.0f, 1.0f};
            const Colour a = {0.9f, 0.2f, 0.1f};
            const Colour b = {0.1f, 0.7f, 0.3f};

            MeshPrimvar tint;
            tint.name = "tint";
            tint.kind = {3, false};
            check("absent", nullptr, {none, none, none, none});

            tint.interpolation = PrimvarInterpolation::Constant;
            tint.values = bits({0.9f, 0.2f, 0.1f});
            check("constant", &tint, {a, a, a, a});

            tint.interpolation = PrimvarInterpolation::Primitive;
            tint.values = bits({0.9f, 0.2f, 0.1f, 0.1f, 0.7f, 0.3f});
            check("primitive", &tint, {a, b, a, b});

            tint.interpolation = PrimvarInterpolation::Instance;
            check("instance", &tint, {a, a, b, b});

            tint.interpolation = PrimvarInterpolation::Corner;
            tint.values = bits({0.9f, 0.2f, 0.1f, 0.9f, 0.2f, 0.1f, 0.9f, 0.2f, 0.1f,
                                0.1f, 0.7f, 0.3f, 0.1f, 0.7f, 0.3f, 0.1f, 0.7f, 0.3f});
            check("corner", &tint, {a, b, a, b});

            tint.interpolation = PrimvarInterpolation::Vertex;
            tint.values = bits({0.9f, 0.2f, 0.1f, 0.9f, 0.2f, 0.1f,
                                0.9f, 0.2f, 0.1f, 0.9f, 0.2f, 0.1f});
            check("vertex", &tint, {a, a, a, a});

            tint.kind = {4, false};
            tint.values = bits({1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1});
            check("another type", &tint, {none, none, none, none});

            // As many values as geometry has, in a buffer of their own.
            MeshPrototype sheet;
            const int across = 100;
            std::vector<float> values;
            for (int row = 0; row <= across; ++row) {
                for (int column = 0; column <= across; ++column) {
                    const float u = float(column) / float(across);
                    const float v = float(row) / float(across);
                    const float corner[] = {2.0f * u - 1.0f, 2.0f * v - 1.0f, 0.0f};
                    sheet.positions.Mutable().insert(sheet.positions.Mutable().end(),
                                                     corner, corner + 3);
                    values.insert(values.end(), {u, v, 0.5f});
                    if (row < across && column < across) {
                        const auto at = static_cast<std::uint32_t>(
                            row * (across + 1) + column);
                        const std::uint32_t up = at + across + 1;
                        for (const std::uint32_t index :
                             {at, at + 1, up + 1, at, up + 1, up}) {
                            sheet.indices.Mutable().push_back(index);
                        }
                    }
                }
            }
            tint.kind = {3, false};
            std::vector<std::uint32_t> many(values.size());
            std::memcpy(many.data(), values.data(), values.size() * sizeof(float));
            tint.values = std::move(many);
            sheet.primvars.push_back(tint);
            Scene scene;
            scene.prototypes.push_back(sheet);
            scene.instances.push_back(
                {0, Transform(2.0f, 2.0f, 1.0f, 0.0f, 0.0f, 0.0f), 0, true});
            tracer.SetScene(scene, {emitter});
            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(2.2f), settings);
            const Pixel left = Window(image, 0.2f, 0.3f, 3);
            const Pixel right = Window(image, 0.8f, 0.7f, 3);
            std::printf("  primvar sheet left %.3f %.3f, right %.3f %.3f\n",
                        left.r, left.g, right.r, right.g);
            CHECK(left.r < 0.45f && left.g < 0.5f);
            CHECK(right.r > 0.55f && right.g > 0.5f);
            // Symmetric about the middle, whatever the camera's framing.
            CHECK_NEAR(left.r + right.r, 1.0f, 0.03f);
            CHECK_NEAR(left.g + right.g, 1.0f, 0.03f);
            CHECK_NEAR(left.b, 0.5f, 0.02f);
            settings = shared;
        }

        // --- The tangent follows the UVs, not the triangle's first edge ------
        //
        // A tangent-space normal map is defined against the texture's own axes:
        // its x perturbs the surface along increasing u. So the frame has to be
        // solved from how position and coordinate vary together across the
        // triangle. Taking the first edge instead also produces a unit vector
        // orthogonal to the normal -- it is simply a different rotation on
        // every triangle, which turns a normal map into per-triangle noise and
        // makes the two triangles of a quad disagree by ninety degrees.
        //
        // This quad's coordinates are laid out deliberately across its edges:
        // u runs along world +Y and v along world -X, while the first edge of
        // both triangles runs along +X. A material whose albedo is its own
        // tangent must therefore render *green*. The edge-derived tangent this
        // replaced rendered it red, and every chess piece and every OpenPBR
        // Playground surface read its normal map through that frame.
        if (Selected("The tangent follows the UVs, not the triangle's first edge")) {
            const CompiledMaterial tangentMaterial = MakeTangentMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), "tangent");
            CHECK(!tangentMaterial.spirv.empty());

            MeshPrototype quad = MakeQuad();
            // Vertices are (-1,-1), (1,-1), (1,1), (-1,1) in the XY plane.
            // u = (y + 1) / 2, v = (1 - x) / 2.
            quad.uvs = {0, 1, 0, 0, 1, 0, 1, 1};

            Scene scene;
            scene.prototypes.push_back(quad);
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, {tangentMaterial});

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            SavePpm(image, "tangent");

            const Pixel centre = At(image, 0.5f, 0.5f);
            std::printf("  tangent as albedo %.4f %.4f %.4f\n", centre.r,
                        centre.g, centre.b);

            // (0, 1, 0), not (1, 0, 0): green dominates, and by a lot, because
            // the two candidate frames are a right angle apart.
            CHECK(centre.g > 0.0f);
            CHECK(centre.g > centre.r * 4.0f);
            CHECK(centre.g > centre.b * 4.0f);
        }

        // --- Per-corner normals belong to a triangle, not to a vertex --------
        //
        // Face-varying normals are how a hard edge is authored: the two sides
        // of a crease need different normals at the same point, so they cannot
        // be stored per vertex at all. The kernel must therefore index them by
        // *primitive*, and a kernel that indexes them by vertex still produces
        // a plausible image -- it just averages the crease away.
        //
        // The two triangles of this quad are given normals that differ in a
        // channel the albedo shows directly: the lower-right half leans in x
        // and the upper-left half in y. Indexed by vertex, both halves would
        // read the same three entries and neither lean would appear.
        if (Selected("Per-corner normals belong to a triangle, not to a vertex")) {
            const CompiledMaterial normalMaterial = MakeNormalMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), "normal");
            CHECK(!normalMaterial.spirv.empty());

            MeshPrototype quad = MakeQuad();
            quad.normalsPerCorner = true;
            // Triangle 0 is (v0, v1, v2), the lower-right half; triangle 1 is
            // (v0, v2, v3), the upper-left. Both still lean towards the camera,
            // so both are lit and the difference is in the albedo alone.
            const float lean = 0.6f;
            const float face = 0.8f;
            quad.normals = {
                lean, 0.0f, face,  lean, 0.0f, face,  lean, 0.0f, face,
                0.0f, lean, face,  0.0f, lean, face,  0.0f, lean, face,
            };

            Scene scene;
            scene.prototypes.push_back(quad);
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, {normalMaterial});

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            SavePpm(image, "corner-normals");

            const Pixel lowerRight = At(image, 0.7f, 0.3f);
            const Pixel upperLeft = At(image, 0.3f, 0.7f);
            std::printf("  corner normals lower-right %.4f %.4f, "
                        "upper-left %.4f %.4f\n",
                        lowerRight.r, lowerRight.g, upperLeft.r, upperLeft.g);

            CHECK(lowerRight.r > lowerRight.g * 4.0f);
            CHECK(upperLeft.g > upperLeft.r * 4.0f);
        }

        // --- A furnace: a diffuse surface under a uniform sky -----------------
        //
        // The one lighting assertion with a closed form. A Lambertian surface
        // of albedo a under a uniform environment of radiance L leaves exactly
        // a*L, whatever the sampling strategy: the estimator integrates
        // f * L * cos over the hemisphere, and albedo/pi times pi is albedo.
        //
        // It is the test that says whether the environment is a *light* --
        // sampled by next-event estimation and weighted against BSDF sampling
        // -- or merely something a lucky ray runs into. The second answer also
        // converges, eventually, to a much noisier version of this number.
        if (Selected("A furnace: a diffuse surface under a uniform sky")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, {materials[0]});   // albedo 0.8, grey

            PathSettings furnace;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            furnace.lightGeometry = true;
            furnace.samplesPerPixel = 256;
            furnace.maxBounces = 2;
            // A white sky and no sun, so the only light in the scene is the one
            // being tested and the expected value has no second term.
            furnace.environmentColor[0] = 1.0f;
            furnace.environmentColor[1] = 1.0f;
            furnace.environmentColor[2] = 1.0f;
            furnace.sunRadiance[0] = 0.0f;
            furnace.sunRadiance[1] = 0.0f;
            furnace.sunRadiance[2] = 0.0f;

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), furnace);
            const Pixel centre = Window(image, 0.5f, 0.5f, 12);
            std::printf("  furnace: %.4f %.4f %.4f (expected 0.80)\n", centre.r,
                        centre.g, centre.b);

            // Five per cent, which is sampling noise at 256 samples and nothing
            // like the factor a missing strategy costs.
            CHECK_NEAR(centre.r, 0.8, 0.05);
            CHECK_NEAR(centre.g, 0.8, 0.05);
            CHECK_NEAR(centre.b, 0.8, 0.05);
        }

        // --- A normal that leans away from the viewer --------------------------
        //
        // On a smooth-shaded bump seen at a low angle the interpolated normal
        // tilts past the viewer's horizon while the triangle still faces them.
        // A closure turns such a normal to face the viewer, which is right for
        // the back of a surface and here points it into the ground: every
        // direction it samples is below the surface, and the far side of each
        // ripple is a black dash. The furnace says what it should be: near the
        // albedo, as the triangles beside it are.
        if (Selected("A normal that leans away from the viewer")) {
            // With a gloss over it too, which takes most of the light edge on.
            const CompiledMaterial soil = MakeThinWalledSurface(
                libraries, compiler, tracer.ShadeKernelSource(), "soil",
                {{"specular_weight", 0.25f}, {"specular_roughness", 0.92f}}, false);
            CHECK(!soil.spirv.empty());
            const auto seen = [&](float lean, const CompiledMaterial& of) {
                MeshPrototype quad = MakeQuad();
                quad.normals.clear();
                for (int i = 0; i < 4; ++i) {
                    quad.normals.insert(quad.normals.end(),
                                        {-std::sin(lean), 0.0f, std::cos(lean)});
                }
                Scene scene;
                scene.prototypes.push_back(quad);
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                tracer.SetScene(scene, {of});

                PathSettings furnace;
                furnace.samplesPerPixel = 256;
                furnace.maxBounces = 2;
                for (int i = 0; i < 3; ++i) {
                    furnace.environmentColor[i] = 1.0f;
                    furnace.sunRadiance[i] = 0.0f;
                }
                // Five degrees above the plane, towards its middle.
                const float low = 5.0f * 3.14159265f / 180.0f;
                const float eye[3] = {4.0f * std::cos(low), 0.0f, 4.0f * std::sin(low)};
                const float forward[3] = {-eye[0], -eye[1], -eye[2]};
                return Window(tracer.Render(kWidth, kHeight,
                                            LookAlong(eye, forward, 0.01f), furnace),
                              0.5f, 0.5f, 12).r;
            };
            const float degree = 3.14159265f / 180.0f;
            const float flat = seen(0.0f, materials[0]);   // albedo 0.8, grey
            const float past = seen(10.0f * degree, materials[0]);
            const float flatSoil = seen(0.0f, soil);
            const float pastSoil = seen(10.0f * degree, soil);
            std::printf("  matte %.4f, leaning past the horizon %.4f; "
                        "with a gloss %.4f and %.4f\n",
                        flat, past, flatSoil, pastSoil);
            CHECK_NEAR(flat, 0.8, 0.05);
            CHECK_NEAR(past, flat, 0.03);
            CHECK_NEAR(pastSoil, flatSoil, 0.1);
        }

        // --- A dielectric reflects exactly its Fresnel share ------------------
        //
        // What a glass ball is right or wrong by. A smooth dielectric viewed
        // head on reflects ((n-1)/(n+1))^2 of what is in front of it -- 4.0 per
        // cent at n = 1.5 -- and under a uniform environment of unit radiance
        // the rendered pixel *is* that number, because every reflected
        // direction returns the same radiance and nothing else contributes.
        //
        // It is worth asserting because the answer is small and a plausible
        // image survives getting it wrong. Glass reflecting a light at a
        // twentieth of gold's strength looks, to the eye, a great deal like
        // glass not reflecting it at all, and the difference between 4 per cent
        // and 8 per cent is invisible without a number to check against.
        if (Selected("A dielectric reflects exactly its Fresnel share")) {
            struct Case { float ior; const char* name; };
            const Case cases[] = {
                {1.5f, "n=1.50"},
                // The IOR the Standard Shader Ball's glass authors.
                {1.54107f, "n=1.54"},
                {2.0f, "n=2.00"},
            };

            for (const Case& probe : cases) {
                const CompiledMaterial dielectric = MakeDielectricMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), probe.ior,
                    probe.name);
                CHECK(!dielectric.spirv.empty());
                if (dielectric.spirv.empty()) {
                    continue;
                }

                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                tracer.SetScene(scene, {dielectric});

                PathSettings mirror;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                mirror.lightGeometry = true;
                mirror.samplesPerPixel = 64;
                mirror.maxBounces = 2;
                // A uniform white sky and nothing else, so the reflected
                // radiance is one whichever way the surface sends the ray.
                for (int i = 0; i < 3; ++i) {
                    mirror.environmentColor[i] = 1.0f;
                    mirror.sunRadiance[i] = 0.0f;
                }

                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(6.0f), mirror);
                // A small window: only the centre of the quad is viewed at
                // normal incidence, and Fresnel climbs away from it.
                const Pixel centre = Window(image, 0.5f, 0.5f, 4);

                const double n = probe.ior;
                const double expected = ((n - 1.0) / (n + 1.0)) *
                                        ((n - 1.0) / (n + 1.0));
                std::printf("  fresnel %s: %.4f (closed form %.4f)\n",
                            probe.name, centre.g, expected);
                CHECK_NEAR(centre.g, expected, expected * 0.08);
            }
        }

        // --- A sharp gloss under a light must not lose what MIS splits --------
        //
        // The case the shader ball's glass actually is, and the one an MIS
        // weight is easiest to get wrong on. A near-mirror lobe puts almost all
        // of its density in a tiny cone, so at a direction toward the light the
        // closure's density dwarfs the light's and the balance heuristic gives
        // next-event estimation almost nothing. Everything then depends on the
        // *other* strategy -- the scattered ray hitting the light -- and if that
        // half is missing, the highlight does not become noisier, it disappears,
        // while every furnace test still passes because a furnace has no light
        // in it to lose.
        //
        // So the assertion is that the answer does not depend on the split. A
        // rect light large enough to swallow the whole specular lobe, mirrored
        // straight back at the camera, must read `R(0) * L` whether the surface
        // is a delta mirror -- which takes it entirely by hitting the light --
        // or a narrow gloss, which splits it between the two strategies.
        if (Selected("A sharp gloss under a light must not lose what MIS splits")) {
            const float ior = 1.5f;
            const float emitted = 2.0f;
            const double reflectance =
                ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));

            // The third case is what the shader ball's glass actually is: a
            // dielectric that *transmits*. Its front face has to reflect the
            // same Fresnel share as one that cannot transmit at all -- what a
            // surface does with the light it does not reflect cannot change how
            // much it reflects. With nothing behind the quad but blackness,
            // whatever is transmitted leaves the scene, so this pixel is the
            // reflection alone and must read the same number as the other two.
            const struct {
                float roughness;
                const char* mode;
                const char* name;
            } lobes[] = {
                {0.0f, "R", "delta"},
                {0.02f, "R", "gloss 0.02"},
                {0.0f, "RT", "delta, transmissive"},
                // Glossy *and* transmissive, which is what the shader ball's
                // glass is and the one combination the three above do not
                // reach. It is also where the two densities have to agree about
                // a convention: the closure picks a lobe before it picks a
                // direction, and if next-event estimation is weighed against a
                // reflection density that has not been multiplied by the chance
                // of choosing reflection -- about one in twenty-two for glass at
                // normal incidence -- while the scattered ray reports one that
                // has, the balance heuristic is being handed two different
                // quantities and the shortfall lands exactly here.
                {0.02f, "RT", "gloss, transmissive"},
            };
            constexpr int kLobes = 4;

            double measured[kLobes] = {0.0, 0.0, 0.0, 0.0};
            for (int which = 0; which < kLobes; ++which) {
                const CompiledMaterial mirror = MakeDielectricMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), ior,
                    lobes[which].name, lobes[which].roughness,
                    lobes[which].mode);
                CHECK(!mirror.spirv.empty());
                if (mirror.spirv.empty()) {
                    continue;
                }

                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});

                // Wide and close, so the mirrored lobe lands entirely on it.
                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[0] = 0.0f;
                rect.position[1] = 0.0f;
                rect.position[2] = 2.0f;
                rect.direction[0] = 0.0f;
                rect.direction[1] = 0.0f;
                rect.direction[2] = -1.0f;
                rect.uAxis[0] = 4.0f; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
                rect.vAxis[0] = 0.0f; rect.vAxis[1] = 4.0f; rect.vAxis[2] = 0.0f;
                rect.area = 8.0f * 8.0f;
                rect.radiance[0] = emitted;
                rect.radiance[1] = emitted;
                rect.radiance[2] = emitted;
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {mirror});

                PathSettings glossy;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                glossy.lightGeometry = true;
                glossy.samplesPerPixel = 512;
                glossy.maxBounces = 2;
                for (int i = 0; i < 3; ++i) {
                    glossy.environmentColor[i] = 0.0f;
                    glossy.sunRadiance[i] = 0.0f;
                }

                // Close in, so the centre is viewed near normal incidence and
                // its mirror direction points into the light.
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(1.0f), glossy);
                measured[which] = Window(image, 0.5f, 0.5f, 4).g;
            }

            const double expected = reflectance * emitted;
            std::printf("  specular under a light: delta %.4f, gloss %.4f, "
                        "delta+T %.4f, gloss+T %.4f (closed form %.4f)\n",
                        measured[0], measured[1], measured[2], measured[3],
                        expected);
            for (int which = 0; which < kLobes; ++which) {
                CHECK_NEAR(measured[which], expected, expected * 0.10);
            }
        }

        // --- Forward scattering goes forward ----------------------------------
        //
        // The sign of the phase function, which no furnace can see: a medium
        // that scatters forward and one that scatters backward are both
        // lossless, so a closed slab of either renders one, and the images
        // differ only in *where* the light ends up.
        //
        // It was wrong. The Henyey-Greenstein sampler is stated in the
        // literature against `wo` -- the direction pointing back along the ray,
        // because a phase function is conventionally written between two
        // directions that both point away from the vertex -- and hdClaude built
        // its basis around the direction of travel. So the cosine's sign was
        // inverted and `g` of 1, which OpenPBR defines as fully forward, sent
        // every ray straight back. The OpenPBR Playground's bottle authors
        // exactly that value.
        //
        // The assertion is a beam through a slab. With a light behind it and
        // blackness everywhere else, a forward-scattering medium barely
        // deviates what passes through and a backward-scattering one turns it
        // around, so the first must read far brighter than the second. Both
        // directions are measured rather than one against a remembered number,
        // because it is their *ratio* that carries the sign.
        if (Selected("Forward scattering goes forward")) {
            const float emitted = 6.0f;
            struct Case { float g; const char* name; };
            const Case cases[] = {{0.9f, "forward"}, {-0.9f, "backward"}};
            double measured[2] = {0.0, 0.0};

            for (int which = 0; which < 2; ++which) {
                const CompiledMaterial medium = MakeScatteringMedium(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(6.0f, 6.0f, 6.0f),
                    cases[which].g, cases[which].name);
                CHECK(!medium.spirv.empty());
                if (medium.spirv.empty()) {
                    continue;
                }

                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(MakeQuadFacingBack());
                Transform3x4 back;
                back.m[11] = -0.25f;
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                scene.instances.push_back({1, back, 0, true});

                // Behind the slab, wide enough that the unscattered beam lands
                // on it whichever way the medium bends what passes through.
                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[2] = -3.0f;
                rect.direction[2] = 1.0f;
                rect.uAxis[0] = 3.0f;
                rect.vAxis[1] = 3.0f;
                rect.area = 6.0f * 6.0f;
                for (int i = 0; i < 3; ++i) {
                    rect.radiance[i] = emitted;
                }
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {medium});

                PathSettings beam;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                beam.lightGeometry = true;
                beam.samplesPerPixel = 512;
                beam.maxBounces = 12;
                for (int i = 0; i < 3; ++i) {
                    beam.environmentColor[i] = 0.0f;
                    beam.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(3.0f), beam);
                measured[which] = Window(image, 0.5f, 0.5f, 8).g;
            }

            std::printf("  phase: forward %.4f, backward %.4f (ratio %.2f)\n",
                        measured[0], measured[1],
                        measured[1] > 0.0 ? measured[0] / measured[1] : 0.0);
            // A factor rather than a value. What is being asserted is which way
            // round the two are, and by enough that noise cannot swap them.
            CHECK(measured[0] > measured[1] * 1.5);
        }

        // --- A light inside a medium, seen through a rough interface ---------
        //
        // The one arrangement in which a shadow ray crosses an interior without
        // meeting a surface, and the one in which a scattered path reaches a
        // light after scattering while a rough surface's density is still on
        // record. Both were wrong, and neither can be seen from outside a
        // medium or through a smooth interface: a smooth interface has no
        // next-event estimate and stores no density, so it takes the whole
        // light by the scattered path, which was always right.
        //
        // The slab is two quads a unit apart with a rect light halfway, all
        // inside the medium, and the camera looks through the front quad.
        if (Selected("A light inside a medium, seen through a rough interface")) {
            const auto slabWithLight = [&](const CompiledMaterial& medium,
                                           float lightZ, float facing,
                                           float halfExtent, float radiance,
                                           float depth,
                                           std::uint32_t samples = 1024) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(MakeQuadFacingBack());
                Transform3x4 back;
                back.m[11] = -depth;
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                scene.instances.push_back({1, back, 0, true});

                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[2] = lightZ;
                rect.direction[2] = facing;
                rect.uAxis[0] = halfExtent;
                rect.vAxis[1] = halfExtent;
                rect.area = 4.0f * halfExtent * halfExtent;
                for (int i = 0; i < 3; ++i) {
                    rect.radiance[i] = radiance;
                }
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {medium});

                PathSettings settings;
                settings.lightGeometry = true;
                settings.samplesPerPixel = samples;
                settings.maxBounces = 8;
                for (int i = 0; i < 3; ++i) {
                    settings.environmentColor[i] = 0.0f;
                    settings.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(3.0f), settings);
                return Luminance(Window(image, 0.5f, 0.5f, 6));
            };

            // Absorption on the shadow ray. A light one unit into a medium that
            // absorbs three quarters of what crosses a unit must arrive at a
            // quarter of what it does through the same slab left clear, and a
            // rough interface splits it between next-event estimation and the
            // scattered path, so each strategy has to attenuate it. The flight
            // through a rough refraction is a little longer than the unit, and
            // the ratio is correspondingly a little below a quarter.
            {
                const float absorption = float(std::log(4.0));
                const struct { float roughness; const char* name; } cases[] = {
                    {0.0f, "smooth"}, {0.3f, "rough"}};
                double ratio[2] = {0.0, 0.0};
                for (int which = 0; which < 2; ++which) {
                    const CompiledMaterial clear = MakeScatteringMedium(
                        libraries, compiler, tracer.ShadeKernelSource(),
                        mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                        0.0f, std::string("clear ") + cases[which].name, 1.5f,
                        cases[which].roughness);
                    const CompiledMaterial absorbing = MakeScatteringMedium(
                        libraries, compiler, tracer.ShadeKernelSource(),
                        mx::Vector3(absorption, absorption, absorption),
                        mx::Vector3(0.0f, 0.0f, 0.0f), 0.0f,
                        std::string("absorbing ") + cases[which].name, 1.5f,
                        cases[which].roughness);
                    CHECK(!clear.spirv.empty() && !absorbing.spirv.empty());
                    if (clear.spirv.empty() || absorbing.spirv.empty()) {
                        continue;
                    }
                    const double lit =
                        slabWithLight(clear, -1.0f, 1.0f, 0.9f, 2.0f, 2.0f);
                    const double dimmed =
                        slabWithLight(absorbing, -1.0f, 1.0f, 0.9f, 2.0f, 2.0f);
                    ratio[which] = lit > 0.0 ? dimmed / lit : 0.0;
                    std::printf("  light in a medium, %s: clear %.4f, absorbing "
                                "%.4f, ratio %.4f (closed form 0.25 at normal "
                                "incidence)\n",
                                cases[which].name, lit, dimmed, ratio[which]);
                }
                CHECK_NEAR(ratio[0], 0.25, 0.0125);
                CHECK_NEAR(ratio[1], 0.25, 0.0125);
            }

            // The density after a walk. A light facing away from the front
            // quad cannot be reached from it along a straight line, so only a
            // path that scatters behind the light finds its emitting side, and
            // next-event estimation from the front quad has nothing to share
            // with it. Weighing such a hit against the rough interface's
            // density anyway took the share `p_bsdf / (p_bsdf + p_light)` from
            // it, and a light's density grows as its area shrinks.
            //
            // So the instrument is the light's size at constant power. Both
            // lights are far smaller than a free path in the medium, which
            // scatters every eighth of a unit, so the light that reaches the
            // camera has forgotten how large its source was; the weight that
            // was wrong has not, and quartering the area quartered it. A
            // smooth interface would be no reference at all: the slab is open
            // at its sides, and roughness changes how much light total internal
            // reflection carries out of them.
            {
                const CompiledMaterial rough = MakeScatteringMedium(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(8.0f, 8.0f, 8.0f),
                    0.0f, "behind rough", 1.5f, 0.3f);
                CHECK(!rough.spirv.empty());
                if (!rough.spirv.empty()) {
                    // Four thousand samples, because a ratio of two
                    // small-light renders carries about three per cent of noise
                    // at one thousand: 1.038 there, where 4096 read 0.990, and
                    // a third light of an eighth the area read 1.026 -- no trend
                    // with size, which is the claim. The old weight read 0.809.
                    const double large = slabWithLight(
                        rough, -0.25f, -1.0f, 0.05f, 400.0f, 0.5f, 4096);
                    const double small = slabWithLight(
                        rough, -0.25f, -1.0f, 0.025f, 1600.0f, 0.5f, 4096);
                    const double ratio = large > 0.0 ? small / large : 0.0;
                    std::printf("  light facing away inside a scattering medium: "
                                "half-extent 0.05 %.4f, 0.025 at the same power "
                                "%.4f, ratio %.4f\n",
                                large, small, ratio);
                    CHECK(large > 0.0);
                    CHECK_NEAR(ratio, 1.0, 0.05);
                }
            }
        }

        // --- And what it transmits is estimated too ---------------------------
        //
        // The other half of a refracting surface, and until 2026-09-07 the half
        // that had no next-event estimate at all: the closure was only ever
        // asked about a light on the viewer's side, so a light seen *through*
        // glass was found by nothing but a scattered ray that happened to point
        // at it. Glass therefore had one strategy where every opaque surface
        // has two, which is unbiased and about twenty times louder.
        //
        // The assertion is the mirror image of the reflection one. A smooth
        // dielectric transmits `1 - R(0)` of what is directly behind it -- 96
        // per cent at n = 1.5 -- so with a rect light behind the quad, black
        // environment, and the camera in front, the pixel must read
        // `(1 - R(0)) * L` whether the surface is delta, which has no
        // next-event estimate and takes the light by hitting it, or glossy,
        // which now splits it between the two. A transmission response missing
        // its cosine, or an estimate weighed against the wrong density, moves
        // this number; the reflection tests cannot, because they never look
        // through anything.
        if (Selected("And what it transmits is estimated too")) {
            const float ior = 1.5f;
            const float emitted = 2.0f;
            const double reflectance =
                ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
            // The quad has nothing behind it but the light, so the light is on
            // the glass's side of it: in the glass, whose n^2 its radiance is
            // taken up over (pathIndex in path_state.glsl).
            const double expected =
                (1.0 - reflectance) * emitted / (double(ior) * ior);

            const struct { float roughness; const char* name; } lobes[] = {
                {0.0f, "delta"},
                {0.02f, "gloss"},
            };
            double measured[2] = {0.0, 0.0};

            for (int which = 0; which < 2; ++which) {
                const CompiledMaterial glass = MakeDielectricMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), ior,
                    lobes[which].name, lobes[which].roughness, "RT");
                CHECK(!glass.spirv.empty());
                if (glass.spirv.empty()) {
                    continue;
                }

                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});

                // Behind the quad, emitting forward through it at the camera.
                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[0] = 0.0f;
                rect.position[1] = 0.0f;
                rect.position[2] = -2.0f;
                rect.direction[0] = 0.0f;
                rect.direction[1] = 0.0f;
                rect.direction[2] = 1.0f;
                rect.uAxis[0] = 4.0f; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
                rect.vAxis[0] = 0.0f; rect.vAxis[1] = 4.0f; rect.vAxis[2] = 0.0f;
                rect.area = 8.0f * 8.0f;
                rect.radiance[0] = emitted;
                rect.radiance[1] = emitted;
                rect.radiance[2] = emitted;
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {glass});

                PathSettings through;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                through.lightGeometry = true;
                through.samplesPerPixel = 512;
                through.maxBounces = 3;
                for (int i = 0; i < 3; ++i) {
                    through.environmentColor[i] = 0.0f;
                    through.sunRadiance[i] = 0.0f;
                }

                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(1.0f), through);
                measured[which] = Window(image, 0.5f, 0.5f, 4).g;
            }

            std::printf("  seen through glass: delta %.4f, gloss %.4f "
                        "(closed form %.4f)\n",
                        measured[0], measured[1], expected);
            CHECK_NEAR(measured[0], expected, expected * 0.10);
            CHECK_NEAR(measured[1], expected, expected * 0.10);
        }

        // --- An interior medium absorbs over the distance travelled -----------
        //
        // What makes honey honey rather than clear glass. OpenPBR hands the
        // colour of a transmissive material to its *volume* whenever
        // `transmission_depth` is above zero -- the surface tint is dropped
        // deliberately -- so a renderer that publishes the medium and never
        // transports it renders honey, wine and coloured glass identically, and
        // identically wrong.
        //
        // Beer-Lambert has a closed form and only one variable that matters, so
        // the test is exact: with the light `d` behind the quad and an
        // absorption of `sigma`, the pixel must read
        // `(1 - R(0)) * L * exp(-sigma * d)`. Absorption applied at the surface
        // instead of over the flight would be independent of `d`; applied with
        // the wrong sign or base it would not match at three different
        // coefficients at once.
        if (Selected("An interior medium absorbs over the distance travelled")) {
            const float ior = 1.5f;
            const float emitted = 2.0f;
            const float distance = 2.0f;   // quad at the origin, light at -2
            // OpenPBR's own mapping: an absorption of -log(colour)/depth.
            const mx::Color3 tint(0.8f, 0.6f, 0.4f);
            const float depth = 1.0f;
            const double sigma[3] = {-std::log(0.8) / depth,
                                     -std::log(0.6) / depth,
                                     -std::log(0.4) / depth};
            const double reflectance =
                ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));

            // Measured as a *ratio* against the same surface with a clear
            // interior, which is what makes this an assertion about the medium
            // rather than about OpenPBR. The absolute value carries whatever
            // factor `open_pbr_surface` puts on transmission -- energy
            // compensation among them, which is not (1 - R(0)) and is not
            // something this test has any business predicting. Dividing two
            // renders that differ only in the interior cancels it exactly, and
            // what survives is Beer-Lambert alone.
            const auto renderWith = [&](const mx::Color3& colour,
                                        const char* label) {
                const CompiledMaterial material = MakeAbsorbingMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), ior, colour,
                    depth, label);
                CHECK(!material.spirv.empty());
                if (material.spirv.empty()) {
                    return Pixel{0.0f, 0.0f, 0.0f};
                }

                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});

                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[2] = -distance;
                rect.direction[0] = 0.0f;
                rect.direction[1] = 0.0f;
                rect.direction[2] = 1.0f;
                rect.uAxis[0] = 4.0f; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
                rect.vAxis[0] = 0.0f; rect.vAxis[1] = 4.0f; rect.vAxis[2] = 0.0f;
                rect.area = 8.0f * 8.0f;
                for (int i = 0; i < 3; ++i) {
                    rect.radiance[i] = emitted;
                }
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {material});

                PathSettings tinted;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                tinted.lightGeometry = true;
                tinted.samplesPerPixel = 512;
                tinted.maxBounces = 3;
                for (int i = 0; i < 3; ++i) {
                    tinted.environmentColor[i] = 0.0f;
                    tinted.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(1.0f), tinted);
                return Window(image, 0.5f, 0.5f, 8);
            };

            const Pixel clear = renderWith(mx::Color3(1.0f, 1.0f, 1.0f), "clear");
            const Pixel absorbing = renderWith(tint, "absorbing");

            const double gotR = absorbing.r / std::max(clear.r, 1.0e-6f);
            const double gotG = absorbing.g / std::max(clear.g, 1.0e-6f);
            const double gotB = absorbing.b / std::max(clear.b, 1.0e-6f);
            const double wantR = std::exp(-sigma[0] * distance);
            const double wantG = std::exp(-sigma[1] * distance);
            const double wantB = std::exp(-sigma[2] * distance);
            std::printf("  absorbing medium: %.4f %.4f %.4f "
                        "(closed form %.4f %.4f %.4f)\n",
                        gotR, gotG, gotB, wantR, wantG, wantB);

            // Wider than the other closed forms: the transmittance is upsampled
            // to the hero wavelengths and integrated back, so it carries the
            // round trip's error as well as the estimator's.
            CHECK_NEAR(gotR, wantR, wantR * 0.08);
            CHECK_NEAR(gotG, wantG, wantG * 0.08);
            CHECK_NEAR(gotB, wantB, wantB * 0.08);
        }

        // --- A lossless slab in a furnace renders the furnace -----------------
        //
        // The only exact assertion available about a transmissive surface, and
        // the one a random walk needs behind it. A closed object that absorbs
        // nothing, in a uniform environment of unit radiance, must render
        // exactly one however the light gets around inside it: every direction
        // sees the same radiance, so bending a path cannot change what it finds.
        //
        // A dielectric reflects and transmits and destroys nothing, so a slab of
        // one is lossless by construction. Anything but one here is energy the
        // closure invented or dropped, and it compounds: a path crosses this
        // slab twice, and a medium inside it many more times.
        if (Selected("A lossless slab in a furnace renders the furnace")) {
            const auto furnace = [&](const CompiledMaterial& material,
                                     const char* label) {
                if (material.spirv.empty()) {
                    return Pixel{0.0f, 0.0f, 0.0f};
                }
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(MakeQuadFacingBack());
                Transform3x4 back;
                back.m[11] = -0.2f;
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                scene.instances.push_back({1, back, 0, true});
                tracer.SetScene(scene, {material});

                PathSettings box;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                box.lightGeometry = true;
                box.samplesPerPixel = 512;
                box.maxBounces = 16;
                for (int i = 0; i < 3; ++i) {
                    box.environmentColor[i] = 1.0f;
                    box.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(3.0f), box);
                const Pixel centre = Window(image, 0.5f, 0.5f, 10);
                std::printf("  furnace, %-16s %.4f %.4f %.4f (expected 1.00)\n",
                            label, centre.r, centre.g, centre.b);
                return centre;
            };

            // The same furnace on a *sphere*, which is what makes it a test of
            // angle rather than of one angle.
            //
            // Two flat parallel quads present a delta refraction with exactly
            // one incidence per pixel and never a steep one, so every furnace
            // above is, without meaning to be, a near-normal measurement. A
            // sphere presents every angle at once and sends a large share of
            // its interior paths past the critical angle. It is still closed
            // and still lossless, so it must still read one.
            const auto sphereFurnace = [&](const CompiledMaterial& material,
                                           const char* label, float u,
                                           std::uint32_t samples) {
                if (material.spirv.empty()) {
                    return Pixel{0.0f, 0.0f, 0.0f};
                }
                Scene scene;
                scene.prototypes.push_back(MakeSphere());
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                tracer.SetScene(scene, {material});

                PathSettings box;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                box.lightGeometry = true;
                // Half the slab furnace's samples over a window four times its
                // area: a sphere fills the frame where two quads fill a patch
                // of it, so the same number of paths reaches the measurement.
                box.samplesPerPixel = samples;
                // Deeper than the slab's sixteen. A path inside a sphere of
                // glass is totally reflected at every incidence past 41.8
                // degrees, so it crosses the boundary many more times before it
                // finds an angle steep enough to leave by.
                box.maxBounces = 32;
                for (int i = 0; i < 3; ++i) {
                    box.environmentColor[i] = 1.0f;
                    box.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(3.0f), box);
                const Pixel patch = Window(image, u, 0.5f, 6);
                std::printf("  sphere furnace, %-14s u=%.2f  %.4f %.4f %.4f "
                            "(expected 1.00)\n",
                            label, u, patch.r, patch.g, patch.b);
                return patch;
            };

            const CompiledMaterial bare = MakeDielectricMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                "bare dielectric", 0.0f, "RT");
            CHECK(!bare.spirv.empty());
            const Pixel bareResult = furnace(bare, "dielectric_bsdf");

            const CompiledMaterial layered = MakeLayeredDielectric(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                "layered dielectric");
            CHECK(!layered.spirv.empty());
            const Pixel layeredResult = furnace(layered, "layer(R, T)");

            const CompiledMaterial openPbr = MakeAbsorbingMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                mx::Color3(1.0f, 1.0f, 1.0f), 1.0f, "openpbr",
                mx::Color3(0.0f, 0.0f, 0.0f), 0.0f);
            CHECK(!openPbr.spirv.empty());
            const Pixel openPbrResult = furnace(openPbr, "open_pbr_surface");
            CHECK_NEAR(bareResult.r, 1.0, 0.03);
            CHECK_NEAR(bareResult.g, 1.0, 0.03);
            CHECK_NEAR(bareResult.b, 1.0, 0.03);

            // Two per cent, which is three times the layered slab's measured
            // error and tight enough to catch either defect this furnace has
            // already found: 1.1505, when a layer of zero weight could still
            // claim a twentieth of the mixture density, and 1.0145, when a four
            // per cent loss and a five per cent gain were cancelling. Those two
            // are within three per cent of each other, which is exactly why the
            // earlier and looser tolerance would have passed the second one
            // indefinitely.
            // A subsurface material of unit albedo, whose radius has a zero
            // component -- which is what the bubblegum asset authors, and the
            // case OpenPBR's own text says has to be regularized: "this may
            // need to be regularized in the limit r -> 0 to avoid numerical
            // issues". A unit albedo absorbs nothing whatever the walk does
            // with the light, so this still has to read one now that a walk is
            // carrying it and not only when it was a Lambertian.
            //
            // Measured on the *slab* rather than on the sphere below, and for
            // the reason the zero component creates. The regularization floors
            // that channel at a mean free path 18.42 times shorter than the
            // longest, which here is 0.054 units; crossing a sphere of radius
            // one at that density is some thirteen hundred collisions and the
            // walk is capped at 256, so the sphere would be measuring the cap.
            // The slab is 0.2 thick, which the same channel crosses in about
            // fourteen collisions. Its open sides cost nothing at that density:
            // the walk wanders about 0.2 from where it entered, against a half
            // width of one.
            const CompiledMaterial sss = MakeSubsurfaceMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Color3(1.0f, 0.0f, 0.068f), "subsurface");
            CHECK(!sss.spirv.empty());
            const Pixel sssResult = furnace(sss, "subsurface_bsdf");
            CHECK_NEAR(sssResult.r, 1.0, 0.02);
            CHECK_NEAR(sssResult.g, 1.0, 0.02);
            CHECK_NEAR(sssResult.b, 1.0, 0.02);

            CHECK_NEAR(layeredResult.r, 1.0, 0.02);
            CHECK_NEAR(layeredResult.g, 1.0, 0.02);
            CHECK_NEAR(layeredResult.b, 1.0, 0.02);
            CHECK_NEAR(openPbrResult.r, 1.0, 0.02);
            CHECK_NEAR(openPbrResult.g, 1.0, 0.02);
            CHECK_NEAR(openPbrResult.b, 1.0, 0.02);

            // And the OpenPBR slab reads what the bare layered pair reads.
            //
            // This is the gate on *which* interior a path enters.
            // `open_pbr_surface` instantiates `subsurface_bsdf` and
            // `anisotropic_vdf` whether or not the material uses either, so
            // this surface -- which transmits and has no subsurface at all --
            // describes two interiors, and the material above authors the
            // subsurface one dense and strongly coloured on purpose. A path
            // that entered it instead of the transmissive one would leave this
            // slab opaque and pink. The two readings agreeing is what says the
            // medium follows the lobe the mixture selected rather than
            // whichever closure ran last.
            CHECK_NEAR(openPbrResult.r, layeredResult.r, 0.01);
            CHECK_NEAR(openPbrResult.g, layeredResult.g, 0.01);
            CHECK_NEAR(openPbrResult.b, layeredResult.b, 0.01);

            // Dispersion moves light between wavelengths; it does not create or
            // destroy any. So the same slab, authored dispersive, must still
            // render one -- and still render *neutral*, which is the second
            // half of the claim and the one a tint would break.
            //
            // This is the gate on the packet collapse rather than on the
            // refraction. A dispersive surface can carry only its hero
            // wavelength, so the other three lanes are terminated there, and
            // the film averages four lanes whether or not three of them are
            // empty. Terminating without compensating renders a quarter of the
            // right answer; compensating twice -- which is what happens without
            // the flag that records the collapse, because a ray entering this
            // slab and leaving it shades the same material twice -- renders
            // four times it. Both are far outside any tolerance a furnace has,
            // which is what makes this the right instrument for a change whose
            // visible effect is a faint colour fringe nobody can check by eye.
            CompiledMaterial dispersive = MakeDielectricMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                "dispersive dielectric", 0.0f, "RT");
            CHECK(!dispersive.spirv.empty());
            // Set here rather than authored, so this measures the transport
            // alone: `dielectric_bsdf` has no dispersion input of its own, and
            // the document route is asserted separately below.
            dispersive.dispersionAbbe = 20.0f;
            const Pixel dispersiveResult = furnace(dispersive, "dispersive RT");
            CHECK_NEAR(dispersiveResult.r, 1.0, 0.04);
            CHECK_NEAR(dispersiveResult.g, 1.0, 0.04);
            CHECK_NEAR(dispersiveResult.b, 1.0, 0.04);

            // And the same again through the whole chain: the Abbe number
            // authored on `open_pbr_surface`, read back off the document
            // because MaterialX drops it, and applied by the integrator.
            const CompiledMaterial authored = MakeAbsorbingMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                mx::Color3(1.0f, 1.0f, 1.0f), 1.0f, "openpbr dispersive",
                mx::Color3(0.0f, 0.0f, 0.0f), 0.0f, 1.0f, 20.0f);
            CHECK(!authored.spirv.empty());
            CHECK_NEAR(authored.dispersionAbbe, 20.0, 1.0e-4);
            const Pixel authoredResult = furnace(authored, "open_pbr dispersive");
            CHECK_NEAR(authoredResult.r, 1.0, 0.04);
            CHECK_NEAR(authoredResult.g, 1.0, 0.04);
            CHECK_NEAR(authoredResult.b, 1.0, 0.04);

            // --- The same closures, at angles the flat furnaces never reach ---
            //
            // A solid glass sphere in a uniform environment must render one at
            // every pixel, exactly as a slab must. It is the same claim and the
            // same closures; the only thing that changes is that a curved
            // surface presents every angle of incidence, so an error that
            // vanishes at normal incidence has nowhere to hide.
            //
            // Sampled across the disc rather than at its centre. The centre of
            // a sphere is a normal-incidence measurement and reproduces the
            // slab; the interesting pixels are the ones whose refracted path
            // meets the far side steeply enough to be totally reflected.
            {
                const CompiledMaterial solid = MakeDielectricMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                    "sphere bare", 0.0f, "RT");
                CHECK(!solid.spirv.empty());

                const CompiledMaterial layeredSphere = MakeLayeredDielectric(
                    libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                    "sphere layered");
                CHECK(!layeredSphere.spirv.empty());

                // The same two, rough.
                //
                // Every transmissive furnace in this file authors roughness
                // zero, and OpenPBR's `specular_roughness` defaults to 0.3, so
                // a rough interface crossed many times was measured nowhere: an
                // `open_pbr_surface` sphere of pure transmission reads 1.0425
                // at thirty-two bounces against 0.9974 for the same material
                // smooth, and the excess grows with the path limit -- 0.9968 at
                // eight and 1.0215 at sixteen -- which is a per-crossing gain
                // compounding rather than a truncation. A lossless interface is
                // lossless at any roughness, so these must read one too. The
                // pair separates the lobe from the layering: RT weighs its own
                // two lobes by Fresnel at the sampled microfacet, while
                // `layer(R, T)` has `mx_layer_bsdf` split the energy from the
                // reflection lobe's declared directional albedo.
                // A lossless interface is lossless at every roughness, so the
                // furnace is a ladder in alpha rather than one reading at zero.
                //
                // It was a reading at zero, and that is how a transmission lobe
                // with no multiple-scattering compensation stayed invisible:
                // every transmissive furnace in this file authored roughness
                // zero, where a single-scattering model loses nothing. At alpha
                // 0.3 the same closed sphere read 0.8840, and the deficit grows
                // with alpha.
                //
                // Both encodings are measured at each rung. `RT` weighs its own
                // two lobes by Fresnel at the sampled microfacet; `layer(R, T)`
                // is what `open_pbr_surface` builds, with `mx_layer_bsdf`
                // splitting the energy. They are the same interface and must
                // read the same thing.
                const struct {
                    float alpha;
                    const char* name;
                    /// Whether the two encodings are held to agreeing. They do
                    /// up to alpha 0.3 and part company at 0.6, which is its
                    /// own finding and is recorded in open question 10 rather
                    /// than asserted away here.
                    bool agree;
                    /// How far from one this roughness is allowed to read.
                    ///
                    /// One is what the physics says, and these are not that:
                    /// they are the residual of the fitted multiple-scattering
                    /// compensation, stated so that losing it fails loudly.
                    /// Without it these read 0.98, 0.88 and 0.63, so every one
                    /// of these bounds is far inside what a regression would
                    /// produce. They tighten when question 10's residual does.
                    double tolerance;
                } roughnesses[] = {{0.1f, "alpha 0.1", true, 0.03},
                                   {0.3f, "alpha 0.3", true, 0.08},
                                   {0.6f, "alpha 0.6", false, 0.20}};
                for (const auto& rough : roughnesses) {
                    CompiledMaterial roughSolid = MakeDielectricMaterial(
                        libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                        std::string("sphere bare ") + rough.name, rough.alpha,
                        "RT");
                    CHECK(!roughSolid.spirv.empty());

                    CompiledMaterial roughLayered = MakeLayeredDielectric(
                        libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                        std::string("sphere layered ") + rough.name,
                        rough.alpha);
                    CHECK(!roughLayered.spirv.empty());

                    for (const float u : {0.50f, 0.36f}) {
                        const std::string bareLabel =
                            std::string("RT ") + rough.name;
                        const std::string layerLabel =
                            std::string("layer ") + rough.name;
                        const Pixel roughBare =
                            sphereFurnace(roughSolid, bareLabel.c_str(), u, 256);
                        const Pixel roughLayer = sphereFurnace(
                            roughLayered, layerLabel.c_str(), u, 256);
                        // One, to the tolerance the fitted compensation leaves.
                        // Before it these read 0.9826, 0.8761 and 0.6321 in RT
                        // mode and 0.9825, 0.8568 and 0.6021 layered.
                        CHECK_NEAR(roughBare.g, 1.0, rough.tolerance);
                        CHECK_NEAR(roughLayer.g, 1.0, rough.tolerance);
                        //
                        // What *is* asserted, and only where it has been
                        // measured to hold, is that the two agree: they are two
                        // encodings of one interface -- the same microfacet
                        // distribution, the same index -- and a renderer that
                        // makes them differ is sampling something other than
                        // what it reports. They differed by a factor of two
                        // before the density defects of 2026-09-17: 0.8840
                        // against 1.1747 at the centre, 0.8538 against 1.9173
                        // off it. Eight per cent is wide enough for two
                        // 256-sample measurements of a configuration this
                        // scattering and far inside the factor of two it is
                        // there to catch.
                        if (rough.agree) {
                            CHECK_NEAR(roughLayer.g, roughBare.g,
                                       roughBare.g * 0.08);
                        }
                    }
                }

                for (const float u : {0.50f, 0.36f}) {
                    const Pixel bareSphere = sphereFurnace(solid, "RT", u, 256);
                    const Pixel layeredPatch =
                        sphereFurnace(layeredSphere, "layer(R, T)", u, 256);
                    CHECK_NEAR(bareSphere.g, 1.0, 0.03);
                    CHECK_NEAR(layeredPatch.g, 1.0, 0.03);
                }

                // --- The back of an open surface, met in the air -----------
                //
                // One pane, not a closed object, tilted to sixty degrees: past
                // the 41.8 at which glass reflects everything from within. Met
                // from behind by a path that is in the air, it has to be the
                // interface it is from the front. Fresnel was already read from
                // where the path is and the bend from which way the surface
                // faces, so the back transmitted ninety-one per cent of the
                // light in a direction that did not exist.
                //
                // Under a uniform sky it reads one. With a black wall behind it
                // it reads its reflectance, which is what tells a pane from a
                // mirror: a mirror passes the furnace too.
                {
                    const CompiledMaterial schlick =
                        MakeSchlickGlass(libraries, compiler,
                                         tracer.ShadeKernelSource(), "schlick glass");
                    CHECK(!schlick.spirv.empty());
                    const CompiledMaterial black = MakeDiffuseMaterial(
                        libraries, compiler, tracer.ShadeKernelSource(),
                        mx::Color3(0.0f, 0.0f, 0.0f), "black wall");
                    CHECK(!black.spirv.empty());

                    const auto pane = [&](const CompiledMaterial& material,
                                          bool fromBehind, bool wall) {
                        Scene scene;
                        scene.prototypes.push_back(
                            fromBehind ? MakeQuadFacingBack() : MakeQuad());
                        scene.prototypes.push_back(MakeQuad());
                        Transform3x4 tilted;
                        tilted.m[0] = 0.5f;
                        tilted.m[2] = 0.8660254f;
                        tilted.m[8] = -0.8660254f;
                        tilted.m[10] = 0.5f;
                        scene.instances.push_back({0, tilted, 0, true});
                        if (wall) {
                            Transform3x4 behind;
                            behind.m[0] = behind.m[5] = 3.0f;
                            behind.m[11] = -3.0f;
                            scene.instances.push_back({1, behind, 1, true});
                        }
                        tracer.SetScene(scene, {material, black});
                        PathSettings settings;
                        settings.samplesPerPixel = 256;
                        settings.maxBounces = 8;
                        for (int i = 0; i < 3; ++i) {
                            settings.environmentColor[i] = 1.0f;
                            settings.sunRadiance[i] = 0.0f;
                        }
                        const std::vector<float> image = tracer.Render(
                            kWidth, kHeight, LookDownZ(3.0f), settings);
                        return double(Window(image, 0.5f, 0.5f, 6).g);
                    };
                    const struct {
                        const CompiledMaterial* material;
                        const char* name;
                    } panes[] = {{&solid, "RT"},
                                 {&layeredSphere, "layer(R, T)"},
                                 {&schlick, "schlick RT"}};
                    for (const auto& each : panes) {
                        const double sky = pane(*each.material, true, false);
                        const double front = pane(*each.material, false, true);
                        const double back = pane(*each.material, true, true);
                        std::printf("  pane at 60 degrees, %-11s from behind: "
                                    "%.4f under the sky; before a wall %.4f, "
                                    "and %.4f from the front\n",
                                    each.name, sky, back, front);
                        CHECK_NEAR(sky, 1.0, 0.02);
                        CHECK(front < 0.2);
                        CHECK_NEAR(back, front, 0.02);
                    }
                }

                // --- The walk's own furnace waits for the defect it found ---
                //
                // A medium that scatters and absorbs nothing loses no light, so
                // a sphere full of one must read what the sphere full of vacuum
                // reads. It does not: at n = 1.5 it reads **1.42**, at n = 1.2
                // it reads 0.94, and with the reflection lobe taken off the top
                // it reads 0.61, while the vacuum control above reads 1.0003 and
                // the same closures read one at every angle probed. The defect
                // is in how `layer(R, layer_vdf(T, vdf))` accounts for its lobes
                // when a path is *inside* and past the critical angle, which is
                // a regime nothing here could reach before: a solid glass
                // sphere's internal rays never exceed the critical angle, and
                // two flat quads never make oblique internal directions at all.
                // It is present in the walk as committed, so it is not the
                // spectral work.
                //
                // The gate is therefore not asserted yet. Committing it at a
                // tolerance that passed 1.42 would record the defect as correct,
                // and this project's rule is that a furnace goes in with the fix
                // rather than ahead of it. `MakeScatteringMedium` and the sphere
                // stay so that it can, and the measurements are in
                // docs/implementation-notes.md.
                const struct {
                    mx::Vector3 scattering;
                    float anisotropy;
                    const char* name;
                } media[] = {
                    // The control: the same graph enclosing nothing, which must
                    // read what the layered dielectric reads. Anything wrong
                    // here belongs to `layer(bsdf, vdf)`, not to the walk.
                    {mx::Vector3(0.0f, 0.0f, 0.0f), 0.0f, "vacuum"},
                    {mx::Vector3(2.0f, 2.0f, 2.0f), 0.0f, "isotropic"},
                    // Forward scattering makes the longest walks, so it is where
                    // a per-step weight that does not cancel compounds furthest
                    // before roulette ends it.
                    {mx::Vector3(2.0f, 2.0f, 2.0f), 0.8f, "forward"},
                    {mx::Vector3(8.0f, 8.0f, 8.0f), 0.0f, "dense"},
                    // Four to one across the channels is far more chromatic than
                    // any real medium, which is the point of a gate.
                    {mx::Vector3(4.0f, 2.0f, 1.0f), 0.0f, "chromatic"},
                    {mx::Vector3(4.0f, 2.0f, 1.0f), 0.8f, "chromatic fwd"},
                };

                for (const auto& probe : media) {
                    const CompiledMaterial medium = MakeScatteringMedium(
                        libraries, compiler, tracer.ShadeKernelSource(),
                        mx::Vector3(0.0f, 0.0f, 0.0f), probe.scattering,
                        probe.anisotropy, probe.name);
                    CHECK(!medium.spirv.empty());
                    if (medium.spirv.empty()) {
                        continue;
                    }
                    // Four times the closure probes' samples. A chromatic
                    // medium's lanes carry different weights, where an
                    // achromatic one's are all exactly one, so the channels
                    // separate at a rate the cheap count cannot resolve against
                    // a gate this tight. The spread halves as it should with
                    // sample count -- 3.2 per cent at 256 and 1.4 at 2048 --
                    // which is what says it is variance and not the compounding
                    // the per-step form had.
                    const Pixel patch =
                        sphereFurnace(medium, probe.name, 0.5f, 1024);
                    CHECK_NEAR(patch.r, 1.0, 0.03);
                    CHECK_NEAR(patch.g, 1.0, 0.03);
                    CHECK_NEAR(patch.b, 1.0, 0.03);
                    // Neutral, asserted separately from unity: a lane weighting
                    // wrong by a common factor moves all three together, and one
                    // wrong per lane pulls them apart. Only the second is a
                    // chromatic defect.
                    CHECK(std::abs(patch.r - patch.b) < 0.025);
                    CHECK(std::abs(patch.r - patch.g) < 0.025);
                }
            }

            // --- Subsurface, on a closed body and against its own colour -----
            //
            // Two claims, and they need different instruments.
            //
            // The first is conservation, and it is the sphere's to make. A
            // subsurface material of unit albedo absorbs nothing, so a closed
            // one in a uniform environment must read one however far the walk
            // wanders and whatever angle it leaves at. The slab furnace above
            // makes the same claim at one incidence; this one makes it at every
            // incidence at once, which is what caught the interface index being
            // wrong when the same pair of tests was written for glass.
            {
                const CompiledMaterial lossless = MakeSubsurfaceMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Color3(0.25f, 0.25f, 0.25f), "sss lossless");
                CHECK(!lossless.spirv.empty());
                const Pixel patch =
                    sphereFurnace(lossless, "sss lossless", 0.5f, 512);
                CHECK_NEAR(patch.r, 1.0, 0.02);
                CHECK_NEAR(patch.g, 1.0, 0.02);
                CHECK_NEAR(patch.b, 1.0, 0.02);
            }

            // The second is the one conservation cannot see, and it is the
            // reason the mapping from `color` to a scattering albedo is not the
            // identity.
            //
            // MaterialX documents `color` as the diffuse reflectivity and
            // OpenPBR as "the observed reflection color", so a body of it thick
            // enough to be opaque, under a uniform sky of radiance one, must
            // render that colour -- the same closed form as the Lambertian
            // furnace far above, and the same reason: a surface under uniform
            // illumination returns its own albedo.
            //
            // This is what says van de Hulst's inversion is being applied and
            // applied the right way round. Handing `color` to the walk as its
            // single-scattering albedo instead -- which is what the mapping
            // looks like if nobody checks -- makes a 0.6 material read about
            // 0.19, because a walk whose collisions each survive with
            // probability 0.6 loses light at every one of them. That is a
            // factor of three, and it is invisible to every furnace above.
            //
            // A mean free path of 0.02 in a sphere of radius one puts the
            // diffusion length at about 0.05, so nothing crosses and the
            // measurement is of a half-space, which is what the relation is
            // written for.
            //
            // Measured achromatic first and chromatic second, which separates
            // the relation from the spectral mapping of the coefficients it
            // produces. An achromatic colour makes both coefficients neutral,
            // so the upsampling is exact and only van de Hulst and the walk are
            // under test. A chromatic one adds a scattering and an absorption
            // coefficient that are fitted to spectra independently and whose
            // *ratio* is the albedo the relation was solved for.
            {
                const mx::Color3 colours[] = {
                    mx::Color3(0.6f, 0.6f, 0.6f),
                    mx::Color3(0.2f, 0.2f, 0.2f),
                    mx::Color3(0.6f, 0.2f, 0.4f),
                };
                for (const mx::Color3& authored : colours) {
                    const CompiledMaterial coloured = MakeSubsurfaceMaterial(
                        libraries, compiler, tracer.ShadeKernelSource(),
                        mx::Color3(0.02f, 0.02f, 0.02f), "sss colour", authored);
                    CHECK(!coloured.spirv.empty());
                    if (coloured.spirv.empty()) {
                        continue;
                    }
                    const Pixel patch =
                        sphereFurnace(coloured, "sss colour", 0.5f, 512);
                    std::printf("  subsurface colour: %.4f %.4f %.4f "
                                "(authored %.2f %.2f %.2f)\n",
                                patch.r, patch.g, patch.b, authored[0], authored[1],
                                authored[2]);
                    // Three hundredths, and it discriminates between the
                    // three things it has to. The identity mistake -- handing
                    // `color` to the walk as its scattering albedo -- takes 0.6
                    // to 0.19. An undeviated entry, which is the other
                    // defensible boundary and the one an index-matched
                    // interface physically has, takes it to 0.5577. The cosine
                    // boundary reads 0.6173, and the 0.017 above the authored
                    // value is where van de Hulst's approximation and that
                    // boundary land together.
                    CHECK_NEAR(patch.r, authored[0], 0.03);
                    CHECK_NEAR(patch.g, authored[1], 0.03);
                    CHECK_NEAR(patch.b, authored[2], 0.03);
                    // Neutral where it was authored neutral, asserted
                    // separately: a relation applied to three channels before
                    // they became a spectrum came back 0.5178, 0.1971, 0.4158
                    // for an authored 0.6, 0.2, 0.4 -- a seventh short in red
                    // with the other two moving the other way, which no check
                    // against a single channel would have called a colour
                    // error.
                    CHECK(std::abs((patch.r - authored[0]) -
                                   (patch.b - authored[2])) < 0.02);
                }
            }
        }

        // --- No pixel is ever non-finite, however long the path --------------
        //
        // The gallery renders at eight bounces and has never seen this. Raise
        // the limit on the glass shader ball and the renderer starts producing
        // non-finite samples -- 208 at sixteen, 115 at thirty-two, 78 at
        // sixty-four, none at eight -- and it predates every closure change
        // made this week, since the code as it stood before them gives 103 at
        // sixteen (docs/implementation-notes.md, 2026-09-08).
        //
        // `hdClaudeImageDiff` already treats a non-finite sample as a gate
        // failure, so the gallery gate is capable of catching this and has
        // simply never been pointed at a long enough path. Nothing in the
        // suite was either: every render test above runs at three bounces or
        // fewer except the furnaces, which run in an empty uniform environment
        // with no lights in it at all.
        //
        // So this is the reproduction attempt, built from what the shader ball
        // has and the furnaces do not: glass, an emitter a ray can hit, and a
        // path long enough to find the awkward parts of both.
        if (Selected("No pixel is ever non-finite, however long the path")) {
            const auto anyNonFinite = [](const std::vector<float>& image) {
                std::size_t count = 0;
                for (std::size_t i = 0; i < image.size(); i += 4) {
                    for (int c = 0; c < 3; ++c) {
                        if (!std::isfinite(image[i + c])) {
                            ++count;
                            break;
                        }
                    }
                }
                return count;
            };

            const CompiledMaterial glass = MakeDielectricMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                "deep glass", 0.02f, "RT");
            CHECK(!glass.spirv.empty());

            if (!glass.spirv.empty()) {
                Scene scene;
                scene.prototypes.push_back(MakeSphere());
                scene.instances.push_back({0, Transform3x4{}, 0, true});

                // An emitter a scattered ray can reach, which is what the
                // furnaces deliberately do not have.
                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[1] = 2.5f;
                rect.direction[1] = -1.0f;
                rect.uAxis[0] = 1.0f;
                rect.vAxis[2] = 1.0f;
                rect.area = 4.0f;
                for (int i = 0; i < 3; ++i) {
                    rect.radiance[i] = 12.0f;
                }
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {glass});

                for (const std::uint32_t bounces : {8u, 16u, 32u, 64u}) {
                    PathSettings deep;
                    // Lights are probed through their geometry here, and read through a
                    // mirror in several of these; the render default is off.
                    deep.lightGeometry = true;
                    deep.samplesPerPixel = 256;
                    deep.maxBounces = bounces;
                    for (int i = 0; i < 3; ++i) {
                        deep.environmentColor[i] = 0.4f;
                        // The stand-in sun, which the shader ball scenes get
                        // because they author no dome, and which every furnace
                        // above deliberately switches off.
                        deep.sunRadiance[i] = 3.0f;
                    }
                    const std::vector<float> image =
                        tracer.Render(kWidth, kHeight, LookDownZ(3.0f), deep);
                    const std::size_t bad = anyNonFinite(image);
                    const Pixel centre = Window(image, 0.5f, 0.5f, 20);
                    std::printf("  depth %2u: %zu non-finite pixels, "
                                "centre %.4f %.4f %.4f\n",
                                bounces, bad, centre.r, centre.g, centre.b);
                    CHECK_EQ(bad, std::size_t(0));
                }
            }
        }

        // --- Dispersion refracts each wavelength by its own index -------------
        //
        // The conservation gate above says the collapse loses nothing. This says
        // the index actually varies, in the right direction and by the right
        // amount, which is the half a furnace can never see: a lossless slab
        // renders one whether the index moves with wavelength or not.
        //
        // The measurement is Fresnel, not the bend. A dispersive surface's
        // reflectance is `R(lambda) = ((n(lambda) - 1) / (n(lambda) + 1))^2`,
        // and with a rect light mirrored back at the camera and nothing else in
        // the scene, that spectrum *is* the pixel: everything transmitted leaves
        // into blackness. So the answer is the colour of a known reflectance
        // spectrum under a white light, which is an integral the host can do
        // exactly rather than a previous render to compare against.
        //
        // At n = 1.5 and an Abbe number of 20 -- a dense flint, more dispersive
        // than SF11 -- the index runs from 1.4888 at 700 nm to 1.5439 at 400 nm,
        // so blue reflects about a fifth more strongly than red. That is a
        // visible tint and a tiny absolute difference, 0.0386 against 0.0457,
        // which is exactly the shape of error an image cannot be checked for.
        //
        // The closed form is asserted against the bare `dielectric_bsdf` in RT
        // mode, which is one closure at one interface with one index. An
        // `open_pbr_surface` is measured beside it but held to a weaker claim,
        // and the difference is a real limit rather than a tolerance: MaterialX
        // builds OpenPBR's specular lobe as a *reflection-only* dielectric
        // layered over a transmission-only one, and dispersion is a property of
        // the transmitted medium, so only the second of the two is given the
        // wavelength's index. The first is indistinguishable at runtime from a
        // coat, which is a different interface and must not be dispersed at all.
        // So an OpenPBR glass refracts a spectrum and reflects a highlight that
        // is only partly tinted -- 1.04 blue over red where the interface itself
        // gives 1.15. It is recorded in docs/implementation-notes.md.
        if (Selected("Dispersion refracts each wavelength by its own index")) {
            const float ior = 1.5f;
            // Authored as scale 1 at Abbe 20; the reader resolves the two to one
            // effective number and only that reaches the integrator.
            const float abbe = 20.0f;
            const float emitted = 2.0f;

            // The closed form. `R(lambda)` weighted by the illuminant a white
            // light emits, integrated against the colour matching functions, and
            // normalised by the illuminant's own luminous integral -- which is
            // the normalisation the film applies, and is what makes a perfect
            // reflector come back as the light's own colour rather than as its
            // absolute power.
            //
            // Stepped at 5 nm because that is the grid the film's tables are
            // uploaded on, and comparing two integrals of the same integrand on
            // different grids measures the grids.
            Vec3 xyz{};
            double norm = 0.0;
            for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
                const float d65 = IlluminantD65(lambda);
                const Vec3 bar = CieXyzBar(lambda);
                const double n = DispersedIor(ior, abbe, lambda);
                const double r = ((n - 1.0) / (n + 1.0)) * ((n - 1.0) / (n + 1.0));
                xyz += bar * float(double(d65) * r);
                norm += double(bar.y) * double(d65);
            }
            const Vec3 expected =
                XyzToLinearSrgb(xyz * float(1.0 / norm)) * emitted;

            const auto mirrorUnderLight = [&](const CompiledMaterial& material) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});

                // Wide and close, so the whole mirrored lobe lands on it.
                Light rect;
                rect.type = static_cast<std::uint32_t>(LightType::Rect);
                rect.position[2] = 2.0f;
                rect.direction[2] = -1.0f;
                rect.uAxis[0] = 4.0f;
                rect.vAxis[1] = 4.0f;
                rect.area = 8.0f * 8.0f;
                for (int i = 0; i < 3; ++i) {
                    rect.radiance[i] = emitted;
                }
                scene.lights.push_back(rect);
                tracer.SetScene(scene, {material});

                PathSettings settings;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                settings.lightGeometry = true;
                // Many times the samples the same measurement needs without
                // dispersion, because a collapsed packet carries one lane where
                // it used to carry four, and because sRGB red is a difference of
                // large XYZ terms and so amplifies what noise is left. That cost
                // is the honest price of dispersion, not a defect to tune away:
                // at 4096 the red channel lands 4.3 per cent below the closed
                // form and at 8192 it lands 2.9 per cent below it.
                settings.samplesPerPixel = 8192;
                settings.maxBounces = 2;
                for (int i = 0; i < 3; ++i) {
                    settings.environmentColor[i] = 0.0f;
                    settings.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(1.0f), settings);
                // The centre, where the closed form is stated, and a window
                // twenty times its area for a ratio that has to resolve a per
                // cent: nine by nine pixels carry about three per cent of noise
                // in blue over red, sRGB red being a difference of large XYZ
                // terms.
                return std::make_pair(Window(image, 0.5f, 0.5f, 4),
                                      Window(image, 0.5f, 0.5f, 20));
            };

            // The control: the same surface with no dispersion authored. It must
            // read the achromatic Fresnel value, which is what says the setup
            // measures reflectance and that the tint below comes from the index.
            const CompiledMaterial flat = MakeAbsorbingMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), ior,
                mx::Color3(1.0f, 1.0f, 1.0f), 0.0f, "openpbr flat",
                mx::Color3(0.0f, 0.0f, 0.0f), 0.0f, 0.0f, abbe);
            CHECK(!flat.spirv.empty());
            CHECK_NEAR(flat.dispersionAbbe, 0.0, 1.0e-6);

            const CompiledMaterial spread = MakeAbsorbingMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), ior,
                mx::Color3(1.0f, 1.0f, 1.0f), 0.0f, "openpbr spread",
                mx::Color3(0.0f, 0.0f, 0.0f), 0.0f, 1.0f, abbe);
            CHECK(!spread.spirv.empty());
            CHECK_NEAR(spread.dispersionAbbe, double(abbe), 1.0e-4);

            // The closure itself: one `dielectric_bsdf` in RT mode, whose single
            // index is the one dispersion moves. Set here rather than authored,
            // because `dielectric_bsdf` has no dispersion input of its own --
            // which is the whole reason this arrives from the host.
            CompiledMaterial bare = MakeDielectricMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), ior,
                "bare dispersive", 0.0f, "RT");
            CHECK(!bare.spirv.empty());
            bare.dispersionAbbe = abbe;

            if (!flat.spirv.empty() && !spread.spirv.empty() &&
                !bare.spirv.empty()) {
                const Pixel bareResult = mirrorUnderLight(bare).first;
                const auto flatPair = mirrorUnderLight(flat);
                const auto spreadPair = mirrorUnderLight(spread);
                const Pixel flatResult = flatPair.first;
                const Pixel spreadResult = spreadPair.first;

                const double achromatic =
                    ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0)) *
                    emitted;
                std::printf("  dispersion off:      %.4f %.4f %.4f "
                            "(closed form %.4f, neutral)\n",
                            flatResult.r, flatResult.g, flatResult.b, achromatic);
                std::printf("  dispersion on:       %.4f %.4f %.4f "
                            "(closed form %.4f %.4f %.4f)\n",
                            bareResult.r, bareResult.g, bareResult.b,
                            expected.x, expected.y, expected.z);
                std::printf("  through open_pbr:    %.4f %.4f %.4f "
                            "(reflection lobe not dispersed)\n",
                            spreadResult.r, spreadResult.g, spreadResult.b);

                // The control has no dispersion and must read the achromatic
                // Fresnel value, which is what says this setup measures
                // reflectance and that the tint below comes from the index.
                CHECK_NEAR(flatResult.r, achromatic, achromatic * 0.08);
                CHECK_NEAR(flatResult.g, achromatic, achromatic * 0.08);
                CHECK_NEAR(flatResult.b, achromatic, achromatic * 0.08);

                // And the dispersive closure must read the reflectance spectrum
                // its own relation implies, channel by channel.
                CHECK_NEAR(bareResult.r, expected.x, expected.x * 0.08);
                CHECK_NEAR(bareResult.g, expected.y, expected.y * 0.08);
                CHECK_NEAR(bareResult.b, expected.z, expected.z * 0.08);

                // The direction, asserted separately from the magnitude. A
                // dispersion relation with its sign inverted still produces a
                // tinted highlight, and still lands near a closed form computed
                // with the same inverted sign; what it cannot do is make blue
                // the strongly reflected end. Blue is the more strongly
                // refracted -- which is why a prism puts it at the bottom -- and
                // so also the more strongly reflected.
                const double bareRatio =
                    bareResult.r > 0.0 ? bareResult.b / bareResult.r : 0.0;
                const double spreadRatio =
                    spreadPair.second.r > 0.0
                        ? spreadPair.second.b / spreadPair.second.r
                        : 0.0;
                const double flatRatio =
                    flatPair.second.r > 0.0 ? flatPair.second.b / flatPair.second.r
                                            : 0.0;
                std::printf("  blue/red: %.4f closure, %.4f open_pbr, "
                            "%.4f flat (closed form %.4f)\n",
                            bareRatio, spreadRatio, flatRatio,
                            expected.z / expected.x);
                CHECK(bareRatio > 1.08);
                CHECK(flatRatio > 0.96 && flatRatio < 1.04);

                // And through `open_pbr_surface` the highlight is *neutral*.
                // Its specular lobe is `layer(reflection-only, transmission-
                // only)`, dispersion belongs to the lobe that transmits, and
                // everything reaching this pixel was reflected by the lobe that
                // does not -- so the expected ratio is the flat control's. This
                // used to assert a partial tint of about 1.037, which was one
                // nine-pixel window's noise: eight independent windows averaged
                // 0.9990 on the same code, and the centre read 0.9730 once lobe
                // selection drew a different sequence. The document's Abbe
                // number reaching the program is asserted above; that it
                // refracts is the closure's own measurement.
                CHECK_NEAR(spreadRatio, flatRatio, 0.02);
            }
        }

        // --- A thin-walled sheet transmits without refracting ----------------
        //
        // OpenPBR's thin-walled surface is "a 2d sheet with no interior" whose
        // translucent base "reduces to a thin sheet of dielectric". Two parallel
        // faces bend nothing, and the bounces between them give a lossless
        // sheet of single-face reflectance R the closed forms
        //
        //     reflected  2R / (1 + R)        transmitted  (1 - R) / (1 + R)
        //
        // -- 0.0769 and 0.9231 at n = 1.5, against a single interface's 0.04 and
        // 0.96. Roughness is ignored on the transmitted side by decision, so a
        // rough sheet transmits exactly what a smooth one does. Each is
        // measured at normal incidence, where R is the closed form's.
        if (Selected("A thin-walled sheet transmits without refracting")) {
            const float ior = 1.5f;
            const float emitted = 2.0f;
            const double R = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
            const double sheetReflect = 2.0 * R / (1.0 + R);
            const double sheetTransmit = (1.0 - R) / (1.0 + R);

            const auto sheetUnderLightAt = [&](const CompiledMaterial& material,
                                               float lightZ, float facing,
                                               float sky, std::uint32_t bounces) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                if (emitted > 0.0f && facing != 0.0f) {
                    Light rect;
                    rect.type = static_cast<std::uint32_t>(LightType::Rect);
                    rect.position[2] = lightZ;
                    rect.direction[2] = facing;
                    rect.uAxis[0] = 20.0f;
                    rect.vAxis[1] = 20.0f;
                    rect.area = 40.0f * 40.0f;
                    for (int i = 0; i < 3; ++i) {
                        rect.radiance[i] = emitted;
                    }
                    scene.lights.push_back(rect);
                }
                tracer.SetScene(scene, {material});

                PathSettings settings;
                settings.lightGeometry = true;
                settings.samplesPerPixel = 256;
                settings.maxBounces = bounces;
                for (int i = 0; i < 3; ++i) {
                    settings.environmentColor[i] = sky;
                    settings.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
                return Window(image, 0.5f, 0.5f, 4).g;
            };
            const auto sheetUnderLight = [&](const CompiledMaterial& material,
                                             float lightZ, float facing,
                                             float sky) {
                return sheetUnderLightAt(material, lightZ, facing, sky, 3);
            };

            const struct { float roughness; const char* name; } sheets[] = {
                {0.0f, "smooth"}, {0.3f, "rough"}};
            for (const auto& sheet : sheets) {
                CompiledMaterial thin = MakeDielectricMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), ior,
                    std::string("thin sheet ") + sheet.name, sheet.roughness, "RT");
                CHECK(!thin.spirv.empty());
                if (thin.spirv.empty()) {
                    continue;
                }
                thin.thinWalled = true;

                // Behind the sheet, facing the camera through it.
                const double through = sheetUnderLight(thin, -2.0f, 1.0f, 0.0f);
                // Behind the camera, facing the sheet, seen in its reflection.
                const double mirrored = sheetUnderLight(thin, 8.0f, -1.0f, 0.0f);
                // A white sky on both sides and no light: a lossless sheet.
                const double furnace = sheetUnderLight(thin, 0.0f, 0.0f, 1.0f);
                std::printf("  thin sheet %s: transmits %.4f (closed form %.4f), "
                            "reflects %.4f (closed form %.4f), furnace %.4f\n",
                            sheet.name, through, sheetTransmit * emitted, mirrored,
                            sheetReflect * emitted, furnace);
                CHECK_NEAR(through, sheetTransmit * emitted, sheetTransmit * emitted * 0.01);
                CHECK_NEAR(furnace, 1.0, 0.02);
                if (sheet.roughness == 0.0f) {
                    CHECK_NEAR(mirrored, sheetReflect * emitted, sheetReflect * emitted * 0.05);
                }
            }

            // Authored through OpenPBR, the flag is read off the document and a
            // depth with a grey colour -- which would absorb inside a volume --
            // changes nothing: the sheet has no interior. MaterialX's graph
            // layers the sheet's transmission under its reflection lobe, so
            // this also measures the internal bounces carried by the base.
            const CompiledMaterial glass = MakeThinWalledGlass(
                libraries, compiler, tracer.ShadeKernelSource(), ior, true,
                "openpbr thin glass");
            CHECK(!glass.spirv.empty());
            CHECK(glass.thinWalled);
            if (!glass.spirv.empty()) {
                const double through = sheetUnderLight(glass, -2.0f, 1.0f, 0.0f);
                const double furnace = sheetUnderLight(glass, 0.0f, 0.0f, 1.0f);
                std::printf("  thin open_pbr glass with a depth: transmits %.4f "
                            "(closed form %.4f), furnace %.4f\n",
                            through, sheetTransmit * emitted, furnace);
                CHECK_NEAR(through, sheetTransmit * emitted, sheetTransmit * emitted * 0.02);
                CHECK_NEAR(furnace, 1.0, 0.02);
            }

            // --- The furnace holds however long the paths are -----------------
            //
            // A furnace at three bounces cannot see a lobe that gains a little
            // on every crossing: three crossings of a one per cent gain is one
            // per cent, and thirty-two is a third again. A sheet is the shape
            // that makes this worth asserting, because a path can cross it
            // repeatedly -- it is transparent and has two faces -- so any
            // mismatch between a delta's response and its density compounds.
            //
            // It is the assertion the OpenPBR Playground needed: that scene
            // renders at a mean of 0.166 at eight bounces, 0.181 at sixteen and
            // 1.53 at thirty-two, which is not a scene converging.
            for (const auto& sheet : sheets) {
                CompiledMaterial thin = MakeDielectricMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), ior,
                    std::string("thin sheet bounces ") + sheet.name,
                    sheet.roughness, "RT");
                if (thin.spirv.empty()) {
                    continue;
                }
                thin.thinWalled = true;
                for (const std::uint32_t bounces : {3u, 8u, 16u, 32u}) {
                    const double furnace =
                        sheetUnderLightAt(thin, 0.0f, 0.0f, 1.0f, bounces);
                    std::printf("  thin sheet %s furnace at %u bounces: %.4f\n",
                                sheet.name, bounces, furnace);
                    CHECK_NEAR(furnace, 1.0, 0.02);
                }
            }

            // --- Thin-walled with the lobes real assets put beside it ---------
            //
            // Every thin-walled material in the OpenPBR Playground carries
            // something else: subsurface on the paint spill and the yellow
            // paint, an anisotropic coat on MeetMat, a thin film and an
            // anisotropic specular on the bottle. Each is a furnace here, and a
            // furnace is the same measurement whatever the lobes are: a
            // lossless surface in a uniform environment renders it exactly.
            {
                const struct {
                    const char* name;
                    std::vector<std::pair<std::string, float>> inputs;
                    /// Whether the furnace is asserted. Two of these do not
                    /// read one yet and are recorded as open questions rather
                    /// than asserted away (docs/roadmap.md): a thin-walled
                    /// transmissive sheet loses all but its own reflection on a
                    /// closed shape, and subsurface loses a tenth whether the
                    /// surface is a sheet or a solid.
                    bool asserted;
                } materials[] = {
                    {"subsurface",
                     {{"subsurface_weight", 0.2f}, {"subsurface_radius", 0.1f}},
                     false},
                    {"anisotropic coat",
                     {{"coat_weight", 1.0f},
                      {"coat_roughness", 0.1f},
                      {"coat_roughness_anisotropy", 1.0f}},
                     true},
                    // The OpenPBR Playground's `paper`, which is thin-walled
                    // with a thin film a thousandth thick and nothing else.
                    //
                    // The weight is authored beside the thickness because
                    // OpenPBR's `thin_film_weight` defaults to *zero* and the
                    // graph mixes the filmed reflection against the unfilmed
                    // one on it. A thickness on its own therefore reaches a
                    // lobe of weight nothing, and these two entries measured an
                    // ordinary opaque surface while naming a film: they read
                    // exactly what the transmission-only entry beside them
                    // read, to the last digit.
                    {"thin film only",
                     {{"thin_film_weight", 1.0f},
                      {"thin_film_thickness", 1.0e-3f}},
                     true},
                    // A soap film: water with air on both sides, so the index
                    // behind it is one. Unfilmed, that interface reflects
                    // nothing, so an energy split read from anything but the
                    // film's own reflectance hands the sheet all of the light
                    // *and* reflects some. A tenth of a micrometre has next to
                    // no colour.
                    {"soap film in air",
                     {{"thin_film_weight", 1.0f},
                      {"thin_film_thickness", 0.1f},
                      {"thin_film_ior", 1.333f},
                      {"specular_ior", 1.0f},
                      {"specular_roughness", 0.0f},
                      {"transmission_weight", 1.0f}},
                     true},
                    // As thick as that it is coloured. What it reflects and what
                    // it lets through are two colours that add up to white, and
                    // two spectra that need not: recorded.
                    {"coloured soap film in air",
                     {{"thin_film_weight", 1.0f},
                      {"thin_film_thickness", 0.3f},
                      {"thin_film_ior", 1.333f},
                      {"specular_ior", 1.0f},
                      {"specular_roughness", 0.0f},
                      {"transmission_weight", 1.0f}},
                     false},
                    // Transmission on its own, which is what separates the film
                    // from the transmission when the pair of them does not read
                    // one. Without this entry a failure of the pair has two
                    // suspects and no way to tell them apart.
                    {"transmission only", {{"transmission_weight", 1.0f}}, false},
                    // The same transmission with a smooth interface. OpenPBR's
                    // `specular_roughness` defaults to 0.3, so every entry here
                    // that does not say otherwise is a *rough* dielectric,
                    // while every transmissive furnace that passes elsewhere in
                    // this file authors roughness zero. That is the difference
                    // the pair of them isolates.
                    {"transmission only, smooth",
                     {{"transmission_weight", 1.0f}, {"specular_roughness", 0.0f}},
                     false},
                    {"thin film and transmission",
                     {{"thin_film_weight", 1.0f},
                      {"thin_film_thickness", 1.0e-3f},
                      {"transmission_weight", 1.0f}},
                     false},
                };
                // A closed sphere, not a quad. A path meets a quad once and
                // leaves; the scene these materials come from is full of
                // objects a path crosses, re-enters and crosses again, and a
                // per-crossing error is only visible once it compounds. The
                // sphere also presents every angle of incidence at once.
                const auto sphereFurnace = [&](const CompiledMaterial& material,
                                               std::uint32_t bounces) {
                    Scene scene;
                    scene.prototypes.push_back(MakeSphere());
                    scene.instances.push_back({0, Transform3x4{}, 0, true});
                    tracer.SetScene(scene, {material});

                    PathSettings settings;
                    settings.samplesPerPixel = 256;
                    settings.maxBounces = bounces;
                    for (int i = 0; i < 3; ++i) {
                        settings.environmentColor[i] = 1.0f;
                        settings.sunRadiance[i] = 0.0f;
                    }
                    const std::vector<float> image =
                        tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
                    return static_cast<double>(Window(image, 0.5f, 0.5f, 8).g);
                };

                // Each is measured thin-walled and solid. The solid render is
                // the control: where both lose the same energy the loss belongs
                // to the lobes, and where only the thin-walled one loses it the
                // sheet is what put it there.
                for (const auto& entry : materials) {
                    for (const bool thinWalled : {false, true}) {
                        CompiledMaterial material = MakeThinWalledSurface(
                            libraries, compiler, tracer.ShadeKernelSource(),
                            std::string(thinWalled ? "thin " : "solid ") +
                                entry.name,
                            entry.inputs, thinWalled);
                        CHECK(!material.spirv.empty());
                        if (material.spirv.empty()) {
                            continue;
                        }
                        material.thinWalled = thinWalled;
                        // A ladder rather than two ends, because the two ways a
                        // furnace misses one look the same at a single depth: a
                        // path limit truncates transport and loses energy that
                        // more bounces restore, while a per-crossing gain
                        // compounds and grows with them. Only the shape of the
                        // sequence separates them.
                        for (const std::uint32_t bounces : {3u, 8u, 16u, 32u}) {
                            const double furnace =
                                sphereFurnace(material, bounces);
                            std::printf("  %s %s sphere furnace at %u bounces: "
                                        "%.4f%s\n",
                                        thinWalled ? "thin-walled" : "solid",
                                        entry.name, bounces, furnace,
                                        entry.asserted ? "" : " (recorded, not "
                                                              "asserted)");
                            // A solid of index one is recorded: its smooth
                            // refraction has no half vector, and it is black.
                            // Nor are three bounces enough to be out of a ball
                            // that reflects inside.
                            if (entry.asserted &&
                                (std::strcmp(entry.name, "soap film in air") != 0 ||
                                 (thinWalled && bounces > 3))) {
                                CHECK_NEAR(furnace, 1.0, 0.03);
                            }
                        }
                    }
                }
            }
        }

        // --- A rect light is an emitter a ray can hit, and MIS splits it ------
        //
        // The analytic lights used to be absent from traversal entirely: they
        // were sampled by next-event estimation and nothing else, so a mirror
        // reflected no light and a glass ball held no highlight, however many
        // samples were thrown at it. They are intersected in closed form now,
        // which means the same light arrives by two strategies and each has to
        // take the share the balance heuristic gives it.
        //
        // The closed form is what makes that checkable. A Lambertian surface of
        // albedo `a` under a rectangular emitter of radiance L, directly above
        // it, leaves `a * L * F`, where F is the configuration factor from the
        // point to the rectangle -- the standard corner formula, four times over
        // for a rectangle centred on the point. It is the right test for an MIS
        // weight because it is a *total*: counting the light twice overshoots
        // it, weighting a strategy that has no partner undershoots it, and only
        // a partition that sums to one lands on it.
        if (Selected("A rect light is an emitter a ray can hit, and MIS splits it")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});

            const float halfU = 1.0f;
            const float halfV = 1.0f;
            const float height = 2.0f;
            const float emitted = 3.0f;

            Light rect;
            rect.type = static_cast<std::uint32_t>(LightType::Rect);
            rect.position[0] = 0.0f;
            rect.position[1] = 0.0f;
            rect.position[2] = height;
            // Emitting along -Z, down onto the quad.
            rect.direction[0] = 0.0f;
            rect.direction[1] = 0.0f;
            rect.direction[2] = -1.0f;
            rect.uAxis[0] = halfU; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
            rect.vAxis[0] = 0.0f; rect.vAxis[1] = halfV; rect.vAxis[2] = 0.0f;
            rect.area = (2.0f * halfU) * (2.0f * halfV);
            rect.radiance[0] = emitted;
            rect.radiance[1] = emitted;
            rect.radiance[2] = emitted;
            rect.castsShadows = 1;
            scene.lights.push_back(rect);

            tracer.SetScene(scene, {materials[0]});   // albedo 0.8, grey

            PathSettings lit;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            lit.lightGeometry = true;
            lit.samplesPerPixel = 512;
            lit.maxBounces = 2;
            for (int i = 0; i < 3; ++i) {
                lit.environmentColor[i] = 0.0f;
                lit.sunRadiance[i] = 0.0f;
            }

            // The camera is below the light and looks at the quad; the light
            // itself is behind the camera, so what is measured is the surface.
            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(1.2f), lit);
            const Pixel centre = Window(image, 0.5f, 0.5f, 12);

            // Configuration factor from a point to one corner rectangle of
            // sides A and B at distance h, in the normalised form.
            const auto corner = [](double A, double B, double h) {
                const double x = A / h;
                const double y = B / h;
                const double rx = std::sqrt(1.0 + x * x);
                const double ry = std::sqrt(1.0 + y * y);
                return (x / rx * std::atan(y / rx) + y / ry * std::atan(x / ry)) /
                       (2.0 * 3.14159265358979);
            };
            const double factor = 4.0 * corner(halfU, halfV, height);
            const double expected = 0.8 * emitted * factor;
            std::printf("  rect light: %.4f %.4f %.4f (closed form %.4f)\n",
                        centre.r, centre.g, centre.b, expected);

            CHECK_NEAR(centre.r, expected, expected * 0.05);
            CHECK_NEAR(centre.g, expected, expected * 0.05);
            CHECK_NEAR(centre.b, expected, expected * 0.05);
        }

        // --- And the light itself is visible ----------------------------------
        //
        // The other half of the same change, and the one the reflection depends
        // on: a ray that reaches a light returns its radiance. A camera ray
        // carries no scatter density -- next-event estimation could not have
        // produced it -- so the light arrives unweighted and the pixel reads the
        // radiance the light was given. Before the lights were hittable this
        // pixel was the empty environment.
        if (Selected("And the light itself is visible")) {
            Scene scene;   // no geometry at all; only the light is in view

            const float emitted = 0.5f;
            Light rect;
            rect.type = static_cast<std::uint32_t>(LightType::Rect);
            rect.position[0] = 0.0f;
            rect.position[1] = 0.0f;
            rect.position[2] = 0.0f;
            // Facing the camera, which looks down -Z from +Z.
            rect.direction[0] = 0.0f;
            rect.direction[1] = 0.0f;
            rect.direction[2] = 1.0f;
            rect.uAxis[0] = 1.0f; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
            rect.vAxis[0] = 0.0f; rect.vAxis[1] = 1.0f; rect.vAxis[2] = 0.0f;
            rect.area = 4.0f;
            rect.radiance[0] = emitted;
            rect.radiance[1] = emitted;
            rect.radiance[2] = emitted;
            scene.lights.push_back(rect);

            tracer.SetScene(scene, {materials[0]});

            PathSettings lit;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            lit.lightGeometry = true;
            lit.samplesPerPixel = 64;
            lit.maxBounces = 2;
            for (int i = 0; i < 3; ++i) {
                lit.environmentColor[i] = 0.0f;
                lit.sunRadiance[i] = 0.0f;
            }

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), lit);
            const Pixel centre = Window(image, 0.5f, 0.5f, 8);
            std::printf("  light seen directly: %.4f %.4f %.4f (emitted %.2f)\n",
                        centre.r, centre.g, centre.b, emitted);

            CHECK_NEAR(centre.r, emitted, 0.02);
            CHECK_NEAR(centre.g, emitted, 0.02);
            CHECK_NEAR(centre.b, emitted, 0.02);
        }

        // --- A furnace under a *textured* dome --------------------------------
        //
        // The same closed form, with the environment sampled from a map's
        // luminance rather than uniformly over the sphere. That is a different
        // estimator reaching the same number, and it is the only way to catch
        // the two errors importance sampling can make without looking wrong:
        // a change of measure that is off by the map's Jacobian, and a
        // direction reconstruction that does not invert the lookup.
        //
        // Note the density here is *not* uniform even though the map is: rows
        // near a pole cover little solid angle, so a distribution built over
        // (u, v) has to carry sin(theta) to describe a uniform sky. A missing
        // Jacobian therefore shows up in this test, not only in a peaky map.
        if (Selected("A furnace under a *textured* dome")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            scene.textures.push_back(std::make_shared<const TextureImage>(
                MakeDome(64, 32, [](float, float) { return true; })));
            scene.domeTexture = 0;
            scene.hasDomeLight = true;
            tracer.SetScene(scene, {materials[0]});   // albedo 0.8, grey

            PathSettings furnace;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            furnace.lightGeometry = true;
            furnace.samplesPerPixel = 256;
            furnace.maxBounces = 2;
            furnace.environmentColor[0] = 1.0f;
            furnace.environmentColor[1] = 1.0f;
            furnace.environmentColor[2] = 1.0f;
            furnace.sunRadiance[0] = 0.0f;
            furnace.sunRadiance[1] = 0.0f;
            furnace.sunRadiance[2] = 0.0f;

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), furnace);
            const Pixel centre = Window(image, 0.5f, 0.5f, 12);
            std::printf("  textured furnace: %.4f %.4f %.4f (expected 0.80)\n",
                        centre.r, centre.g, centre.b);

            CHECK_NEAR(centre.r, 0.8, 0.05);
            CHECK_NEAR(centre.g, 0.8, 0.05);
            CHECK_NEAR(centre.b, 0.8, 0.05);

            // --- The same dome hidden from the camera -------------------------
            //
            // Hydra's domeLightCameraVisibility: a camera ray takes nothing
            // from the dome, and nothing else moves: the quad is lit by the same dome to the same 0.8,
            // because every ray that lights it left its surface and is not a
            // camera ray. The quad fills the middle half of the frame, so a
            // corner sees only the sky -- white with the background on, black
            // with it off.
            const Pixel sky = Window(image, 0.08f, 0.08f, 6);
            RenderSettings hidden = furnace;
            hidden.domeLightCameraVisibility = false;
            const std::vector<float> withoutBackground =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), hidden);
            const Pixel lit = Window(withoutBackground, 0.5f, 0.5f, 12);
            const Pixel corner = Window(withoutBackground, 0.08f, 0.08f, 6);
            std::printf("  dome hidden from the camera: quad %.4f (on %.4f), corner %.4f "
                        "(on %.4f)\n",
                        Luminance(lit), Luminance(centre), Luminance(corner),
                        Luminance(sky));
            CHECK_NEAR(Luminance(sky), 1.0, 0.02);
            CHECK_EQ(Luminance(corner), 0.0f);
            CHECK_NEAR(Luminance(lit), Luminance(centre), 0.03);
        }

        // --- A dome stored top row first ---------------------------------------
        //
        // An OpenEXR or DDS file read as authored keeps its rows top first
        // (TextureImage::topDown). As a material's texture that was honoured;
        // as a dome's it was not -- the environment lookup and the sampling
        // distribution both read the rows bottom-up -- so such a sky was drawn
        // upside down: Stirling's atrium showed its shelves where the floor
        // should be. A quad turned to face up and toward the camera, under a
        // sky lit only above the horizon, must receive the same light from the
        // map stored either way; and more than from the same sky lit only
        // below, which is what says the test can tell up from down at all.
        if (Selected("A dome stored top row first")) {
            const float tilt = -0.25f * 3.14159265f;
            Transform3x4 upward;
            upward.m[5] = std::cos(tilt);  upward.m[6] = -std::sin(tilt);
            upward.m[9] = std::sin(tilt);  upward.m[10] = std::cos(tilt);

            RenderSettings sky = settings;
            sky.lightGeometry = true;
            sky.samplesPerPixel = 256;
            sky.maxBounces = 2;
            for (int i = 0; i < 3; ++i) {
                sky.environmentColor[i] = 1.0f;
                sky.sunRadiance[i] = 0.0f;
            }
            const auto receives = [&](const TextureImage& map) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, upward, 0, true});
                scene.textures.push_back(std::make_shared<const TextureImage>(map));
                scene.domeTexture = 0;
                scene.hasDomeLight = true;
                tracer.SetScene(scene, {materials[0]});
                return Luminance(Window(
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), sky), 0.5f, 0.5f, 10));
            };
            const TextureImage above =
                MakeDome(64, 32, [](float, float v) { return v > 0.5f; });
            TextureImage flipped = above;
            const std::size_t row = flipped.texels.size() / flipped.height;
            for (std::uint32_t y = 0; y < flipped.height; ++y) {
                std::memcpy(flipped.texels.data() + y * row,
                            above.texels.data() + (above.height - 1u - y) * row, row);
            }
            flipped.topDown = true;
            const float fromAbove = receives(above);
            const float fromFlipped = receives(flipped);
            const float fromBelow =
                receives(MakeDome(64, 32, [](float, float v) { return v < 0.5f; }));
            std::printf("  top-down dome: sky above %.4f, the same stored top first "
                        "%.4f, sky below %.4f\n",
                        fromAbove, fromFlipped, fromBelow);
            CHECK(fromAbove > 1.5f * fromBelow);
            CHECK_NEAR(fromFlipped, fromAbove, 0.05 * fromAbove);
        }

        // --- Half a sky, and which half -----------------------------------
        //
        // The furnace above pins the measure but not the *orientation*: a
        // reconstruction rotated by a quarter turn integrates a uniform sky to
        // the same number. So this one lights only u < 0.5, which the dome's
        // parameterisation places at x > 0, and asks a quad facing +Z what it
        // receives.
        //
        // The answer is exactly half the furnace. The lit set is the half-space
        // x > 0; the quad integrates over the hemisphere z > 0; and the cosine
        // weight is symmetric in x, so the lit part is exactly half of it. A
        // reconstruction rotated a quarter turn would light z > 0 or z < 0
        // instead, and answer 0.8 or 0.0.
        if (Selected("Half a sky, and which half")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            scene.textures.push_back(std::make_shared<const TextureImage>(
                MakeDome(64, 32, [](float u, float) { return u < 0.5f; })));
            scene.domeTexture = 0;
            scene.hasDomeLight = true;
            tracer.SetScene(scene, {materials[0]});

            PathSettings half;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            half.lightGeometry = true;
            half.samplesPerPixel = 512;
            // Two, not one. Both halves of a multiple-importance estimate
            // have to actually run: at one bounce the scattered ray is
            // retired before it reaches the environment kernel, so only the
            // next-event half is ever added and each contribution keeps just
            // its MIS weight. That is not a small bias -- it renders this
            // scene at 0.11 instead of 0.40 -- and it is a property of the
            // estimator rather than a fault, which is exactly why it is worth
            // stating here.
            half.maxBounces = 2;
            half.environmentColor[0] = 1.0f;
            half.environmentColor[1] = 1.0f;
            half.environmentColor[2] = 1.0f;
            half.sunRadiance[0] = 0.0f;
            half.sunRadiance[1] = 0.0f;
            half.sunRadiance[2] = 0.0f;

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), half);
            const Pixel centre = Window(image, 0.5f, 0.5f, 12);
            std::printf("  half sky: %.4f %.4f %.4f (expected 0.40)\n",
                        centre.r, centre.g, centre.b);

            CHECK_NEAR(centre.r, 0.4, 0.04);
            CHECK_NEAR(centre.g, 0.4, 0.04);
            CHECK_NEAR(centre.b, 0.4, 0.04);

            // Published again holding the same image, as a transform edit
            // republishes: nothing is uploaded -- not the map, not its
            // distribution -- and the sky is the same sky. One texture, not
            // two: the dome is bound from its pool slot, where it used to be
            // uploaded a second time for its own binding.
            tracer.SetScene(scene, {materials[0]});
            CHECK_EQ(tracer.TexturesUploaded(), 0u);
            CHECK_EQ(tracer.TextureBytesUploaded(), std::uint64_t(0));
            CHECK_EQ(tracer.TexturesReused(), 1u);
            const Pixel kept =
                Window(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), half),
                       0.5f, 0.5f, 12);
            CHECK_NEAR(kept.r, 0.4, 0.04);

            // A new image in the slot, as a changed texture quality decodes
            // one, is uploaded, and a dome kept by mistake would still light
            // half the sky: the whole sky reads the furnace's 0.8.
            scene.textures[0] = std::make_shared<const TextureImage>(
                MakeDome(64, 32, [](float, float) { return true; }));
            tracer.SetScene(scene, {materials[0]});
            CHECK_EQ(tracer.TexturesUploaded(), 1u);
            CHECK_EQ(tracer.TexturesReused(), 0u);
            const Pixel replaced =
                Window(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), half),
                       0.5f, 0.5f, 12);
            CHECK_NEAR(replaced.r, 0.8, 0.05);
            std::printf("  half sky republished: kept %.4f, replaced by a "
                        "whole sky %.4f (expected 0.40, 0.80)\n",
                        kept.r, replaced.r);
        }

        // --- A colour temperature tints and does not brighten -----------------
        //
        // `enableColorTemperature` is the single input where transporting a
        // spectrum instead of a colour is most obviously the point: a light at
        // 2700 K emits Planck's law, and an RGB renderer can only multiply by
        // the blackbody's *colour*, which is a metamer of it.
        //
        // Two claims, and they pull against each other, which is why both are
        // asserted. The image has to change hue -- warm at 2700 K, cool at
        // 9000 K, measured as the red-to-blue ratio -- and its luminance has to
        // stay where the author put it, because UsdLux's control is a colour
        // control. A blackbody normalised to its *peak* rather than to its
        // luminous integral would pass the first and fail the second badly: a
        // 2700 K blackbody peaks well outside the visible range, so peak
        // normalisation would render this scene dark as well as warm.
        if (Selected("A colour temperature tints and does not brighten")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});

            Light distant;
            distant.type = static_cast<std::uint32_t>(LightType::Distant);
            // Emitting along -Z, so it lights the quad's +Z face head on.
            distant.direction[0] = 0.0f;
            distant.direction[1] = 0.0f;
            distant.direction[2] = -1.0f;
            distant.angularRadius = 0.01f;
            // A distant light's irradiance is its radiance times the solid
            // angle of its disk, which at 0.01 rad is 3.1e-4. Unit radiance
            // would render this quad at a luminance of 1e-4 -- correct, and
            // far too dark for a ratio between two of them to be worth
            // reading. The reciprocal of that solid angle puts the neutral
            // render near the middle of the range instead, so what the
            // luminance assertion below rules out is a real shift rather than
            // a rounding one.
            const float kDistantRadiance = 1.0f / (3.14159265f * 0.01f * 0.01f);
            distant.radiance[0] = kDistantRadiance;
            distant.radiance[1] = kDistantRadiance;
            distant.radiance[2] = kDistantRadiance;
            distant.castsShadows = 0;

            PathSettings lit;
            // Lights are probed through their geometry here, and read through a
            // mirror in several of these; the render default is off.
            lit.lightGeometry = true;
            lit.samplesPerPixel = 256;
            lit.maxBounces = 2;
            // Nothing else may light the quad, or it would dilute the shift
            // being measured.
            for (int i = 0; i < 3; ++i) {
                lit.environmentColor[i] = 0.0f;
                lit.sunRadiance[i] = 0.0f;
            }

            const auto renderAt = [&](float kelvin) {
                Light light = distant;
                light.colorTemperature = kelvin;
                light.temperatureScale =
                    kelvin > 0.0f ? BlackbodyLuminousScale(kelvin) : 1.0f;
                Scene withLight = scene;
                withLight.lights.push_back(light);
                tracer.SetScene(withLight, {materials[0]});
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), lit);
                return Window(image, 0.5f, 0.5f, 12);
            };

            const Pixel neutral = renderAt(0.0f);
            const Pixel warm = renderAt(2700.0f);
            const Pixel cool = renderAt(9000.0f);

            const auto ratio = [](const Pixel& p) {
                return p.r / std::max(p.b, 1.0e-6f);
            };
            std::printf("  colour temperature r/b: neutral %.3f, 2700 K %.3f, "
                        "9000 K %.3f\n",
                        ratio(neutral), ratio(warm), ratio(cool));
            std::printf("  luminance: neutral %.4f, 2700 K %.4f, 9000 K %.4f\n",
                        Luminance(neutral), Luminance(warm), Luminance(cool));

            // Lit, and lit well enough that the ratios below mean something.
            CHECK(Luminance(neutral) > 0.05f);
            // Warmer means more red than blue, and cooler means less. The
            // margins are wide because what is being asserted is the direction
            // of a large shift, not its size.
            CHECK(ratio(warm) > ratio(neutral) * 1.5f);
            CHECK(ratio(cool) < ratio(neutral));

            // And the luminance is the author's, whatever the temperature.
            CHECK_NEAR(Luminance(warm) / Luminance(neutral), 1.0, 0.05);
            CHECK_NEAR(Luminance(cool) / Luminance(neutral), 1.0, 0.05);
        }

        // --- Light linking and shadow linking ----------------------------------
        //
        // UsdLux's `collection:lightLink` says which geometry a light
        // illuminates and `collection:shadowLink` which geometry blocks it. The
        // closed forms are the unlinked scenes themselves: a surface that a
        // shadow link lets see past an occluder must render exactly as it does
        // with no occluder at all, and a surface a light link leaves out must
        // receive nothing. Each is paired with the render the link changes, so
        // a link that did nothing could not pass.
        //
        // The occluders are black, so the only thing they can do to the floor
        // is block it. A white one would reflect light back and the "no
        // occluder" render would stop being the right reference.
        //
        // Both kinds of emitter a scattered ray can reach are covered: a distant
        // light, found in the environment kernel's cone test, and the
        // environment itself. A shadow-linked emitter is estimated by next-event
        // estimation alone (shade.comp.glsl), so these renders are also the
        // check that doing so neither drops nor doubles the light.
        if (Selected("Light linking and shadow linking")) {
            const CompiledMaterial black = MakeDiffuseMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Color3(0.0f, 0.0f, 0.0f), "black");
            CHECK(!black.spirv.empty());
            const std::vector<CompiledMaterial> linkMaterials = {materials[0],
                                                                 black};

            constexpr int kLink = 0;
            const auto instance = [](const Transform3x4& transform,
                                     std::uint32_t material,
                                     std::vector<std::uint32_t> categories) {
                MeshInstance placed{0, transform, material, true};
                placed.linkCategories = std::move(categories);
                return placed;
            };

            // A distant light 45 degrees off the floor's normal, emitting
            // towards -x and -z. A 1x1 occluder two units up at x = 2 casts
            // its shadow on the centre of the floor while lying outside the
            // camera's view, which at that height spans |x| < 1.
            Light distant;
            distant.type = static_cast<std::uint32_t>(LightType::Distant);
            distant.direction[0] = -0.70710678f;
            distant.direction[1] = 0.0f;
            distant.direction[2] = -0.70710678f;
            distant.angularRadius = 0.01f;
            const float kDistantRadiance = 1.0f / (3.14159265f * 0.01f * 0.01f);
            for (int i = 0; i < 3; ++i) {
                distant.radiance[i] = kDistantRadiance;
            }

            PathSettings linkSettings;
            linkSettings.lightGeometry = true;
            linkSettings.samplesPerPixel = 256;
            linkSettings.maxBounces = 3;
            for (int i = 0; i < 3; ++i) {
                linkSettings.environmentColor[i] = 0.0f;
                linkSettings.sunRadiance[i] = 0.0f;
            }

            const Transform3x4 floorPlace = Transform(4, 4, 1, 0, 0, 0);
            const Transform3x4 occluderPlace = Transform(0.5f, 0.5f, 1, 2, 0, 2);

            const auto renderDistant = [&](bool occluder, std::int32_t lightLink,
                                           std::int32_t shadowLink,
                                           std::vector<std::uint32_t> floorIn,
                                           std::vector<std::uint32_t> occluderIn) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back(instance(floorPlace, 0, floorIn));
                if (occluder) {
                    scene.instances.push_back(
                        instance(occluderPlace, 1, occluderIn));
                }
                Light light = distant;
                light.lightLink = lightLink;
                light.shadowLink = shadowLink;
                scene.lights.push_back(light);
                scene.linkCategoryCount = 1;
                tracer.SetScene(scene, linkMaterials);
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), linkSettings);
                return Luminance(Window(image, 0.5f, 0.5f, 8));
            };

            const float open = renderDistant(false, -1, -1, {}, {});
            const float shadowed = renderDistant(true, -1, -1, {}, {});
            const float pastExcluded =
                renderDistant(true, -1, kLink, {kLink}, {});
            const float blockedIncluded =
                renderDistant(true, -1, kLink, {kLink}, {kLink});
            const float unlinkedFloor =
                renderDistant(false, kLink, -1, {}, {kLink});
            const float linkedFloor = renderDistant(false, kLink, -1, {kLink}, {});
            std::printf("  distant light links: open %.4f, shadowed %.4f, "
                        "occluder outside shadowLink %.4f, inside %.4f; floor "
                        "outside lightLink %.4f, inside %.4f\n",
                        open, shadowed, pastExcluded, blockedIncluded,
                        unlinkedFloor, linkedFloor);

            // White at 0.8 under an irradiance of cos 45: 0.8 / pi * 0.7071.
            CHECK_NEAR(open, 0.18006, 0.01);
            CHECK(shadowed < open * 0.02f);
            CHECK_NEAR(pastExcluded / open, 1.0, 0.02);
            CHECK(blockedIncluded < open * 0.02f);
            CHECK(unlinkedFloor < open * 0.001f);
            CHECK_NEAR(linkedFloor / open, 1.0, 0.02);

            // The environment, under a black roof one unit above the floor and
            // wider than anything it could let past at the sides. The camera
            // sits under the roof, looking down, so the roof is never seen.
            RenderSettings skySettings = linkSettings;
            skySettings.samplesPerPixel = 512;
            for (int i = 0; i < 3; ++i) {
                skySettings.environmentColor[i] = 1.0f;
            }
            const Transform3x4 skyFloor = Transform(200, 200, 1, 0, 0, 0);
            const Transform3x4 roof = Transform(200, 200, 1, 0, 0, 1);

            const auto renderSky = [&](bool roofed, std::int32_t lightLink,
                                       std::int32_t shadowLink,
                                       std::vector<std::uint32_t> floorIn,
                                       std::vector<std::uint32_t> roofIn) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back(instance(skyFloor, 0, floorIn));
                if (roofed) {
                    scene.instances.push_back(instance(roof, 1, roofIn));
                }
                scene.hasDomeLight = true;
                scene.domeLightLink = lightLink;
                scene.domeShadowLink = shadowLink;
                scene.linkCategoryCount = 1;
                tracer.SetScene(scene, linkMaterials);
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(0.5f), skySettings);
                return Luminance(Window(image, 0.5f, 0.5f, 12));
            };

            const float skyOpen = renderSky(false, -1, -1, {}, {});
            const float skyRoofed = renderSky(true, -1, -1, {}, {});
            const float skyPastRoof = renderSky(true, -1, kLink, {kLink}, {});
            const float skyUnlinked = renderSky(false, kLink, -1, {}, {kLink});
            const float skyLinked = renderSky(false, kLink, -1, {kLink}, {});
            std::printf("  environment links: open %.4f, roofed %.4f, roof "
                        "outside shadowLink %.4f; floor outside lightLink %.4f, "
                        "inside %.4f\n",
                        skyOpen, skyRoofed, skyPastRoof, skyUnlinked, skyLinked);

            // A white furnace for the upper hemisphere: the albedo.
            CHECK_NEAR(skyOpen, 0.8, 0.02);
            CHECK(skyRoofed < skyOpen * 0.02f);
            CHECK_NEAR(skyPastRoof / skyOpen, 1.0, 0.02);
            CHECK(skyUnlinked < skyOpen * 0.001f);
            CHECK_NEAR(skyLinked / skyOpen, 1.0, 0.02);
        }

        // --- A wide distant light, with its geometry out of the frame ----------
        //
        // A distant light's irradiance on a surface facing it is its radiance
        // times the cone's projected solid angle, `pi sin^2 theta`, so a white
        // floor under one reads `0.8 sin^2 theta` times the radiance. The
        // `lightGeometry` setting is off by default, and with it off no ray can
        // reach a light: next-event estimation takes the whole contribution.
        // The environment kernel added a scattered ray's share of the disc all
        // the same, which went unseen for as long as every test rendered with
        // geometry on and every sun was half a degree wide. At 40 degrees it
        // was 19 per cent.
        if (Selected("A wide distant light, with its geometry out of the frame")) {
            constexpr float kHalfAngle = 20.0f * 3.14159265f / 180.0f;
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform(4, 4, 1, 0, 0, 0), 0, true});
            Light distant;
            distant.type = static_cast<std::uint32_t>(LightType::Distant);
            distant.direction[0] = 0.0f;
            distant.direction[1] = 0.0f;
            distant.direction[2] = -1.0f;
            distant.angularRadius = kHalfAngle;
            for (int i = 0; i < 3; ++i) {
                distant.radiance[i] = 1.0f;
            }
            scene.lights.push_back(distant);
            tracer.SetScene(scene, materials);

            const double expected =
                0.8 * std::sin(kHalfAngle) * std::sin(kHalfAngle);
            for (const bool geometry : {false, true}) {
                PathSettings wide;
                wide.lightGeometry = geometry;
                wide.samplesPerPixel = 256;
                wide.maxBounces = 3;
                for (int i = 0; i < 3; ++i) {
                    wide.environmentColor[i] = 0.0f;
                    wide.sunRadiance[i] = 0.0f;
                }
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), wide);
                const float measured = Luminance(Window(image, 0.5f, 0.5f, 12));
                std::printf("  distant light of 40 degrees, geometry %s: %.4f "
                            "(closed form %.4f)\n",
                            geometry ? "on" : "off", measured, expected);
                CHECK_NEAR(measured, expected, expected * 0.02);
            }
        }

        // --- A texture arrives the way round it was decoded -------------------
        //
        // The quad's UVs put v = 0 at the bottom, and the texture's first row
        // is v = 0, so each texel must land in the corner that names it. This
        // is the assertion that was missing while every texture in the gallery
        // was uploaded upside down: a noise or a gradient map looks equally
        // plausible flipped, and it took a backdrop with printed numbers on it
        // for anyone to notice.
        if (Selected("A texture arrives the way round it was decoded")) {
            const CompiledMaterial imageMaterial = MakeImageMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), "orientation");
            CHECK(!imageMaterial.spirv.empty());

            MeshPrototype quad = MakeQuad();
            quad.uvs = {0, 0, 1, 0, 1, 1, 0, 1};

            Scene scene;
            scene.prototypes.push_back(quad);
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            scene.textures.push_back(
                std::make_shared<const TextureImage>(MakeOrientationTexture()));
            tracer.SetScene(scene, {imageMaterial});

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            SavePpm(image, "texture-orientation");

            // At the texel centres, where bilinear filtering returns one texel
            // exactly. The quad covers the middle half of the frame, so the
            // texel centres at uv 0.25 and 0.75 are at 0.375 and 0.625 of the
            // image; sampling further out blends across the wrap seam and the
            // corners stop being one colour each.
            const Pixel bottomLeft = Window(image, 0.375f, 0.375f, 8);
            const Pixel bottomRight = Window(image, 0.625f, 0.375f, 8);
            const Pixel topLeft = Window(image, 0.375f, 0.625f, 8);
            const Pixel topRight = Window(image, 0.625f, 0.625f, 8);
            std::printf("  texture corners: bl %.2f %.2f %.2f, br %.2f %.2f %.2f, "
                        "tl %.2f %.2f %.2f, tr %.2f %.2f %.2f\n",
                        bottomLeft.r, bottomLeft.g, bottomLeft.b, bottomRight.r,
                        bottomRight.g, bottomRight.b, topLeft.r, topLeft.g,
                        topLeft.b, topRight.r, topRight.g, topRight.b);

            // Each corner is dominated by its own channel. Absolute values
            // depend on the lighting; which channel wins does not.
            CHECK(bottomLeft.r > bottomLeft.g && bottomLeft.r > bottomLeft.b);
            CHECK(bottomRight.g > bottomRight.r && bottomRight.g > bottomRight.b);
            CHECK(topLeft.b > topLeft.r && topLeft.b > topLeft.g);
            // White at the fourth corner: no channel dominates.
            CHECK_NEAR(topRight.r / std::max(topRight.g, 1.0e-6f), 1.0, 0.2);

            // An upload that fails takes nothing else with it. The image that
            // was already on the device is there for the scene after, where it
            // had been lost and the record of it kept, so that every later
            // scene drew the placeholder.
            {
                Scene broken = scene;
                TextureImage unreadable;
                unreadable.debugName = "a decoder that stops the upload";
                unreadable.width = 1;
                unreadable.height = 1;
                unreadable.decode = [](TextureImage*, std::string*) -> bool {
                    throw 1;
                };
                broken.textures.push_back(
                    std::make_shared<const TextureImage>(std::move(unreadable)));
                bool stopped = false;
                try {
                    tracer.SetScene(broken, {imageMaterial});
                } catch (int) {
                    stopped = true;
                }
                CHECK(stopped);
                tracer.SetScene(scene, {imageMaterial});
                const std::vector<float> after =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
                const Pixel corner = Window(after, 0.375f, 0.375f, 8);
                std::printf("  after a failed upload: bl %.2f %.2f %.2f\n",
                            corner.r, corner.g, corner.b);
                CHECK(after == image);
            }

            // A frame no device here can hold is refused, and the next one is
            // rendered as if it had not been asked for.
            {
                bool refused = false;
                try {
                    tracer.Render(65536, 65536, LookDownZ(4.0f), settings);
                } catch (const std::runtime_error& error) {
                    refused = true;
                    std::printf("  %s\n", error.what());
                }
                CHECK(refused);
                CHECK(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings) ==
                      image);
            }

            // The same texels stored top row first and flagged so, as a DDS
            // file's own blocks are uploaded (TextureImage::topDown). The
            // image function reads them upside down, so every corner lands
            // where it did. The same texels with the same weights, up to the
            // rounding of 1 - v.
            TextureImage flipped = MakeOrientationTexture();
            const std::size_t row = flipped.texels.size() / flipped.height;
            std::vector<std::uint8_t> rows(flipped.texels.size());
            for (std::uint32_t y = 0; y < flipped.height; ++y) {
                std::memcpy(rows.data() + y * row,
                            flipped.texels.data() + (flipped.height - 1u - y) * row,
                            row);
            }
            flipped.texels = std::move(rows);
            flipped.topDown = true;
            scene.textures[0] = std::make_shared<const TextureImage>(flipped);
            tracer.SetScene(scene, {imageMaterial});
            const std::vector<float> topDown =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            double worst = 0.0;
            for (std::size_t i = 0; i < image.size(); ++i) {
                worst = std::max(worst, double(std::fabs(image[i] - topDown[i])));
            }
            std::printf("  top-down texture: worst difference %.3g\n", worst);
            CHECK(worst < 1.0e-3);

            // And block-compressed by hdClaude itself, as an image it decoded
            // top row first is -- a DDS decoded on the host, an OpenEXR read
            // directly. The blocks keep the rows as given, so the flag that
            // says how to read them has to survive the encoding; it did not,
            // and such an image rendered upside down. The encoding is lossy,
            // so the claim is the orientation: every corner keeps its colour.
            tracer.SetTextureCompression(true);
            tracer.SetScene(scene, {imageMaterial});
            const std::vector<float> compressedTopDown =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            tracer.SetTextureCompression(false);
            const Pixel cBottomLeft = Window(compressedTopDown, 0.375f, 0.375f, 8);
            const Pixel cBottomRight = Window(compressedTopDown, 0.625f, 0.375f, 8);
            const Pixel cTopLeft = Window(compressedTopDown, 0.375f, 0.625f, 8);
            std::printf("  compressed top-down texture: bl %.2f %.2f %.2f, "
                        "tl %.2f %.2f %.2f\n",
                        cBottomLeft.r, cBottomLeft.g, cBottomLeft.b, cTopLeft.r,
                        cTopLeft.g, cTopLeft.b);
            CHECK(cBottomLeft.r > cBottomLeft.g && cBottomLeft.r > cBottomLeft.b);
            CHECK(cBottomRight.g > cBottomRight.r && cBottomRight.g > cBottomRight.b);
            CHECK(cTopLeft.b > cTopLeft.r && cTopLeft.b > cTopLeft.g);

            // A signed normal's X and Y in BC5 SNORM blocks, as a DDS file's
            // BC5S arrives (TextureImage::signedNormal): read as the normal
            // map it stands for, Z reconstructed and encoded 0 to 1. So it
            // renders like an ordinary texture holding (x, y, z) * 0.5 + 0.5
            // -- here x = 76/127, y = 0, z = 0.801, which is (204, 128, 229).
            TextureImage signedXy;
            signedXy.width = 4;
            signedXy.height = 4;
            signedXy.format = TexelFormat::Bc5Snorm;
            signedXy.signedNormal = true;
            signedXy.texels = {76, 76, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
            TextureImage encoded;
            encoded.width = 4;
            encoded.height = 4;
            encoded.format = TexelFormat::Rgba8Unorm;
            for (int i = 0; i < 16; ++i) {
                encoded.texels.insert(encoded.texels.end(), {204, 128, 229, 255});
            }
            scene.textures[0] = std::make_shared<const TextureImage>(encoded);
            tracer.SetScene(scene, {imageMaterial});
            const std::vector<float> plain =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            scene.textures[0] = std::make_shared<const TextureImage>(signedXy);
            tracer.SetScene(scene, {imageMaterial});
            const std::vector<float> reconstructed =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            double worstNormal = 0.0;
            double largest = 0.0;
            for (std::size_t i = 0; i < plain.size(); ++i) {
                worstNormal = std::max(
                    worstNormal, double(std::fabs(plain[i] - reconstructed[i])));
                largest = std::max(largest, double(std::fabs(plain[i])));
            }
            std::printf("  signed normal texture: worst difference %.3g of %.3g\n",
                        worstNormal, largest);
            // One 8-bit step of the encoding, as a share of the brightest
            // value, is what the two can differ by.
            CHECK(worstNormal < 0.01 * std::max(largest, 1.0e-3) + 1.0e-4);
        }

        // --- A UDIM set is one image per tile, chosen per sample --------------
        //
        // `<UDIM>` names a 10x10 grid of images over UV space, tile
        // `1001 + floor(u) + 10 * floor(v)`. Until 2026-09-08 hdClaude expanded
        // the token to the set's first existing tile and shaded every tile with
        // it, which is right for the many assets that ship one tile and wrong
        // for every asset that does not: ALab's `electronics_turntable01` has
        // nineteen of its twenty-two meshes on a tile other than 1001, so 53.5
        // per cent of its surface carried the wrong image.
        //
        // One quad, three units wide in u and two in v, so it spans tiles 1001,
        // 1002 and 1003 along the bottom and 1011, 1012 and 1013 along the top.
        // The set ships only 1001, 1002 and 1012 -- deliberately neither
        // contiguous nor a rectangle, because a lookup that assumed
        // `first + offset` would pass on a contiguous set and fail on ALab's,
        // which jumps from 1007 to 1013.
        //
        // Each tile is a solid primary, so the assertion is which colour lands
        // where and needs no filtering argument. The three squares the set does
        // not ship must read the image node's `default`, which is black here:
        // an absent tile has no image, and reading a neighbour's would be the
        // same class of mistake as reading tile 1001 for everything.
        if (Selected("A UDIM set is one image per tile, chosen per sample")) {
            const CompiledMaterial udimMaterial = MakeUdimMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), "udim");
            CHECK(!udimMaterial.spirv.empty());

            MeshPrototype quad = MakeQuad();
            // The quad is 2x2 in object space; three tiles across and two up.
            quad.uvs = {0, 0, 3, 0, 3, 2, 0, 2};

            Scene scene;
            scene.prototypes.push_back(quad);
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            scene.textures.push_back(std::make_shared<const TextureImage>(
                MakeTileTexture(255, 0, 0, "tile.1001")));
            scene.textures.push_back(std::make_shared<const TextureImage>(
                MakeTileTexture(0, 255, 0, "tile.1002")));
            scene.textures.push_back(std::make_shared<const TextureImage>(
                MakeTileTexture(0, 0, 255, "tile.1012")));
            tracer.SetScene(scene, {udimMaterial});

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
            SavePpm(image, "texture-udim");

            // The quad covers the middle half of the frame in both axes, so a
            // point at (fu, fv) in UV space is at 0.25 + 0.5 * f of the image.
            // Sampled at the middle of each tile.
            const auto atTile = [&](float u, float v) {
                return Window(image, 0.25f + 0.5f * ((u + 0.5f) / 3.0f),
                              0.25f + 0.5f * ((v + 0.5f) / 2.0f), 5);
            };

            const Pixel t1001 = atTile(0.0f, 0.0f);
            const Pixel t1002 = atTile(1.0f, 0.0f);
            const Pixel t1003 = atTile(2.0f, 0.0f);
            const Pixel t1011 = atTile(0.0f, 1.0f);
            const Pixel t1012 = atTile(1.0f, 1.0f);
            const Pixel t1013 = atTile(2.0f, 1.0f);

            std::printf("  udim 1001 %.2f %.2f %.2f, 1002 %.2f %.2f %.2f, "
                        "1012 %.2f %.2f %.2f\n",
                        t1001.r, t1001.g, t1001.b, t1002.r, t1002.g, t1002.b,
                        t1012.r, t1012.g, t1012.b);
            std::printf("  udim absent tiles: 1003 %.3f, 1011 %.3f, 1013 %.3f "
                        "(expected 0)\n",
                        Luminance(t1003), Luminance(t1011), Luminance(t1013));

            // --- The seam ----------------------------------------------
            //
            // A tile is a whole image and the shared sampler addresses REPEAT,
            // so a bilinear fetch just inside a tile's right edge reaches past
            // it and comes back with the tile's *left* edge -- a one-texel band
            // of the wrong thing down every boundary where two tiles meet. It
            // is invisible on a solid tile, which is why these tiles have a
            // dark first column, and invisible at a tile's centre, which is why
            // every assertion above would have passed with it there.
            //
            // Sampled at 0.97 of the way across tile 1001, between the last
            // texel's centre at 0.9375 and the edge, which is where a wrap
            // blends and a clamp does not. Correct is the tile's full colour;
            // wrapped is that blended with the dark column, about half of it.
            // Single pixels, not a window. The quad puts about twenty pixels
            // across a tile, so any window wide enough to average noise is also
            // wide enough to reach into the next tile -- which is a different
            // effect, and one that would fail this whether the seam were fixed
            // or not.
            const auto pixelAtU = [&](float u) {
                return At(image, 0.25f + 0.5f * (u / 3.0f), 0.5f);
            };
            // Two points a texel apart, which a clamp resolves to the same
            // texel and a wrap does not: 0.875 is the last texel's centre,
            // and 0.96 is past it, in the only band where the two differ.
            //
            // Compared against each other rather than against the tile's
            // middle, because they are close enough that the quad's own
            // illumination falloff between them is negligible where between
            // here and the middle it is not. Against the middle the failing
            // margin was 0.89 to a 0.9 threshold, which is a coin toss
            // rather than a gate.
            const Pixel seam = pixelAtU(0.96f);
            const Pixel edge = pixelAtU(0.875f);
            const Pixel middle = pixelAtU(0.5f);
            std::printf("  udim seam: %.3f past the last texel against %.3f "
                        "at it (%.3f at the tile's middle)\n",
                        seam.r, edge.r, middle.r);
            CHECK(edge.r > 0.05f);
            // Wrapping blends the dark first column into the outer sample
            // and costs about a third of it; clamping to the edge texel
            // costs nothing, so the two read the same.
            CHECK(seam.r > edge.r * 0.85f);

            // Each tile that exists shows its own colour, and no other.
            CHECK(t1001.r > t1001.g && t1001.r > t1001.b);
            CHECK(t1002.g > t1002.r && t1002.g > t1002.b);
            CHECK(t1012.b > t1012.r && t1012.b > t1012.g);

            // The three the set does not ship read the node's default. This is
            // the half of the claim that the old behaviour would fail loudest:
            // with every tile collapsed to 1001 these would be red.
            CHECK(Luminance(t1003) < 0.02f);
            CHECK(Luminance(t1011) < 0.02f);
            CHECK(Luminance(t1013) < 0.02f);
        }

        // --- Cut-out opacity: camera rays meet a surface with its opacity ----
        //
        // MaterialX's `surface` opacity is the surface's cutout opacity, so a
        // camera ray meets a quad of opacity 0.25 a quarter of the time and
        // sees the environment through it the rest. Nothing else in the frame
        // can reach the quad, so the pixel is exactly 0.25 of the opaque quad
        // plus 0.75 of the empty frame -- a closed form that needs no estimate
        // of how the quad is lit.
        if (Selected("Cut-out opacity: camera rays meet a surface with its opacity")) {
            RenderSettings lit = settings;
            lit.samplesPerPixel = 256;
            for (int i = 0; i < 3; ++i) {
                lit.environmentColor[i] = 1.0f;
                lit.sunRadiance[i] = 0.0f;
            }

            const std::vector<CompiledMaterial> cutoutMaterials = {
                MakeStandardSurfaceWithOpacity(libraries, compiler,
                                               tracer.ShadeKernelSource(), 0.25f,
                                               "quarter_present"),
                MakeStandardSurfaceWithOpacity(libraries, compiler,
                                               tracer.ShadeKernelSource(), 1.0f,
                                               "present"),
            };
            CHECK(!cutoutMaterials[0].cutoutOpacity.empty());
            // An opacity of one is no cutout at all, and costs nothing.
            CHECK(cutoutMaterials[1].cutoutOpacity.empty());
            const TraversalPrograms traversal = CompileTraversal(
                cutoutMaterials, libraries, compiler, tracer);
            CHECK(traversal.Valid());

            auto render = [&](int material) {
                Scene scene;
                if (material >= 0) {
                    scene.prototypes.push_back(MakeQuad());
                    scene.instances.push_back(
                        {0, Transform3x4{}, std::uint32_t(material), true});
                }
                tracer.SetScene(scene, cutoutMaterials, traversal);
                return Window(tracer.Render(kWidth, kHeight, LookDownZ(4.0f), lit),
                              0.5f, 0.5f, 10);
            };
            const Pixel cutout = render(0);
            const Pixel opaque = render(1);
            const Pixel empty = render(-1);
            const double expected = 0.25 * Luminance(opaque) + 0.75 * Luminance(empty);
            std::printf("  cut-out 0.25 in front of the sky: %.4f (opaque %.4f, "
                        "empty %.4f, expected %.4f)\n",
                        Luminance(cutout), Luminance(opaque), Luminance(empty),
                        expected);
            CHECK(std::abs(Luminance(opaque) - Luminance(empty)) > 0.1);
            CHECK_NEAR(Luminance(cutout), expected, expected * 0.02);

            // Without the traversal programs the same material is opaque:
            // nothing marks the placement, so nothing asks.
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, cutoutMaterials);
            const Pixel untraced = Window(
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), lit), 0.5f, 0.5f, 10);
            CHECK_NEAR(Luminance(untraced), Luminance(opaque),
                       Luminance(opaque) * 0.02);
        }

        // --- Cut-out opacity: shadow rays are stopped with its opacity ------
        //
        // A floor lit by one distant light from the upper left, and an
        // occluder above it whose shadow falls to the right of where the
        // camera sees it. Direct light only, so every light sample crosses the
        // occluder at most once: a half-present occluder lets exactly half the
        // light through, and an opaque one none.
        if (Selected("Cut-out opacity: shadow rays are stopped with its opacity")) {
            RenderSettings direct = settings;
            direct.samplesPerPixel = 256;
            direct.maxBounces = 1;
            for (int i = 0; i < 3; ++i) {
                direct.environmentColor[i] = 0.0f;
                direct.sunRadiance[i] = 0.0f;
            }

            const std::vector<CompiledMaterial> shadowMaterials = {
                materials[0],
                MakeOpenPbrWithOpacity(libraries, compiler,
                                       tracer.ShadeKernelSource(), 0.5f,
                                       "half_present"),
                MakeOpenPbrWithOpacity(libraries, compiler,
                                       tracer.ShadeKernelSource(), 1.0f,
                                       "occluder"),
            };
            CHECK(!shadowMaterials[1].cutoutOpacity.empty());
            CHECK(shadowMaterials[2].cutoutOpacity.empty());
            const TraversalPrograms traversal = CompileTraversal(
                shadowMaterials, libraries, compiler, tracer);
            CHECK(traversal.Valid());

            auto render = [&](int occluder) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back(
                    {0, Transform(3.0f, 3.0f, 1.0f, 0.0f, 0.0f, 0.0f), 0, true});
                if (occluder >= 0) {
                    scene.instances.push_back(
                        {0, Transform(0.5f, 1.0f, 1.0f, -0.6f, 0.0f, 1.0f),
                         std::uint32_t(occluder), true});
                }
                Light distant;
                distant.direction[0] = 0.70710678f;
                distant.direction[1] = 0.0f;
                distant.direction[2] = -0.70710678f;
                distant.angularRadius = 0.02f;
                for (int i = 0; i < 3; ++i) {
                    distant.radiance[i] = 1000.0f;
                }
                scene.lights.push_back(distant);
                tracer.SetScene(scene, shadowMaterials, traversal);
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), direct);
                SavePpm(image, "cutout-shadow-" + std::to_string(occluder));
                // World x = 0.4 on the floor, inside the shadow of the
                // occluder and clear of where the camera sees it.
                return Window(image, 0.6f, 0.5f, 4);
            };
            const Pixel absent = render(-1);
            const Pixel half = render(1);
            const Pixel opaque = render(2);
            std::printf("  floor under a half-present occluder: %.4f (no "
                        "occluder %.4f, opaque %.4f)\n",
                        Luminance(half), Luminance(absent), Luminance(opaque));
            CHECK(Luminance(absent) > 0.05);
            CHECK(Luminance(opaque) < Luminance(absent) * 0.01);
            CHECK_NEAR(Luminance(half), 0.5 * Luminance(absent),
                       Luminance(absent) * 0.02);
        }

        // --- Cut-out opacity from a texture, at a threshold ----------------
        //
        // The leaf-card idiom: a `UsdPreviewSurface` whose opacity is a mask
        // texture and whose `opacityThreshold` makes it all or nothing. Left of
        // the mask's edge the camera sees the sky, right of it the surface.
        // The library holds a second, unused cut-out material too, so each
        // material's graph has to stay in its own case.
        if (Selected("Cut-out opacity from a texture, at a threshold")) {
            RenderSettings lit = settings;
            lit.samplesPerPixel = 64;
            for (int i = 0; i < 3; ++i) {
                lit.environmentColor[i] = 1.0f;
                lit.sunRadiance[i] = 0.0f;
            }

            const std::vector<CompiledMaterial> maskMaterials = {
                MakeMaskedPreviewSurface(libraries, compiler,
                                         tracer.ShadeKernelSource(), true, "masked"),
                MakeMaskedPreviewSurface(libraries, compiler,
                                         tracer.ShadeKernelSource(), false,
                                         "unmasked"),
                MakeStandardSurfaceWithOpacity(libraries, compiler,
                                               tracer.ShadeKernelSource(), 0.25f,
                                               "unused_cutout"),
            };
            CHECK(!maskMaterials[0].cutoutOpacity.empty());
            // An unmasked UsdPreviewSurface's own graph still says
            // `opacity >= opacityThreshold ? 1 : 0`, and that has to fold away
            // or every surface in a USD asset would be cut out.
            CHECK(maskMaterials[1].cutoutOpacity.empty());
            const TraversalPrograms traversal = CompileTraversal(
                maskMaterials, libraries, compiler, tracer, {0});
            CHECK(traversal.Valid());
            CHECK(traversal.cutoutMaterials.size() == 2);

            auto render = [&](int material) {
                Scene scene;
                if (material >= 0) {
                    MeshPrototype quad = MakeQuad();
                    quad.uvs = {0, 0, 1, 0, 1, 1, 0, 1};
                    scene.prototypes.push_back(quad);
                    scene.instances.push_back(
                        {0, Transform3x4{}, std::uint32_t(material), true});
                }
                scene.textures.push_back(
                    std::make_shared<const TextureImage>(MakeHalfMask()));
                tracer.SetScene(scene, maskMaterials, traversal);
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), lit);
                SavePpm(image, "cutout-mask-" + std::to_string(material));
                return image;
            };
            const std::vector<float> masked = render(0);
            const std::vector<float> unmasked = render(1);
            const std::vector<float> empty = render(-1);
            // The texel centres, at u = 0.25 and 0.75 of the quad.
            const Pixel left = Window(masked, 0.375f, 0.5f, 3);
            const Pixel right = Window(masked, 0.625f, 0.5f, 3);
            const Pixel sky = Window(empty, 0.375f, 0.5f, 3);
            const Pixel surface = Window(unmasked, 0.625f, 0.5f, 3);
            std::printf("  masked quad: left %.4f (sky %.4f), right %.4f "
                        "(surface %.4f)\n",
                        Luminance(left), Luminance(sky), Luminance(right),
                        Luminance(surface));
            CHECK(std::abs(Luminance(sky) - Luminance(surface)) > 0.1);
            CHECK_NEAR(Luminance(left), Luminance(sky), Luminance(sky) * 0.01);
            CHECK_NEAR(Luminance(right), Luminance(surface),
                       Luminance(surface) * 0.03);
        }

        // --- Diffuse transmission goes to the far side of the viewer ---------
        //
        // `translucent_bsdf` is diffuse *transmission*: light reaches the eye
        // through the sheet from its far side, whichever way the sheet's
        // normal points. One sheet, lit from below and seen from above, must
        // read the same whether its normal faces the camera or the light; lit
        // from the camera's side, it must read nothing, since it reflects
        // nothing. Upstream inverts the authored normal as given -- right for a
        // rasteriser, which only shades front faces -- and with the normal
        // facing the light that sent the camera's ray back to its own side.
        if (Selected("Diffuse transmission goes to the far side of the viewer")) {
            RenderSettings direct = settings;
            direct.samplesPerPixel = 64;
            direct.maxBounces = 1;
            for (int i = 0; i < 3; ++i) {
                direct.environmentColor[i] = 0.0f;
                direct.sunRadiance[i] = 0.0f;
            }
            const std::vector<CompiledMaterial> translucent = {
                MakeTranslucentMaterial(libraries, compiler,
                                        tracer.ShadeKernelSource(), "translucent")};

            auto render = [&](bool facingCamera, bool litFromBelow) {
                Scene scene;
                scene.prototypes.push_back(facingCamera ? MakeQuad()
                                                        : MakeQuadFacingBack());
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                Light distant;
                distant.direction[2] = litFromBelow ? 1.0f : -1.0f;
                distant.angularRadius = 0.05f;
                for (int i = 0; i < 3; ++i) {
                    distant.radiance[i] = 100.0f;
                }
                scene.lights.push_back(distant);
                tracer.SetScene(scene, translucent);
                return Luminance(Window(
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), direct), 0.5f,
                    0.5f, 10));
            };
            const float throughFront = render(true, true);
            const float throughBack = render(false, true);
            const float reflectedFront = render(true, false);
            const float reflectedBack = render(false, false);
            // E / pi for a white Lambertian transmitter, E = L pi sin^2(r).
            const double expected = 100.0 * std::sin(0.05) * std::sin(0.05);
            std::printf("  translucent, lit from behind: normal to camera %.4f, "
                        "to light %.4f (expected %.4f); lit from the camera's "
                        "side %.4f, %.4f (expected 0)\n",
                        throughFront, throughBack, expected, reflectedFront,
                        reflectedBack);
            CHECK_NEAR(throughFront, expected, expected * 0.02);
            CHECK_NEAR(throughBack, expected, expected * 0.02);
            CHECK(reflectedFront < expected * 0.001);
            CHECK(reflectedBack < expected * 0.001);
        }

        // --- A frame decides its own invalidation, and says what it is of ----
        //
        // The single frame-scoped entry point exists because independent
        // setters do not work: hdCodex's SetScene / SetShadingMode /
        // implicit-resize-inside-Trace triad each had to guess what the others
        // implied, each guessed wrong differently, and that triad is the direct
        // cause of four shipped defects (docs/lessons-from-hdcodex.md D3).
        //
        // So the claim under test is not that BeginFrame renders -- every test
        // above already proves that -- but that a caller which *forgets* to ask
        // for a reset still gets one whenever the renderer knows the
        // accumulation cannot continue. Each case below asks for
        // `resetAccumulation = false` and is right to be overruled.
        if (Selected("A frame decides its own invalidation, and says what it is of")) {
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, {materials[0]});

            RenderSettings frameSettings = settings;
            frameSettings.samplesPerPixel = 4;
            frameSettings.maxBounces = 1;

            hdclaude::FrameDescription description;
            description.width = kWidth;
            description.height = kHeight;
            description.camera = LookDownZ(4.0f);
            description.settings = frameSettings;
            description.sceneRevision = 1;

            // The first frame of all restarts, because there is nothing to
            // continue.
            description.settings.resetAccumulation = false;
            hdclaude::FrameResult first =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(first.Valid());
            CHECK(first.accumulationReset);

            // A second frame that changes nothing may continue, and the
            // renderer must not invent a reason to restart it.
            description.settings.firstSample = 4;
            hdclaude::FrameResult second =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(second.Valid());
            CHECK(!second.accumulationReset);

            // Its identity is its own, and increasing.
            CHECK(second.index > first.index);

            // What it is a frame *of* travels with it. Re-deriving this from
            // the renderer's current extents is what hdCodex did, and it is why
            // a host that resized mid-frame got an image of the wrong size with
            // nothing to say so.
            CHECK_EQ(second.width, kWidth);
            CHECK_EQ(second.height, kHeight);
            CHECK_EQ(second.image.size(),
                     std::size_t(kWidth) * kHeight * 4);
            CHECK_EQ(second.firstSample, 4u);
            CHECK_EQ(second.sampleCount, frameSettings.samplesPerPixel);

            // A different resolution cannot continue an accumulation of the
            // old one, whatever the caller believes.
            description.width = kWidth / 2;
            description.height = kHeight / 2;
            hdclaude::FrameResult resized =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(resized.Valid());
            CHECK(resized.accumulationReset);
            CHECK_EQ(resized.width, kWidth / 2);
            CHECK_EQ(resized.image.size(),
                     std::size_t(kWidth / 2) * (kHeight / 2) * 4);

            // Nor can a different scene.
            description.sceneRevision = 2;
            hdclaude::FrameResult revised =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(revised.accumulationReset);

            // Nor a switch between the two accumulation contracts, which never
            // share storage or history.
            description.mode = hdclaude::RenderMode::Interactive;
            hdclaude::FrameResult switched =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(switched.accumulationReset);

            // --- Motion vectors ---------------------------------------------
            //
            // A static scene seen from a camera that has not moved has moved
            // by nothing, and that is worth asserting rather than assuming:
            // the previous placement of an instance defaults to the identity,
            // and a renderer that believed it would report every surface as
            // having flown in from the origin.
            {
                hdclaude::FrameDescription still = description;
                // Its own extents: an earlier case above resized this
                // description, and a test that inherits a size it did not
                // choose is measuring something it did not mean to.
                still.width = kWidth;
                still.height = kHeight;
                still.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                still.settings.resetAccumulation = true;
                (void)tracer.EndFrame(tracer.BeginFrame(still));
                const hdclaude::FrameResult second =
                    tracer.EndFrame(tracer.BeginFrame(still));
                CHECK_EQ(second.motion.size(),
                         std::size_t(kWidth) * kHeight * 2);
                double worstStill = 0.0;
                for (const float value : second.motion) {
                    worstStill = std::max(worstStill, std::abs(double(value)));
                }
                CHECK(worstStill < 1e-3);

                // A camera that steps sideways moves a static surface across
                // the film by an amount trigonometry gives without rendering
                // anything: the quad sits at z = 0, four units ahead, and the
                // half-width of the frame there is 4 * tanHalfFov.
                const float step = 0.1f;
                hdclaude::FrameDescription moved = still;
                moved.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                moved.camera.cameraToWorld[12] = step;
                // The view translation enters the clip matrix's last column.
                moved.camera.worldToClip[12] -=
                    step * moved.camera.worldToClip[0];
                const hdclaude::FrameResult after =
                    tracer.EndFrame(tracer.BeginFrame(moved));

                const std::size_t centre =
                    (static_cast<std::size_t>(kHeight / 2) * kWidth) +
                    kWidth / 2;
                const double halfWidth = 4.0 * 0.5;  // distance * tanHalfFov
                const double expectedX =
                    step / halfWidth * (kWidth * 0.5);
                const double measuredX = after.motion[centre * 2 + 0];
                const double measuredY = after.motion[centre * 2 + 1];
                // The surface moves *right* on the film when the camera steps
                // left, so the history of this pixel lies to its right.
                CHECK(std::abs(measuredX - expectedX) < 0.05 * expectedX + 0.05);
                CHECK(std::abs(measuredY) < 1e-2);
                std::printf("  motion: still %.2e, stepped %.3f px, expected "
                            "%.3f\n",
                            worstStill, measuredX, expectedX);

                // An instance moved by the same step, under the camera that
                // has stopped: the move is the motion into the first frame
                // that sees it, and the frames after see it where it is. A
                // history held until the next publication reports the move
                // on every one of them, which is what reconstruction was
                // given after a single interactive edit.
                Scene shifted;
                shifted.prototypes.push_back(MakeQuad());
                MeshInstance instance{0, Transform3x4{}, 0, true};
                instance.transform.m[3] = step;
                instance.hasPreviousTransform = true;  // from the identity
                shifted.instances.push_back(instance);
                tracer.SetScene(shifted, {materials[0]});

                hdclaude::FrameDescription stopped = moved;
                stopped.sceneRevision = description.sceneRevision + 1;
                const hdclaude::FrameResult moving =
                    tracer.EndFrame(tracer.BeginFrame(stopped));
                // The surface moved right, so its history lies to the left.
                const double movingX = moving.motion[centre * 2 + 0];
                CHECK(std::abs(movingX + expectedX) < 0.05 * expectedX + 0.05);
                CHECK(std::abs(moving.motion[centre * 2 + 1]) < 1e-2);

                stopped.settings.firstSample = stopped.settings.samplesPerPixel;
                stopped.settings.resetAccumulation = false;
                double worstStopped = 0.0;
                for (int frame = 0; frame < 2; ++frame) {
                    const hdclaude::FrameResult resting =
                        tracer.EndFrame(tracer.BeginFrame(stopped));
                    for (const float value : resting.motion) {
                        worstStopped =
                            std::max(worstStopped, std::abs(double(value)));
                    }
                    stopped.settings.firstSample +=
                        stopped.settings.samplesPerPixel;
                }
                CHECK(worstStopped < 1e-3);
                std::printf("  object motion: moving %.3f px, expected %.3f; "
                            "at rest %.2e\n",
                            movingX, -expectedX, worstStopped);
            }

            // --- The frame's jitter -----------------------------------------
            //
            // A reconstruction backend is handed one sample and must be told
            // where in the pixel it landed, so an interactive frame reports
            // the offset it actually used. A reference frame has no single
            // offset -- it jitters each of its samples independently -- and
            // reports none rather than an average that describes nothing.
            {
                hdclaude::FrameDescription jitterFrame = description;
                jitterFrame.mode = hdclaude::RenderMode::Reference;
                jitterFrame.settings.resetAccumulation = true;
                const hdclaude::FrameResult reference =
                    tracer.EndFrame(tracer.BeginFrame(jitterFrame));
                CHECK_EQ(reference.jitter[0], 0.0f);
                CHECK_EQ(reference.jitter[1], 0.0f);

                // Interactive frames each report their own offset, inside the
                // pixel and not all the same.
                jitterFrame.mode = hdclaude::RenderMode::Interactive;
                std::vector<std::pair<float, float>> offsets;
                for (int i = 0; i < 8; ++i) {
                    const hdclaude::FrameResult interactive =
                        tracer.EndFrame(tracer.BeginFrame(jitterFrame));
                    CHECK(interactive.jitter[0] >= -0.5f &&
                          interactive.jitter[0] <= 0.5f);
                    CHECK(interactive.jitter[1] >= -0.5f &&
                          interactive.jitter[1] <= 0.5f);
                    offsets.emplace_back(interactive.jitter[0],
                                         interactive.jitter[1]);
                }
                // No two of eight repeat. A sequence that repeated would put
                // a standing pattern into whatever reconstructs it.
                for (std::size_t i = 0; i < offsets.size(); ++i) {
                    for (std::size_t j = i + 1; j < offsets.size(); ++j) {
                        CHECK(offsets[i] != offsets[j]);
                    }
                }
                std::printf("  jitter: reference none, interactive "
                            "(%.3f %.3f) (%.3f %.3f) ...\n",
                            offsets[0].first, offsets[0].second,
                            offsets[1].first, offsets[1].second);
            }

            // --- The depth guide -------------------------------------------
            //
            // Depth is checkable in closed form, which is the only kind of
            // check worth having for it: a plane at a known distance, seen
            // through a known projection, has one normalised device depth and
            // it can be computed rather than compared against a previous run.
            {
                hdclaude::FrameDescription depthFrame = description;
                depthFrame.width = kWidth;
                depthFrame.height = kHeight;
                depthFrame.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                depthFrame.settings.resetAccumulation = true;
                depthFrame.settings.firstSample = 0;
                const hdclaude::FrameResult depthResult =
                    tracer.EndFrame(tracer.BeginFrame(depthFrame));
                CHECK(depthResult.Valid());
                CHECK_EQ(depthResult.depth.size(),
                         std::size_t(kWidth) * kHeight);

                // The quad sits at z = 0 and fills the middle of the frame.
                const std::size_t centre =
                    (static_cast<std::size_t>(kHeight / 2) * kWidth) + kWidth / 2;
                const double expected = ExpectedNdcDepth(0.0f, 4.0f, 0.1f, 100.0f);
                const double measured = depthResult.depth[centre];
                CHECK(std::abs(measured - expected) < 1e-4);

                // A corner sees nothing, and a ray that hit nothing is at the
                // far plane rather than at zero: reporting zero there would put
                // the background in front of everything.
                CHECK_EQ(depthResult.depth[0], 1.0f);

                // Every value is inside the range the AOV is defined over.
                double lowest = 1.0;
                double highest = 0.0;
                for (const float value : depthResult.depth) {
                    CHECK(value >= 0.0f && value <= 1.0f);
                    lowest = std::min(lowest, double(value));
                    highest = std::max(highest, double(value));
                }
                CHECK(lowest < 1.0);   // something was hit
                CHECK_EQ(highest, 1.0);  // and something was not
                std::printf("  depth: centre %.6f, expected %.6f, range %.3f..%.3f\n",
                            measured, expected, lowest, highest);
            }

            // --- Reconstruction ---------------------------------------------
            //
            // Phase 13's gate, which has two halves.
            //
            // The half that holds on every machine: a reference render is
            // bit-identical whether or not a backend exists
            // (docs/dlss-integration.md 6). It is checked here by rendering one
            // before anything has created a backend, creating one by asking for
            // an interactive frame, and rendering the same reference frame
            // again -- which is the strongest form of the claim available
            // inside one process, because the second render happens with NGX
            // initialised and the backend alive rather than merely compiled in.
            // The comparison is bit-for-bit over the film, not by tolerance:
            // "untouched" has no epsilon.
            //
            // The half that needs the hardware: an interactive frame asking to
            // be reconstructed comes back at the extent it asked for, from an
            // estimator that traced a smaller one. Skipped, loudly, on a build
            // or a machine without DLSS -- and even then the extents and the
            // honesty of `reconstructed` are still checked, because a frame
            // that cannot be reconstructed must still be a frame.
            {
                hdclaude::FrameDescription referenceFrame = description;
                referenceFrame.mode = hdclaude::RenderMode::Reference;
                referenceFrame.width = kWidth;
                referenceFrame.height = kHeight;
                referenceFrame.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                referenceFrame.settings.resetAccumulation = true;
                referenceFrame.settings.firstSample = 0;
                // Asked for, and ignored, because this is a reference frame.
                // A caller that renders both modes from one settings struct
                // should not have to remember to clear it.
                referenceFrame.settings.reconstruct = true;
                referenceFrame.settings.reconstructionQuality =
                    hdclaude::ReconstructionQuality::Performance;

                const hdclaude::FrameResult before =
                    tracer.EndFrame(tracer.BeginFrame(referenceFrame));
                CHECK(before.Valid());
                CHECK(!before.reconstructed);
                CHECK(before.reconstructionBackend.empty());
                CHECK_EQ(before.width, kWidth);
                CHECK_EQ(before.renderWidth, kWidth);
                // Nothing has been created yet, which is the point: a gallery
                // render must not initialise NGX.
                CHECK_EQ(std::string(tracer.ReconstructionBackendName()),
                         std::string());

                constexpr std::uint32_t kOutputWidth = 256;
                constexpr std::uint32_t kOutputHeight = 256;

                hdclaude::FrameDescription interactive = referenceFrame;
                interactive.mode = hdclaude::RenderMode::Interactive;
                interactive.width = kOutputWidth;
                interactive.height = kOutputHeight;
                interactive.settings.samplesPerPixel = 1;
                interactive.settings.maxBounces = 2;

                const hdclaude::FrameResult upscaled =
                    tracer.EndFrame(tracer.BeginFrame(interactive));
                CHECK(upscaled.Valid());
                // Whatever happened, the result describes itself: the image is
                // exactly as large as the extents it reports, and the guides
                // are exactly as large as the extents that were traced.
                CHECK_EQ(upscaled.image.size(),
                         std::size_t(upscaled.width) * upscaled.height * 4);
                CHECK_EQ(upscaled.depth.size(),
                         std::size_t(upscaled.renderWidth) * upscaled.renderHeight);
                CHECK_EQ(upscaled.motion.size(),
                         std::size_t(upscaled.renderWidth) * upscaled.renderHeight * 2);

                if (!upscaled.reconstructed) {
                    // No backend: the frame is the one that would have been
                    // rendered without one, at the size it was asked for, and
                    // the renderer says why rather than leaving it to be
                    // guessed at.
                    CHECK_EQ(upscaled.width, kOutputWidth);
                    CHECK_EQ(upscaled.renderWidth, kOutputWidth);
                    CHECK(upscaled.reconstructionBackend.empty());
                    CHECK(!tracer.ReconstructionUnavailable().empty());
                    std::printf("  reconstruction . skipped: %s\n",
                                tracer.ReconstructionUnavailable().c_str());
                } else {
                    CHECK_EQ(upscaled.width, kOutputWidth);
                    CHECK_EQ(upscaled.height, kOutputHeight);
                    // Performance upscales, so the estimator traced fewer
                    // pixels than were returned. This is the assertion that
                    // separates reconstruction from a copy.
                    CHECK(upscaled.renderWidth < kOutputWidth);
                    CHECK(upscaled.renderHeight < kOutputHeight);
                    CHECK(!upscaled.reconstructionBackend.empty());

                    // The image is finite everywhere and is an image of
                    // something: a backend that produced a black frame, or one
                    // that produced NaNs, passes every extent check above.
                    double brightest = 0.0;
                    bool finite = true;
                    for (std::size_t i = 0; i < upscaled.image.size(); i += 4) {
                        for (int c = 0; c < 3; ++c) {
                            const float value = upscaled.image[i + std::size_t(c)];
                            finite = finite && std::isfinite(value);
                            brightest = std::max(brightest, double(value));
                        }
                        CHECK_EQ(upscaled.image[i + 3], 1.0f);
                    }
                    CHECK(finite);
                    CHECK(brightest > 0.0);

                    std::printf("  reconstruction . %s, %ux%u -> %ux%u, "
                                "brightest %.4f\n",
                                upscaled.reconstructionBackend.c_str(),
                                upscaled.renderWidth, upscaled.renderHeight,
                                upscaled.width, upscaled.height, brightest);

                    // DLAA is the same backend asked for no upscaling at all,
                    // and it answers its own output extent as its render
                    // extent. It also rebuilds the feature and the images,
                    // which is the path a quality-mode change takes.
                    hdclaude::FrameDescription native = interactive;
                    native.settings.reconstructionQuality =
                        hdclaude::ReconstructionQuality::NativeResolution;
                    const hdclaude::FrameResult dlaa =
                        tracer.EndFrame(tracer.BeginFrame(native));
                    CHECK(dlaa.reconstructed);
                    CHECK_EQ(dlaa.renderWidth, kOutputWidth);
                    CHECK_EQ(dlaa.renderHeight, kOutputHeight);
                    CHECK_EQ(dlaa.image.size(),
                             std::size_t(kOutputWidth) * kOutputHeight * 4);
                    // Changing what the extents mean is a history reset even
                    // though the camera never moved.
                    CHECK(dlaa.historyReset);

                    // Ray Reconstruction, the same backend building its other
                    // feature -- fed the reconstruction guides, which exist
                    // only because MaterialX closures report them. Asserted
                    // the way the upscale above is, and then the reference
                    // below is compared after it too, which is phase 14's
                    // gate: a reference render is untouched by it.
                    hdclaude::FrameDescription denoised = native;
                    denoised.settings.reconstructionModel =
                        hdclaude::ReconstructionModel::RayReconstruction;
                    const hdclaude::FrameResult rr =
                        tracer.EndFrame(tracer.BeginFrame(denoised));
                    if (!rr.reconstructed) {
                        std::printf("  ray reconstruction . not run: %s\n",
                                    tracer.ReconstructionUnavailable().c_str());
                    }
                    CHECK(rr.reconstructed);
                    CHECK(rr.historyReset);
                    CHECK_EQ(rr.image.size(),
                             std::size_t(kOutputWidth) * kOutputHeight * 4);
                    double rrBrightest = 0.0;
                    bool rrFinite = true;
                    for (std::size_t i = 0; i < rr.image.size(); i += 4) {
                        for (int c = 0; c < 3; ++c) {
                            const float value = rr.image[i + std::size_t(c)];
                            rrFinite = rrFinite && std::isfinite(value);
                            rrBrightest = std::max(rrBrightest, double(value));
                        }
                    }
                    CHECK(rrFinite);
                    CHECK(rrBrightest > 0.0);
                    std::printf("  ray reconstruction . %s, %ux%u -> %ux%u, "
                                "brightest %.4f\n",
                                rr.reconstructionBackend.c_str(), rr.renderWidth,
                                rr.renderHeight, rr.width, rr.height,
                                rrBrightest);
                }

                // And the reference frame again, now that a backend either
                // exists or has been proven not to.
                const hdclaude::FrameResult after =
                    tracer.EndFrame(tracer.BeginFrame(referenceFrame));
                CHECK(after.Valid());
                CHECK(!after.reconstructed);
                CHECK_EQ(after.image.size(), before.image.size());
                const bool identical =
                    after.image.size() == before.image.size() &&
                    std::memcmp(after.image.data(), before.image.data(),
                                before.image.size() * sizeof(float)) == 0;
                CHECK(identical);

                // The other half of "present and absent" is across two builds,
                // which no single process can compare. So the film's bytes are
                // hashed and printed: the build with the SDK and the build
                // without it print the same number, or the claim is false. FNV
                // over the raw bytes, because the claim is about bytes.
                std::uint64_t filmHash = 1469598103934665603ull;
                const auto* bytes =
                    reinterpret_cast<const unsigned char*>(after.image.data());
                for (std::size_t i = 0; i < after.image.size() * sizeof(float);
                     ++i) {
                    filmHash = (filmHash ^ bytes[i]) * 1099511628211ull;
                }
                std::printf("  reference is bit-identical with a backend "
                            "%s: %s (film hash %016llx)\n",
                            tracer.ReconstructionBackendName()[0] != '\0'
                                ? "alive"
                                : "absent",
                            identical ? "yes" : "NO",
                            static_cast<unsigned long long>(filmHash));
            }

            // Nor a camera that moved, which this decision did not previously
            // include. An accumulated film is an average of one integral and a
            // moved camera makes it an average of two, so a caller that moves
            // the camera and forgets to say so must still be overruled.
            description.mode = hdclaude::RenderMode::Reference;
            (void)tracer.EndFrame(tracer.BeginFrame(description));
            description.camera = LookDownZ(5.0f);
            hdclaude::FrameResult moved =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(moved.accumulationReset);

            // And a camera that then stays put may continue again, so the test
            // above is not passing merely because everything resets.
            hdclaude::FrameResult still =
                tracer.EndFrame(tracer.BeginFrame(description));
            CHECK(!still.accumulationReset);

            // History reset is the *subset* a reconstructor must discard on,
            // and the camera is exactly what separates the two. Moving it
            // restarts the reference accumulation and does not invalidate a
            // history that motion vectors can carry forward; a resize, a scene
            // change or a mode switch leaves nothing to carry.
            CHECK(!moved.historyReset);
            CHECK(!still.historyReset);
            CHECK(resized.historyReset);
            CHECK(revised.historyReset);
            CHECK(switched.historyReset);

            std::printf("  frames: %llu..%llu, resets on resize %s, scene %s, "
                        "mode %s\n",
                        static_cast<unsigned long long>(first.index),
                        static_cast<unsigned long long>(switched.index),
                        resized.accumulationReset ? "yes" : "no",
                        revised.accumulationReset ? "yes" : "no",
                        switched.accumulationReset ? "yes" : "no");
            std::printf("  camera move resets accumulation %s, history %s\n",
                        moved.accumulationReset ? "yes" : "no",
                        moved.historyReset ? "yes" : "no");

            // A handle whose frame has already been taken yields nothing, not
            // the frame before it. Handing back a stale image is the failure
            // this whole shape exists to make impossible, so it must not be
            // reachable by asking twice either.
            hdclaude::FrameHandle handle = tracer.BeginFrame(description);
            CHECK(tracer.EndFrame(handle).Valid());
            CHECK(!tracer.EndFrame(handle).Valid());
            CHECK(!tracer.EndFrame(hdclaude::FrameHandle{}).Valid());
        }

        // --- A chain of segments is the capsule it describes -----------------
        //
        // Four segments laid end to end along one line, with one radius
        // throughout, describe exactly the same solid as a single segment
        // spanning the whole of it. So the two must render the same surface,
        // and the depth AOV is where to ask: it is geometry with no lighting in
        // it, so a difference here cannot be blamed on a normal or a shadow.
        //
        // This exists because the implicit curve path drew a crescent at every
        // joint (roadmap open question 5), and the argument about whether that
        // was geometry or shading needed an instrument rather than a picture.
        if (Selected("A chain of segments is the capsule it describes")) {
            constexpr std::uint32_t kSize = 192;
            constexpr float kRadius = 0.25f;

            const auto depthOf = [&](const std::vector<float>& segments,
                                     std::uint64_t revision) {
                Scene scene;
                MeshPrototype strand;
                strand.debugName = "chain";
                strand.segments = segments;
                scene.prototypes.push_back(strand);
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                tracer.SetScene(scene, {materials[1]});

                hdclaude::FrameDescription frame;
                frame.width = kSize;
                frame.height = kSize;
                frame.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                frame.mode = hdclaude::RenderMode::Reference;
                frame.sceneRevision = revision;
                frame.settings.samplesPerPixel = 1;
                frame.settings.maxBounces = 1;
                return tracer.EndFrame(tracer.BeginFrame(frame)).depth;
            };

            // One segment from y = -1 to y = 1.
            const std::vector<float> single = {
                0.0f, -1.0f, 0.0f, kRadius, 0.0f,
                0.0f,  1.0f, 0.0f, kRadius, 1.0f,
            };
            // The same span in four, joined end to end.
            std::vector<float> chain;
            for (int i = 0; i < 4; ++i) {
                const float y0 = -1.0f + 0.5f * float(i);
                const float y1 = y0 + 0.5f;
                const float v0 = 0.25f * float(i);
                chain.insert(chain.end(),
                             {0.0f, y0, 0.0f, kRadius, v0,
                              0.0f, y1, 0.0f, kRadius, v0 + 0.25f});
            }

            const std::vector<float> one = depthOf(single, 51);
            const std::vector<float> four = depthOf(chain, 52);
            CHECK_EQ(one.size(), std::size_t(kSize) * kSize);
            CHECK_EQ(four.size(), one.size());

            std::size_t differing = 0;
            double worst = 0.0;
            for (std::size_t i = 0; i < one.size(); ++i) {
                const double delta = std::abs(double(one[i]) - double(four[i]));
                if (delta > 1.0e-5) {
                    ++differing;
                    worst = std::max(worst, delta);
                }
            }
            std::printf("  curve chain: %zu of %zu depths differ, worst %.6f\n",
                        differing, one.size(), worst);
            // Exactly nothing, because the two descriptions are of one solid.
            //
            // This was 656 of 36,864, worst 0.00163, from the day curves were
            // intersected, and was the crescent at every joint (roadmap open
            // question 5). The cause was that `extend` generated a hit without
            // asking whether it was nearer than the one already committed. At a
            // joint a ray meets the neighbouring segment's end sphere *behind*
            // the surface it already found, and the driver committed that
            // farther hit whenever its box was visited later. Vulkan's closest
            // hit determination says a confirmed hit with t > t_max is dropped;
            // this driver did not, and the kernel now makes the comparison
            // itself. Reverting that check brings back exactly 656.
            CHECK_EQ(differing, std::size_t(0));
        }

        // --- A scaled curve is the curve it describes ------------------------
        //
        // A segment placed through an instance scaled by `s`, with its points
        // and radii divided by `s`, is the same capsule in world space as the
        // unscaled one, and must render the same depths. The traversal kernels
        // intersect a curve with the *object-space* ray, whose direction a
        // scaled instance leaves at length 1/s, so this is where an intersection
        // that assumed a unit direction shows. It did: the Moana island's palms
        // are placed at a scale of 0.93, and their fronds' leaflets grew until
        // each crown rendered as one solid, flat shell
        // (docs/implementation-notes.md, 2026-11-12).
        if (Selected("A scaled curve is the curve it describes")) {
            constexpr std::uint32_t kSize = 192;
            constexpr float kRadius = 0.25f;

            const auto depthOf = [&](float scale, std::uint64_t revision) {
                Scene scene;
                MeshPrototype strand;
                strand.debugName = "scaled";
                const float k = 1.0f / scale;
                strand.segments = {
                    0.0f, -1.0f * k, 0.0f, kRadius * k, 0.0f,
                    0.0f,  1.0f * k, 0.0f, kRadius * k, 1.0f,
                };
                scene.prototypes.push_back(strand);
                Transform3x4 placement;
                placement.m[0] = scale;
                placement.m[5] = scale;
                placement.m[10] = scale;
                scene.instances.push_back({0, placement, 0, true});
                tracer.SetScene(scene, {materials[1]});

                hdclaude::FrameDescription frame;
                frame.width = kSize;
                frame.height = kSize;
                frame.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                frame.mode = hdclaude::RenderMode::Reference;
                frame.sceneRevision = revision;
                frame.settings.samplesPerPixel = 1;
                frame.settings.maxBounces = 1;
                return tracer.EndFrame(tracer.BeginFrame(frame)).depth;
            };

            const std::vector<float> reference = depthOf(1.0f, 53);
            CHECK_EQ(reference.size(), std::size_t(kSize) * kSize);
            std::uint64_t revision = 54;
            for (const float scale : {0.93f, 0.5f, 2.0f}) {
                const std::vector<float> scaled = depthOf(scale, revision++);
                CHECK_EQ(scaled.size(), reference.size());
                std::size_t differing = 0;
                double worst = 0.0;
                for (std::size_t i = 0;
                     i < std::min(scaled.size(), reference.size()); ++i) {
                    const double delta =
                        std::abs(double(scaled[i]) - double(reference[i]));
                    if (delta > 1.0e-4) {
                        ++differing;
                        worst = std::max(worst, delta);
                    }
                }
                std::printf("  curve under scale %.2f: %zu of %zu depths differ, "
                            "worst %.6f\n",
                            scale, differing, reference.size(), worst);
                CHECK_EQ(differing, std::size_t(0));
            }
        }

        // --- The primary surface's reconstruction guides ----------------------
        //
        // What the integrator writes for Ray Reconstruction, checked against
        // what is known without rendering: a quad turned 0.6 rad about Y has
        // the normal (sin 0.6, 0, cos 0.6); white diffuse reports its colour as
        // diffuse albedo, no specular albedo and a roughness of one; a
        // dielectric of alpha 0.3 reports no diffuse albedo, some specular
        // albedo and a linear roughness of sqrt(0.3); and a pixel that misses
        // holds NVIDIA's sky defaults. One bounce, deliberately: that is the
        // render in which the scattering pass never runs, so a guide read from
        // it would be missing.
        if (Selected("The primary surface's reconstruction guides")) {
            constexpr std::uint32_t kSize = 64;
            const float angle = 0.6f;
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            Transform3x4 rotation;
            rotation.m[0] = c;  rotation.m[2] = s;
            rotation.m[8] = -s; rotation.m[10] = c;

            const CompiledMaterial glossy = MakeDielectricMaterial(
                libraries, compiler, tracer.ShadeKernelSource(), 1.5f,
                "guide.glossy", 0.3f);
            CHECK(!glossy.spirv.empty());

            const auto guidesOf = [&](const CompiledMaterial& material,
                                      std::uint64_t revision) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, rotation, 0, true});
                tracer.SetScene(scene, {material});

                hdclaude::FrameDescription frame;
                frame.width = kSize;
                frame.height = kSize;
                frame.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                frame.mode = hdclaude::RenderMode::Reference;
                frame.sceneRevision = revision;
                frame.settings.samplesPerPixel = 1;
                frame.settings.maxBounces = 1;
                return tracer.EndFrame(tracer.BeginFrame(frame));
            };

            const std::size_t centre = (kSize / 2) * kSize + kSize / 2;
            const std::size_t corner = 0;

            const hdclaude::FrameResult diffuse = guidesOf(materials[0], 61);
            CHECK_EQ(diffuse.normalRoughness.size(), std::size_t(kSize) * kSize * 4);
            CHECK_EQ(diffuse.diffuseAlbedo.size(), std::size_t(kSize) * kSize * 3);
            CHECK_EQ(diffuse.specularAlbedo.size(), std::size_t(kSize) * kSize * 3);
            if (diffuse.normalRoughness.size() == std::size_t(kSize) * kSize * 4) {
                const float* n = &diffuse.normalRoughness[centre * 4];
                std::printf("  guides, diffuse: normal (%.5f, %.5f, %.5f) against"
                            " (%.5f, 0, %.5f), roughness %.3f, albedo %.3f / %.3f\n",
                            n[0], n[1], n[2], s, c, n[3],
                            diffuse.diffuseAlbedo[centre * 3],
                            diffuse.specularAlbedo[centre * 3]);
                CHECK_NEAR(n[0], s, 1.0e-4);
                CHECK_NEAR(n[1], 0.0f, 1.0e-4);
                CHECK_NEAR(n[2], c, 1.0e-4);
                CHECK_NEAR(n[3], 1.0f, 1.0e-6);
                for (int k = 0; k < 3; ++k) {
                    CHECK_NEAR(diffuse.diffuseAlbedo[centre * 3 + k], 0.8f, 1.0e-5);
                    CHECK_EQ(diffuse.specularAlbedo[centre * 3 + k], 0.0f);
                }

                const float* sky = &diffuse.normalRoughness[corner * 4];
                CHECK_EQ(sky[0], 0.0f);
                CHECK_EQ(sky[1], 0.0f);
                CHECK_EQ(sky[2], 0.0f);
                CHECK_EQ(sky[3], 0.0f);
                for (int k = 0; k < 3; ++k) {
                    CHECK_EQ(diffuse.diffuseAlbedo[corner * 3 + k], 0.5f);
                    CHECK_EQ(diffuse.specularAlbedo[corner * 3 + k], 0.0f);
                }
            }

            const hdclaude::FrameResult shiny = guidesOf(glossy, 62);
            if (shiny.normalRoughness.size() == std::size_t(kSize) * kSize * 4) {
                const float* n = &shiny.normalRoughness[centre * 4];
                std::printf("  guides, dielectric: roughness %.4f against %.4f,"
                            " albedo %.4f / %.4f\n",
                            n[3], std::sqrt(0.3), shiny.diffuseAlbedo[centre * 3],
                            shiny.specularAlbedo[centre * 3]);
                CHECK_NEAR(n[0], s, 1.0e-4);
                CHECK_NEAR(n[2], c, 1.0e-4);
                CHECK_NEAR(n[3], std::sqrt(0.3f), 1.0e-5);
                CHECK_EQ(shiny.diffuseAlbedo[centre * 3], 0.0f);
                CHECK(shiny.specularAlbedo[centre * 3] > 0.0f);
                CHECK(shiny.specularAlbedo[centre * 3] < 1.0f);
            }
        }

        // --- The specular hit distance guide -----------------------------------
        //
        // A mirror turned 45 degrees about Y, seen straight down -Z, reflects
        // the view to exactly +X; a wall facing it at x = 1.5 is then 1.5 away
        // along the specular probe from the mirror's centre, which is where the
        // centre pixel's primary surface is. The wall is edge-on to the camera,
        // so it cannot be the primary surface of that pixel. A pixel that
        // misses everything holds FP16_MAX, and a surface whose reflection
        // meets nothing does too.
        if (Selected("The specular hit distance guide")) {
            constexpr std::uint32_t kSize = 64;
            constexpr float kWall = 1.5f;
            const float quarter = 0.25f * 3.14159265f;
            Transform3x4 mirror;
            mirror.m[0] = std::cos(quarter);   mirror.m[2] = std::sin(quarter);
            mirror.m[8] = -std::sin(quarter);  mirror.m[10] = std::cos(quarter);
            // A quad turned -90 degrees about Y faces -X, and moved to x = 1.5.
            Transform3x4 wall;
            wall.m[0] = 0.0f;  wall.m[2] = -1.0f;  wall.m[3] = kWall;
            wall.m[8] = 1.0f;  wall.m[10] = 0.0f;

            const auto hitDistanceOf = [&](bool withWall, std::uint64_t revision) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, mirror, 0, true});
                if (withWall) {
                    scene.instances.push_back({0, wall, 0, true});
                }
                tracer.SetScene(scene, {materials[0]});
                hdclaude::FrameDescription frame;
                frame.width = kSize;
                frame.height = kSize;
                frame.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                frame.mode = hdclaude::RenderMode::Reference;
                frame.sceneRevision = revision;
                frame.settings.samplesPerPixel = 1;
                frame.settings.maxBounces = 1;
                return tracer.EndFrame(tracer.BeginFrame(frame)).specularHitDistance;
            };

            const std::size_t centre = (kSize / 2) * kSize + kSize / 2;
            const std::vector<float> walled = hitDistanceOf(true, 71);
            const std::vector<float> open = hitDistanceOf(false, 72);
            CHECK_EQ(walled.size(), std::size_t(kSize) * kSize);
            CHECK_EQ(open.size(), std::size_t(kSize) * kSize);
            if (walled.size() == std::size_t(kSize) * kSize &&
                open.size() == walled.size()) {
                std::printf("  specular hit distance: %.5f against %.5f, open "
                            "%.1f, miss %.1f\n",
                            walled[centre], kWall, open[centre], walled[0]);
                // Pixel 32 spans x in [0, 4/64] on the mirror, which is where
                // its probe starts, and a probe starting at x reaches the wall
                // after 1.5 - x. So the distance lies in [1.5 - 1/16, 1.5],
                // plus the ray offset and the few thousandths by which a
                // perspective ray is not exactly -Z.
                CHECK(walled[centre] > kWall - 0.0625f - 0.005f);
                CHECK(walled[centre] < kWall + 0.005f);
                CHECK_EQ(open[centre], 65504.0f);
                CHECK_EQ(walled[0], 65504.0f);
            }
        }

        // --- A shadow ray is not stopped by a curve beyond its light ----------
        //
        // The other half of the same fault. A shadow ray runs from a surface to
        // a point on the light and ends there, so a curve beyond the light
        // cannot shade the surface -- but its box can begin before the light,
        // and then the traversal hands it over as a candidate whose real hit
        // lies past the end of the ray. Generating that hit is outside the
        // ray's interval, which the driver shown above does not reliably drop.
        //
        // The geometry is chosen so that the claim is exact rather than
        // approximate. A diffuse quad at z = 0 is lit by a rect light off to
        // its side at z = 1.5, and every shadow ray therefore ends on the plane
        // z = 1.5, inside the bundle x in [-1 + 5z/3, 1 + 5z/3]. The comb's
        // teeth descend from (2, y, 2.8) to (4, y, 1.2): below z = 1.5 they are
        // at x > 3.6, where no shadow ray is, so no ray can truly meet them --
        // yet each tooth's box reaches down to z = 1.185, across the rays'
        // path. With the ray's interval honoured the comb changes nothing.
        //
        // The control is what stops this passing vacuously: a grate of the same
        // teeth laid flat across the bundle at z = 1.2 must darken the quad,
        // so a renderer whose curves cast no shadow at all fails here. Both
        // are outside the camera's view, which at z >= 1.2 is under a unit
        // wide, so only the quad's lighting is measured.
        if (Selected("A shadow ray is not stopped by a curve beyond its light")) {
            constexpr std::uint32_t kSize = 64;
            constexpr float kTooth = 0.015f;

            Light aside;
            aside.type = static_cast<std::uint32_t>(LightType::Rect);
            aside.position[0] = 2.5f;
            aside.position[1] = 0.0f;
            aside.position[2] = 1.5f;
            aside.direction[0] = 0.0f;
            aside.direction[1] = 0.0f;
            aside.direction[2] = -1.0f;
            aside.uAxis[0] = 1.0f; aside.uAxis[1] = 0.0f; aside.uAxis[2] = 0.0f;
            aside.vAxis[0] = 0.0f; aside.vAxis[1] = 1.0f; aside.vAxis[2] = 0.0f;
            aside.area = 4.0f;
            aside.radiance[0] = 6.0f;
            aside.radiance[1] = 6.0f;
            aside.radiance[2] = 6.0f;
            aside.castsShadows = 1;

            const auto meanLit = [&](const std::vector<float>& segments) {
                Scene lit;
                lit.prototypes.push_back(MakeQuad());
                lit.instances.push_back({0, Transform3x4{}, 0, true});
                if (!segments.empty()) {
                    MeshPrototype teeth;
                    teeth.debugName = "comb";
                    teeth.segments = segments;
                    lit.prototypes.push_back(teeth);
                    lit.instances.push_back({1, Transform3x4{}, 0, true});
                }
                lit.lights.push_back(aside);
                lit.environmentColor[0] = 0.0f;
                lit.environmentColor[1] = 0.0f;
                lit.environmentColor[2] = 0.0f;
                tracer.SetScene(lit, {materials[1]});

                PathSettings settings;
                settings.samplesPerPixel = 64;
                settings.maxBounces = 1;
                settings.environmentColor[0] = 0.0f;
                settings.environmentColor[1] = 0.0f;
                settings.environmentColor[2] = 0.0f;
                settings.lightGeometry = false;
                const std::vector<float> image =
                    tracer.Render(kSize, kSize, LookDownZ(3.0f), settings);
                double total = 0.0;
                const std::size_t pixels = image.size() / 4;
                for (std::size_t i = 0; i < pixels; ++i) {
                    total += 0.2126 * image[i * 4 + 0] +
                             0.7152 * image[i * 4 + 1] +
                             0.0722 * image[i * 4 + 2];
                }
                return pixels > 0 ? total / double(pixels) : 0.0;
            };

            std::vector<float> beyond;
            std::vector<float> across;
            for (int i = 0; i <= 60; ++i) {
                const float y = -1.2f + 0.04f * float(i);
                beyond.insert(beyond.end(), {2.0f, y, 2.8f, kTooth, 0.0f,
                                             4.0f, y, 1.2f, kTooth, 1.0f});
            }
            for (int i = 0; i <= 50; ++i) {
                const float x = 1.0f + 0.04f * float(i);
                across.insert(across.end(), {x, -1.5f, 1.2f, kTooth, 0.0f,
                                             x,  1.5f, 1.2f, kTooth, 1.0f});
            }

            const double open = meanLit({});
            const double behind = meanLit(beyond);
            const double blocked = meanLit(across);
            std::printf("  curve beyond a light: open %.4f, comb beyond %.4f "
                        "(ratio %.4f), grate across %.4f (ratio %.4f)\n",
                        open, behind, open > 0.0 ? behind / open : 0.0, blocked,
                        open > 0.0 ? blocked / open : 0.0);
            CHECK(open > 0.0);
            // Two per cent is the estimator's own disagreement between two
            // renders at this sample count; without the guard this read 0.9105.
            CHECK_NEAR(behind / open, 1.0, 0.02);
            CHECK(blocked / open < 0.5);
        }

        // --- A curve is intersected, not tessellated -------------------------
        //
        // The whole implicit path end to end: an acceleration structure of
        // boxes, a candidate handled in the traversal kernel, a round cone
        // intersected there, and a surface rebuilt from the segment in `shade`.
        // Every one of those can fail by simply producing no hit, and the scene
        // then renders as though the curve were not there -- which is exactly
        // what it did until the structure's move constructor was taught to
        // carry the segment buffer.
        //
        // Measured on the depth AOV rather than on the image, because the claim
        // is about where the geometry *is*: a shading difference could hide a
        // silhouette that is the wrong width, and a depth of less than one is a
        // ray that hit something whatever it was shaded as.
        //
        // The closed form is the silhouette: a cylinder of radius r seen
        // side-on covers exactly 2r of a view 2 * distance * tanHalfFov wide.
        // An intersector with the radius squared, halved or ignored lands
        // nowhere near it.
        if (Selected("A curve is intersected, not tessellated")) {
            constexpr std::uint32_t kSize = 128;
            constexpr float kRadius = 0.25f;
            constexpr float kDistance = 4.0f;

            Scene curves;
            MeshPrototype strand;
            strand.debugName = "capsule";
            // One vertical segment through the origin with equal radii, so the
            // round cone is a cylinder and the closed form is exact.
            strand.segments = {
                0.0f, -1.0f, 0.0f, kRadius, 0.0f,
                0.0f,  1.0f, 0.0f, kRadius, 1.0f,
            };
            curves.prototypes.push_back(strand);
            curves.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(curves, {materials[1]});

            hdclaude::FrameDescription frame;
            frame.width = kSize;
            frame.height = kSize;
            frame.camera = LookDownZWithClip(kDistance, 0.1f, 100.0f);
            frame.mode = hdclaude::RenderMode::Reference;
            frame.sceneRevision = 41;
            frame.settings.samplesPerPixel = 1;
            frame.settings.maxBounces = 1;
            const hdclaude::FrameResult result =
                tracer.EndFrame(tracer.BeginFrame(frame));
            CHECK(result.Valid());
            CHECK_EQ(result.depth.size(), std::size_t(kSize) * kSize);

            const std::size_t row = kSize / 2;
            std::size_t covered = 0;
            for (std::size_t x = 0; x < kSize; ++x) {
                if (result.depth[row * kSize + x] < 1.0f) {
                    ++covered;
                }
            }

            const double halfExtent = kDistance * 0.5;  // LookDownZ's tanHalfFov
            const double expected =
                double(kSize) * (2.0 * kRadius) / (2.0 * halfExtent);
            std::printf("  implicit curve: %zu of %u pixels across, closed "
                        "form %.1f\n",
                        covered, kSize, expected);
            CHECK(covered > 0);
            CHECK(double(covered) > expected - 2.0);
            CHECK(double(covered) < expected + 2.0);

            // And nothing at the edges: a box reported as a hit without the
            // cone being tested would still be only its own width, so this is
            // about the structure holding what it should rather than the
            // intersector.
            CHECK_EQ(result.depth[row * kSize + 2], 1.0f);
            CHECK_EQ(result.depth[row * kSize + kSize - 3], 1.0f);
        }

        // --- Light geometry, and what turning it off may not cost -------------
        //
        // Two claims, because the setting makes two promises and only one of
        // them is about the picture.
        //
        // The shape goes: with a light facing the camera and nothing else in
        // the scene, the frame is exactly black when its geometry is off and is
        // not when it is on. Exactly black, not nearly: there is no other
        // emitter, the environment is zero, and a single sample that found the
        // light would show.
        //
        // The light does not go: a surface lit by that light reads the same
        // whether or not the shape is rendered. This is the claim that would
        // fail if the mixture density had been left alone. A hidden light
        // cannot be found by a scattered ray, so next-event estimation is the
        // only strategy left and must take the contribution whole; weighting it
        // against a ray that can no longer arrive would make every hidden light
        // too dark by exactly the share it gave away.
        if (Selected("Light geometry, and what turning it off may not cost")) {
            constexpr std::uint32_t kSize = 96;

            // A rect light square to the camera, four units ahead of it.
            Light facing;
            facing.type = static_cast<std::uint32_t>(LightType::Rect);
            facing.position[0] = 0.0f;
            facing.position[1] = 0.0f;
            facing.position[2] = 0.0f;
            facing.direction[0] = 0.0f;
            facing.direction[1] = 0.0f;
            facing.direction[2] = 1.0f;
            facing.uAxis[0] = 1.0f; facing.uAxis[1] = 0.0f; facing.uAxis[2] = 0.0f;
            facing.vAxis[0] = 0.0f; facing.vAxis[1] = 1.0f; facing.vAxis[2] = 0.0f;
            facing.area = 4.0f;
            facing.radiance[0] = 3.0f;
            facing.radiance[1] = 3.0f;
            facing.radiance[2] = 3.0f;
            facing.castsShadows = 1;

            const auto meanOfImage = [](const std::vector<float>& image) {
                double total = 0.0;
                const std::size_t pixels = image.size() / 4;
                for (std::size_t i = 0; i < pixels; ++i) {
                    total += 0.2126 * image[i * 4 + 0] +
                             0.7152 * image[i * 4 + 1] +
                             0.0722 * image[i * 4 + 2];
                }
                return pixels > 0 ? total / double(pixels) : 0.0;
            };

            // Nothing but the light, and a black sky, so the only thing a ray
            // can find is the shape under test.
            {
                Scene empty;
                empty.lights.push_back(facing);
                empty.environmentColor[0] = 0.0f;
                empty.environmentColor[1] = 0.0f;
                empty.environmentColor[2] = 0.0f;
                tracer.SetScene(empty, {});

                PathSettings shown;
                shown.samplesPerPixel = 8;
                shown.maxBounces = 1;
                shown.environmentColor[0] = 0.0f;
                shown.environmentColor[1] = 0.0f;
                shown.environmentColor[2] = 0.0f;
                shown.lightGeometry = true;
                const std::vector<float> visible =
                    tracer.Render(kSize, kSize, LookDownZ(4.0f), shown);

                RenderSettings hidden = shown;
                hidden.lightGeometry = false;
                const std::vector<float> gone =
                    tracer.Render(kSize, kSize, LookDownZ(4.0f), hidden);

                const double withShape = meanOfImage(visible);
                const double withoutShape = meanOfImage(gone);
                std::printf("  light geometry: on %.4f, off %.6f\n", withShape,
                            withoutShape);
                CHECK(withShape > 0.0);
                CHECK_EQ(withoutShape, 0.0);
            }

            // And now the half that is about transport rather than the picture.
            // The light is turned to face a diffuse quad and moved out of the
            // frame, so the only thing either render can show is the surface it
            // lights.
            {
                Scene lit;
                lit.prototypes.push_back(MakeQuad());
                lit.instances.push_back({0, Transform3x4{}, 0, true});
                // Off to the side and out of the frame, still square to the
                // quad so it lights it well. The camera is at z = 3 with a
                // half-angle whose tangent is 0.414, so the frustum is 0.62
                // wide at z = 1.5 and this light -- spanning x from 1.5 to 3.5
                // -- is entirely outside it. That matters: a light *in* frame
                // would put its own pixels into the comparison and the
                // measurement would be about the shape rather than about the
                // light, which is exactly the mistake this comment exists to
                // stop being made again.
                Light aside = facing;
                aside.position[0] = 2.5f;
                aside.position[1] = 0.0f;
                aside.position[2] = 1.5f;
                aside.direction[0] = 0.0f;
                aside.direction[1] = 0.0f;
                aside.direction[2] = -1.0f;
                aside.radiance[0] = 6.0f;
                aside.radiance[1] = 6.0f;
                aside.radiance[2] = 6.0f;
                lit.lights.push_back(aside);
                lit.environmentColor[0] = 0.0f;
                lit.environmentColor[1] = 0.0f;
                lit.environmentColor[2] = 0.0f;
                tracer.SetScene(lit, {materials[1]});

                PathSettings shown;
                shown.samplesPerPixel = 256;
                shown.maxBounces = 2;
                shown.environmentColor[0] = 0.0f;
                shown.environmentColor[1] = 0.0f;
                shown.environmentColor[2] = 0.0f;
                shown.lightGeometry = true;
                const std::vector<float> visible =
                    tracer.Render(kSize, kSize, LookDownZ(3.0f), shown);

                RenderSettings hidden = shown;
                hidden.lightGeometry = false;
                const std::vector<float> gone =
                    tracer.Render(kSize, kSize, LookDownZ(3.0f), hidden);

                const double withShape = meanOfImage(visible);
                const double withoutShape = meanOfImage(gone);
                const double ratio =
                    withShape > 0.0 ? withoutShape / withShape : 0.0;
                std::printf("  light geometry, lit surface: on %.4f, off %.4f "
                            "(ratio %.4f)\n",
                            withShape, withoutShape, ratio);
                CHECK(withShape > 0.0);
                // Two per cent, which is the two estimators' own disagreement
                // at this sample count and nothing like the share the balance
                // heuristic would have taken.
                CHECK_NEAR(ratio, 1.0, 0.02);
            }
        }

        // --- DLAA against the converged reference ----------------------------
        //
        // The other half of phase 13's gate, and the half that says whether the
        // reconstruction is any *good* rather than merely plumbed in. Two
        // measurements, because either alone can be satisfied by a failure.
        //
        // SSIM against the converged reference says the reconstructed frame is
        // a better picture of the truth than the noisy frame it was made from.
        // RMS could not ask this: a reconstructor moves every pixel a little
        // and is meant to, and RMS cannot tell that apart from a picture that
        // fell apart.
        //
        // Temporal instability says the sequence does not boil. A reconstructor
        // could score well on every still frame and still flicker, because
        // being close to the reference on each frame says nothing about being
        // close to the frame before it -- and flicker is the artefact a
        // temporal method actually produces when it is wrong.
        //
        // The comparison is against the *same estimator at one sample*, not
        // against a fixed number, so the claim is "reconstruction improved
        // this" rather than "reconstruction reached a threshold somebody chose".
        // A threshold would be a tolerance to tune; this cannot be tuned
        // without making the renderer worse.
        //
        // Skipped, loudly, on a build or a machine without DLSS.
        if (Selected("DLAA against the converged reference")) {
            Scene scene;
            scene.prototypes.push_back(MakeSphere());
            scene.prototypes.push_back(MakeQuad());
            Transform3x4 behind;
            behind.m[3] = 0.0f;
            behind.m[7] = 0.0f;
            behind.m[11] = -1.5f;
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            scene.instances.push_back({1, behind, 1, true});

            // A rect light, so there is a shadow edge and a specular highlight
            // -- structure for the metric to be about. A furnace would give it
            // nothing to measure.
            Light rect;
            rect.type = static_cast<std::uint32_t>(LightType::Rect);
            rect.position[0] = 0.0f;
            rect.position[1] = 2.5f;
            rect.position[2] = 1.5f;
            rect.direction[0] = 0.0f;
            rect.direction[1] = -1.0f;
            rect.direction[2] = 0.0f;
            rect.uAxis[0] = 1.0f; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
            rect.vAxis[0] = 0.0f; rect.vAxis[1] = 0.0f; rect.vAxis[2] = 1.0f;
            rect.area = 4.0f;
            rect.radiance[0] = 4.0f;
            rect.radiance[1] = 4.0f;
            rect.radiance[2] = 4.0f;
            rect.castsShadows = 1;
            scene.lights.push_back(rect);

            tracer.SetScene(scene, {materials[0], materials[1]});

            constexpr std::uint32_t kDlaaWidth = 256;
            constexpr std::uint32_t kDlaaHeight = 256;
            constexpr int kSequence = 24;

            hdclaude::FrameDescription converged;
            converged.width = kDlaaWidth;
            converged.height = kDlaaHeight;
            converged.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
            converged.mode = hdclaude::RenderMode::Reference;
            converged.sceneRevision = 7;
            converged.settings.samplesPerPixel = 512;
            converged.settings.maxBounces = 4;
            converged.settings.resetAccumulation = true;

            const hdclaude::FrameResult reference =
                tracer.EndFrame(tracer.BeginFrame(converged));
            CHECK(reference.Valid());

            // One sample per frame, the same estimator and the same path
            // length as the reference: an interactive preview that changed the
            // estimator would be measuring two different integrals against each
            // other (docs/architecture.md 5).
            bool reconstructed = false;
            const auto sequence = [&](bool reconstruct,
                                      hdclaude::ReconstructionModel model =
                                          hdclaude::ReconstructionModel::
                                              SuperResolution) {
                hdclaude::FrameDescription frame = converged;
                frame.mode = hdclaude::RenderMode::Interactive;
                frame.settings.samplesPerPixel = 1;
                frame.settings.reconstruct = reconstruct;
                frame.settings.reconstructionModel = model;
                frame.settings.reconstructionQuality =
                    hdclaude::ReconstructionQuality::NativeResolution;

                std::vector<std::vector<float>> frames;
                frames.reserve(kSequence);
                for (int i = 0; i < kSequence; ++i) {
                    // Each frame is its own single sample, decorrelated from
                    // the last by the sample index -- which is what an
                    // interactive host does, and what leaves the reconstructor
                    // rather than the film to do the averaging.
                    frame.settings.firstSample = static_cast<std::uint32_t>(i);
                    frame.settings.resetAccumulation = true;
                    const hdclaude::FrameResult result =
                        tracer.EndFrame(tracer.BeginFrame(frame));
                    CHECK_EQ(result.width, kDlaaWidth);
                    if (reconstruct) {
                        reconstructed = result.reconstructed;
                    }
                    frames.push_back(std::move(result.image));
                }
                return frames;
            };

            const std::vector<std::vector<float>> noisy = sequence(false);
            const std::vector<std::vector<float>> clean = sequence(true);

            if (!reconstructed) {
                std::printf("  DLAA quality ... skipped: %s\n",
                            tracer.ReconstructionUnavailable().c_str());
            } else {
                const double ssimNoisy =
                    hdclaude::Ssim(noisy.back().data(), reference.image.data(),
                                   kDlaaWidth, kDlaaHeight);
                const double ssimClean =
                    hdclaude::Ssim(clean.back().data(), reference.image.data(),
                                   kDlaaWidth, kDlaaHeight);

                // The last eight frames of each, by which point DLSS has a
                // history to be unstable with. Measuring from the first frame
                // would mostly measure the reset.
                const std::vector<std::vector<float>> tailNoisy(
                    noisy.end() - 8, noisy.end());
                const std::vector<std::vector<float>> tailClean(
                    clean.end() - 8, clean.end());
                const double flickerNoisy = hdclaude::TemporalInstability(
                    tailNoisy, kDlaaWidth, kDlaaHeight);
                const double flickerClean = hdclaude::TemporalInstability(
                    tailClean, kDlaaWidth, kDlaaHeight);

                // What fraction of the light survived. A reconstructor is not
                // an estimator and owes no unbiasedness, but the number is
                // worth carrying: DLSS rejects outliers against a
                // neighbourhood, a one-sample path trace is largely outliers,
                // and this is where the cost of feeding a raster-trained model
                // path-traced noise actually shows up. Reported here, and
                // *asserted* further down where the input is nearly converged
                // and there is no longer anything legitimate to reject.
                const auto meanLuminance = [](const std::vector<float>& image) {
                    double total = 0.0;
                    const std::size_t pixels = image.size() / 4;
                    for (std::size_t i = 0; i < pixels; ++i) {
                        total += 0.2126 * image[i * 4 + 0] +
                                 0.7152 * image[i * 4 + 1] +
                                 0.0722 * image[i * 4 + 2];
                    }
                    return pixels > 0 ? total / double(pixels) : 0.0;
                };
                const double convergedMean = meanLuminance(reference.image);
                const double keptAtOneSample =
                    convergedMean > 0.0
                        ? meanLuminance(clean.back()) / convergedMean
                        : 0.0;

                std::printf("  DLAA quality ... ssim %.4f against %.4f "
                            "unreconstructed; flicker %.4f against %.4f; "
                            "energy kept %.1f%% at one sample a frame\n",
                            ssimClean, ssimNoisy, flickerClean, flickerNoisy,
                            100.0 * keptAtOneSample);

                // Both claims, and neither is a threshold: the reconstructed
                // frame is a better picture of the converged reference than the
                // frame it was made from, and the reconstructed sequence is
                // steadier than the sequence it was made from.
                CHECK(ssimClean > ssimNoisy);
                CHECK(flickerClean < flickerNoisy);

                // And it is a picture of *something*: a backend that returned
                // the reference itself would pass both tests above and be
                // wrong, so the reconstruction must still be short of the
                // converged image it is estimating.
                CHECK(ssimClean < 1.0);

                // Ray Reconstruction over the same one-sample sequence, held
                // to the same two claims against the same unreconstructed
                // frames -- still not thresholds. It is the model built for
                // this input, so how it compares with Super Resolution is
                // printed beside it: that is a statement about NVIDIA's
                // models, which this suite measures and does not assert.
                const std::vector<std::vector<float>> denoised = sequence(
                    true, hdclaude::ReconstructionModel::RayReconstruction);
                const double ssimDenoised =
                    hdclaude::Ssim(denoised.back().data(), reference.image.data(),
                                   kDlaaWidth, kDlaaHeight);
                const std::vector<std::vector<float>> tailDenoised(
                    denoised.end() - 8, denoised.end());
                const double flickerDenoised = hdclaude::TemporalInstability(
                    tailDenoised, kDlaaWidth, kDlaaHeight);
                const double keptDenoised =
                    convergedMean > 0.0
                        ? meanLuminance(denoised.back()) / convergedMean
                        : 0.0;
                std::printf("  RR quality ..... ssim %.4f against %.4f "
                            "unreconstructed and %.4f super resolution; "
                            "flicker %.4f; energy kept %.1f%% at one sample a "
                            "frame\n",
                            ssimDenoised, ssimNoisy, ssimClean, flickerDenoised,
                            100.0 * keptDenoised);
                CHECK(ssimDenoised > ssimNoisy);
                CHECK(flickerDenoised < flickerNoisy);
                CHECK(ssimDenoised < 1.0);
            }

            // --- Which way the sub-pixel offset points ----------------------
            //
            // hdClaude's jitter says where the sample landed; DLSS's says how
            // the projection was offset, and the two are the same displacement
            // seen from opposite ends (docs/dlss-integration.md 5). Getting it
            // backwards does not break the image, which is why it survived this
            // long: over a Halton sequence the errors are symmetric about the
            // pixel centre and show up as softening, which nothing here can
            // tell from the softening a reconstructor legitimately produces.
            //
            // Hold the offset still and it stops being a blur and becomes a
            // *displacement*, of twice the offset: DLSS resolves its history at
            // the pixel centre by shifting it by the jitter it was told, and a
            // reversed sign shifts it the wrong way by exactly as much as the
            // samples were already displaced. At an offset of half a pixel that
            // is a whole pixel.
            //
            // The frames are traced at many samples each, so the input is
            // nearly converged and the only thing left for the measurement to
            // be about is where the picture sits. A one-sample sequence would
            // bury the shift under its own noise: at one sample a frame the
            // reversal moves the DLAA SSIM above by 0.004, which is nothing.
            if (reconstructed) {
                constexpr std::uint32_t kSignWidth = 256;
                constexpr std::uint32_t kSignHeight = 256;
                constexpr std::uint32_t kSignFrames = 8;

                hdclaude::FrameDescription converged;
                converged.width = kSignWidth;
                converged.height = kSignHeight;
                converged.camera = LookDownZWithClip(4.0f, 0.1f, 100.0f);
                converged.mode = hdclaude::RenderMode::Reference;
                converged.sceneRevision = 9;
                converged.settings.samplesPerPixel = 512;
                converged.settings.maxBounces = 4;

                const hdclaude::FrameResult centred =
                    tracer.EndFrame(tracer.BeginFrame(converged));
                CHECK(centred.Valid());

                hdclaude::FrameDescription frame = converged;
                frame.mode = hdclaude::RenderMode::Interactive;
                frame.settings.samplesPerPixel = 128;
                frame.settings.reconstruct = true;
                frame.settings.reconstructionQuality =
                    hdclaude::ReconstructionQuality::NativeResolution;
                // Half a pixel on each axis, so a reversed sign displaces the
                // picture by a whole pixel on each axis -- as far from correct
                // as a sub-pixel offset can put it.
                frame.settings.fixedJitter = true;
                frame.settings.jitter[0] = 0.5f;
                frame.settings.jitter[1] = 0.5f;

                hdclaude::FrameResult held;
                for (std::uint32_t i = 0; i < kSignFrames; ++i) {
                    frame.settings.firstSample = i;
                    held = tracer.EndFrame(tracer.BeginFrame(frame));
                }
                CHECK(held.reconstructed);
                // The offset was the caller's and is reported back as given,
                // rather than being replaced by the sequence.
                CHECK_EQ(held.jitter[0], 0.5f);
                CHECK_EQ(held.jitter[1], 0.5f);

                // Where the reconstruction sits relative to the converged
                // render, in pixels. Not SSIM: a sphere and a backdrop lit by
                // one light have almost no detail for a shift to disturb, and
                // SSIM over this scene reads 0.6675 aligned against 0.6655 a
                // whole pixel out -- a difference of two parts in a thousand,
                // which would have "passed" whichever sign was handed over.
                // A displacement is what is in question, so a displacement is
                // what is measured (docs/dlss-integration.md 5).
                const hdclaude::ImageShift placement = hdclaude::EstimateShift(
                    centred.image.data(), held.image.data(), kSignWidth,
                    kSignHeight);
                CHECK(placement.valid);

                std::printf("  jitter sign ... reconstruction sits %.4f px "
                            "from the converged render (%+.4f %+.4f); "
                            "reversing the sign puts it at 1.39\n",
                            placement.Magnitude(), placement.dx, placement.dy);

                // A quarter of a pixel, which is nowhere near either answer:
                // the offset was half a pixel on each axis, so reversing it
                // displaces the picture by a whole pixel on each axis, and
                // there is no tolerance between the two that could be tuned to
                // make a wrong sign pass. Measured: 0.1302 px as it stands,
                // and 1.3934 px with the sign handed to NGX reversed -- close
                // to the 1.4142 a whole pixel on each axis would be, short of
                // it because DLSS's resolve is not a pure translation.
                CHECK(placement.Magnitude() < 0.25);

                // And the light is still there.
                //
                // These frames are traced at many samples each, so there is
                // almost no variance left for an outlier rejector to reject,
                // and a reconstruction of an image that is already converged
                // must not change how much light is in it. This is the
                // assertion that catches the plumbing failing -- a pre-exposure
                // dropped, a format that cannot carry the range, a packing
                // kernel scaling what it copies -- none of which the
                // displacement above or the structure before it would notice.
                //
                // The bound is loose against what it measures on purpose. About
                // 3% goes here and on the gallery's gold shader ball, which is
                // DLSS still rejecting the little variance that remains; a
                // tenth is well clear of that and far below the 30% a
                // one-sample sequence loses, so it separates "reconstructing"
                // from "losing the image" without being a number tuned to pass.
                const auto meanOf = [](const std::vector<float>& image) {
                    double total = 0.0;
                    const std::size_t pixels = image.size() / 4;
                    for (std::size_t i = 0; i < pixels; ++i) {
                        total += 0.2126 * image[i * 4 + 0] +
                                 0.7152 * image[i * 4 + 1] +
                                 0.0722 * image[i * 4 + 2];
                    }
                    return pixels > 0 ? total / double(pixels) : 0.0;
                };
                const double truth = meanOf(centred.image);
                const double retained =
                    truth > 0.0 ? meanOf(held.image) / truth : 0.0;
                std::printf("  reconstruction energy ... %.1f%% of the "
                            "converged mean at %u samples a frame\n",
                            100.0 * retained, frame.settings.samplesPerPixel);
                CHECK(retained > 0.90);
                CHECK(retained < 1.10);
            }
        }

        // --- The renderer reproduces its own output --------------------------
        //
        // Every "byte identical" claim in this project's record rests on this,
        // and until 2026-09-08 nothing checked it. What prompted the check was
        // the New Zealand height map -- one textured quad -- moving against its
        // committed baseline by an RMS of 3.7e-5 in a gallery run, and then
        // matching that same baseline exactly on the two runs after it, with
        // the same binary throughout.
        //
        // The gate's RMS limit is 0.01 and that noise is two orders below it,
        // so the gallery has never failed on it and never will. What it costs
        // is worse than a failure: a genuine change of that size becomes
        // indistinguishable from nothing having happened, which is exactly the
        // argument every remaining step of phase 9 depends on.
        //
        // Three things this is careful about.
        //
        // It compares the *films*, not display images. The gallery's own gate
        // compares display-transformed JPEGs, and anything the transform
        // normalises never reaches it -- which is the same blindness that hid
        // the OpenPBR Playground's 2.18e25 for as long as that image existed.
        //
        // It renders *progressively*, in chunks that accumulate, because that
        // is what the gallery does and what an interactive host will do. A
        // single one-shot render exercises neither the continuation path nor
        // the repeated compaction across it.
        //
        // And it repeats, because one identical pair proves nothing about
        // something that is usually identical. The height map compared clean
        // twice in a row while being demonstrably not reproducible.
        if (Selected("The renderer reproduces its own output")) {
            Scene scene;
            scene.prototypes.push_back(MakeSphere());
            scene.prototypes.push_back(MakeQuad());
            // Two prototypes on two materials, so the per-material sort has
            // more than one group to scatter into -- the compaction and the
            // sort are where the order paths take through a frame stops being
            // fixed, and a single-material scene would not exercise either.
            Transform3x4 behind;
            behind.m[3] = 0.0f;
            behind.m[7] = 0.0f;
            behind.m[11] = -1.5f;
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            scene.instances.push_back({1, behind, 1, true});

            Light rect;
            rect.type = static_cast<std::uint32_t>(LightType::Rect);
            rect.position[0] = 0.0f;
            rect.position[1] = 2.5f;
            rect.position[2] = 1.5f;
            rect.direction[0] = 0.0f;
            rect.direction[1] = -1.0f;
            rect.direction[2] = 0.0f;
            rect.uAxis[0] = 1.0f; rect.uAxis[1] = 0.0f; rect.uAxis[2] = 0.0f;
            rect.vAxis[0] = 0.0f; rect.vAxis[1] = 0.0f; rect.vAxis[2] = 1.0f;
            rect.area = 4.0f;
            rect.radiance[0] = 4.0f;
            rect.radiance[1] = 4.0f;
            rect.radiance[2] = 4.0f;
            // Shadow rays are a second queue filled by an atomic, so a scene
            // without them would leave half the ordering untested.
            rect.castsShadows = 1;
            scene.lights.push_back(rect);

            tracer.SetScene(scene, {materials[0], materials[1]});

            constexpr std::uint32_t kChunks = 4;
            constexpr std::uint32_t kChunkSamples = 8;
            constexpr int kRepeats = 6;

            const auto renderProgressively = [&]() {
                PathSettings chunk;
                // Lights are probed through their geometry here, and read through a
                // mirror in several of these; the render default is off.
                chunk.lightGeometry = true;
                chunk.maxBounces = 6;
                chunk.samplesPerPixel = kChunkSamples;
                std::vector<float> image;
                for (std::uint32_t c = 0; c < kChunks; ++c) {
                    chunk.firstSample = c * kChunkSamples;
                    chunk.resetAccumulation = (c == 0);
                    image = tracer.Render(kWidth, kHeight, LookDownZ(4.0f), chunk);
                }
                return image;
            };

            const std::vector<float> reference = renderProgressively();
            CHECK(!reference.empty());

            int differingRuns = 0;
            double worst = 0.0;
            std::size_t worstIndex = 0;
            for (int repeat = 0; repeat < kRepeats; ++repeat) {
                const std::vector<float> again = renderProgressively();
                CHECK_EQ(again.size(), reference.size());
                bool differs = false;
                for (std::size_t i = 0; i < again.size(); ++i) {
                    // Exact, not near. Two runs of the same arithmetic on the
                    // same inputs have no tolerance to be within: any
                    // difference at all is an ordering that was not fixed, and
                    // a tolerance here would re-create the blindness this
                    // exists to remove.
                    const double delta =
                        std::abs(double(again[i]) - double(reference[i]));
                    if (delta > 0.0) {
                        differs = true;
                        if (delta > worst) {
                            worst = delta;
                            worstIndex = i;
                        }
                    }
                }
                if (differs) {
                    ++differingRuns;
                }
            }

            std::printf("  determinism: %d of %d repeats differ from the first"
                        "; worst %.3e at component %zu\n",
                        differingRuns, kRepeats, worst, worstIndex);

            CHECK_EQ(differingRuns, 0);

            // The same again, with the scene *republished* between renders.
            //
            // Publishing rebuilds the acceleration structures, and a GPU
            // builder is under no obligation to produce the same tree
            // twice. A different tree should still give the same closest
            // hit -- the nearest intersection along a ray is unique,
            // whatever order a traversal finds it in -- so this asks
            // whether that holds in practice.
            //
            // It is the discriminator the loop above cannot be: that one
            // never rebuilds anything, so it cannot tell "the renderer is
            // not reproducible" from "the structure it traverses is not".
            // Across processes a real scene *is* irreproducible -- three
            // runs of the chess set give three different films, worst
            // pixel 1.22 -- and the scene store's ordering and the
            // generated MaterialX are both already ruled out, so what is
            // rebuilt per process is what is left to suspect.
            int rebuildDiffering = 0;
            double rebuildWorst = 0.0;
            for (int repeat = 0; repeat < kRepeats; ++repeat) {
                tracer.SetScene(scene, {materials[0], materials[1]});
                const std::vector<float> again = renderProgressively();
                CHECK_EQ(again.size(), reference.size());
                bool differs = false;
                for (std::size_t i = 0; i < again.size(); ++i) {
                    const double delta =
                        std::abs(double(again[i]) - double(reference[i]));
                    if (delta > 0.0) {
                        differs = true;
                        rebuildWorst = std::max(rebuildWorst, delta);
                    }
                }
                if (differs) {
                    ++rebuildDiffering;
                }
            }

            std::printf("  determinism across a scene rebuild: %d of %d "
                        "differ; worst %.3e\n",
                        rebuildDiffering, kRepeats, rebuildWorst);

            CHECK_EQ(rebuildDiffering, 0);
        }

        // --- An instance transform is the same as baking it ------------------
        //
        // The same surface in the same place in the world, expressed two ways:
        // a tilted quad reached through an instance transform, and a quad whose
        // vertices and normals were tilted on the host and instanced with the
        // identity. Both describe identical world geometry, so they must shade
        // identically.
        //
        // This is what catches a transform used where its transpose belongs.
        // A wrong basis still produces a picture -- the surface is in the right
        // place, because positions come from the acceleration structure -- and
        // only the shading is off, by an amount that looks like a lighting
        // choice until it is compared against the same surface built the other
        // way.
        if (Selected("An instance transform is the same as baking it")) {
            const float angle = 0.6f;   // radians about Y
            const float c = std::cos(angle);
            const float s = std::sin(angle);

            Transform3x4 rotation;
            rotation.m[0] = c;  rotation.m[2] = s;
            rotation.m[8] = -s; rotation.m[10] = c;

            MeshPrototype baked = MakeQuad();
            for (std::size_t i = 0; i < baked.positions.size(); i += 3) {
                const float x = baked.positions[i];
                const float z = baked.positions[i + 2];
                baked.positions.Mutable()[i] = c * x + s * z;
                baked.positions.Mutable()[i + 2] = -s * x + c * z;

                const float nx = baked.normals[i];
                const float nz = baked.normals[i + 2];
                baked.normals.Mutable()[i] = c * nx + s * nz;
                baked.normals.Mutable()[i + 2] = -s * nx + c * nz;
            }

            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.prototypes.push_back(baked);
            scene.instances.push_back({0, rotation, 0, true});
            tracer.SetScene(scene, materials);
            const std::vector<float> transformed =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);

            Scene bakedScene;
            bakedScene.prototypes.push_back(MakeQuad());
            bakedScene.prototypes.push_back(baked);
            bakedScene.instances.push_back({1, Transform3x4{}, 0, true});
            tracer.SetScene(bakedScene, materials);
            const std::vector<float> onHost =
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);

            SavePpm(transformed, "tilted-by-transform");
            SavePpm(onHost, "tilted-on-host");

            const Pixel byTransform = At(transformed, 0.5f, 0.5f);
            const Pixel byHost = At(onHost, 0.5f, 0.5f);
            std::printf("  tilted by transform %.4f %.4f %.4f, on host "
                        "%.4f %.4f %.4f\n",
                        byTransform.r, byTransform.g, byTransform.b, byHost.r,
                        byHost.g, byHost.b);

            CHECK(Luminance(byHost) > 0.0f);
            // Compared in proportion, not in absolute radiance: the two renders
            // agree analytically but are separate Monte Carlo estimates, and a
            // fixed tolerance silently becomes a tighter one every time the
            // scene gets brighter. What this has to separate is a few per cent
            // of sampling noise from the defect it was written for, which put
            // these two at 0.20 against 0.55.
            const float tiltedLuminance = Luminance(byTransform);
            const float bakedLuminance = Luminance(byHost);
            CHECK(std::abs(tiltedLuminance - bakedLuminance) <=
                  0.04f * std::max(tiltedLuminance, bakedLuminance));
        }

        // --- MaterialX space transforms use the placement and the camera ------
        //
        // `transformpoint`, `transformvector` and `transformnormal` between
        // object and world read the hit's instance transform. A material cannot
        // see that matrix any other way, so a transform that never receives it
        // compiles, renders, and returns its input unchanged; on an instance
        // placed with the identity -- every other test here -- that is even
        // the right answer. Camera space, which MaterialX does not define, is
        // USD's: right handed, looking down -Z, as `cameraToWorld` says.
        //
        // Each probe is placed so that the identity lands on the other side of
        // its threshold from the true answer, and the albedo says which side:
        // red right, green wrong. Read in a furnace, so the pixel is the albedo.
        if (Selected("MaterialX space transforms use the placement and the camera")) {
            PathSettings furnace;
            furnace.lightGeometry = true;
            furnace.samplesPerPixel = 16;
            furnace.maxBounces = 2;
            for (int i = 0; i < 3; ++i) {
                furnace.environmentColor[i] = 1.0f;
                furnace.sunRadiance[i] = 0.0f;
            }

            const float angle = 0.6f;   // radians about Y
            Transform3x4 rotation;
            rotation.m[0] = std::cos(angle);   rotation.m[2] = std::sin(angle);
            rotation.m[8] = -std::sin(angle);  rotation.m[10] = std::cos(angle);

            // LookDownZ(4), rolled a quarter turn about its view axis: camera
            // x is world +Y and camera y world -X, so a direction differs
            // between the two spaces as well as a point.
            RenderCamera rolled = LookDownZ(4.0f);
            rolled.cameraToWorld[0] = 0.0f;  rolled.cameraToWorld[1] = 1.0f;
            rolled.cameraToWorld[4] = -1.0f; rolled.cameraToWorld[5] = 0.0f;

            const Transform3x4 back = Transform(1.0f, 1.0f, 1.0f, 0.0f, 0.0f, -1.0f);
            struct Case {
                const char* name;
                SpaceProbe probe;
                Transform3x4 placement;
                RenderCamera camera;
            };
            const Case cases[] = {
                // A point on a quad moved back to z = -1: -1 in world, 0 in
                // object space.
                {"space-point-object-to-world",
                 {"transformpoint", "object", "world", "position", "object",
                  mx::Vector3(0.0f), 2, -0.5f, false},
                 back, LookDownZ(4.0f)},
                {"space-point-world-to-object",
                 {"transformpoint", "world", "object", "position", "world",
                  mx::Vector3(0.0f), 2, -0.5f, true},
                 back, LookDownZ(4.0f)},
                // A direction on a quad stretched twice in x: object x 1 is
                // world x 2.
                {"space-vector-object-to-world",
                 {"transformvector", "object", "world", "", "",
                  mx::Vector3(1.0f, 0.0f, 0.0f), 0, 1.5f, true},
                 Transform(2.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f), LookDownZ(4.0f)},
                // The quad's normal, +Z in object space, turned about Y: its
                // world x is sin(0.6) = 0.56.
                {"space-normal-object-to-world",
                 {"transformnormal", "object", "world", "normal", "object",
                  mx::Vector3(0.0f), 0, 0.3f, true},
                 rotation, LookDownZ(4.0f)},
                // The same quad seen from z = 4: five units ahead of the camera,
                // so camera z is -5, from world space and from object space.
                {"space-point-world-to-camera",
                 {"transformpoint", "world", "camera", "position", "world",
                  mx::Vector3(0.0f), 2, -4.5f, false},
                 back, LookDownZ(4.0f)},
                {"space-point-object-to-camera",
                 {"transformpoint", "object", "camera", "position", "object",
                  mx::Vector3(0.0f), 2, -4.5f, false},
                 back, LookDownZ(4.0f)},
                // And back: the point five units ahead of the camera is the
                // quad's own origin.
                {"space-point-camera-to-object",
                 {"transformpoint", "camera", "object", "", "",
                  mx::Vector3(0.0f, 0.0f, -5.0f), 2, -0.5f, true},
                 back, LookDownZ(4.0f)},
                // Directions under the rolled camera: world +X is camera -Y,
                // and a camera +X normal is world +Y.
                {"space-vector-world-to-camera",
                 {"transformvector", "world", "camera", "", "",
                  mx::Vector3(1.0f, 0.0f, 0.0f), 1, -0.5f, false},
                 Transform3x4{}, rolled},
                {"space-normal-camera-to-world",
                 {"transformnormal", "camera", "world", "", "",
                  mx::Vector3(1.0f, 0.0f, 0.0f), 1, 0.5f, true},
                 Transform3x4{}, rolled},
            };

            for (const Case& entry : cases) {
                const CompiledMaterial probe = MakeSpaceProbeMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(), entry.probe,
                    entry.name);
                CHECK(!probe.spirv.empty());
                if (probe.spirv.empty()) {
                    continue;
                }

                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, entry.placement, 0, true});
                tracer.SetScene(scene, {probe});
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, entry.camera, furnace);
                SavePpm(image, entry.name);

                const Pixel centre = Window(image, 0.5f, 0.5f, 6);
                std::printf("  %s: %.4f %.4f %.4f (red right, green wrong)\n",
                            entry.name, centre.r, centre.g, centre.b);
                CHECK(centre.r > centre.g * 4.0f);
            }
        }

        // --- A camera inside a closed transmissive body is in its medium ----
        //
        // A path learns it is in a medium by refracting into one, which a
        // camera ray that starts inside never does: it saw the water clear up
        // to the surface, and the surface from below as glass seen from the
        // air (docs/camera-medium.md). Each case puts the eye at the centre of
        // the cube [-2, 2]^3 in a white furnace.
        //
        // Total internal reflection is the sharp instrument. Looking along
        // (1, 1, 1), every wall is met at 54.7 degrees from its normal, past
        // water's critical angle of 48.8, and a cube's walls keep those angles
        // under reflection: a camera that knows it is in the water sees a ray
        // that can never leave, and reads black; one that does not sees the
        // walls as air-side glass and the furnace through them.
        if (Selected("A camera inside a closed transmissive body is in its medium")) {
            PathSettings furnace;
            furnace.lightGeometry = true;
            furnace.samplesPerPixel = 16;
            furnace.maxBounces = 8;
            for (int i = 0; i < 3; ++i) {
                furnace.environmentColor[i] = 1.0f;
                furnace.sunRadiance[i] = 0.0f;
            }
            const float eye[3] = {0.0f, 0.0f, 0.0f};
            const float diagonal[3] = {1.0f, 1.0f, 1.0f};
            const float alongX[3] = {1.0f, 0.0f, 0.0f};
            // Narrow, so the whole read window is within a degree of the axis.
            const RenderCamera trapped = LookAlong(eye, diagonal, 0.05f);
            const RenderCamera straight = LookAlong(eye, alongX, 0.05f);
            const Transform3x4 cube = Transform(2.0f, 2.0f, 2.0f, 0.0f, 0.0f, 0.0f);

            const CompiledMaterial water = MakeScatteringMedium(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                0.0f, "camera medium clear water", 1.33f);
            // ln(4) / 2 per unit, so the two units from the eye to the wall
            // transmit exactly a quarter.
            const float sigma = float(std::log(4.0) / 2.0);
            const CompiledMaterial murky = MakeScatteringMedium(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Vector3(sigma, sigma, sigma), mx::Vector3(0.0f, 0.0f, 0.0f),
                0.0f, "camera medium absorbing water", 1.33f);
            CHECK(!water.spirv.empty() && !murky.spirv.empty());
            if (!water.spirv.empty() && !murky.spirv.empty()) {
                const auto render = [&](const std::vector<MeshPrototype>& pieces,
                                        const CompiledMaterial& material,
                                        const RenderCamera& camera,
                                        const char* name) {
                    Scene scene;
                    for (std::size_t i = 0; i < pieces.size(); ++i) {
                        scene.prototypes.push_back(pieces[i]);
                        scene.instances.push_back(
                            {static_cast<std::uint32_t>(i), cube, 0, true});
                    }
                    tracer.SetScene(scene, {material});
                    const std::vector<float> image =
                        tracer.Render(kWidth, kHeight, camera, furnace);
                    SavePpm(image, name);
                    const double value = Luminance(Window(image, 0.5f, 0.5f, 4));
                    std::printf("  %s: %.4f\n", name, value);
                    return value;
                };

                const MeshPrototype box = MakeBoxFaces(0x3Fu, "box");
                const MeshPrototype hull = MakeBoxFaces(0x3Fu & ~0x04u, "hull");
                const MeshPrototype lid = MakeBoxFaces(0x04u, "lid");

                // One closed mesh: inside, so the diagonal is trapped.
                const double closed = render({box}, water, trapped,
                                             "camera-medium-closed");
                CHECK(closed < 0.05);
                // The same body as a lid and a hull, two placements of two
                // meshes sharing a material: the shape a tiled ocean surface
                // closed by a skirt and a floor has, and inside it just the same.
                const double pieces = render({hull, lid}, water, trapped,
                                             "camera-medium-pieces");
                CHECK(pieces < 0.05);
                // The lid alone encloses nothing. Met from behind on the way up
                // and not at all on the way down, it must not be read as water
                // around the camera, and the diagonal leaves through it.
                const double sheet = render({lid}, water, trapped,
                                            "camera-medium-open-sheet");
                CHECK(sheet > 0.5);

                // Absorption between the eye and the first surface. Straight
                // out through the +X wall, two units of water at a quarter per
                // two units: the murky box reads a quarter of the clear one.
                const double clear = render({box}, water, straight,
                                            "camera-medium-clear");
                const double dimmed = render({box}, murky, straight,
                                             "camera-medium-absorbing");
                const double ratio = clear > 0.0 ? dimmed / clear : 0.0;
                std::printf("  camera in absorbing water: ratio %.4f (closed "
                            "form 0.25)\n", ratio);
                CHECK(clear > 0.5);
                CHECK_NEAR(ratio, 0.25, 0.02);

                // --- Radiance across the interface ---------------------------
                //
                // Radiance over n^2 is what refraction keeps, so the furnace
                // of 1 outside is n^2 inside: the closed form for a clear body
                // in equilibrium with it, whatever its walls reflect.
                const double n2 = 1.33 * 1.33;
                std::printf("  furnace seen from in the water: %.4f (closed "
                            "form %.4f)\n", clear, n2);
                CHECK_NEAR(clear, n2, 0.02 * n2);

                RenderSettings dark = furnace;
                dark.samplesPerPixel = 256;
                for (int i = 0; i < 3; ++i) {
                    dark.environmentColor[i] = 0.0f;
                }
                // The unit quad turned to face -X, half size, at x = 1.
                Transform3x4 facing;
                facing.m[0] = 0.0f;  facing.m[2] = -0.5f;  facing.m[3] = 1.0f;
                facing.m[5] = 0.5f;
                facing.m[8] = 0.5f;  facing.m[10] = 0.0f;
                const float away[3] = {-4.0f, 0.0f, 0.0f};
                const RenderCamera outside = LookAlong(away, alongX, 0.02f);

                const auto renderWith = [&](const CompiledMaterial* body,
                                            const CompiledMaterial* card,
                                            const Light* lamp,
                                            const RenderCamera& camera,
                                            const RenderSettings& with,
                                            const char* name) {
                    Scene scene;
                    std::vector<CompiledMaterial> used;
                    const auto place = [&](const MeshPrototype& mesh,
                                           const Transform3x4& at,
                                           const CompiledMaterial& material) {
                        const auto id = static_cast<std::uint32_t>(used.size());
                        scene.prototypes.push_back(mesh);
                        scene.instances.push_back({id, at, id, true});
                        used.push_back(material);
                    };
                    if (body) place(box, cube, *body);
                    if (card) place(MakeQuad(), facing, *card);
                    if (lamp) scene.lights.push_back(*lamp);
                    tracer.SetScene(scene, used);
                    const double value = Luminance(Window(
                        tracer.Render(kWidth, kHeight, camera, with), 0.5f, 0.5f, 8));
                    std::printf("  %s: %.4f\n", name, value);
                    return value;
                };

                // An emitter in the water. Seen from in it, its own radiance;
                // seen from the air, that over n^2 and through one interface.
                const CompiledMaterial glow = MakeEmitter(
                    libraries, compiler, tracer.ShadeKernelSource(), 1.0f,
                    "camera medium emitter");
                CHECK(!glow.spirv.empty());
                const double inAir = renderWith(nullptr, &glow, nullptr, straight,
                                                dark, "emitter in air");
                const double fromWater = renderWith(&water, &glow, nullptr, straight,
                                                    dark, "emitter and eye in water");
                const double fromAir = renderWith(&water, &glow, nullptr, outside,
                                                  dark, "emitter in water, eye in air");
                const double f0 = (0.33 / 2.33) * (0.33 / 2.33);
                CHECK(inAir > 0.5);
                CHECK_NEAR(fromWater / inAir, 1.0, 0.01);
                CHECK_NEAR(fromAir / inAir, (1.0 - f0) / n2, 0.01);

                // A lamp in the water lighting a card in it, seen from in it:
                // one medium throughout, so its index changes nothing. Dense
                // enough that nothing returns from the walls, which do differ.
                const CompiledMaterial white = MakeDiffuseMaterial(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Color3(0.8f, 0.8f, 0.8f), "camera medium card");
                const CompiledMaterial dense = MakeScatteringMedium(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Vector3(2.0f, 2.0f, 2.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                    0.0f, "camera medium dense water", 1.33f);
                const CompiledMaterial denseMatched = MakeScatteringMedium(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Vector3(2.0f, 2.0f, 2.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                    0.0f, "camera medium dense air", 1.0001f);
                Light lamp;
                lamp.type = static_cast<std::uint32_t>(LightType::Rect);
                lamp.position[0] = -1.0f;
                lamp.direction[0] = 1.0f;
                lamp.direction[1] = lamp.direction[2] = 0.0f;
                lamp.uAxis[0] = 0.0f;
                lamp.uAxis[1] = 0.5f;
                lamp.vAxis[1] = 0.0f;
                lamp.vAxis[2] = 0.5f;
                lamp.area = 1.0f;
                for (float& channel : lamp.radiance) {
                    channel = 1000.0f;
                }
                const double lit = renderWith(&dense, &white, &lamp, straight, dark,
                                              "lamp, card and eye in water");
                const double matched = renderWith(&denseMatched, &white, &lamp,
                                                  straight, dark,
                                                  "the same at index one");
                CHECK(matched > 0.0);
                CHECK_NEAR(lit / matched, 1.0, 0.03);

                // A lamp behind a rough interface, which a shadow ray and a
                // scattered ray both reach. With its geometry hidden only the
                // shadow ray does, and must carry the same light alone.
                const CompiledMaterial frosted = MakeScatteringMedium(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                    0.0f, "camera medium rough water", 1.33f, 0.2f);
                lamp.position[0] = 1.0f;
                lamp.direction[0] = -1.0f;
                for (float& channel : lamp.radiance) {
                    channel = 1.0f;
                }
                RenderSettings hidden = dark;
                dark.samplesPerPixel = hidden.samplesPerPixel = 1024;
                hidden.lightGeometry = false;
                const double both = renderWith(&frosted, nullptr, &lamp, outside,
                                               dark, "lamp in rough water, both ways");
                const double shadowOnly =
                    renderWith(&frosted, nullptr, &lamp, outside, hidden,
                               "lamp in rough water, shadow rays only");
                CHECK(both > 0.0);
                CHECK_NEAR(shadowOnly / both, 1.0, 0.03);
            }
        }

        // --- A water surface across the near plane ---------------------------
        //
        // Rays that start on the near plane (RenderSettings::cameraNearClip),
        // each in the medium its own point of the plane is in. The eye looks
        // level along -Z with the plane one unit ahead, spanning 0.05 either
        // side of it, and a box of absorbing water has its top 0.005
        // below the eye, or above it: either way the top crosses the plane, and
        // the lower part of the frame is under water.
        //
        // The furnace of 1 reads 1 in the air part. In the water it reads 1 too
        // where the water is clear, the plane being glass with air behind it,
        // and exp(-sigma d) through the d from the *plane* to the far wall
        // where it absorbs. Taken from the eye it would be a unit more.
        if (Selected("A water surface across the near plane")) {
            const float sigma = 0.3f;
            const float farWall = 3.0f;   // from the near plane
            const CompiledMaterial clearWater = MakeScatteringMedium(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                0.0f, "near plane clear water", 1.33f);
            const CompiledMaterial absorbingWater = MakeScatteringMedium(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Vector3(sigma, sigma, sigma), mx::Vector3(0.0f, 0.0f, 0.0f),
                0.0f, "near plane absorbing water", 1.33f);
            const CompiledMaterial wall = MakeDiffuseMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Color3(0.1f, 0.1f, 0.1f), "near plane wall");
            CHECK(!clearWater.spirv.empty() && !absorbingWater.spirv.empty() &&
                  !wall.spirv.empty());

            PathSettings split;
            split.samplesPerPixel = 64;
            split.maxBounces = 8;
            split.cameraNearClip = true;
            for (int i = 0; i < 3; ++i) {
                split.environmentColor[i] = 1.0f;
                split.sunRadiance[i] = 0.0f;
            }
            // The eye at the origin, the near plane at z = -1.
            RenderCamera camera = LookDownZWithClip(0.0f, 1.0f, 100.0f);
            {
                const float narrow = 0.05f;
                camera.tanHalfFov = narrow;
                camera.worldToClip[0] = 1.0f / (narrow * camera.aspect);
                camera.worldToClip[5] = 1.0f / narrow;
            }

            // Upper and lower quarter lines of the frame, both well clear of
            // the water line at a tenth of the half height from the middle.
            struct Halves { double air; double water; };
            const auto render = [&](const CompiledMaterial& medium, float top,
                                    const RenderSettings& settings,
                                    bool wallInFront, const char* name) {
                Scene scene;
                scene.prototypes.push_back(MakeBoxFaces(0x3Fu, "water"));
                scene.prototypes.push_back(MakeQuad());
                // MakeBoxFaces spans -1 to 1: ten units deep, six wide, and
                // from two behind the eye to the far wall.
                const float back = -1.0f - farWall;
                scene.instances.push_back(
                    {0, Transform(6.0f, 5.0f, 0.5f * (2.0f - back), 0.0f,
                                  top - 5.0f, 0.5f * (2.0f + back)),
                     0, true});
                if (wallInFront) {
                    scene.instances.push_back(
                        {1, Transform(1.0f, 1.0f, 1.0f, 0.0f, 0.0f, -0.5f), 1,
                         true});
                }
                tracer.SetScene(scene, {medium, wall});
                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, camera, settings);
                SavePpm(image, name);
                const Halves halves{Luminance(Window(image, 0.5f, 0.8f, 4)),
                                    Luminance(Window(image, 0.5f, 0.2f, 4))};
                std::printf("  %s: air %.4f, water %.4f\n", name, halves.air,
                            halves.water);
                return halves;
            };

            const double through = std::exp(-double(sigma) * farWall);
            for (const float top : {-0.005f, 0.005f}) {
                const bool eyeInWater = top > 0.0f;
                const Halves clear =
                    render(clearWater, top, split, false,
                           eyeInWater ? "near-plane-clear-eye-in"
                                      : "near-plane-clear-eye-out");
                CHECK(tracer.CameraInMedium());
                CHECK(tracer.CameraMediumCrossesNear());
                CHECK_NEAR(clear.air, 1.0, 0.02);
                CHECK_NEAR(clear.water, 1.0, 0.03);
                const Halves murky =
                    render(absorbingWater, top, split, false,
                           eyeInWater ? "near-plane-murky-eye-in"
                                      : "near-plane-murky-eye-out");
                CHECK_NEAR(murky.air, 1.0, 0.02);
                CHECK_NEAR(murky.water / clear.water, through, 0.02);
            }

            // A wall half way to the plane is not seen, and with the setting
            // off it is all that is. It must not hide the water either: the
            // plane is past it, so it encloses nothing.
            const Halves clipped = render(absorbingWater, -0.005f, split, true,
                                          "near-plane-clips-a-wall");
            CHECK_NEAR(clipped.air, 1.0, 0.02);
            CHECK_NEAR(clipped.water, through, 0.03);
            RenderSettings whole = split;
            whole.cameraNearClip = false;
            const Halves seen = render(absorbingWater, -0.005f, whole, true,
                                       "near-plane-off");
            CHECK(seen.air < 0.5);
            CHECK(!tracer.CameraMediumCrossesNear());
        }

        // --- The meniscus on the near plane ----------------------------------
        //
        // RenderSettings::meniscusHeight, with the same level eye and the near
        // plane one unit ahead, in front of water that lets nothing through. A
        // level ray inside the rim meets a surface leaning by psi at an
        // incidence of 90 - psi, so where psi is under asin(cos critical), 41.2
        // degrees for 1.33, it is totally reflected down into the water and
        // the pixel is black. The rim leans by psi at a height of
        // 2 a sin(psi / 2), against 2 a sin(45 - contact / 2) at the glass:
        // the lower half of it is black at a contact angle of 0, and all of it
        // at 60. Above it nothing changes, and in clear water in a furnace no
        // light is lost but what goes back through the glass.
        if (Selected("The meniscus on the near plane")) {
            const float rise = 0.02f;
            const CompiledMaterial blackWater = MakeScatteringMedium(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Vector3(8.0f, 8.0f, 8.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                0.0f, "meniscus black water", 1.33f);
            const CompiledMaterial clearWater = MakeScatteringMedium(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Vector3(0.0f, 0.0f, 0.0f), mx::Vector3(0.0f, 0.0f, 0.0f),
                0.0f, "meniscus clear water", 1.33f);
            CHECK(!blackWater.spirv.empty() && !clearWater.spirv.empty());

            PathSettings settings;
            settings.samplesPerPixel = 64;
            settings.maxBounces = 8;
            for (int i = 0; i < 3; ++i) {
                settings.environmentColor[i] = 1.0f;
                settings.sunRadiance[i] = 0.0f;
            }
            const float half = 0.05f;   // of the near plane's height
            RenderCamera camera = LookDownZWithClip(0.0f, 1.0f, 100.0f);
            camera.tanHalfFov = half;
            camera.worldToClip[0] = 1.0f / (half * camera.aspect);
            camera.worldToClip[5] = 1.0f / half;

            // The mean over the rows from `low` to `high` rises above the line.
            const auto render = [&](const CompiledMaterial& medium, float top,
                                    float height, float contact, const char* name) {
                Scene scene;
                scene.prototypes.push_back(MakeBoxFaces(0x3Fu, "water"));
                scene.instances.push_back(
                    {0, Transform(6.0f, 5.0f, 3.0f, 0.0f, top - 5.0f, -1.0f), 0,
                     true});
                tracer.SetScene(scene, {medium});
                settings.meniscusHeight = height;
                settings.meniscusContactAngle = contact;
                std::vector<float> image =
                    tracer.Render(kWidth, kHeight, camera, settings);
                SavePpm(image, name);
                return image;
            };
            const auto rows = [&](const std::vector<float>& image, float top,
                                  float low, float high) {
                double sum = 0.0;
                int count = 0;
                for (int row = 0; row < 128; ++row) {
                    const float v = (float(row) + 0.5f) / 128.0f;
                    const float z = ((2.0f * v - 1.0f) * half - top) / rise;
                    if (z >= low && z <= high) {
                        sum += Luminance(Window(image, 0.5f, float(row) / 127.0f, 0));
                        sum += Luminance(Window(image, 0.3f, float(row) / 127.0f, 0));
                        sum += Luminance(Window(image, 0.7f, float(row) / 127.0f, 0));
                        count += 3;
                    }
                }
                CHECK(count > 0);
                return count > 0 ? sum / count : 0.0;
            };
            for (const float top : {-0.005f, 0.005f}) {
                const bool eyeIn = top > 0.0f;
                const auto off = render(blackWater, top, 0.0f, 0.0f,
                                        eyeIn ? "meniscus-off-eye-in" : "meniscus-off");
                CHECK_NEAR(rows(off, top, 0.1f, 1.5f), 1.0, 0.03);
                const auto clean = render(blackWater, top, rise, 0.0f,
                                          eyeIn ? "meniscus-clean-eye-in" : "meniscus-clean");
                std::printf("  meniscus, eye %s: below %.4f, lower half %.4f, "
                            "upper half %.4f, above %.4f\n",
                            eyeIn ? "in" : "out", rows(clean, top, -1.0f, -0.1f),
                            rows(clean, top, 0.05f, 0.43f), rows(clean, top, 0.6f, 0.95f),
                            rows(clean, top, 1.05f, 1.5f));
                CHECK(rows(clean, top, -1.0f, -0.1f) < 0.02);
                CHECK(rows(clean, top, 0.05f, 0.43f) < 0.02);
                CHECK(rows(clean, top, 0.6f, 0.95f) > 0.1);
                CHECK(rows(clean, top, 0.6f, 0.95f) < 0.95);
                CHECK(rows(clean, top, 1.05f, 1.5f) == rows(off, top, 1.05f, 1.5f));
                const auto coated = render(blackWater, top, rise, 60.0f,
                                           eyeIn ? "meniscus-coated-eye-in"
                                                 : "meniscus-coated");
                CHECK(rows(coated, top, 0.05f, 0.92f) < 0.02);
                CHECK(rows(coated, top, 1.05f, 1.5f) == rows(off, top, 1.05f, 1.5f));
                const auto furnace = render(clearWater, top, rise, 0.0f,
                                            eyeIn ? "meniscus-furnace-eye-in"
                                                  : "meniscus-furnace");
                std::printf("  meniscus in a furnace: %.4f\n",
                            rows(furnace, top, -0.03f, 1.0f));
                // The line itself is one of these rows.
                CHECK_NEAR(rows(furnace, top, -0.03f, 1.0f), 1.0, 0.03);
                CHECK_NEAR(rows(furnace, top, -0.03f, 0.05f), 1.0, 0.08);
                CHECK_NEAR(rows(furnace, top, -1.0f, -0.1f), 1.0, 0.03);

                // A ray sent back through the glass sees nothing, and names
                // nothing either. It went on to what is behind the camera, and
                // a click on the rim picked that. What is behind has a name and
                // no depth, which nothing in front of the far plane has. One
                // sample, so that a black pixel is one such ray, in water that
                // loses no light but what is still inside at the last bounce.
                Scene behind;
                behind.prototypes.push_back(MakeBoxFaces(0x3Fu, "water"));
                behind.prototypes.push_back(MakeQuad());
                behind.instances.push_back(
                    {0, Transform(6.0f, 5.0f, 3.0f, 0.0f, top - 5.0f, -1.0f), 0,
                     true});
                behind.instances.push_back(
                    {1, Transform(50.0f, 50.0f, 1.0f, 0.0f, 0.0f, 4.0f), 0, true});
                behind.instances[0].pickId = 3;
                behind.instances[1].pickId = 7;
                tracer.SetScene(behind, {clearWater});
                FrameDescription one;
                one.width = kWidth;
                one.height = kHeight;
                one.camera = camera;
                one.settings = settings;
                one.settings.samplesPerPixel = 1;
                one.settings.meniscusHeight = rise;
                one.settings.meniscusContactAngle = 0.0f;
                one.settings.maxBounces = 32;
                const FrameResult frame = tracer.EndFrame(tracer.BeginFrame(one));
                int swallowed = 0;
                int named = 0;
                for (std::size_t i = 0; i < frame.pick.size() / 2; ++i) {
                    const bool black = frame.image[4 * i + 1] == 0.0f;
                    const bool picked = frame.pick[2 * i] != -1;
                    swallowed += black && !(picked && frame.depth[i] < 1.0f) ? 1 : 0;
                    named += picked && !(frame.depth[i] < 1.0f) ? 1 : 0;
                }
                std::printf("  meniscus: %d rays back through the glass, %d "
                            "pixels naming what is behind the camera\n",
                            swallowed, named);
                CHECK(swallowed > 0);
                CHECK_EQ(frame.depth.size(), frame.pick.size() / 2);
                CHECK_EQ(named, 0);
            }
        }

        // --- Caustics --------------------------------------------------------
        //
        // A sun over a pool: a grey floor half way down a box of water with an
        // index of 1.33, seen from straight above. No camera path finds that sun
        // through the surface, so all of this light is photons
        // (docs/caustics.md).
        if (Selected("Caustics")) {
            const CompiledMaterial grey = MakeDiffuseMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                mx::Color3(0.5f, 0.5f, 0.5f), "caustic floor");
            const auto water = [&](float absorption, float scattering,
                                   const char* name) {
                return MakeScatteringMedium(
                    libraries, compiler, tracer.ShadeKernelSource(),
                    mx::Vector3(absorption, absorption, absorption),
                    mx::Vector3(scattering, scattering, scattering), 0.6f, name,
                    1.33f);
            };
            const CompiledMaterial clear = water(0.0f, 0.0f, "caustic clear");
            const CompiledMaterial absorbing = water(0.4f, 0.0f, "caustic absorbing");
            const CompiledMaterial murky = water(0.1f, 0.6f, "caustic murky");
            CHECK(!grey.spirv.empty() && !clear.spirv.empty() &&
                  !absorbing.spirv.empty() && !murky.spirv.empty());

            constexpr double kPi = 3.14159265358979;
            RenderSettings settings;
            settings.samplesPerPixel = 64;
            for (int i = 0; i < 3; ++i) {
                settings.environmentColor[i] = 0.0f;
                settings.sunRadiance[i] = 0.0f;
            }
            // The floor at z = 0, the water from -1 to 1, the sun `tilt` off
            // the vertical and delivering `pi` across its own beam.
            float horizon = 0.0f;
            const auto pool = [&](const CompiledMaterial& medium, double tilt,
                                  float angularRadius) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(MakeBoxFaces(0x3Fu, "pool"));
                scene.instances.push_back(
                    {0, Transform(5.0f, 5.0f, 1.0f, 0.0f, 0.0f, 0.0f), 0, true});
                scene.instances.push_back(
                    {1, Transform(6.0f, 6.0f, 1.0f, 0.0f, 0.0f, 0.0f), 1, true});
                if (horizon > 0.0f) {
                    scene.instances.push_back(
                        {0, Transform(horizon, horizon, 1.0f, 0.0f, 0.0f, -3.0f), 0,
                         true});
                }
                Light sun;
                sun.type = static_cast<std::uint32_t>(LightType::Distant);
                sun.direction[0] = static_cast<float>(-std::sin(tilt));
                sun.direction[1] = 0.0f;
                sun.direction[2] = static_cast<float>(-std::cos(tilt));
                sun.angularRadius = angularRadius;
                const double solidAngle = 2.0 * kPi * (1.0 - std::cos(angularRadius));
                for (float& channel : sun.radiance) {
                    channel = static_cast<float>(kPi / solidAngle);
                }
                sun.visibleGeometry = 1;
                scene.lights.push_back(sun);
                tracer.SetScene(scene, {grey, medium});
            };
            // Windows on the side away from the sun, whose reflection in the
            // surface is no caustic.
            const std::vector<float> across = {0.15f, 0.3f};
            const std::vector<float> down = {0.2f, 0.35f, 0.5f, 0.65f, 0.8f};
            const auto render = [&](const char* name) {
                std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
                SavePpm(image, name);
                return image;
            };
            // The mean over the windows of what is seen, or of its ratio to a
            // value given for each one's line of sight.
            const auto mean = [&](const std::vector<float>& image,
                                  const std::function<double(double)>& expected) {
                double sum = 0.0;
                for (const float x : across) {
                    for (const float y : down) {
                        const double tangent =
                            0.5 * std::hypot(2.0 * x - 1.0, 2.0 * y - 1.0);
                        sum += Luminance(Window(image, x, y, 5)) /
                               expected(std::sin(std::atan(tangent)));
                    }
                }
                return sum / static_cast<double>(across.size() * down.size());
            };
            const auto one = [](double) { return 1.0; };
            const auto refracted = [](double sine) {
                return std::sqrt(1.0 - sine * sine / (1.33 * 1.33));
            };
            const auto through = [&](double sine) {
                // One minus Fresnel's reflectance, from air into the water.
                const double c = std::sqrt(1.0 - sine * sine);
                const double t = refracted(sine);
                const double s = (c - 1.33 * t) / (c + 1.33 * t);
                const double p = (1.33 * c - t) / (1.33 * c + t);
                return 1.0 - 0.5 * (s * s + p * p);
            };

            // Two bounces: the surface and the floor, and nothing the floor
            // sends back up. The beam carries pi cos(tilt) T to it, over an area
            // the surface does not change, and the camera reads rho / pi of
            // that, over n^2 and less its own crossing.
            settings.maxBounces = 2;
            for (const double tilt : {0.0, 0.7}) {
                const double sine = std::sin(tilt);
                for (const bool absorbs : {false, true}) {
                    const auto expected = [&](double view) {
                        const double way =
                            1.0 / refracted(sine) + 1.0 / refracted(view);
                        return 0.5 * std::cos(tilt) * through(sine) *
                               through(view) / (1.33 * 1.33) *
                               (absorbs ? std::exp(-0.4 * way) : 1.0);
                    };
                    pool(absorbs ? absorbing : clear, tilt, 0.005f);
                    const double ratio = mean(
                        render(absorbs ? "caustic-absorbing" : "caustic-clear"),
                        expected);
                    std::printf("  caustics in %s water, the sun %.1f off vertical: "
                                "%.4f of expected (%u photons)\n",
                                absorbs ? "absorbing" : "clear", tilt, ratio,
                                tracer.CausticPhotonsStored());
                    CHECK(tracer.CausticPhotonsStored() > 0u);
                    CHECK_NEAR(ratio, 1.0, 0.02);
                }
            }

            // The same pool on ground that goes on to the horizon. A grid spread
            // evenly over that would have the whole pool in one cell, and send it
            // a hundredth of the photons.
            {
                const std::uint32_t before = tracer.CausticPhotonsStored();
                horizon = 3000.0f;
                for (const double tilt : {0.0, 0.7}) {
                    const auto expected = [&](double view) {
                        return 0.5 * std::cos(tilt) * through(std::sin(tilt)) *
                               through(view) / (1.33 * 1.33);
                    };
                    pool(clear, tilt, 0.005f);
                    const double ratio = mean(render("caustic-horizon"), expected);
                    std::printf("  caustics with a horizon, the sun %.1f off vertical: "
                                "%.4f of expected (%u photons, %u without it)\n",
                                tilt, ratio, tracer.CausticPhotonsStored(), before);
                    CHECK(tracer.CausticPhotonsStored() > before / 3);
                    CHECK_NEAR(ratio, 1.0, 0.02);
                }
                horizon = 0.0f;
            }

            // Everything else has no closed form, but a wide enough sun can be
            // found by chance. With its disc in the scene the camera's paths
            // find it, slowly, and with photons the same paths leave it to
            // them: the two must agree, scattering in the water included.
            // Collected close by, because this picture is small and the reach
            // is in pixels: a sphere of them that leaves the water finds less.
            settings.maxBounces = 8;
            settings.causticRadius = 0.7f;
            for (const bool scatters : {false, true}) {
                pool(scatters ? murky : clear, 0.5, 0.35f);
                settings.lightGeometry = true;
                settings.caustics = false;
                settings.samplesPerPixel = 512;
                const double found = mean(
                    render(scatters ? "caustic-murky-paths" : "caustic-wide-paths"),
                    one);
                CHECK(tracer.CausticPhotonsStored() == 0u);
                settings.caustics = true;
                settings.samplesPerPixel = 48;
                const double sent = mean(render(scatters ? "caustic-murky-photons"
                                                         : "caustic-wide-photons"),
                                         one);
                settings.lightGeometry = false;
                const double hidden = mean(render("caustic-hidden"), one);
                std::printf("  a wide sun over %s water: %.4f by chance, %.4f by "
                            "photons, %.4f with its disc hidden\n",
                            scatters ? "murky" : "clear", found, sent, hidden);
                CHECK_NEAR(sent, found, (scatters ? 0.05 : 0.03) * found);
                CHECK_NEAR(hidden, sent, 0.02 * sent);
            }

            // A frame traced at a part of its size sends as many fewer photons
            // and gathers them from as much further away: as bright.
            {
                pool(clear, 0.0, 0.005f);
                settings.maxBounces = 2;
                settings.causticRadius = 1.5f;
                settings.samplesPerPixel = 16;
                hdclaude::FrameDescription frame;
                frame.width = kWidth;
                frame.height = kHeight;
                frame.camera = LookDownZ(6.0f);
                frame.settings = settings;
                const double whole =
                    mean(tracer.EndFrame(tracer.BeginFrame(frame)).image, one);
                const std::uint32_t sent = tracer.CausticPhotonsStored();
                frame.downsample = 2;
                const double part =
                    mean(tracer.EndFrame(tracer.BeginFrame(frame)).image, one);
                std::printf("  caustics at one pixel in 2: %.4f, and %.4f whole, of "
                            "%u photons and %u\n",
                            part, whole, tracer.CausticPhotonsStored(), sent);
                CHECK_NEAR(part, whole, 0.03 * whole);
                CHECK(tracer.CausticPhotonsStored() < sent / 2);
            }

            // A view with no caustic in it says nothing about the next one. A
            // camera that looks at the sky asks for no photons and gets none,
            // and what that call decided is not to be carried to a camera that
            // sees the pool: not for its first call, in one or in many, and not
            // for a viewport's first frame of it.
            {
                // The scene is published again each time, so that the sky is
                // the first thing it is seen from: photons a camera has once
                // asked for go on being sent when it turns away.
                pool(clear, 0.0, 0.005f);
                settings.maxBounces = 2;
                settings.causticRadius = 3.0f;
                settings.samplesPerPixel = 16;
                const double fresh = mean(render("caustic-fresh"), one);
                CHECK(fresh > 0.0);

                // Above the pool with its back to it.
                RenderCamera sky = LookDownZ(6.0f);
                sky.cameraToWorld[5] = -1.0f;
                sky.cameraToWorld[10] = -1.0f;
                const auto lookAway = [&]() {
                    pool(clear, 0.0, 0.005f);

                    tracer.Render(kWidth, kHeight, sky, settings);
                    CHECK(tracer.CausticPhotonsStored() == 0u);
                };

                lookAway();
                const double turned = mean(render("caustic-turned"), one);
                CHECK(tracer.CausticPhotonsStored() > 0u);

                lookAway();
                settings.samplesPerPixel = 1;
                std::vector<float> image;
                for (std::uint32_t call = 0; call < 16; ++call) {
                    settings.firstSample = call;
                    settings.resetAccumulation = call == 0;
                    image = tracer.Render(kWidth, kHeight, LookDownZ(6.0f), settings);
                }
                settings.firstSample = 0;
                settings.resetAccumulation = true;
                const double inCalls = mean(image, one);

                lookAway();
                hdclaude::FrameDescription frame;
                frame.width = kWidth;
                frame.height = kHeight;
                frame.camera = sky;
                frame.mode = hdclaude::RenderMode::Interactive;
                frame.settings = settings;
                tracer.EndFrame(tracer.BeginFrame(frame));
                frame.camera = LookDownZ(6.0f);
                tracer.EndFrame(tracer.BeginFrame(frame));
                CHECK(tracer.CausticPhotonsStored() > 0u);

                std::printf("  caustics after a view of the sky: %.4f, %.4f in "
                            "sixteen calls, against %.4f\n",
                            turned, inCalls, fresh);
                CHECK_NEAR(turned, fresh, 0.03 * fresh);
                CHECK_NEAR(inCalls, fresh, 0.03 * fresh);
                settings.maxBounces = 8;
                settings.causticRadius = 0.7f;
            }

            // Lamps. One small enough and far enough above the pool is a point,
            // and the floor under it has a closed form: a ring of directions
            // around the vertical lands in a ring on the floor, and what it
            // carries over that ring's area is what falls there. The floor reads
            // rho / pi of it, over n^2 and less the view's own crossing. It lies
            // half way down, one unit under the surface, and the lamp 7 above
            // that.
            const auto lampPool = [&](const CompiledMaterial& medium, LightType type,
                                      float size, float height, float cone) {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(MakeBoxFaces(0x3Fu, "pool"));
                scene.instances.push_back(
                    {0, Transform(5.0f, 5.0f, 1.0f, 0.0f, 0.0f, 0.0f), 0, true});
                scene.instances.push_back(
                    {1, Transform(6.0f, 6.0f, 1.0f, 0.0f, 0.0f, 0.0f), 1, true});
                Light lamp;
                lamp.type = static_cast<std::uint32_t>(type);
                // Beside the camera's axis, so that its mirror image in the
                // surface is out of the windows.
                lamp.position[0] = 0.0f;
                lamp.position[1] = 0.0f;
                lamp.position[2] = 1.0f + height;
                lamp.direction[0] = 0.0f;
                lamp.direction[1] = 0.0f;
                lamp.direction[2] = -1.0f;
                const float pi = static_cast<float>(kPi);
                // A unit of intensity straight down, whatever the shape: the
                // radiance over the area seen from below.
                float seen = pi * size * size;
                lamp.radius = size;
                lamp.area = seen;
                if (type == LightType::Sphere) {
                    lamp.area = 4.0f * seen;
                } else if (type == LightType::Rect) {
                    lamp.radius = 0.0f;
                    lamp.uAxis[0] = size;
                    lamp.vAxis[1] = size;
                    seen = lamp.area = 4.0f * size * size;
                } else if (type == LightType::Cylinder) {
                    lamp.uAxis[0] = size;
                    lamp.area = 2.0f * pi * size * 2.0f * size;
                    seen = 2.0f * size * 2.0f * size;
                }
                for (float& channel : lamp.radiance) {
                    channel = 49.0f / seen;
                }
                lamp.coneCosAngle = cone;
                lamp.visibleGeometry = 1;
                scene.lights.push_back(lamp);
                tracer.SetScene(scene, {grey, medium});
            };
            settings.caustics = true;
            settings.maxBounces = 2;
            settings.causticRadius = 1.5f;
            settings.samplesPerPixel = 64;
            struct Shape {
                LightType type;
                const char* name;
            };
            for (const Shape shape : {Shape{LightType::Sphere, "sphere"},
                                      Shape{LightType::Disk, "disk"},
                                      Shape{LightType::Rect, "rectangle"},
                                      Shape{LightType::Cylinder, "cylinder"}}) {
                for (const float cone : {-1.0f, 0.93f}) {
                    if (shape.type == LightType::Cylinder && cone > 0.0f) {
                        continue;
                    }
                    // Seen from the lamp's own axis, the floor's distance from
                    // it follows from the camera's line of sight.
                    const auto landing = [&](double sine, double height) {
                        const double inWater = sine / 1.33;
                        return height * sine / std::sqrt(1.0 - sine * sine) +
                               inWater / std::sqrt(1.0 - inWater * inWater);
                    };
                    const auto expected = [&](double view) {
                        const double at = landing(view, 5.0);
                        double low = 0.0;
                        double high = 0.9;
                        for (int i = 0; i < 60; ++i) {
                            const double middle = 0.5 * (low + high);
                            (landing(middle, 7.0) < at ? low : high) = middle;
                        }
                        const double sine = 0.5 * (low + high);
                        const double cosine = std::sqrt(1.0 - sine * sine);
                        // d(solid angle) over d(area), both over 2 pi.
                        const double step = 1.0e-5;
                        const double spread =
                            (landing(sine + step, 7.0) - landing(sine - step, 7.0)) /
                            (2.0 * step);
                        // A flat lamp's intensity falls as the cosine off its axis.
                        const bool flat = shape.type == LightType::Rect ||
                                          shape.type == LightType::Disk;
                        const double falling =
                            49.0 * (flat ? cosine : 1.0) * (sine / cosine) /
                            (at * spread) * through(sine);
                        return 0.5 / kPi * falling * through(view) / (1.33 * 1.33);
                    };
                    lampPool(clear, shape.type, 0.02f, 7.0f, cone);
                    const double ratio = mean(render("caustic-lamp"), expected);
                    std::printf("  a small %s lamp over the pool%s: %.4f of expected "
                                "(%u photons)\n",
                                shape.name, cone > 0.0f ? ", in a cone" : "", ratio,
                                tracer.CausticPhotonsStored());
                    CHECK(tracer.CausticPhotonsStored() > 0u);
                    // A cylinder lies along x, so it is dimmer that way.
                    CHECK_NEAR(ratio, 1.0,
                               shape.type == LightType::Cylinder ? 0.06 : 0.025);
                }
            }

            // A large lamp near the water, which chance finds as well.
            settings.maxBounces = 8;
            settings.causticRadius = 0.7f;
            for (const bool scatters : {false, true}) {
                lampPool(scatters ? murky : clear, LightType::Disk, 0.8f, 1.5f, 0.5f);
                settings.lightGeometry = true;
                settings.causticLamps = false;
                settings.samplesPerPixel = 512;
                const double found = mean(render("caustic-lamp-paths"), one);
                CHECK(tracer.CausticPhotonsStored() == 0u);
                settings.causticLamps = true;
                settings.samplesPerPixel = 48;
                const double sent = mean(render("caustic-lamp-photons"), one);
                settings.lightGeometry = false;
                const double hidden = mean(render("caustic-lamp-hidden"), one);
                std::printf("  a wide lamp over %s water: %.4f by chance, %.4f by "
                            "photons, %.4f with its shape hidden\n",
                            scatters ? "murky" : "clear", found, sent, hidden);
                CHECK_NEAR(sent, found, (scatters ? 0.05 : 0.03) * found);
            }

            // With nothing smooth in the scene there is nothing for photons to
            // do, and they change nothing: not one bit.
            {
                Scene scene;
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back(
                    {0, Transform(5.0f, 5.0f, 1.0f, 0.0f, 0.0f, 0.0f), 0, true});
                Light sun;
                sun.type = static_cast<std::uint32_t>(LightType::Distant);
                sun.direction[0] = -0.6f;
                sun.direction[1] = 0.0f;
                sun.direction[2] = -0.8f;
                sun.angularRadius = 0.005f;
                scene.lights.push_back(sun);
                tracer.SetScene(scene, {grey, clear});
                settings.samplesPerPixel = 4;
                const std::vector<float> with = render("caustic-none");
                CHECK(tracer.CausticPhotonsStored() == 0u);
                settings.caustics = false;
                CHECK(with == render("caustic-none"));
            }
        }

        // --- A cast shadow ---------------------------------------------------
        if (Selected("A cast shadow")) {
            // A large backdrop with a smaller quad in front of it, both facing
            // the camera, and the sun off to one side. Everything stays in the
            // camera's own plane because a translation-only matrix looks
            // straight down -Z; tilting would need a look-at, which the Hydra
            // camera adapter will provide and this test does not need.
            //
            // With the sun offset diagonally, the near quad's shadow lands on
            // the backdrop beside it rather than hidden behind it.
            Scene scene;
            scene.prototypes.push_back(MakeQuad());

            Transform3x4 backdrop = Transform(4.0f, 4.0f, 1.0f, 0.0f, 0.0f, 0.0f);
            scene.instances.push_back({0, backdrop, 0, true});

            Transform3x4 blocker = Transform(0.7f, 0.7f, 1.0f, -0.6f, 0.6f, 1.5f);
            scene.instances.push_back({0, blocker, 0, true});

            tracer.SetScene(scene, materials);

            RenderSettings shadowSettings = settings;
            // Sun from up and to the left, so the shadow falls down and right
            // of the blocker, onto backdrop the camera can see.
            const float inv = 1.0f / std::sqrt(3.0f);
            shadowSettings.sunDirection[0] = -inv;
            shadowSettings.sunDirection[1] = inv;
            shadowSettings.sunDirection[2] = inv;
            shadowSettings.environmentColor[0] = 0.01f;
            shadowSettings.environmentColor[1] = 0.01f;
            shadowSettings.environmentColor[2] = 0.015f;

            const std::vector<float> image =
                tracer.Render(kWidth, kHeight, LookDownZ(7.0f), shadowSettings);
            SavePpm(image, "shadow");

            // Search the backdrop for its darkest and brightest lit points
            // rather than sampling fixed coordinates. The assertion is that a
            // shadow exists and is substantially darker than lit backdrop --
            // not that it lands on a particular pixel, which depends on framing
            // rather than on transport.
            float brightest = 0.0f;
            float darkestLit = 1.0e9f;
            for (std::uint32_t y = 0; y < kHeight; ++y) {
                for (std::uint32_t x = 0; x < kWidth; ++x) {
                    const std::size_t i =
                        (static_cast<std::size_t>(y) * kWidth + x) * 4;
                    const Pixel p{image[i], image[i + 1], image[i + 2]};
                    const float lum = Luminance(p);
                    // Ignore the sky, which is darker than any lit surface.
                    if (lum < 0.02f) {
                        continue;
                    }
                    brightest = std::max(brightest, lum);
                    darkestLit = std::min(darkestLit, lum);
                }
            }
            std::printf("  backdrop lit %.4f, darkest surface %.4f\n", brightest,
                        darkestLit);

            CHECK(brightest > 0.1f);
            CHECK(darkestLit < brightest * 0.6f);
        }

        // --- A displaced prototype is what gets traced -----------------------
        //
        // The pass moves vertices, and this is what says the renderer traces
        // the moved ones. Two quads: the first carries a material that
        // displaces it a whole unit towards the camera, the second is plain
        // white and sits half a unit in front of where the first one started.
        // Undisplaced, the white quad hides the red one; displaced, the red
        // one is half a unit in front of the white one and hides it. Which
        // colour comes back is the assertion, and the two cases differ by
        // nothing but the displacement.
        if (Selected("A displaced prototype is what gets traced")) {
            CompiledMaterial displacing = MakeDisplacingMaterial(
                libraries, compiler, tracer.ShadeKernelSource(),
                tracer.DisplaceKernelSource(), mx::Color3(0.8f, 0.1f, 0.1f),
                1.0f, "displacing_red");
            CHECK(!displacing.spirv.empty());
            CHECK(displacing.Displaces());

            if (displacing.Displaces()) {
                Scene scene;
                // Two entries of identical geometry rather than one shared by
                // both instances: a prototype is displaced as a whole, so a
                // prototype that two materials disagreed about could not be
                // displaced at all.
                scene.prototypes.push_back(MakeQuad());
                scene.prototypes.push_back(MakeQuad());
                scene.instances.push_back({0, Transform3x4{}, 0, true});
                scene.instances.push_back(
                    {1, Transform(1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f), 1,
                     true});

                std::vector<CompiledMaterial> displaced;
                displaced.push_back(displacing);
                displaced.push_back(materials[0]);  // white, and displaces not

                tracer.SetScene(scene, displaced);
                std::printf("  displaced %u prototype(s), reused %u\n",
                            tracer.LastDisplacedCount(),
                            tracer.LastDisplacementReusedCount());
                CHECK_EQ(tracer.LastDisplacedCount(), std::uint32_t(1));
                CHECK_EQ(tracer.LastDisplacementReusedCount(),
                         std::uint32_t(0));

                const std::vector<float> image =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
                SavePpm(image, "displaced-quad");
                const Pixel centre = At(image, 0.5f, 0.5f);
                std::printf("  displaced centre %.4f %.4f %.4f\n", centre.r,
                            centre.g, centre.b);

                // Republishing the same scene must not run the program again:
                // neither the geometry nor the material changed, and a
                // displacement recomputed every publication is a cost that no
                // image would show.
                tracer.SetScene(scene, displaced);
                std::printf("  republished: displaced %u, reused %u\n",
                            tracer.LastDisplacedCount(),
                            tracer.LastDisplacementReusedCount());
                CHECK_EQ(tracer.LastDisplacedCount(), std::uint32_t(0));
                CHECK_EQ(tracer.LastDisplacementReusedCount(),
                         std::uint32_t(1));

                // The control: the same two quads, the same two colours, the
                // same places -- and a red material that does not displace.
                // Nothing else differs, so a difference in the image is the
                // displacement and can be nothing else.
                std::vector<CompiledMaterial> undisplaced;
                undisplaced.push_back(materials[1]);  // red, no displacement
                undisplaced.push_back(materials[0]);  // white
                tracer.SetScene(scene, undisplaced);
                CHECK_EQ(tracer.LastDisplacedCount(), std::uint32_t(0));

                const std::vector<float> control =
                    tracer.Render(kWidth, kHeight, LookDownZ(4.0f), settings);
                SavePpm(control, "displaced-quad-control");
                const Pixel plain = At(control, 0.5f, 0.5f);
                std::printf("  undisplaced centre %.4f %.4f %.4f\n", plain.r,
                            plain.g, plain.b);

                // Displaced: the red quad is in front, so the centre is red.
                CHECK(centre.r > centre.g * 2.0f);
                // Undisplaced: the white quad is in front, so it is not.
                CHECK(plain.r < plain.g * 2.0f);
                CHECK_NEAR(plain.r / plain.g, 1.0, 0.25);
            }
        }

        // --- Displacement ----------------------------------------------------
        //
        // The generated displacement program decides where the surface is, and
        // this is the first thing that runs it. A quad of known vertices is
        // displaced by an amount known in closed form, so the assertion is the
        // arithmetic itself rather than a picture of it: every vertex must
        // land exactly where the authored number puts it.
        if (Selected("Displacement")) {
            CHECK(!tracer.DisplaceKernelSource().empty());

            // The quad spans [-1, 1] in x and y with normals along +z, and a
            // texture coordinate running 0 to 1 across it. That makes the
            // frame exact: dP/du is (2, 0, 0), dP/dv is (0, 2, 0), so the
            // tangent is +x, the bitangent +y and the normal +z at every
            // vertex.
            MeshPrototype quad = MakeQuad();
            quad.uvs = {0, 0, 1, 0, 1, 1, 0, 1};
            const VertexFrames frames = ComputeVertexFrames(quad);
            CHECK_EQ(frames.VertexCount(), quad.VertexCount());

            struct Probe {
                const char* name;
                const char* nodeDef;
                mx::Vector3 amount;
                float scale;
                DisplacementSpace space;
            };
            const Probe probes[] = {
                // A scalar displacement is "along the surface normal
                // direction", so a quad facing +z rises in z and moves in
                // nothing else.
                {"along the normal", "ND_displacement_float",
                 mx::Vector3(0.25f, 0.0f, 0.0f), 2.0f,
                 DisplacementSpace::AlongNormal},
                // A vector displacement is in "(dPdu, dPdv, N) tangent/normal
                // space", which on this quad is (x, y, z) -- so each component
                // has somewhere different to go and a frame built in the wrong
                // order cannot pass.
                {"tangent frame", "ND_displacement_vector3",
                 mx::Vector3(0.5f, -0.25f, 0.125f), 3.0f,
                 DisplacementSpace::Tangent},
            };

            for (const Probe& probe : probes) {
                mx::DocumentPtr doc = mx::createDocument();
                doc->importLibrary(libraries);

                const mx::NodeDefPtr definition = doc->getNodeDef(probe.nodeDef);
                CHECK(definition != nullptr);
                if (!definition) {
                    continue;
                }
                mx::NodePtr displacement = doc->addNodeInstance(definition, "d");
                CHECK(displacement != nullptr);
                if (!displacement) {
                    continue;
                }
                if (probe.space == DisplacementSpace::Tangent) {
                    SetValue(displacement, "displacement", probe.amount);
                } else {
                    SetValue(displacement, "displacement", probe.amount[0]);
                }
                SetValue(displacement, "scale", probe.scale);

                mx::NodePtr material =
                    AddNode(doc, "surfacematerial", "m", "material");
                Connect(material, "displacementshader", displacement);

                // Found the way the material compiler finds it, and with it
                // the only thing that says what the program's three floats
                // mean.
                std::vector<std::string> diagnostics;
                const DisplacementTerminal terminal =
                    AuthoredDisplacement(doc, &diagnostics);
                CHECK(terminal.terminal == displacement);
                CHECK(terminal.space == probe.space);
                CHECK(diagnostics.empty());
                if (!terminal.terminal) {
                    continue;
                }

                mx::ShaderGeneratorPtr generator =
                    PathTracerShaderGenerator::create();
                mx::GenContext genContext(generator);
                genContext.registerSourceCodeSearchPath(
                    DefaultMaterialXSourceSearchPath());
                genContext.getOptions().shaderInterfaceType =
                    mx::SHADER_INTERFACE_REDUCED;
                mx::ShaderPtr shader = generator->generate(
                    "hdclaude_displace_" + std::string(probe.nodeDef),
                    terminal.terminal, genContext);
                CHECK(shader != nullptr);
                if (!shader) {
                    continue;
                }

                GlslCompileOptions options;
                options.moduleName = probe.nodeDef;
                const GlslCompileResult compiled = compiler.Compile(
                    shader->getSourceCode(mx::Stage::PIXEL) +
                        tracer.DisplaceKernelSource(),
                    options);
                if (!compiled.ok) {
                    std::fprintf(stderr, "  displace %s failed:\n%s\n",
                                 probe.name, compiled.log.c_str());
                }
                CHECK(compiled.ok);
                if (!compiled.ok) {
                    continue;
                }

                DisplacementPass pass(*context, compiled.spirv, terminal.space,
                                      std::string("displace.") + probe.nodeDef);
                CHECK(pass.Valid());
                if (!pass.Valid()) {
                    continue;
                }

                const std::vector<float> displaced =
                    pass.Displace(allocator, quad, frames);
                CHECK_EQ(displaced.size(), quad.positions.size());
                if (displaced.size() != quad.positions.size()) {
                    continue;
                }

                // Where each vertex must be. The frame is the identity basis
                // on this quad, so the offset applies componentwise -- and
                // that is exactly what makes a wrong basis visible rather than
                // hidden behind a rotation.
                const mx::Vector3 expected =
                    probe.space == DisplacementSpace::Tangent
                        ? mx::Vector3(probe.amount[0] * probe.scale,
                                      probe.amount[1] * probe.scale,
                                      probe.amount[2] * probe.scale)
                        : mx::Vector3(0.0f, 0.0f,
                                      probe.amount[0] * probe.scale);

                float worst = 0.0f;
                for (std::size_t v = 0; v < quad.VertexCount(); ++v) {
                    for (int axis = 0; axis < 3; ++axis) {
                        const float want = quad.positions[v * 3 + axis] +
                                           expected[axis];
                        worst = std::max(
                            worst,
                            std::fabs(displaced[v * 3 + axis] - want));
                    }
                }
                std::printf(
                    "  displacement %s: worst error %.3e over %zu vertices\n",
                    probe.name, worst, quad.VertexCount());
                CHECK(worst < 1.0e-6f);
            }

            // A displacement that *varies*. The height is the u coordinate, so
            // each vertex moves by its own texture coordinate and a program
            // evaluated once and copied everywhere -- or handed the same
            // vertex's geometry every time -- cannot pass.
            {
                mx::DocumentPtr doc = mx::createDocument();
                doc->importLibrary(libraries);

                mx::NodePtr texcoord = AddNode(doc, "texcoord", "t", "vector2");
                mx::NodePtr height = AddNode(doc, "extract", "h", "float");
                Connect(height, "in", texcoord);
                SetValue(height, "index", 0);

                const mx::NodeDefPtr definition =
                    doc->getNodeDef("ND_displacement_float");
                CHECK(definition != nullptr);
                mx::NodePtr displacement =
                    definition ? doc->addNodeInstance(definition, "d") : nullptr;
                CHECK(displacement != nullptr);
                if (displacement) {
                    Connect(displacement, "displacement", height);
                    SetValue(displacement, "scale", 0.5f);

                    mx::NodePtr material =
                        AddNode(doc, "surfacematerial", "m", "material");
                    Connect(material, "displacementshader", displacement);

                    const DisplacementTerminal terminal =
                        AuthoredDisplacement(doc);
                    CHECK(terminal.terminal == displacement);

                    mx::ShaderGeneratorPtr generator =
                        PathTracerShaderGenerator::create();
                    mx::GenContext genContext(generator);
                    genContext.registerSourceCodeSearchPath(
                        DefaultMaterialXSourceSearchPath());
                    genContext.getOptions().shaderInterfaceType =
                        mx::SHADER_INTERFACE_REDUCED;
                    mx::ShaderPtr shader = generator->generate(
                        "hdclaude_displace_varying", terminal.terminal,
                        genContext);
                    CHECK(shader != nullptr);

                    GlslCompileOptions options;
                    options.moduleName = "displace_varying";
                    const GlslCompileResult compiled =
                        shader ? compiler.Compile(
                                     shader->getSourceCode(mx::Stage::PIXEL) +
                                         tracer.DisplaceKernelSource(),
                                     options)
                               : GlslCompileResult{};
                    if (shader && !compiled.ok) {
                        std::fprintf(stderr, "  displace varying failed:\n%s\n",
                                     compiled.log.c_str());
                    }
                    CHECK(compiled.ok);

                    if (compiled.ok) {
                        DisplacementPass pass(*context, compiled.spirv,
                                              terminal.space,
                                              "displace.varying");
                        CHECK(pass.Valid());
                        const std::vector<float> displaced =
                            pass.Displace(allocator, quad, frames);
                        CHECK_EQ(displaced.size(), quad.positions.size());
                        if (displaced.size() == quad.positions.size()) {
                            float worst = 0.0f;
                            for (std::size_t v = 0; v < quad.VertexCount();
                                 ++v) {
                                const float u = frames.uvs[v * 2 + 0];
                                const float want =
                                    quad.positions[v * 3 + 2] + 0.5f * u;
                                worst = std::max(
                                    worst,
                                    std::fabs(displaced[v * 3 + 2] - want));
                            }
                            std::printf(
                                "  displacement by u: worst error %.3e\n",
                                worst);
                            CHECK(worst < 1.0e-6f);
                            // The two vertices at u = 0 did not move, and the
                            // two at u = 1 moved by the whole scale. A
                            // constant, however right its average, fails this.
                            CHECK(std::fabs(displaced[0 * 3 + 2]) < 1.0e-6f);
                            CHECK(std::fabs(displaced[1 * 3 + 2] - 0.5f) <
                                  1.0e-6f);
                        }
                    }
                }
            }
        }

        // --- The kernel profile holds a deeper render than its first ---------
        //
        // Its timestamps are twelve to a bounce, in a pool made by the first
        // call to be profiled. A later one with more bounces wrote past the end
        // of it, which the count of validation errors below sees.
        if (Selected("The kernel profile holds a deeper render than its first")) {
#ifdef _WIN32
            _putenv_s("HDCLAUDE_PROFILE_KERNELS", "1");
#else
            setenv("HDCLAUDE_PROFILE_KERNELS", "1", 1);
#endif
            Scene scene;
            scene.prototypes.push_back(MakeQuad());
            scene.instances.push_back({0, Transform3x4{}, 0, true});
            tracer.SetScene(scene, materials);
            PathSettings profiled;
            for (const std::uint32_t bounces : {2u, 12u, 3u}) {
                profiled.maxBounces = bounces;
                tracer.Render(kWidth, kHeight, LookDownZ(4.0f), profiled);
                CHECK(tracer.LastKernelProfile().valid);
            }
        }

        const std::uint64_t errors = context->ValidationErrorCount();
        if (errors != 0) {
            std::fprintf(stderr, "FAIL: %llu validation error(s). Last: %s\n",
                         static_cast<unsigned long long>(errors),
                         context->LastValidationError().c_str());
        }
        CHECK_EQ(errors, std::uint64_t(0));
        // Findings inside NVIDIA's runtime, which this cannot fix, said every
        // run so that they do not become a thing nobody knows about.
        const std::uint64_t ngxErrors = context->ThirdPartyValidationErrorCount();
        std::printf("  validation ..... %llu errors, %llu inside NGX%s%s\n",
                    static_cast<unsigned long long>(errors),
                    static_cast<unsigned long long>(ngxErrors),
                    ngxErrors != 0 ? " -- last: " : "",
                    ngxErrors != 0
                        ? context->LastThirdPartyValidationError().c_str()
                        : "");
    } catch (const std::exception& error) {
        // Reported rather than left to terminate: a kernel that fails to
        // compile should name itself, not abort with a status code.
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }

    return hdclaude_test::Summarize("hdClaudeRenderTests");
}
