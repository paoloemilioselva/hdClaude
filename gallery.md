# Gallery

These images are versioned visual baselines, not golden-reference renders. They
exist so that an intentional improvement and an unintentional regression are
both visible in a diff.

**Status: every scene renders.** The renderer is under construction; see
[docs/roadmap.md](docs/roadmap.md). These images are what hdClaude produces
today, and every scene below says what its baseline still gets wrong. Judging
those images against the specifications -- USD, MaterialX, the spectral model,
and the physics of path tracing -- is phase 8, and it is not finished.

Each scene shows its baseline inline. The image is the committed artefact
itself, not a reduced copy of it: what a reader sees is the same file the
SHA-256 in the timing table identifies, so a preview cannot drift from the
baseline it stands for.

The first pass through this gallery found seven defects that no test had:
textures uploaded upside down, texture coordinates dropped by refinement and by
the `geompropvalue` path, an image node with no file rendered as a failure, a
prototype reusing another's texture coordinates, an acceleration-structure
scratch address that lost the device, and every refraction evaluated by the
reflection closure. That is what the gallery is for, and it is why the images
are committed before they are right.

## Contract

Baselines are 1024 pixels wide at 1024 samples per pixel, in 32-sample
progressive updates and up to 32 bounces, with subdivision at the deterministic
level-2 gallery setting. The exceptions are deliberate: the New Zealand height
map's single authored quad is uniformly refined at level 6, the terrarium takes
4096 samples and the flooded kitchen 2048, for the reasons given with them.

**Thirty-two bounces**, since 2026-12-26, against the delegate's default of eight.
What it adds is light that has gone through a lot of glass: 13% to the glass
shader ball, which reads 0.374, 0.412, 0.423 and 0.426 at 8, 16, 32 and 64
bounces, 2% to the honey one, 1% to bubblegum, and 0.7% or less elsewhere. It
costs a seventh to two thirds more tracing in most scenes, and two and a half
times in the Playground's closed room. The commands below need
`set "HDCLAUDE_MAX_BOUNCES=32"` as well.

**The images are denoised** by Open Image Denoise at its high quality, once, on
the finished frame, since 2026-12-26 ([docs/denoising.md](docs/denoising.md)). The
renderer's own default is not to, so the commands below need
`set "HDCLAUDE_DENOISER=oidn"` as well; `render_gallery.bat` sets it. Against the
films of the day before, every scene keeps between 99.3% and 100.4% of its light.
What a scene's notes say of grain, fireflies and negative pixels is about the
film, which `HDCLAUDE_DENOISER=off` before `render_gallery.bat` shows; use that to
judge a change to transport, since a denoiser can hide one. The renderer
leaves a non-finite sample out of the film and counts it, and one fails the scene.

**Transport is spectral.** Every image below carries four hero wavelengths per
path; RGB appears only where the asset authors one and where the film resolves
the image. That has a visible cost at a fixed sample count, and it is worth
knowing before reading an image that is not denoised: a pixel's colour comes from four
wavelengths drawn at random, so a grey surface is neutral only in the mean and
every film is speckled with colour where an RGB renderer's would be smooth. It
also costs time -- between fifteen and forty per cent across the ten scenes there were when it was measured.
What is not yet spectral: a MaterialX graph's own colour arithmetic, since the
upsampling happens where a closure hands back its response. Dispersion is
transported, and a path meeting a dispersive interface keeps its hero lane and
terminates the other three, which costs four times the noise on those paths.

**Refinement is per face in one of them.** `Per-face subdivision` gives each
side of each face the rate its own depth earns and takes the positions from the
limit surface rather than from a refined cage, so faces tessellated differently
still meet: the renderer measures that and reports the worst disagreement per
mesh, which on the one scene using it is 6.7e-08 on a sphere of radius one.
Only `sphere_refinement` renders this way.

**Refinement is uniform in all the others.** `Adaptive subdivision` gives each
mesh the level its projected size earns, with the level above as a ceiling, and
it is off here so that every baseline is the same picture it was. What it buys,
measured on Pixar's Kitchen Set at these settings: 2,109,620 triangles against
8,706,088 and 812 MiB of device memory against 1.29 GiB, for an image that
differs by rms 0.0085 over 2.6% of the frame. Tracing is not faster -- 106.7 s
against 104.7 s -- because a BVH is logarithmic in its primitive count and this
frame's cost is shading and rays; the saving is memory and build time. The
camera it is derived from is sampled once and held, so a camera move does not
republish the geometry.

**Displacement is evaluated by the generated MaterialX program**, on the GPU,
over the refined mesh, before the acceleration structure is built. Two scenes
here author one and both render it: the height map's quad is terrain, and the
subdivision matrix's magenta panel tilts. A displaced surface is shaded with
the normals of the shape it now has, not the ones the mesh arrived with.

The renderer's output is always scene-linear. `render_gallery.bat` records
temporary EXRs under `build/gallery-linear`, then writes the display JPEGs
through a neutral HDR highlight compressor and the standard sRGB transfer
function. `HDCLAUDE_GALLERY_EXPOSURE` sets display exposure in stops; the
versioned baselines use the default of zero.

Each row also carries the device memory the render peaked at, and each scene has
a committed `gallery/<name>.stats` beside its `.usda` with the whole breakdown --
what the scene *is* in one group and what it cost on one machine in another, so
a diff says which of those changed. `build/gallery-timings.json` carries the same
figures for the table's own use: how long the
scene took to ingest and to publish, how long refinement took and how many points it
produced, how many materials and textures were compiled and loaded and what they
weigh, and the camera rays traced. The figures come from the renderer through
`GetRenderStats()`, because only it knows what it is holding -- including the
rays, which are counted on the device and read back once after the frame. The
ratio of traced rays to camera rays is how far paths actually get in a scene, and
it ranges from 1.16 on the subdivision matrix to 4.15 on the glass ball at
identical settings.

Two of the figures in that group are not costs but identities. `hitHash` is a
hash over every hit the render resolved -- which instance, which triangle, and
which path found it -- and `rayHash` the same over the origin and direction bits
of every ray traced. Neither means anything on its own; what they are for is
being equal. Two runs of a scene that agree on both traced the same rays and
found the same geometry, and the scene group is compared against the committed
file before it is replaced, so a run that did *not* reproduce says so in the
suite's output instead of arriving quietly as a diff. That is not hypothetical:
the committed `chess_board.stats` carried a `tracedRays` written by a run that
had the renderer's intermittent nondeterminism, and nothing at the time noticed.

**Wall time is not render time, and on some scenes it is mostly not.** The
`[cost]` group splits it: `traceMs` is the path tracing itself, and
`outsideSeconds` is what the wall clock saw that no stage of the renderer
claims -- opening the stage, USD's plugin discovery, Hydra populating its scene
index before the delegate is asked for anything, writing the EXR, and tearing
the device down. It is not a fixed startup tax: it runs from 9.1 s on the height
map to 65.7 s on the Kitchen Set, scaling with the stage rather than with the
render, while the four shader balls share one asset and sit between 12.3 and
13.1 s however long they trace. (Those are September's figures. On 2026-12-25 it
is about 7 s for most scenes, 13.4 s for Sponza and 14.5 s for the Playground.)
Read `traceMs` for what the renderer cost and the table's wall time for
what a person waits.

It is also where a startup regression shows up, and it did: `IsSupported` built
and destroyed a full Vulkan context to answer whether this machine can render,
Hydra asked three times per `usdrecord`, and every scene in the table carried
about fourteen seconds of it. The probe now stops at the physical device and is
answered once per process, which is worth 62 ms rather than 14.4 s.

A change there is reported rather than fatal. The image gate already fails a
render that moved, and a deliberate change that legitimately alters how far
paths travel should not have to fight the suite to land -- so the suite says
what moved and leaves the reading to a person.

**Every render is compared against its committed baseline before that baseline
is replaced.** RMS, per-pixel maximum, and failed-pixel count all have
thresholds, and a render that fails any of them stops the script. Exit status
alone is not a gate: hdCodex gated on exit status, and a run that lost the
Vulkan device wrote a black image and exited 0, which was accepted. See
[docs/lessons-from-hdcodex.md](docs/lessons-from-hdcodex.md) R9. Use
`render_gallery.bat -Accept` to deliberately adopt a changed image.

Whenever a baseline is regenerated, refresh its wall time, SHA-256, and machine
record in this file using the exact command shown for that scene. The hashes
identify the committed display JPEGs. Do not infer timings from file timestamps
or from partial diagnostic renders. Timings include renderer startup, scene
loading, MaterialX generation and compilation, geometry processing, and
sampling; display-JPEG conversion is excluded.

**Measure on a quiet machine.** A timing taken while another render shares the
device is not a timing of this render. The rows measured during the OpenPBR
Playground debugging session read 120.5 s for Sponza and 115.6 s for the gold
shader ball against 55.6 s and 31.0 s on an idle GPU -- with `publishMs` at
49447 and 29148 against 2212 and 175, which is the tell. Nothing about the
renderer had changed. If a diagnostic render is running, wait for it.

`render_gallery.bat` does all of that: it renders each scene, times the render
alone, converts the EXR through `hdClaudeDisplayTransform`, runs
`hdClaudeImageDiff` against the committed baseline, and rewrites the table
below. `-Scene <keys>` renders a subset, `-Accept` adopts a deliberate change,
`-UpdateOnly` rewrites the table without rendering. It stops at the first scene
that fails, so a scene listed as not measured has to be run explicitly once the
scenes before it are fixed.

### Machine record

Recorded with every measurement, because a timing without it cannot be compared
and a device-loss investigation cannot start without it. hdCodex spent days on a
"TDR timeout" hypothesis that this one row falsifies
([lessons](docs/lessons-from-hdcodex.md) R11).

| Field | Value |
|---|---|
| GPU | NVIDIA GeForce RTX 5060 Ti |
| Driver | 32.0.16.1692 (616.92) |
| `TdrDelay` | 60 |
| `TdrLevel` | unset (default) |
| `TdrDdiDelay` | unset (default) |
| OpenUSD | 26.03 |
| MaterialX | 1.39.3 (from the OpenUSD distribution) |

<!-- gallery-timings:start -->
| Scene | Measured | Wall time | Device memory | SHA-256 | Device | Settings |
|---|---:|---:|---:|---|---|---|
| Intel Sponza | 2026-12-26 | 38.127 s (0m 38.127s) | 3.4 GiB | `611c6ff772d0f3a460a86ce4e0572c8abf1321e7fe798329c91c8f2b56572559` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| OpenChessSet | 2026-12-26 | 26.864 s (0m 26.864s) | 1.5 GiB | `4771aaac476c16a92700ebd6259db196d9735c532245834fd36eb221c33b40e5` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| StandardShaderBall Gold | 2026-12-26 | 40.773 s (0m 40.773s) | 1.5 GiB | `f3e2a66099034c9b7ee14497b66d099600e124941149da5ba1578193ea8b8582` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| StandardShaderBall Glass | 2026-12-26 | 50.194 s (0m 50.194s) | 1.5 GiB | `939b7f9cb7670ebb4b7c9d94dc335765a41036b46d47013cd69713fc252ff389` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| StandardShaderBall BubbleGum | 2026-12-26 | 180.136 s (3m 0.136s) | 1.5 GiB | `93ac6b9ded31ce9dec45c5464a8143cc5ed2a25eaeb899e01bf726b13fdd7283` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| StandardShaderBall Honey | 2026-12-26 | 122.655 s (2m 2.655s) | 1.5 GiB | `01bab2d0de90f4df4814986ff1705cce77e06368a5f54cf7b037d5dc5698429e` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Pixar's KitchenSet | 2026-12-26 | 20.417 s (0m 20.417s) | 1.1 GiB | `b6b5d2ac4914f8225b68a4ede62c5a56942157a2da354a3bf86fc7fc45a19eae` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Collective Project 001 | 2026-12-26 | 21.381 s (0m 21.381s) | 1.1 GiB | `81ef02b80fd450bc74ba1fa6a431e07b8572e73f2be6c2ee19d097e25cb4afe9` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| OpenPBR Playground | 2026-12-26 | 234.302 s (3m 54.302s) | 8.4 GiB | `bd9d619e829d42620ca7b786c5b3d935cf570674cd7910c85bd541403df3dc7d` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Subdivision Feature Matrix | 2026-12-26 | 16.590 s (0m 16.590s) | 956.9 MiB | `8134f6a2bc07dd86409487688ed73df4caca3dfa9a87e5d7d4d67aa92d71ba67` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| New Zealand Height Map | 2026-12-26 | 11.610 s (0m 11.610s) | 572.9 MiB | `1710ead608054501fe2651a06c1179382fd446271ea9793b1dbc66f20a6c06c4` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 6, OIDN |
| Sphere Refinement | 2026-12-26 | 15.051 s (0m 15.051s) | 673.1 MiB | `f0cbec929b3f4daeaf945d7ccb27c1a672ec8cc2922da71fe941c789fa02ad26` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 6, OIDN |
| Cull Volumes | 2026-12-26 | 15.383 s (0m 15.383s) | 656.1 MiB | `2ed1d0445473cf88ad608469a3dde613c9ef59cccf9a5ab4709ceccdc9044b43` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Cornell Box | 2026-12-26 | 24.325 s (0m 24.325s) | 954.9 MiB | `8c879e02c79a416dc14872ab5b8cdd5d59e50eed5fbfe0c25164f48c4eeda1cd` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Underwater, Above | 2026-12-26 | 19.769 s (0m 19.769s) | 642.9 MiB | `d876bc406c940b054e81500f7f30265e089668ff388e6016aa172550153ee673` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Underwater, Below | 2026-12-26 | 21.124 s (0m 21.124s) | 642.9 MiB | `13c0e6b2a09089816a5c6bea4e5212cf39b32f7a330489fcebbd8415842316cd` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Underwater, Split | 2026-12-26 | 17.840 s (0m 17.840s) | 642.9 MiB | `f9fcda27b9f720a92519cabe00c1324905a0e310ba692728cd5249b53107984b` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Caustics Pool | 2026-12-26 | 62.137 s (1m 2.137s) | 642.9 MiB | `4a4c0e48782c6925e1ab134ba901f0289972f987a35ecc96317a88eb3407ed3c` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 1024 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Flooded KitchenSet | 2026-12-26 | 357.302 s (5m 57.302s) | 1.2 GiB | `766c835548642a776a03d5a4f1dd2e00c88a1fe2386d3ef67c34ffeb331d391e` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 2048 spp, 32/update, 32 bounces, subdiv 2, meniscus 3.9 mm, OIDN |
| Terrarium | 2026-12-26 | 290.308 s (4m 50.308s) | 922.1 MiB | `fa8f1522d9d93e2e649b6acb686abe5bba60c4a78f0fe0566f638031a3d9d8f3` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 4096 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Terrarium, Shore | 2026-12-26 | 201.903 s (3m 21.903s) | 908.9 MiB | `1e722109a7bacc2b82ded4ed19c7af6399201011ea0459e215f1cb232844cad3` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 4096 spp, 32/update, 32 bounces, subdiv 2, OIDN |
| Terrarium, Leaves | 2026-12-26 | 172.910 s (2m 52.910s) | 908.9 MiB | `19f6f6bc93029b2838fca35ef02c254daec78e76488363b2e4632579a936d755` | NVIDIA GeForce RTX 5060 Ti | 1024 px wide, 4096 spp, 32/update, 32 bounces, subdiv 2, OIDN |
<!-- gallery-timings:end -->

## Against hdCodex

**hdCodex is a second opinion, not the answer.** Phase 8 does not ask for parity
with it. Correctness comes from the specifications, and some of that renderer's
images are themselves wrong -- it draws no lights at all, and shades 137 of
Intel Sponza's materials as flat grey -- so a difference is a question rather
than a defect. The question is which renderer the specification agrees with, and
the reading in each row is the answer to that, not a distance still to close.
Several of these divergences are hdClaude being right.

What the comparison is good for is saying where to look. It is what revealed
that the Kitchen Set's committed baseline had been wrong from the day it was
adopted, which no self-comparison could have caught. Mean display brightness of
the two renderers' images of the same stage, at the same camera and settings, is
the crudest possible measure and the one that separates "different" from
"missing":

| Scene | RMS vs hdCodex | mean | reading |
|---|---:|---:|---|
| StandardShaderBall Gold | 0.068 | 0.674 | its mirror now reflects the lights, which hdCodex does not draw at all |
| StandardShaderBall BubbleGum | 0.078 | 0.714 | |
| StandardShaderBall Glass | 0.112 | 0.677 | the largest deliberate divergence in the gallery: the glass holds the highlights of the five rect lights, and hdCodex's image of the same stage has none, because neither renderer used to draw a light. Dispersion still absent |
| Subdivision Feature Matrix | 0.134 | 0.310 | the creased cube is a cube again, now that subdivision tags reach the refiner |
| Pixar's KitchenSet | 0.056 | 0.226 | RMS fell by more than half once instanced meshes stopped losing their transform inside the prototype, and again when the stand-in sun learned which way is up: the stage is Z-up, and the sun's hardcoded Y-up direction had been running horizontally through the room |
| OpenChessSet | 0.045 | 0.556 | 0.199 four changes ago: a normal-map frame, then its dome kept its range and started being sampled where the light is, and now it is lit by that dome alone -- a dome is not in the light table, so the stand-in sun had been adding a second key light to a scene that lights itself |
| OpenPBR Playground | 0.246 | 0.402 | brighter than hdCodex now rather than darker; its float textures no longer clamp |
| Intel Sponza | 0.368 | 0.018 | hdCodex shades 137 `UsdPreviewSurface` materials as flat grey; hdClaude shades the brick and stone the asset authors, in an arcade lit by a stand-in sky and a stand-in sun, which now stands 70 degrees above the horizon and so reaches the floor and the far columns rather than raking the near wall. Roughness and metalness now reach those materials: the asset connects its scalar inputs to a nodegraph's three-component `outputs:rgb`, which `gallery/intel_sponza.usda` overrides to the single channel the maps carry |

Three of these moved *away* from hdCodex on 2026-09-07, when the analytic
lights became emitters a ray can hit. hdCodex does not draw a light either, so
its images have no light in any reflection, and the closer hdClaude gets to what
the scene actually describes the further it reads from that. The glass ball is
the clearest case and the largest divergence in the table.

Parity is not the goal where the two disagree about how much of the asset to
shade. What the comparison is for is finding the places where hdClaude is
missing something, and Sponza is now understood rather than suspect: the
estimator is confirmed by a white furnace -- a 0.8 Lambertian under a unit sky
renders 0.811 against a closed form of 0.800 -- and the same stage rendered
from outside is bright, textured and correct.

## External assets

The gallery stages are thin layers that reference assets living outside this
repository, so the repository stays small and carries no redistributed content.
Each scene below names its source. Paths are absolute in the committed `.usda`
files, matching the development workstation; adjust the `subLayers` path to
relocate an asset.

---

### Intel Sponza

![The Sponza courtyard in stand-in sun and sky: arcades of worn stone on both sides, sunlight falling across the left columns and the paving, the vaults in shade](gallery/intel_sponza.jpg)

**Source:** [Intel Graphics Research Samples](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html)

A large textured architectural scene. Its bound materials are USD-native
`UsdPreviewSurface` networks, which hdClaude shades through MaterialX's own
`ND_UsdPreviewSurface_surfaceshader` -- so this baseline is the test of that
path, not of a fallback.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=1024"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera PhysCamera001 gallery\intel_sponza.usda build\gallery-linear\intel_sponza.exr
```

**Current state.** The baseline was replaced on 2026-12-25. The one before was
nearly black and had been out of date for some time: a build from before
2026-11-14 already rendered this courtyard. The comparison below was made with
the dark image.

Renders its authored materials -- 137 of them, and 25
textures where there were none -- and is still much darker than hdCodex's
baseline of the same stage. The difference is now understood rather than
suspected, and it is two things.

The stage authors no light at all, so both renderers are showing their own
stand-in. hdCodex's is brighter, and hdClaude's is now bright enough to light a
room rather than a tenth of that, which is what the stand-in is for.

The larger part is that hdCodex shades all 137 materials as flat grey
`displayColor` while hdClaude shades the brick, stone and fabric the asset
authors, and an interior of dark albedo under sky-and-sun is genuinely dark.
Matching the brighter image would mean shading less of the asset. What would
close the gap honestly is a stage that authors its own lighting, and an
environment density that samples where the sky actually is -- uniform sphere
sampling spends most of its shadow rays on the ceiling of a covered arcade.

### OpenChessSet

![A marble chess set on a green stone board, all thirty-two pieces placed, under a studio HDRI](gallery/chess_board.jpg)

**Source:** [usd-wg/assets OpenChessSet](https://github.com/usd-wg/assets/tree/main/full_assets/OpenChessSet)

Instancing, HDR dome lighting, and many distinct materials. This is the scene
that most directly measures whether per-material dispatch scales.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=1024"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera renderCam gallery\chess_board.usda build\gallery-linear\chess_board.exr
```

**Current state.** All thirty-two pieces, in the right places, under the right
half of the HDRI. It took both: the pawns are a `PointInstancer` whose
instances hdClaude was not placing, and the dome was sampled half a turn out of
USD's orientation, so the scene was lit and backed by the wall behind the
camera.

The stone pieces author subsurface, and since 2026-09-08 they transport it: the
marble bleeds instead of reading as painted plaster.

The pieces were faceted and the board carried a fine herringbone until two
defects in how a normal map is read were fixed together: the tangent frame was
taken from a triangle edge rather than solved from the texture coordinates, so
every map was applied at a rotation that changed per triangle, and the maps
themselves -- 8-bit JPEGs on `vector3` and `float` nodes -- were being
sRGB-decoded, which tilts a flat normal map and exaggerates every bump. Every
material in this asset is a `<normalmap>`, so the set showed both at once.

Its dome then stopped being clamped. The 4k HDRI behind this scene is a float
image, and every texture was being quantised into eight bits, so the window and
the lamps that are the whole of its light were flattened to white. Restoring
the range made the image brighter, correct in the mean, and covered in
fireflies -- which is what uniform sphere sampling of a real HDRI produces --
until the environment gained a distribution built from its own luminance. What
the scene shows now is a room lit through a window, with the window's light
where it belongs. RMS against hdCodex has gone 0.199, 0.108, 0.060 across the
three changes.

**Open: this scene does not reproduce.** Its render differs from the committed
baseline by rms 1.6e-3 with a worst pixel of 0.53 against the gate's limit of
0.3, on 0.026% of the frame -- a handful of pixels, which is the shape of a
firefly rather than of a changed image. Nor is it deterministic: two
consecutive runs of one binary differ from each other by rms 3.7e-4 with a
worst pixel of 0.28. Rebuilt at `ad57ff5` it fails identically, so it predates
the displacement work that found it. The baseline is deliberately not
accepted, because adopting an image the next run will not reproduce would turn
the gate off for this scene. It is the only scene in the gallery in this state.

### StandardShaderBall Gold

![The StandardShaderBall in polished gold, on a backdrop printed with large numbers that the metal reflects](gallery/shader_ball_gold.jpg)

**Source:** [usd-wg/assets StandardShaderBall](https://github.com/usd-wg/assets/tree/main/full_assets/StandardShaderBall)

Artistic-metalness conductor response.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\shader_ball_gold.usda build\gallery-linear\shader_ball_gold.exr
```

**Current state.** The conductor reads as metal, the inner shell is neutral,
and the ground now carries the region of its texture that it should -- the same
numbers in the same places as hdCodex. This scene found two texture defects:
every texture was uploaded upside down, and the ground and all five walls
author their UVs face-varying, which hdClaude used to reject and shade from
barycentrics instead.

> **Asset note, shared by all four shader balls — for the asset's authors.**
>
> `materials/neutral`, which the StandardShaderBall binds to the **base** and to
> the **internal sphere**, ships `maps/neutral.ACEScg.exr` — the
> "Material Preview - 4 cm Grid" lettering the asset's own
> `thumbnails/standard_shader_ball_scene.png` shows around the plinth. Its
> MaterialX surface never reads it.
>
> `neutral`'s `outputs:mtlx:surface` points at a **NodeGraph**, not at a shader,
> and that nodegraph holds *two* surface shaders. Which one its `outputs:out`
> reaches is chosen by a `material_model` variantSet on the enclosing
> `materials` Scope, whose values are `standard_surface` and `OpenPBRSurface`.
> The asset defaults it to `OpenPBRSurface`.
>
> The two variants of `neutral` are not equivalent, and they are meant to be:
>
> - `standard_surface` selects `mtlxstandard_surface1`, which has
>   `inputs:base_color.connect -> mtlximage1`, the correct EXR. The plinth is
>   lettered.
> - `OpenPBRSurface` selects `open_pbr_surface1`, which has **no `base_color`
>   connection at all**. The whole of its reachable network is `emission_color`
>   and `emission_luminance`, both fed from `mtlximage2` — an `ND_image_vector3`
>   with no `inputs:file` authored — plus `specular_weight = 0`. `mtlximage1` is
>   not reached, and the plinth is blank.
>
> Checked, rather than argued: flipping `material_model` to `standard_surface` on
> the unmodified asset reaches `mtlximage1` and the map, with no override of any
> kind. The two variants are otherwise identical — same emission wiring, same
> zero specular — so the OpenPBR one is short exactly one connection.
>
> The sibling materials say the same thing from the other side. `sss_bars` and
> `uvgrid` wire `base_color -> mtlximage1` on **both** of their surface shaders,
> so both of their variants are complete; only `neutral`'s OpenPBR one is not.
> And `neutral`'s third representation, `outputs:surface` ->
> `usdpreview/usdpreviewsurface1`, reads the map into `diffuseColor`. So a
> renderer taking the `mtlx` context under the asset's own default selection is
> the only one that loses the lettering, which is what hdClaude did until
> 2026-09-08.
>
> A second, smaller thing in the same material: `mtlximage2` has no `inputs:file`
> and is wired to both emission inputs. hdClaude reads such a node's *default*
> rather than the magenta missing-texture placeholder — a node with no file is an
> ordinary authored value, not a broken asset reference — so it contributes
> nothing and nothing warns about it.
>
> **What this repository does about it.** The four `gallery/shader_ball_*.usda`
> entrypoints sublayer the asset and author the one missing connection as a local
> `over` on `neutral/mtlx/open_pbr_surface1`. The vendored asset is not edited,
> and removing those four overrides reproduces it as published.
>
> Selecting the `standard_surface` variant instead would also produce the
> lettering, and is not what this gallery does. That variantSet is on the
> `materials` Scope, so it would switch `neutral`, `sss_bars` and `uvgrid` to a
> different surface model while the example material, the box and the walls stay
> on `OpenPBRSurface` — three separate `material_model` variantSets, all of which
> the asset defaults to OpenPBR. These scenes are meant to render the asset in
> the configuration it publishes; the override keeps that and repairs the single
> connection, where flipping the variant would work around it and hide it.


### StandardShaderBall Glass

![The StandardShaderBall in clear glass, with the printed backdrop visible through and reflected in it](gallery/shader_ball_glass.jpg)

**Source:** [usd-wg/assets StandardShaderBall](https://github.com/usd-wg/assets/tree/main/full_assets/StandardShaderBall)

Spectral dielectric transmission, dispersion, and total internal reflection.
The scene where four hero wavelengths earn their cost.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\shader_ball_glass.usda build\gallery-linear\shader_ball_glass.exr
```

**Current state.** Transmits, and since the plinth carries its authored
lettering the refracted image through the ball is legible rather than a blank
grey -- which is most of what this scene is for. It rendered opaque black until
the integrator stopped evaluating refractions with the reflection closure, which
is the defect this scene exists to catch. The cut ends of its ring were black until
2026-12-26: light reaches them along the ring, by more reflections than the eight
bounces it was rendered with.

The plinth and the internal sphere are shaded through a local override; see the
asset note under [StandardShaderBall Gold](#standardshaderball-gold).


### StandardShaderBall BubbleGum

![The StandardShaderBall in pink coated plastic on the same printed backdrop](gallery/shader_ball_bubblegum.jpg)

**Source:** [usd-wg/assets StandardShaderBall](https://github.com/usd-wg/assets/tree/main/full_assets/StandardShaderBall)

Subsurface transport and image textures.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\shader_ball_bubblegum.usda build\gallery-linear\shader_ball_bubblegum.exr
```

**Current state.** Subsurface is transported. The asset authors
`subsurface_color (1, 0.22, 0.493)` with a radius of `(1, 0, 0.068)` at a scale
of 0.0325, so red has a mean free path of 0.0325 where green has none at all and
blue has 0.0022: red travels through the thin parts of the ball and the other
two do not, which is why the pink deepens and the thin handle lights from
within. It read as a flat diffuse surface until 2026-09-08, because
`subsurface_bsdf` published a medium and never sampled a direction into it.

The colour is OpenPBR's `subsurface_color`, which is documented as the light
that comes back *out* and is not the fraction of a collision that survives; van
de Hulst's inversion between them is what makes the ball render the colour it
was authored with rather than about a third of it. The green channel's zero
radius is the case that has to be regularized, and OpenPBR's own text says so.

What is missing: there is no next-event estimation at a scattering vertex, so
the interior is lit only by what its walk runs into on the way out, and the
walk's collision cap is reached rather than avoided where the mean free path is
small against the object -- which biases where the light leaves, not how much of
it there is.

The plinth and the internal sphere are shaded through a local override; see the
asset note under [StandardShaderBall Gold](#standardshaderball-gold).


### StandardShaderBall Honey

![The StandardShaderBall in amber honey on the same printed backdrop, golden where the shell is thin and deepening to red where the light passes through the most material](gallery/shader_ball_honey.jpg)

**Source:** [usd-wg/assets StandardShaderBall](https://github.com/usd-wg/assets/tree/main/full_assets/StandardShaderBall),
with an `open_pbr_surface` authored in `gallery/openpbr_honey.mtlx`

An interior medium, which is a different thing from a tinted surface. OpenPBR
hands a transmissive material's colour to its *volume* whenever
`transmission_depth` is above zero -- the surface tint is deliberately dropped --
so this scene renders identically to clear glass in any renderer that publishes
the medium and never transports it, which is what hdClaude did until 2026-09-07.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\shader_ball_honey.usda build\gallery-linear\shader_ball_honey.exr
```

**Current state.** Renders, with Beer-Lambert absorption over the distance each
path travels inside the shell and a random walk for the scattering the asset
authors at 0.9, which is what makes it cloudy rather than a clear amber.
Both coefficients are spectral, and the walk weighs the four lanes' densities
against each other by the balance heuristic once per walk. Its albedo is
(1.0, 0.552, 0.229) -- red scatters losslessly and blue is absorbed -- and that
ratio survives being resolved to wavelengths only because the medium is carried
as an extinction and an albedo rather than as two coefficients fitted to spectra
separately, which is what deepened the amber on 2026-09-08. There is still no
next-event estimation at a scattering vertex, so the medium is lit by what
enters it and the estimate is noisier than an opaque surface's.

The plinth and the internal sphere are shaded through a local override; see the
asset note under [StandardShaderBall Gold](#standardshaderball-gold).


### Pixar's KitchenSet

![A crowded kitchen at dusk: a blue refrigerator papered with notes on the right, a green stove beside it, a counter of crockery and utensils, a stool and a rug, and a table with a red chair and a red mug in the left foreground](gallery/pixar_kitchen.jpg)

**Source:** [OpenUSD Kitchen Set](https://openusd.org/release/dl_kitchen_set.html)

Authored Z-up coordinates, deep instancing, and unbound meshes that fall back to
`displayColor`. Also the subdivision performance reference.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera renderCam gallery\pixar_kitchen.usda build\gallery-linear\pixar_kitchen.exr
```

**Current state.** Renders, in 17.6 s where it was once the most expensive scene
in the gallery at about two minutes. It used to lose the Vulkan device inside scene publication;
the cause was an acceleration-structure scratch address that did not meet
`minAccelerationStructureScratchOffsetAlignment`, which is a build requirement
no allocator enforces. Its unbound meshes fall back to `displayColor` as the
asset intends.

Until recently its refrigerator, stove, table and chairs were simply not in the
image, and the props that were had drifted into the air. Nothing was missing:
all 1788 mesh instances the stage holds were published, each at its instancer's
placement and *without* its own transform inside the prototype, which 1460 of
the 1462 meshes have. Every model's parts therefore collapsed onto that model's
origin. It is the defect that says most about this gallery's limits -- the gate
compares a render against its own committed baseline, so it could never flag a
baseline that was wrong when adopted, and it took hdCodex's image of the same
stage to see it. RMS against hdCodex fell from 0.194 to 0.074.

### Collective Project 001

![An orange robot with two antennae, one hand raised, standing in a spotlight against a dark magenta wall](gallery/collectiveproject001.jpg)

**Source:** [usd-wg/collectiveproject001](https://github.com/usd-wg/collectiveproject001/blob/main/shots/s001_001/index.usda)

UsdSkel deformation through Hydra `extComputation`, and per-face material
subsets. The scene that exercises in-place BLAS update under deformation.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --purposes render --camera mono --frames 1246 C:\Users\paolo\Desktop\code\collectiveproject001\shots\s001_001\index.usda build\gallery-linear\collectiveproject001.exr
```

**Current state.** Renders: the skinned character deforms through its
`ExtComputation`, the per-face material subsets read correctly, and the
electric arc between the antennae is a curve primitive reading a float geomprop
this renderer does not carry, so it takes that geomprop's zero and shades
white. It needed `UsdPrimvarReader` rewritten into the `geompropvalue` it
wraps, which MaterialX cannot read through a nodegraph interface.

The eye is a lens. Until 2026-09-08 it was frosted glass, and nothing in the
asset asked for that: its face is a `standard_surface` with `transmission 1` and
a clear interior, but `standard_surface` instantiates `subsurface_bsdf`
unconditionally and has no volume node at all, so hdClaude's hand-off filled
every transmissive material of that kind with the default subsurface medium --
a dense scattering interior nobody authored. The concentric rings behind the
lens are what the fix looks like.

The eye's glow is dimmer than it was until 2026-12-24, by 2.23. The glowing disc
is seen through the lens and nothing closes the glass off before it, so its light
counts as given off inside the glass, where radiance is larger by the square of
the index, 1.5 here. What an emitter authors is its radiance outside
([docs/implementation-notes.md](docs/implementation-notes.md), 2026-12-24).

The spotlight is softer and dimmer than it was until 2026-11-15, and so is
everything its bounce lights. It is a rect light shaped to a 45-degree cone
at softness 0.75, and hdClaude read the softness backwards: its pool had a
hard edge, fading only over its last six degrees. UsdLuxShapingAPI fades it
from a quarter of the cone angle outward, from 11 degrees to 45. Rendered with
only the old shaping function restored, this frame matches the earlier
baseline to an RMS of 0.0001, so the shaping is the whole of the change.

### OpenPBR Playground

![A child's craft table under a desk lamp, crowded with toys, jars and paper, with strings of small lights behind it](gallery/openpbr_playground.jpg)

**Source:** [OpenPBRShaderPlayground](https://github.com/DigitalProductionExampleLibrary/OpenPBRShaderPlayground/blob/main/ShdrPlygrnd/ShdrPlygrnd_OpenPBR.usda)

The MaterialX/OpenPBR reference. This is the scene hdClaude's whole shading
commitment is aimed at: every material here must compile and execute through
the `genglsl_pt` target with no approximation and no fallback
([docs/materialx-codegen.md](docs/materialx-codegen.md) 8).

It is also the scene on which hdCodex reproducibly lost the Vulkan device.
Recorded here so the first hdClaude run of it is treated as evidence.

```cmd
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --purposes render --camera renderCam_mainCU gallery\openpbr_playground.usda build\gallery-linear\openpbr_playground.exr
```

**Current state.** Daylight falls through the windows, on the wall behind the
table, on the cloth and under the chair. The asset stands two cards in the walls
(`window` and `window_scrnRT`) whose opacity is a picture of a window, and since
2026-10-28 light passes where that picture is clear. The baseline kept until
2026-12-25 had them solid. The scene also hung the GPU between 2026-12-24 and
2026-12-25
([docs/implementation-notes.md](docs/implementation-notes.md), "The Playground
hung the GPU").

Its green jar and the purple toy on the shelf transport
subsurface as of 2026-09-08; both read as opaque diffuse before that.

Its 85 UDIM textures also find the tile they belong to as of the same day. Every
tile of a set used to be shaded with the set'"'"'s first existing image, which for a
single-tile set is right and for this scene was not: the rolled mat on the shelf
was grey rather than teal, the toy beside it had lost its colour, the jar its
label, and the books their separate covers.

It renders after three unrelated refusals were resolved:
`mx_aastep`'s `dFdx`, an `open_pbr_surface` input this MaterialX does not
declare, and eighty-five UDIM textures whose `<UDIM>` token opened nothing. All
100 of its textures load: the ones that did not were a UDIM set authored on
tile 1003 rather than 1001, and three 16-bit masks this renderer used to
refuse -- not, as it looked, a missing TIFF decoder.

It was also a blizzard of fireflies on every surface, and that turned out not
to be a sampling problem: 132 of its material nodes are `<normalmap>`, and both
of the defects the chess set exposed -- an edge-derived tangent frame and
sRGB-decoded data maps -- perturb a normal into directions the surface never
faces, which is a firefly generator. With those fixed the film is still the
noisiest in the gallery, which is what an interior lit through small emitters
looks like while the analytic lights have no MIS of their own, but it is noise
rather than a hash. Its 195 meshes that author face-varying `primvars:normals`
are also read now, though most of them are `catmullClark` and so take the limit
surface's normals rather than the cage's.

Its float textures then stopped being quantised into eight bits, which
brightened it: it now reads brighter than hdCodex where it used to read darker,
and RMS against that baseline moved the wrong way, 0.235 to 0.262. That is a
real change in the right direction being measured against a baseline this
renderer is not yet trying to match. What it costs is time -- 55 seconds to
103 -- because a hundred textures at sixteen bits a channel is twice the
sampler bandwidth. The scene has no dome light, so the environment distribution
does nothing for it, and the firefly cluster on the toy aeroplane's fuselage is
still there: one material, not the whole image, and not yet diagnosed.

**Three of its five lights cast no shadows, and it was not the asset's doing**
(2026-09-16). `sun_screenRight`, `moonLight_screenLFT` and `LEDmeetMat` declare
`bool inputs:shadow:enable` and give it *no value*, without applying
`UsdLuxShadowAPI`. The fallback of true that UsdLux documents belongs to that
API schema, so a prim which does not apply it has no fallback for the property
at all -- `GetAttributeFallbackValue` reports the name as absent from the prim
definition. And an attribute that exists without a value is worse than one that
does not: `UsdImagingDataSourceAttribute::GetTypedValue` zero-initialises when
neither the attribute nor a schema fallback answers, so `false` reaches every
Hydra render delegate. The rig demonstrates both halves at once, because
`mainLamp_spill_AL` does not declare the property at all, arrives with no value,
and is shadowed as a light with no shadow controls should be.

Those three therefore lit the room *through its walls*, and did it again at
every bounce: a third of the frame's light. The scene's mean falls from 0.260 to
0.169 with them shadowing, and the image stops being a flat wash and reads as a
room lit by its lamp. The gallery entry applies `ShadowAPI` to the three prims
and authors no value -- the smaller claim, since it says only that these lights
have shadow controls and lets the specification supply the rest -- and the
render is bit-identical to authoring `true`. Reported to the asset's author; the
UsdImaging half is a defect every Hydra renderer inherits.

A previous session had seen those same three lights reported as unshadowed,
believed it, and written it into `shade.comp.glsl` as a fact about the asset. The
reasoning built on it was sound and its premise was a library defect.

**An albedo of four.** Its `paper`, `paperPlans` and `OJfoam` drive
`subsurface_color` through a `colorcorrect` node with `gain = 4`. A subsurface
colour is an albedo, and the thin subsurface lobe's estimate is exactly
`color * weight`, so every scatter multiplied a path by four: invisible at eight
bounces, and 4^32 at thirty-two. The scene's mean went 0.166, 0.181, **1.53** as
the bounce limit rose, with 253 pixels above 100 and a peak of 124,828 -- not a
scene converging. hdClaude clamps a colour used as an albedo to [0, 1] where it
is used, as it already did for the volumetric subsurface lobe and for a medium's
single-scattering albedo, and the ladder converges: 0.159, 0.164, 0.168.
`scripts/check_scene_materials.py` names the three materials, since a
texture-driven value cannot be attributed from the host.

**Against Karma.** Rendered through the same `usdrecord` command, hdClaude
carried 4.6 times Karma CPU's light. 1.74 of that was the shadow defect above;
most of the rest is bounce depth, since Karma defaults to two diffuse bounces
against this renderer's eight -- with `karma:global:diffuselimit = 8` the ratio
is 1.56. What remains is fill rather than brightness: isolating the dome light
and banding by luminance, the two agree to within 3-6% in the bands holding 62%
of Karma's light and differ only in the three darkest. Neither renderer is the
standard, so both were measured against
[tests/usd/closed_form_rect_light.usda](tests/usd/closed_form_rect_light.usda)
and [tests/usd/closed_form_cavity.usda](tests/usd/closed_form_cavity.usda),
whose answers are known: hdClaude reads 0.119279 and 0.204642 against 0.119728
and 0.2; Karma reads 0.094759 and 0.759176.

**And again at thirty-two bounces, on the other side of the paper** (2026-12-26).
That clamp was on the lobe light goes through. The one it comes back from,
`oren_nayar_diffuse_bsdf`, still took the colour of four, and two of the paper
sheets on the shelf's side hang 0.04 units apart: light between them gained at
every bounce. The mean read 0.187, 0.195, 0.205 and **1.03** at 8, 16, 32 and 64
bounces, so eight already carried some of it. With both lobes clamped it is 0.1600,
0.1629, 0.1630 and 0.1632, and the picture is darker than the baselines before it,
most of all around the paper.

It does have a dome light -- `aiSkyDomeLight1`, with a latitude-longitude map --
and an earlier note here saying it has none was wrong. On its own that dome
accounts for 0.0878 of the frame's 0.160.

It is also the scene on which hdCodex reproducibly lost the Vulkan device.
hdClaude renders it in a minute.

### Subdivision Feature Matrix

![Six subdivision test shapes on a flat blue-grey ground: a dark textured sphere, a sharp-edged brown cube, and a small cyan form above; three quads below, the middle quad split olive and violet by its two material subsets](gallery/subdivision_features.jpg)

A renderer-owned scene isolating six subdivision paths: an indexed face-varying
UV seam, a Catmull-Clark cube with edge creases and a sharp corner, a Loop
tetrahedron, a Catmull-Clark grid with a holed coarse face, two coarse-face
material subsets, and MaterialX displacement on a bilinear patch.

```cmd
set "HDCLAUDE_ENABLE_SUBDIVISION=1"
set "HDCLAUDE_SUBDIVISION_LEVEL=2"
set "HDCLAUDE_ENABLE_DISPLACEMENT=1"
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\subdivision_features.usda build\gallery-linear\subdivision_features.exr
```

**Current state.** Renders, and is the cheapest scene in the gallery. The
displacement panel is no longer flat: its graph is `u - 0.5` scaled by 1.1, a
ramp across the patch rather than a bump, so the quad tilts about its vertical
axis by a little over half a unit at each edge -- which is what that graph
says and what the scene was authored to show.

The creased cube was a smooth brown blob until 2026-09-07, when subdivision
tags started reaching the refiner. Its creases, corners and boundary rule had
been dropped on the way in, so the one shape in the gallery whose whole purpose
is to prove creases survive refinement was proving the opposite -- against a
baseline that had recorded the rounded version as correct.

The UV-seam sphere was a flat magenta until 2026-09-07: its material named
`newzealand_height_map.png`, which lives under `gallery/textures/`, so the file
was never found and hdClaude drew the failure placeholder it draws for a texture
it cannot read. The baseline had encoded that placeholder since the scene was
adopted, so the seam test asserted nothing about a seam -- the gate only ever
compared one flat colour against the same flat colour. `check_usd_materials.py`
found the broken path on its first run, which is the argument for the tool in
one line.

### Sphere Refinement

![Four bumpy brown spheres receding across a grey-blue plain under a blue sky, each smaller than the last, the nearest showing its displaced silhouette](gallery/sphere_refinement.jpg)

A renderer-owned scene for adaptive refinement, and the only gallery entry
rendered with it on. Six identical spheres of radius 1 differing only in where
they are: four in frame at 8, 16, 32 and 64 units, one well to the right of the
frustum, and one behind the eye.

```cmd
set "HDCLAUDE_ENABLE_SUBDIVISION=1"
set "HDCLAUDE_SUBDIVISION_LEVEL=6"
set "HDCLAUDE_ADAPTIVE_SUBDIVISION=1"
set "HDCLAUDE_SPHERE_RADIAL=24"
set "HDCLAUDE_SPHERE_AXIAL=16"
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\sphere_refinement.usda build\gallery-linear\sphere_refinement.exr
```

**Current state.** Rendered per face, which is what the ground is here to
show. It is a grid of 256 quads running from just behind the camera to well
past the last sphere, and its near faces are tessellated 64 segments to a side
where its far faces are tessellated 16 -- a spread no single level can cover,
since a level chosen for the horizon is missing in the foreground and one
chosen for the foreground is wasted on the horizon. 422 of its 1024 sides have
nothing in frame at all and are held at the floor rather than dropped. The four spheres read 8, 8,
4 and 1 at the sides facing the camera, and the two off-screen ones read 1: a
reduction rather than a cull, because neither is drawn by a camera ray and both
still reach the film through the dome and through the ground.

Nothing cracks, and that is measured rather than asserted. The renderer files
every sample on a side under that side's identity and how far along it the
sample is, both named the same way by whichever face is asking, and reports the
largest disagreement it finds: 0 for most of these meshes and 6.7e-08 at worst,
which is float rounding on a sphere of radius one. It is zero by construction
rather than by luck -- the rate belongs to the side rather than to either face,
and the positions come from evaluating the limit surface rather than from a
refined cage, so two faces tessellated differently are sampling the same curve
at the same parameters. The end caps are Gregory patches for the same reason:
around an extraordinary vertex, which every pole of a sphere has, a B-spline
cap is only approximately continuous with the regular patches beside it.

Read per mesh instead, each doubling of the distance costs exactly one level --
3, 2, 1, 0 across the four in frame -- which is the claim the projected-size
arithmetic rests on. The ground asks for level 16 that way and is held at 6 by
the ceiling; uniform refinement at that level renders 18,284,546 triangles for
the spheres alone where the whole frame here renders 641,994.

It also exercises two things a sphere could not do before. Its cage is
hdClaude's rather than OpenUSD's, so the density is a render setting instead of
a pair of `static constexpr` tens; and it carries face-varying texture
coordinates, without which the displacement would read a single texel at every
vertex and swell each sphere by a constant.

### New Zealand Height Map

![A dark brown quad seen in perspective, with the two islands of New Zealand standing out of it in green relief, the Southern Alps a ridge of peaks along the lower island](gallery/newzealand_heightmap.jpg)

One authored bilinear quad displaced by a MaterialX `ND_image_float` height map
after uniform level-6 refinement. The same map drives surface colour, so texture
resolution and UV orientation are visible independently of the displaced
silhouette. The texture is committed under `gallery/textures/`.

```cmd
set "HDCLAUDE_ENABLE_SUBDIVISION=1"
set "HDCLAUDE_SUBDIVISION_LEVEL=6"
set "HDCLAUDE_ENABLE_DISPLACEMENT=1"
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\newzealand_heightmap.usda build\gallery-linear\newzealand_heightmap.exr
```

**Current state.** The map reaches the surface and now moves it. Both islands
are legible in the quad's colour, which is what says the image node, the UV
orientation and the texture resolution are all right, and the same scalar
raises the terrain: the Southern Alps are a ridge of peaks along the lower
island and the North Island's ranges stand up behind them, at the 0.3 units
the graph's scale asks for.

The normals are recomputed from the moved positions, because the array the
refiner produced describes the flat quad and shading a mountain with it would
light a surface that is not there. On this asset that is worth rms 4.1e-4 and
at most 0.037 in a pixel -- small, because the terrain is mostly flat, and not
because the normals go unread: forcing every one of them to (1, 0, 0) moves
8.6% of the frame where recomputing them moves 0.004%.

### Cull Volumes

![Six stations of simple shapes on a grey ground. Back row: an orange column reduced to two floating rings, a blue box with its near top corner cut away to show its lit inside, and a green column sliced on the slant beside a whole pink sphere. Front row: three white spheres, the middle one with a black hole in its upper left, the right one whole but with the far end of its shadow cut off](gallery/cull_volumes.jpg)

A renderer-owned scene for the proposed cull volume schema
([extensions/cullVolume](extensions/cullVolume/README.md)), one setting per
station. Every volume's `cullLink` collection includes only its own station,
so the ground and the other stations are never culled. Read back row then
front row, left to right:

| Station | Volume | What it shows |
|---|---|---|
| Inverted | two inverted cubes | a column kept only inside the union of the two, as two floating rings, with ring-shaped shadows |
| Cube, all rays | a cube around the box's near top corner | the camera sees into the box, and sunlight enters through the same opening |
| Plane | a tilted `PlaneCullVolume`, the sphere excluded | the column is cut on the slant; the sphere crosses the plane and stays whole |
| Reference | none | the sphere the next two are compared against |
| Primary rays only | a sphere-shaped bite | the camera sees into the sphere; its shadow is the reference's |
| Secondary rays only | the same bite | the sphere looks whole; the far end of its shadow is gone |

The bite sits on the sphere's upper-left edge as the sun sees it. A shadow ray
is blocked by any part of its chord through the sphere, so only where the
whole chord is inside the bite does light pass; a bite on the sphere's sunlit
side removes no shadow at all, which is what the first draft of the scene
showed.

The volumes reach the renderer only through the UsdImaging adapter built with
hdClaude (`HDCLAUDE_BUILD_CULL_VOLUMES`, on by default). Without it the stage
renders as if it had no volumes, and the gate fails.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=1024"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
render_claude.bat --imageWidth 1024 --colorCorrectionMode disabled --camera camera gallery\cull_volumes.usda build\gallery-linear\cull_volumes.exr
```

**Current state.** Renders as the schema's rules describe, at 5.3 s of
tracing.

The inside of the primary-only sphere is black, and should be. For every ray
but the camera's, the sphere is still closed, so nothing lights its inside.
It is not exactly zero: it measures 0.0049 in the linear image, against 0.86
on the sphere's lit side. That is sparse coloured fireflies, and a closed
sphere with no cull volume, seen from inside, shows the same pattern. So it
is a light leak through closed meshes that predates cull volumes, and is
recorded in the
[implementation notes](docs/implementation-notes.md#2026-10-22----light-inside-closed-meshes).

### Cornell Box

![The Cornell box: a red wall on the left and a green one on the right, white ceiling, back wall and floor, a tall block back left and a short one front right, all lit warm orange by a small square light in the ceiling](gallery/cornell_box.jpg)

**Source:** [Cornell Box Data](https://bowers.cornell.edu/computer-graphics/data#cornellbox),
Cornell Program of Computer Graphics. The physical box's measured geometry,
camera, light, and the reflectance spectra of its three paints. The stage is
generated by [`scripts/cornell_box.py`](scripts/cornell_box.py), which holds
the published numbers verbatim and says where the page is silent (units, and
the light's reflectance). Edit the script, not the `.usda`.

The geometry is the measured quads, deliberately not squared up, in
millimetres. The camera is the published 35 mm lens on a 25 mm film, 800 mm in
front of the open side. The paints are Lambertian MaterialX diffuses, and the
light is a 130 x 105 mm `RectLight` in a hole cut in the ceiling.

**Spectral as measured.** The light carries its measured emission (four
samples) through the draft UsdLux physical-lighting proposal's
`PhysicalLightIlluminantAPI` -- `physical:illuminant = "custom"` and
`physical:customIlluminant` -- which resamples it to 5 nm by ASTM E308
([usd-proposals.md](docs/usd-proposals.md)). Each paint carries its measured
reflectance (76 samples, 400-700 nm) through hdClaude's own
`hdclaude:spectrum:*`, since no proposal covers material spectra yet
([spectral-rendering.md](docs/spectral-rendering.md) 6). Both sit beside the
colour any other renderer reads. The light's emission is nothing at 400 nm and
rises to its peak at 700, which is why the white paint renders orange. The 1991
photograph is warm for the same reason, and this is not a white-balance error:
the film is D65-referred.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=1024"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
set "HDCLAUDE_LIGHT_GEOMETRY=1"
render_claude.bat --imageWidth 1024 --camera camera gallery\cornell_box.usda build\gallery-linear\cornell_box.exr
```

**Current state: matches an independent solution.** This scene does not just
look plausible: it is checked against an answer. Every surface is flat and
Lambertian, the case the radiosity equation solves without Monte Carlo, so
`usd_cornell_box` ([tests/usd/cornell_box_reference.py](tests/usd/cornell_box_reference.py))
solves it independently, per nanometre from 400 to 700. It gathers at every
pixel of eight windows and compares the linear EXR at 64 bounces:

| Window | Reference (linear sRGB) | Render | Off by |
| --- | --- | --- | --- |
| Light, seen directly | 66.704, 35.196, 8.800 | 66.575, 35.243, 8.783 | 0.19% |
| Ceiling | 0.3285, 0.1219, 0.0261 | 0.3295, 0.1213, 0.0258 | 0.49% |
| Back wall | 0.8952, 0.4594, 0.1076 | 0.8965, 0.4615, 0.1078 | 0.44% |
| Red wall | 0.4645, 0.0205, 0.0006 | 0.4665, 0.0205, 0.0006 | 0.43% |
| Green wall | 0.1305, 0.2123, 0.0024 | 0.1306, 0.2117, 0.0024 | 0.29% |
| Floor | 0.6713, 0.3134, 0.0772 | 0.6691, 0.3128, 0.0770 | 0.33% |
| Short block, top | 0.6009, 0.3160, 0.0753 | 0.6043, 0.3158, 0.0751 | 0.57% |
| Tall block, front | 0.2703, 0.1370, 0.0301 | 0.2698, 0.1368, 0.0300 | 0.47% |

"Off by" is the worst channel carrying at least a tenth of the window's
brightest, relative to itself. The gate is 1.5%. The same box with the paints
given only their D65 colours misses by up to 5.39%, on the red wall. That is
the test's control: it shows the comparison can see whether the measured
spectra are used. RGB and spectrum agree under D65, and this light is not D65.

What the image does not have that the physical box does:

- **The light's reflectance of 0.78.** A UsdLux light is not a surface and
  reflects nothing. The reference solved with it brightens every window by
  0.8%.

At the gallery's 32 bounces nothing measurable is missing for want of more of
them. At eight the image was 0.2% darker.

The light's opening is drawn because the gallery turns light geometry on. Both
1991 photographs show it black.

82,880 pixels of the film go slightly negative, down to -0.008. The
first the scan reports lie along the box's outer edge, where it meets the black
outside, and the rest wherever a channel is truly near zero, such as the red
wall's blue at 0.0007. There a single hero-wavelength sample taken through the
XYZ-to-sRGB matrix can land below zero. Every window's mean is positive and
agrees with the reference.

### Underwater

![Seen from above a calm green sea under an overcast sky: a glowing cream sphere, a chrome one and a red one hang in the air, with their reflections in the water and three more spheres faintly below it](gallery/underwater_above.jpg)

![Seen from under the water, looking up: the same three spheres, muted to green and brown by the water, and above them the bright window of the sky with the spheres in the air bent into it](gallery/underwater_below.jpg)

![Half in the water: a water line crosses the picture, with bright sky and three spheres above it and dark green water with three larger, dimmer ones below](gallery/underwater_split.jpg)

A renderer-owned scene for a camera in a medium
([docs/camera-medium.md](docs/camera-medium.md)). The same three spheres, an
emitter, a chrome and a plastic, are in the air and under water that absorbs and
scatters as measured for Jerlov's ocean type II. Everything is in physical units,
and each camera has its own exposure. The three images are three cameras of one
stage: `above`, `below`, and `split`, whose near plane the water crosses.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=1024"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
set "HDCLAUDE_LIGHT_GEOMETRY=1"
render_claude.bat --imageWidth 1024 --camera above gallery\underwater.usda build\gallery-linear\underwater_above.exr
render_claude.bat --imageWidth 1024 --camera below gallery\underwater.usda build\gallery-linear\underwater_below.exr
render_claude.bat --imageWidth 1024 --camera split gallery\underwater.usda build\gallery-linear\underwater_split.exr
```

**Current state.** What refraction should do is there to see. From below, the
whole sky is inside one bright window overhead, and outside it the surface
mirrors the water. In the film the water keeps a fine grain at this sample count, since the sky is only
found by scattering or refracting into it. The sky is overcast for that reason.

### Caustics Pool

![A pool of clear blue-green water seen from above one corner, with a net of bright lines over its floor, a red ball half broken up by the waves, and faint light thrown on the white walls](gallery/caustics_pool.jpg)

A renderer-owned scene for caustics ([docs/caustics.md](docs/caustics.md)). A sun
shines on a rippled pool a metre deep. The waves gather it into a net of light on
the floor and the ball, and reflect more of it up the two white walls. No path
from the camera finds a sun this small through moving water, so photons are sent
from it.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=1024"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
set "HDCLAUDE_LIGHT_GEOMETRY=1"
render_claude.bat --imageWidth 1024 --camera camera gallery\caustics_pool.usda build\gallery-linear\caustics_pool.exr
```

**Current state.** Renders the net sharp, and nearly free of noise in the film too. Two runs of
this scene do not agree to the bit, as those of most scenes here do, so its ray
and hit hashes move from run to run.

### Terrarium

![A glass tank in a dark room, planted with a mangrove, broad ribbed leaves and creepers on a shore that slopes under clear water, lit only by the round lamp on its lid](gallery/terrarium.jpg)

![The same tank seen along the water's surface, which the front pane cuts: seedlings and prop roots stand in it, with gravel and sunken leaves below](gallery/terrarium_shore.jpg)

![Large ribbed leaves under the lamp, light coming through the blades, with a pale branch and hanging creepers above them](gallery/terrarium_leaves.jpg)

A renderer-owned scene: a 60 by 36 by 40 cm tank of 6 mm glass, 11 cm of water at
one end and a shore at the other. One stage and three cameras. Its only light is a
spot light in the lamp, above a glass lid, so everything seen is lit through
glass, and what is under water through that as well: all of it is caustics from a
lamp ([docs/caustics.md](docs/caustics.md)). The broad and the round leaves and the
mushrooms are closed bodies that light scatters inside; the grasses, ferns and
everything in the water are thin-walled sheets, since a medium cannot be nested in
another.

It is put together as an asset library. Each file in
[gallery/terrarium/assets](gallery/terrarium/assets) is one asset, referenced once
as a class, `/_class_/<asset>`; what stands in the scene, `/World/<asset>001` and
so on, is an instance that inherits from it, as is every prototype of the point
instancers. An opinion on a class reaches all of its placements. The meshes are too
large for git; write them once with `python scripts/generate_terrarium.py`, which
needs `pxr` and `numpy`.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=4096"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
set "HDCLAUDE_LIGHT_GEOMETRY=1"
render_claude.bat --imageWidth 1024 --camera camera gallery\terrarium.usda build\gallery-linear\terrarium.exr
render_claude.bat --imageWidth 1024 --camera shore gallery\terrarium.usda build\gallery-linear\terrarium_shore.exr
render_claude.bat --imageWidth 1024 --camera leaves gallery\terrarium.usda build\gallery-linear\terrarium_leaves.exr
```

**Current state.** Renders. The leaves glow where light comes through them, and the
water, its cut edge at the pane and what lies in it read as they should. The film
has grain in the dark corners, which only see light that has gone through the lid
and bounced, and coloured specks among the plants; the denoiser removes both, and
softens the plants in the darkest of them. Like the pool, it does not repeat to
the bit.

### Flooded KitchenSet

![Pixar's Kitchen Set half under water: above the line the walls, cabinets, pans and blue refrigerator in low sun; below it the table, a red chair and drawers in green water, crossed by bright lines of refracted sunlight](gallery/pixar_kitchen_flooded.jpg)

**Source:** [OpenUSD Kitchen Set](https://openusd.org/release/dl_kitchen_set.html),
in 1.1 m of open water.

The larger example of both of the above: a water surface made of instanced tiles
of an FFT sea, a camera half in it, and a low sun whose caustics cross everything
under water and, off the surface, the ceiling. The scene has no camera, being one
to walk around in, so
[gallery/pixar_kitchen_flooded_camera.usda](gallery/pixar_kitchen_flooded_camera.usda)
adds the one used here. The water's mesh is too large for git; write it once with
`python scripts/generate_flooded_kitchen.py`.

```cmd
set "HDCLAUDE_SAMPLES_PER_PIXEL=2048"
set "HDCLAUDE_SAMPLES_PER_FRAME=32"
set "HDCLAUDE_LIGHT_GEOMETRY=1"
set "HDCLAUDE_UP_AXIS=Z"
set "HDCLAUDE_MENISCUS_HEIGHT=3.9"
render_claude.bat --imageWidth 1024 --camera split gallery\pixar_kitchen_flooded_camera.usda build\gallery-linear\pixar_kitchen_flooded.exr
```

The dark line along the water is its meniscus
([docs/camera-medium.md](docs/camera-medium.md)): water climbs the glass in front
of the camera, 20 cm away, by the 3.9 mm it climbs clean glass, about eleven
pixels here.

**Current state.** Renders, and its film is the noisiest of the water scenes:
coloured specks remain on the ceiling and walls after 2048 samples, where light
arrives by way of the water. The denoiser removes them, leaving faint blotches
that differ from run to run. Like the pool, it does not repeat to the bit, and
here that is enough to fail the gate: two denoised runs at 1024 samples differed by rms 0.019
against its 0.01, with the same mean. The pool's differed by 0.005 and pass.
