# hdClaude

An out-of-tree OpenUSD Hydra render delegate: a **spectral, wavefront GPU path
tracer** whose shading is **MaterialX-generated code, compiled and executed**.

**[Project overview](https://paoloemilioselva.github.io/hdClaude/)**: what
hdClaude renders today, the evidence that it is right, and the USD → Hydra →
GPU pipeline step by step. It is [`index.html`](index.html), served by GitHub
Pages from the repository root.

> **Status: under construction.** The design is settled and recorded; the
> renderer is being built phase by phase. See
> [docs/roadmap.md](docs/roadmap.md) for what works today. Nothing in this
> README describes behaviour that is not yet built without saying so.

## What makes it different

**MaterialX shaders are executed, not reinterpreted.** There is no OpenPBR
parameter extractor, no Standard Surface special case, and no hand-written
"closure ABI" that a material graph is lowered into. A bound material is
compiled by MaterialX's own shader generator into GLSL, compiled to SPIR-V, and
run. Arbitrary pattern graphs, procedural nodes, and user nodegraphs work
because MaterialX generates them.

The one thing stock MaterialX GLSL generation does not emit is BSDF importance
sampling, so hdClaude adds it as a derived MaterialX target — `genglsl_pt`,
declared with `<targetdef name="genglsl_pt" inherit="genglsl"/>` — overriding
only the `pbrlib` closure nodes and inheriting everything else unchanged. That
is the extension mechanism the MaterialX documentation prescribes, and it is
why there is no third "approximated" material state: a material either compiles
and renders with full fidelity, or it is reported as an error.

**Light is transported spectrally.** Four correlated hero wavelengths per path,
drawn at ray generation and held for the path's life; throughput and radiance are
per wavelength, and RGB appears only where an asset authors one and where the
film resolves an image. The upsampling happens where a closure hands back a
response, so a MaterialX graph's own colour arithmetic is still RGB. A
dispersive surface bends each wavelength by its own index, and a path that meets
one goes on with its hero wavelength alone: unbiased, and noisier than the
wavelength MIS that is not implemented yet.
Authored RGB reflectances are upsampled to bounded, energy-conserving spectra;
colour temperature resolves to an actual Planckian blackbody; dielectric IOR
varies by wavelength where the material says so. The sensor integrates CIE XYZ
once, at the film. RGB is an asset-input and display-output format, never the
transport representation — and there is no RGB fast path to be tempted by.

**The integrator is wavefront, not a megakernel.** Path state lives in device
memory; each bounce traverses, sorts hits by material, and dispatches **once
per material** so that each dispatch contains only that material's compiled
program. This is what makes real MaterialX programs affordable: a 400-node
nodegraph on one object cannot cost occupancy on every pixel in the frame.

**Real-time is reached by reconstruction, correctly.** NVIDIA DLSS Super
Resolution, DLAA, and Ray Reconstruction are optional and discovered at
runtime; a native spatiotemporal filter for every other Vulkan 1.3 ray-query
device is planned. A reference render can be denoised by Open Image Denoise. Reconstruction guides come from what the MaterialX closures report
about themselves, never from a surface-model name. Reference renders never pass
through a reconstruction backend at all.

## Design documents

The architecture is written down before it is built, and updated as it is.

| Document | Contents |
|---|---|
| [Architecture](docs/architecture.md) | commitments, layering, frame lifecycle, resource rules |
| [Roadmap](docs/roadmap.md) | phase tracker, exit gates, decision log, open questions |
| [MaterialX code generation](docs/materialx-codegen.md) | the `genglsl_pt` target, closures, combinators |
| [Spectral rendering](docs/spectral-rendering.md) | wavelengths, upsampling, illuminants, the sensor |
| [Wavefront integrator](docs/wavefront-integrator.md) | path state, queues, kernels, scheduling |
| [Caustics](docs/caustics.md) | light through and off water, glass and mirrors, from a sun or a lamp |
| [DLSS integration](docs/dlss-integration.md) | backends, guides, frame metadata, boundaries |
| [Render stats](docs/render-stats.md) | what a render cost, live in Houdini and usdview, at no cost to it |
| [Lessons from hdCodex](docs/lessons-from-hdcodex.md) | defects inherited from the predecessor as rules |
| [Implementation notes](docs/implementation-notes.md) | running log of findings that corrected the design |
| [Building](docs/building.md) | dependencies, environment, toolchain |
| [Changelog](CHANGELOG.md) | what changed in each packaged version |
| [Gallery](gallery.md) | versioned baselines, settings, and the machine record |

hdClaude is a second implementation. Its predecessor,
[`hdCodex`](../hdCodex), is a working renderer whose Phase 2 was reopened after
three reviews found thirteen defects, most traceable to four structural
decisions. Those four are adopted here as rules from day one rather than
rediscovered — that is what
[docs/lessons-from-hdcodex.md](docs/lessons-from-hdcodex.md) is for.

## Building

```bat
compile.bat core-only      :: dependency-free core and its tests
compile.bat                :: the full delegate
compile.bat dev-dlss       :: with the optional NVIDIA DLSS backend
```

`compile.bat` forwards to `compile.py`, the build driver on every platform; on
Linux run `python3 compile.py` with the same arguments. On Linux hdClaude is
used in production, built with GCC from a fresh clone into a rez package --
see [docs/building.md](docs/building.md#linux).

Third-party dependencies are **not committed**. They are referenced by pinned
tag in [cmake/Dependencies.cmake](cmake/Dependencies.cmake) and fetched by CMake
into the gitignored `_deps/` tree on the first configure, so a fresh clone
reproduces the same tree with one command and no manual setup. OpenUSD is the
one exception: it is an external prebuilt distribution, discovered by
`setup_usd_env.bat`, never vendored.

Every USD-facing script calls `setup_usd_env.bat` (`setup_usd_env.sh` on
Linux), which locates OpenUSD,
derives the required Python version from the distribution's own
`pxrConfig.cmake` rather than hard-coding it, and discovers the optional Vulkan
and DLSS SDKs. See [docs/building.md](docs/building.md).

## Rendering

```bat
render_claude.bat --imageWidth 1024 --camera renderCam gallery\chess_board.usda out.exr
launch_claude.bat gallery\shader_ball_gold.usda
render_gallery.bat
```

`render_claude.bat` accepts normal `usdrecord` arguments and always disables
camera lighting, so authored or fallback lighting is what gets tested. For tools
that do not expose Hydra settings, set them in the environment:

```bat
set HDCLAUDE_SAMPLES_PER_PIXEL=1024   :: samples in the image
set HDCLAUDE_SAMPLES_PER_FRAME=32     :: samples per progressive update
set HDCLAUDE_MAX_BOUNCES=8            :: path length
set HDCLAUDE_PREVIEW_DOWNSAMPLE=1     :: 1: no coarse first look in a viewport; default 4
set HDCLAUDE_MOTION_BLUR=0           :: no blur, whatever the camera's shutter; default 1
set HDCLAUDE_MOTION_SAMPLES=64       :: moments of the shutter a frame is made of; default 32
set HDCLAUDE_SUBDIVISION_LEVEL=2      :: 0 to 10; default 0, the control cage
set HDCLAUDE_EXPOSURE=0               :: stops, applied after the film resolves
set HDCLAUDE_FALLBACK_LIGHTING=sunSky :: a stage with no lights; default facingRatio
set HDCLAUDE_FALLBACK_BACKGROUND=0    :: its background grey; default 0.18
set HDCLAUDE_WORKING_COLOR_SPACE=acescg :: the output's RGB; default lin_rec709
set HDCLAUDE_DEVICE=5060              :: substring of the GPU to select
```

**Motion blur.** What moves while the camera's `shutter:open` to `shutter:close` is
blurred: transforms, instances, points, authored velocities and the camera. See
[motion-blur.md](docs/motion-blur.md).

**Primvars.** A material reads any primvar of its geometry by name, through
`geompropvalue`, `UsdPrimvarReader`, `geomcolor` or `texcoord`: constant, per
face, per vertex, per corner or per instance, on meshes, refined surfaces and
curves, and as many sets of texture coordinates as the asset has. One whose type
is not what the material asks for is reported, and the material's default used.
See [materialx-codegen.md](docs/materialx-codegen.md).

**Colour spaces.** Every colour space a MaterialX document declares -- on a
value, on a texture, or on the document as its working space -- is converted
to linear Rec.709 in the generated code by MaterialX's own colour library,
as MaterialX's renderers do. A name MaterialX does not define is reported and
read as linear Rec.709. An sRGB texture is decoded by the sampler before
filtering; every other declared encoding is read raw and converted exactly.

The `Working color space` (`HDCLAUDE_WORKING_COLOR_SPACE`) is where that
colour goes next: the RGB the color AOV and the albedo AOVs are in, and how
colours outside Rec.709 become spectra. In `lin_rec709`, the default, such a
colour is clipped to Rec.709 first. In `acescg` it is upsampled through an
ACEScg table whole, which keeps the saturated colours a spectrum can carry and
Rec.709 cannot; colours inside Rec.709 render exactly as before. Match it to
the host's scene-linear space: an ACES OCIO config's `scene_linear` role is
ACEScg, so set `acescg` when viewing through one. OpenUSD's names
`lin_rec709_scene` and `lin_ap1_scene` are accepted too. For a usdrecord EXR,
pass the same space to `hdClaudeDisplayTransform --working-space`.

A stage can say it for itself: when its active `UsdRenderSettings` prim (the
one its `renderSettingsPrimPath` metadata names, or usdrecord's `-rs`) authors
`renderingColorSpace`, that is the working space, and the setting is only the
default for stages that say nothing. A `renderingColorSpace` hdClaude cannot
render in -- an encoded space, or a linear one it has no table for -- is
reported, and the setting stands.

**Texture files.** Whatever OpenUSD's image plugins read (PNG, JPEG, TIFF,
OpenEXR, HDR, TGA and the rest), plus DDS, which hdClaude decodes itself. An
OpenEXR file under an extension no plugin claims -- a RenderMan `.tex` -- is
recognised by its content and read too; a `.tex` in RenderMan's older native
format is reported, since only RenderMan reads it. When an OpenEXR file's
`colorInteropID` disagrees with the colour space its material reads it in,
that is reported, and the material's declaration is what is shaded.

A file written over while a session is open is read again when a material that
uses it is edited, or when the `Reload textures` setting
(`HDCLAUDE_RELOAD_TEXTURES`) is given a new value. Only the files that changed are
read.

A stage with no lights of its own (no UsdLux light, no dome) is not lit by
default. Each surface shows its material's albedo times the cosine to the eye,
plus its emission, against a grey background (`Fallback background`, 0.18).
Colour is carried as RGB rather than as a spectrum, so the image is clean from
the first sample. `Fallback lighting` set to `sunSky` lights such a stage with a
stand-in sun and sky instead, scaled by `Environment intensity` and
`Sun intensity`; the gallery and the USD tests render that way. Emissive
geometry does not count as a light. A host's own default light does: usdview's
default camera light is a light, so turn it off to see the fallback.

`render_claude.bat` with no arguments prints the same list. Every name there is
one the delegate reads; there is no setting documented that it ignores.

In usdview, **hdClaude > Render Stats** opens a live panel of what the render
cost: progress, the flattened instancing and its bytes per placement, device
memory by what holds it, and time by stage. Set `HDCLAUDE_USDVIEW_STATS=1` to
open it at start-up. Houdini's Render Stats panel and viewport overlay show
the same figures ([docs/render-stats.md](docs/render-stats.md)).

`render_gallery.bat` renders the versioned gallery at the settings
[gallery.md](gallery.md) fixes, compares each image against its committed
baseline before replacing it, and records the wall time and machine in that
file. `-Scene <keys>` renders a subset, `-Accept` adopts a deliberate change,
and `-UpdateOnly` rewrites the table from the recorded timings.

## Licence

hdClaude is available under the [MIT Licence](LICENSE). It vendors no
third-party code. The optional NVIDIA DLSS SDK is proprietary, is never
committed here, and is obtained through the same pinned-fetch mechanism as
every other dependency.
