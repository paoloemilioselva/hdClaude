# Antigravity Codebase Review — Bugfixes and Adjustments

- **Date:** 2026-12-25
- **Reviewer:** Antigravity
- **Reviewed revision:** `9c518d7` (`main`, *"Put a low sun over the flooded Kitchen Set"*, project version `1.9.1`)
- **Scope:** Full read-only audit of `shaders/`, `mtlx/`, `src/materialx/`, `src/gpu/`, `src/hydra/`, `src/core/`, `src/denoise/`, `extensions/cullVolume/`, `tools/`, `resources/`, and `CMakeLists.txt` / `cmake/` / `compile.py`.
- **Methodology:** Every finding below was verified directly against the source tree at `9c518d7`. Prior reviews (`docs/code-review-2026-10-26.md`, `docs/independent-analysis-2026-11-15.md`, `docs/repository-analysis-2026-11-15.md`) and all commits since `v1.6.0` were cross-checked so resolved issues are not re-reported, while still-unfixed items from `v1.6.0` are tracked explicitly in Section 3. Concurrent agent review files were not read prior to writing this report.

---

## 1. Executive Assessment

Between `v1.6.0` and `9c518d7`, `hdClaude` added major rendering capabilities while maintaining unusually strong architectural clarity and testing discipline:

- **Transport & shading:** camera-guided single-bounce caustic photon mapping, camera-in-medium and housing meniscus transport, spectral tracking for MaterialX fog volumes, implicit cubic curves, 3D Gaussian splats, OpenPBR 1.1 closures across MaterialX 1.39.3 and 1.39.5, and selectable `lin_rec709` / `acescg` working colour spaces.
- **Systems & host integration:** deferred parallel texture decoding, optional BC6H/BC7 compression and VRAM budgeting, final-frame Open Image Denoise integration, `UsdCullVolume` ray-space culling, and zero-stall render stats panels for both `usdview` and Houdini Solaris.
- **Resolved `v1.6.0` review items:** out-of-range float32 HDR texture clamping above `65504` (`59b655f`), per-user shader cache location and PID-qualified atomic temp files (`0fb4ce7`), 1- and 2-channel texture swizzles (`f15131e`), and parallel texture quality reloads / zero-copy `SharedVector` mesh handoff (`172df88`, `92ee03f`).

The most important remaining defects sit at **stateful frame-to-frame boundaries** and **medium/orientation edge cases**:

1. **Progressive & animated invalidation gaps:** caustic idle/guidance state survives camera moves and accumulation resets (**B1**), and time-dependent MaterialX displacement (`<frame>` / `<time>`) is frozen across timeline changes by two stacked invalidation/cache omissions (**B2**).
2. **Interface & orientation mismatches:** back-facing hits in vacuum compute outside Fresnel against inside Snell's law in `mx_dielectric_bsdf.glsl` (losing ~80–95% of energy past the critical angle), while `mx_generalized_schlick_bsdf.glsl` omits both `hdclaude_inside_medium` and `hdclaude_thin_walled` (**B3**); photometric dome lux normalization ignores `TextureImage::topDown` (**B4**); and meniscus-swallowed primary rays trace backwards behind the camera, corrupting picking and guide AOVs (**B5**).
3. **Resource & memory hazards:** 32-bit `width * height * stride` overflow in `PathTracer::EnsureResolution` at $\ge 8192 \times 8192$ (**B6**), unintended BLAS rebuilds from `triangleMaterials` in `MeshPrototype::Fingerprint()` (**B7**), lost `alphaRead` flags on eagerly decoded textures (**B8**), and several unclosed `v1.6.0` loader/exception-safety issues (**C1–C6**).

---

## 2. Newly Identified Bugfixes (Post-`v1.6.0`)

### B1 (P1) — Caustic `_causticIdleCalls` and `_causticGuided` survive camera moves and accumulation resets, permanently biasing progressive reference renders

- **Location:** [src/gpu/path_tracer.cpp](../src/gpu/path_tracer.cpp) (`SetScene` lines 2806–2807; `InvalidateFor` lines 3409–3460; `RenderFrame` lines 4185–4191, 4489–4490, 4969–4977).
- **Root cause:**
  When a caustic photon pass stores zero photons (for example, while the camera looks away from smooth refractive water/glass in a large set so guided votes miss the refractive surface), `RenderFrame` disables caustic tracing for the next `kCausticIdleCalls` (15) calls (`_causticIdleCalls = kCausticIdleCalls` at line 4975). However, `_causticIdleCalls` and `_causticGuided` are only reset inside `SetScene` (lines 2806–2807) or when `_causticCapacity == 0`. Moving the camera or restarting accumulation goes through `InvalidateFor`, which never resets either field.
- **Impact:**
  1. **Permanent progressive convergence bias:** If the user pans the camera onto a refractive pool/glass object after `_causticIdleCalls` was armed, `InvalidateFor` clears the film, and the **first 15 progressive calls** (e.g. $15 \times 32 = 480\text{ spp}$ in batch/progressive `RenderFrame` chunks, or 15 interactive frames) accumulate with `causticPhotons = 0`. On call 16, `_causticIdleCalls` reaches zero and caustics turn back on *mid-accumulation* without clearing the film, averaging 480 dark samples with photon-lit samples into a permanently under-lit converged image.
  2. **Stale vote ring across camera cuts:** Even when `_causticIdleCalls == 0`, `_causticGuided` stays `true` across camera cuts. No pilot pass runs for the new view, so `_causticGuide` retains up to `HDCLAUDE_CAUSTIC_GUIDE_VOTES` (262,144) votes aimed at the previous camera frustum for ~11 samples (`HDCLAUDE_CAUSTIC_VOTES = 22938`), starving newly visible refractive surfaces or producing severe `1 / perArea` density spikes at the boundary.
- **Fix:**
  - In `PathTracer::InvalidateFor` (or whenever `settings.resetAccumulation` is true at the top of `RenderFrame`), reset `_causticIdleCalls = 0`.
  - When `cameraMoved || _historyReset` in `InvalidateFor`, reset `_causticGuided = false` so the pilot pass re-seeds `_causticGuide` for the new view before progressive accumulation proceeds.
- **Suggested test:** Render a scene with a distant sun and localized glass/water slab: first render 1 call looking away from the slab (verifying `LastCausticPhotons() == 0`), then switch the camera onto the slab and accumulate $16 \times 4\text{ spp}$; assert its converged caustic patch matches a fresh $64\text{ spp}$ render from that camera within Monte Carlo tolerance.

---

### B2 (P1) — Time-dependent MaterialX displacement (`HDCLAUDE_READS_TIME`) is frozen across frame changes, and displacement cache keys ignore underlying texture changes

- **Location:** [src/hydra/render_pass.cpp](../src/hydra/render_pass.cpp) (lines 1312–1314, 1402–1409), [src/hydra/material_compiler.cpp](../src/hydra/material_compiler.cpp) (line 1639), and [src/gpu/path_tracer.cpp](../src/gpu/path_tracer.cpp) (`ApplyDisplacement` lines 2017–2029, 2080–2114).
- **Root cause:**
  Commit `509bced` added `HDCLAUDE_READS_TIME` support to `displace.comp.glsl` and `DisplacementPass::SetTime(_sceneFrame, ...)`, intending animated MaterialX `<frame>` / `<time>` displacement graphs to evaluate per frame without recompiling SPIR-V. Two stacked checks prevent it from ever running on frame changes:
  1. **No scene re-upload on frame advance:** In `HdClaudeRenderPass::_Execute` (`render_pass.cpp:1312–1314`), `SetSceneTime` and `SetScene` execute only when `!_hasUploaded || _uploadedRevision != framing.sceneRevision || _uploadedSelection != framing.selection`. Advancing `_currentFrame` restarts accumulation via `Framing::currentFrame`, but does not increment `store->Revision()`, so `SetScene` (and therefore `ApplyDisplacement`) is never called on subsequent frames.
  2. **Cache key omits time and texture identity:** Even when `SetScene` *is* triggered, `PathTracer::ApplyDisplacement` (`path_tracer.cpp:2017–2029`) hashes only `material.displaceSpirv`, `material.displacementSpace`, the integer slot numbers in `material.displaceTextureSlots`, and `prototype.Fingerprint()`. It does **not** fold `_sceneFrame` / `_sceneTimeCodesPerSecond` into `program` when the displacement shader reads time, so `_displacedPositions.find(key)` at line 2080 immediately hits frame 1's cached vertex positions and skips `Displace()`. By the same token, because `HdClaudeTexturePool::SetMaxEdge` replaces `TextureImage` pointers in-place at the *same* slot indices (`texture_loader.cpp:850–883`), changing `textureQuality` reuses stale low-resolution displaced vertices.
- **Fix:**
  1. Add a distinct `bool displaceReadsTime = false;` field on `hdclaude::CompiledMaterial` (set from `pt->ReadsTime()` in `HdClaudeMaterialCompiler::CompileDisplacement`, while keeping `readsTime` as the union for accumulation resets). That way, surface-only time shaders continue to reset only the film without paying a `SetScene` republish every frame, while `_sceneDisplaceReadsTime` in `HdClaudeRenderPass` triggers `SetSceneTime` + `SetScene` whenever `_uploadedFrame != framing.currentFrame`.
  2. In `PathTracer::ApplyDisplacement`, fold `_sceneFrame` and `_sceneTimeCodesPerSecond` into `program` when `material.displaceReadsTime` is true, and hash the `const TextureImage*` identity (or width/height/format/generation) of `publishedScene.textures[slot]` alongside each slot index in `material.displaceTextureSlots`.
- **Suggested test:** Build a unit/GPU test with a MaterialX `<time>`-driven `displacement` shader on a subdivided plane; render at `frame = 1.0` and `frame = 10.0` without mutating any USD prims, and verify `LastDisplacementReused() == 0` and vertex bounds / rendered silhouette shift as expected.

---

### B3 (P1) — Relative-IOR mismatch on unenclosed back-facing dielectric hits loses 80–95% of energy past the critical angle, and `generalized_schlick_bsdf` ignores `thin_walled` and `inside_medium`

- **Location:** [mtlx/pbrlib/genglsl_pt/mx_dielectric_bsdf.glsl](../mtlx/pbrlib/genglsl_pt/mx_dielectric_bsdf.glsl) (lines 243–250, 273–277, 565–605) and [mtlx/pbrlib/genglsl_pt/mx_generalized_schlick_bsdf.glsl](../mtlx/pbrlib/genglsl_pt/mx_generalized_schlick_bsdf.glsl) (lines 97–108).
- **Root cause:**
  1. **`mx_dielectric_bsdf.glsl` Fresnel vs. Snell disagreement:** Lines 243–250 carefully distinguish a ray genuinely inside a dense medium from a ray in air hitting the back face of an open or unenclosed surface:
     ```glsl
     bool thinSheet = hdclaude_thin_walled > 0.5;
     bool insideDenseMedium =
         !thinSheet && !entering && hdclaude_inside_medium > 0.5;
     float relativeIor =
         insideDenseMedium ? 1.0 / max(ior, M_FLOAT_EPS) : ior;
     ```
     Yet lines 273–276 compute Snell's ratio from `entering` directly instead of `insideDenseMedium`:
     ```glsl
     float etaI = entering ? 1.0 : ior;
     float etaT = entering ? ior : 1.0;
     float etaRatio = etaI / etaT;
     ```
     Whenever a ray in air (`hdclaude_inside_medium == 0.0`) strikes the back face (`entering == false`) of a non-thin-walled transmissive mesh—such as an open water surface viewed from an air pocket or undercut, single-sided glass shells, or geometry encountered after a mis-nested medium exit—`FresnelData` evaluates **air-to-glass** Fresnel (`relativeIor = ior`, `Fv ≈ 0.04–0.20`, never reaching TIR), while `mx_pt_refract` evaluates **glass-to-air** refraction (`etaRatio = ior > 1.0`), which fails with TIR (`refracts == false`) for every angle past $\arcsin(1/\text{ior}) \approx 41.8^\circ$. In `open_pbr_surface` (which layers a `scatter_mode = 0` reflection lobe over a `scatter_mode = 1` transmission base), the top layer selects reflection with probability `dirAlbedoV ≈ Fv ≈ 0.08` and hands the remaining **92%** of samples to the transmission base, which hits `!refracts` on `layerBase == true` and terminates the sample with `bsdf.sampledL = vec3(0.0)`.
  2. **`mx_generalized_schlick_bsdf.glsl` omits both `insideDenseMedium` and `thinSheet`:** Lines 99–107 use `etaI = entering ? 1.0 : ior` without checking `hdclaude_inside_medium > 0.5`—reintroducing the spurious back-face TIR rim (`hdclaude_schlick_fresnel` returning `vec3(1.0)`) on single-sided opaque/transmissive shells—and call `hdclaude_publish_index(bsdf, ior)` unconditionally whenever `transmissive` is true, even when `hdclaude_thin_walled > 0.5`, corrupting `pathMedium` / `pathMediumIndex` after crossing a thin-walled surface (e.g. glTF `pbr_metallic_roughness` or Standard Surface graphs compiling to `generalized_schlick_bsdf`).
- **Fix:**
  - In `mx_dielectric_bsdf.glsl:273–276`, derive `etaI` and `etaT` from `insideDenseMedium`:
    ```glsl
    float etaI = insideDenseMedium ? ior : 1.0;
    float etaT = insideDenseMedium ? 1.0 : ior;
    ```
  - In `mx_generalized_schlick_bsdf.glsl:97–108`, apply the same `thinSheet = hdclaude_thin_walled > 0.5` and `insideDenseMedium = !thinSheet && !entering && hdclaude_inside_medium > 0.5` guards for `etaI`/`etaT`, skip `hdclaude_publish_index` when `thinSheet` is true, and mirror the straight-through thin-sheet branch when `thinSheet && transmissive`.
- **Suggested test:** Furnace test an open single-sided `open_pbr_surface` dielectric quad (`transmission_weight = 1`, `thin_walled = false`, `ior = 1.5`) viewed from its back-normal side at $60^\circ$ inside a uniform white dome; verify mean luminance stays $\approx 1.0$ instead of dropping below $0.15$.

---

### B4 (P2) — `EnvironmentUpperHemisphereIrradiance` ignores `TextureImage::topDown`, inverting sky and ground for photometric OpenEXR / `.tex` dome lights

- **Location:** [src/gpu/environment_distribution.cpp](../src/gpu/environment_distribution.cpp) (lines 102–167 vs. line 208).
- **Root cause:**
  Commit `bceb864` added `TextureImage::topDown` support so top-row-first OpenEXR (including RenderMan `.tex` files decoded via `HdClaudeDecodeExr`, `src/hydra/exr_image.cpp:181`) and DDS environment maps are not flipped in memory: `BuildEnvironmentDistribution` maps `row = map.topDown ? map.height - 1u - sy : sy` (line 208), and `hdclaude_environment` flips `uv.y` in GLSL (`shaders/path_state.glsl:1929`). However, `EnvironmentUpperHemisphereIrradiance` in the same file still indexes `TexelRgb(map, x, y, rgb)` directly at line 156 under the comment `Row 0 is v = 0, the bottom`.
- **Impact:**
  When a `DomeLight` using a top-down `.tex` / OpenEXR environment map is authored in photometric illuminance (`lux`) or radiometric irradiance (`W/m^2`), `HdClaudeRenderPass::_Execute` (`src/hydra/render_pass.cpp:1338–1361`) normalizes the dome's emission by integrating the **lower hemisphere (ground)** instead of the **upper hemisphere (sky)**, mis-scaling scene exposure by orders of magnitude (or reporting zero upward delivery when the ground hemisphere is black).
- **Fix:**
  In `EnvironmentUpperHemisphereIrradiance` (`environment_distribution.cpp:156`), read `const std::uint32_t row = map.topDown ? map.height - 1u - y : y; TexelRgb(map, x, row, rgb);`—and ensure `map` in `render_pass.cpp:1331–1339` is decoded first if `map->Deferred()` is ever true for a dome slot.
- **Suggested test:** Unit-test `EnvironmentUpperHemisphereIrradiance` on two identical sky-bright / ground-dark lat-long `TextureImage`s—one bottom-up (`topDown = false`) and one row-reversed (`topDown = true`)—and assert identical `out[3]` irradiance.

---

### B5 (P2) — Meniscus-swallowed primary rays trace backwards behind the camera, corrupting picking and guide AOVs, and meniscus-bent rays report spurious motion vectors

- **Location:** [shaders/extend.comp.glsl](../shaders/extend.comp.glsl) (`extend_meniscus` lines 881–955; `extend_near_plane` lines 974–976; `main` lines 1215–1235) and [shaders/guides.comp.glsl](../shaders/guides.comp.glsl) (lines 29–117).
- **Root cause:**
  1. **Dead rays still trace geometry on bounce 0:** When a camera ray entering the waterline meniscus reflects back into the housing glass, `extend_meniscus` sets `swallowed = true` and zeros `pathThroughput.values[path] = vec4(0.0)`, but writes the reflected backward direction into `pathDirection.values[path]` (line 953) and returns normally. Bounce-0 `extend` never checks `dot(throughput, throughput) == 0.0` before `extend_closest`, so it traces that zero-throughput ray into the scene behind or inside the camera housing and writes the resulting hit into `hits.values[path]` and `pathOrigin.values[path]`. `guides.comp.glsl` then unconditionally writes `guidePick` (lines 51–55: `"a hit behind the camera is still what this pixel's ray met first"`), and if the hit lies in front of the camera's projection plane (`clip.w > 0`), writes `guideDepth` and `guideMotion` for an invisible pixel whose radiance contribution is identically zero.
  2. **Projecting refracted world hits breaks static screen-space motion:** For non-swallowed rays bent by the meniscus, `guides.comp.glsl:110–116` computes `nowNdc = clip.xy / clip.w` by projecting the refracted 3D hit point through the unbent pinhole `frame.worldToClip` rather than comparing against the pixel's screen position (or even better, zeroing/flagging non-pinhole motion), and under animated water ripples (`<time>`) or subpixel jitter this yields large false motion vectors across static geometry.
  3. **Unchecked division by `reach` in `extend_near_plane`:** At `extend.comp.glsl:975–976`, `float reach = length(toPoint); vec3 direction = toPoint / reach;` has no `reach > 0.0` guard if a degenerate or custom projection places a near-plane point at the camera eye, producing `NaN` ray directions.
- **Fix:**
  - When `swallowed` is true in `extend_meniscus`, record `hits.values[path] = ivec4(-1, -1, 0, 0)` and skip `extend_closest` on bounce 0 whenever `pathThroughput` is zero so dead meniscus pixels clear guides and pick IDs cleanly (`-1`).
  - Guard `if (!(reach > 1.0e-8)) return;` in `extend_near_plane`.
- **Suggested test:** Place an identifiable mesh behind a camera straddling a water plane with meniscus enabled; verify that swallowed black meniscus-rim pixels output `primId == -1` and `depth == 1.0`.

---

### B6 (P2) — 32-bit unsigned integer overflow in `PathTracer::EnsureResolution` wraps GPU buffer sizes at $\ge 8192 \times 8192$

- **Location:** [src/gpu/path_tracer.cpp](../src/gpu/path_tracer.cpp) (`EnsureResolution` lines 3108–3215, plus `RenderFrame` lines 4291–4299).
- **Root cause:**
  Line 3114 computes `const std::uint32_t paths = width * height;` as a 32-bit integer and multiplies it by literal `int` byte strides (`paths * 64` for `shadowRays` at line 3156, `paths * 48` for `guideSurface` and `surfaceReadback` at lines 3144 and 3173, `paths * 32` for `medium`, `guideSpecularRay`, and `denoiseGuides` at lines 3130, 3148, 4293) *before* implicit widening to `VkDeviceSize` (`uint64_t`).
- **Impact:**
  - At `8192 x 8192` (`paths = 67,108,864`), `paths * 64` overflows `uint32_t` to **`0`**, throwing `"Zero-sized buffer: queue.shadow"`.
  - At slightly larger offline print/film resolutions (e.g. `9000 x 8000`, `paths = 72,000,000`), `paths * 64` wraps modulo $2^{32}$ to `309 MB` instead of `4.6 GB`. Allocation succeeds, and compute dispatches + `vkCmdCopyBuffer` (`static_cast<VkDeviceSize>(paths) * 48` at line 4915, which *is* widened to 64-bit!) write gigabytes past the end of the device and host-mapped readback buffers (`VK_ERROR_DEVICE_LOST` or host heap corruption).
- **Fix:**
  Widen `paths` immediately after checking `uint64_t(width) * uint64_t(height) <= UINT32_MAX` (since `frame.pathCount` in shaders is `uint`):
  ```cpp
  const std::uint64_t totalPaths =
      static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
  if (totalPaths == 0 || totalPaths > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("Unsupported render resolution");
  }
  const VkDeviceSize paths = static_cast<VkDeviceSize>(totalPaths);
  ```
- **Suggested test:** Extract a helper `ComputeFrameBufferSizes(width, height)` in `core` or `gpu` and unit-test `8192 x 8192` and `12000 x 8000` for strictly monotonic 64-bit byte sizes without wraparound.

---

### B7 (P2) — `MeshPrototype::Fingerprint()` still hashes `triangleMaterials`, causing avoidable uncompacted BLAS rebuilds on material-set changes, and `BottomLevelStructure` uploads dead `_segmentMaterials`

- **Location:** [src/gpu/acceleration_structure.cpp](../src/gpu/acceleration_structure.cpp) (lines 325–330, 499–504) vs. [src/gpu/path_tracer.cpp](../src/gpu/path_tracer.cpp) (lines 2401–2420).
- **Root cause:**
  `PathTracer::SetScene` (`path_tracer.cpp:2401–2420`) explicitly moved per-triangle and per-segment material indices out of BLAS storage into `_triangleMaterials` so that adding or reordering materials on the stage would not invalidate BLAS reuse. However:
  1. `MeshPrototype::Fingerprint()` (`acceleration_structure.cpp:328`) still folds in `triangleMaterials.ContentHash()`, whereas `TopologyFingerprint()` folds in only `triangleMaterials.size()`. Whenever a stage adds or removes an unrelated material, material indices shift on any mesh with `GeomSubset` bindings: `_byFingerprint` misses, `byTopology` hits (Thinking the mesh deformed!), the compacted static BLAS is destroyed, all vertex/index buffers are re-uploaded, and a larger uncompacted `ALLOW_UPDATE` BLAS is built in its place.
  2. `BottomLevelStructure` (`acceleration_structure.cpp:499–504`) still allocates and uploads `_segmentMaterials` into device memory, even though nothing binds `blas->SegmentMaterials()` (`path_tracer.cpp:2416` uploads `prototype.segmentMaterials` into `_triangleMaterials`).
- **Fix:**
  Remove `triangleMaterials.ContentHash()` and `segmentMaterials.ContentHash()` from `MeshPrototype::Fingerprint()` (leaving `opacity`—which affects `VK_GEOMETRY_OPAQUE_BIT_KHR`—and geometry arrays), and delete the dead `_segmentMaterials` upload from `BottomLevelStructure`.
- **Suggested test:** Publish a scene containing a `GeomSubset` mesh, record `BlasReused()` after inserting an unused material at an alphabetically earlier `SdfPath` (shifting subset material indices), and assert `BlasReused() == 1` and `BlasBuilt() == 0`.

---

### B8 (P3) — Eagerly decoded texture slots leave `TextureImage::alphaRead == false`, letting BC6H drop alpha

- **Location:** [src/hydra/texture_loader.cpp](../src/hydra/texture_loader.cpp) (`AcquireAll` lines 748–754, 813–815; `SetMaxEdge` lines 872–878).
- **Root cause:**
  `DeferredImage(...)` populates `TextureImage::alphaRead`, which `CompressTexture` (`src/gpu/path_tracer.cpp:95`) checks before choosing alpha-less BC6H over RGBA16F for float textures. However, the three eager decode paths in `HdClaudeTexturePool` never copy `_alphaRead[slot]` onto `TextureImage::alphaRead`:
  1. `Acquire` (`decodeNow == true`, lines 813–815) leaves `decode.image.alphaRead == false`.
  2. `SetMaxEdge` on an already-decoded slot (`_decoded[slot] == true`, lines 872–878) leaves `image.alphaRead == false`.
  3. Upgrading an already-decoded slot when a later material requests `request.readsAlpha == true` (lines 748–754) updates `_alphaRead[slot] = true` but leaves `_images[slot]->alphaRead == false`.
- **Impact:**
  If an EXR/HDR texture is eagerly decoded (e.g. first referenced by a dome light or reloaded via `SetMaxEdge`) and also sampled for alpha by a material—and later ceases to be the active `_domeSlot`—`UploadTextures` compresses it to BC6H and discards its alpha channel.
- **Fix:**
  Set `decode.image.alphaRead = _alphaRead[decode.slot];` before publishing in `AcquireAll` (line 813), set `image.alphaRead = _alphaRead[slot];` in `SetMaxEdge` (line 877), and when `request.readsAlpha && !_alphaRead[slot]` on an already-decoded `_images[slot]`, clone the `TextureImage` header (or `shared_ptr` copy) with `alphaRead = true`.

---

## 3. Status of Prior `v1.6.0` (2026-11-15) Review Findings

To keep review tracking consolidated at `9c518d7`, the table below records which findings from the November 15 reviews are now resolved and which remain open in code:

| Prior Item | Summary | Status at `9c518d7` | Notes / Remaining Action |
| :--- | :--- | :--- | :--- |
| HDR float clamping (`texture_loader.cpp`) | Values $> 65504$ clamped to half max | **Resolved** (`59b655f`) | Out-of-range float textures promote to `Rgba32Sfloat`. |
| CWD `.hdclaude_cache` & temp collision (`shader_cache.cpp`) | Relative cache dir & ASLR-identical temp suffix | **Resolved** (`0fb4ce7`) | Uses OS per-user cache root and `_getpid()`/`getpid()`. |
| 1-/2-channel texture formats | Expanded to 4 channels on host | **Resolved** (`f15131e`) | Native `R`/`RG` formats with `VkComponentMapping` swizzles. |
| Serial texture quality reload & mesh copy | Single-threaded `SetMaxEdge`, duplicate mesh vectors | **Resolved** (`172df88`, `92ee03f`) | `WorkParallelForN` reload and `SharedVector<T>` sharing. |
| **C1 (P1)** — DDS & EXR integer overflows | `TopLevelBytes` 64-bit wraparound (`dds_image.cpp:412–425, 683`); signed `int32_t` UB on `window.max - window.min + 1` (`exr_image.cpp:153–154`) | **Still Open** | Cap width/height (e.g. $\le 65536$) using `int64_t` window math in `exr_image.cpp` and checked `size_t` multiplication in `dds_image.cpp` before `DecodeMasked`. |
| **C2 (P2)** — `UploadTextures` exception safety | Reused `VulkanImage`s `std::move`d out of `_texturePool` (`path_tracer.cpp:1680`) before `UploadTexture` runs (`1833`) | **Still Open** | An exception on a newly added texture leaves `_texturePool` empty while `_uploadedTextures` retains stale keys, turning reused textures magenta on retry. Move reused handles only during final commit. |
| **C3 (P2)** — `_timestampPool` never resized | Created once when `VK_NULL_HANDLE` (`path_tracer.cpp:4477–4486`) | **Still Open** | Raising `maxBounces` under `HDCLAUDE_PROFILE=1` writes timestamps past `queryCount`. Track `_timestampPoolCapacity` and recreate when `stampCount` grows. |
| **C4 (P2)** — Late `Reconstruct()` fallback rejected | Fallback returns render-res `traced.width/height` (`path_tracer.cpp:4084–4086`), which `render_pass.cpp:1710–1717` drops | **Still Open** | Either mark the reconstruction backend unavailable and re-trace at display extent, or nearest/bilinear-blit the fallback frame into the display AOV. |
| **C5 (P3)** — `Probe()` vs `SelectPhysicalDevice()` & fence leak | `Probe()` skips queue/feature/device-filter checks (`vulkan_context.cpp:324–354`); `SubmitImmediate` leaks `VkFence` on `IsDeviceLost()` (`1013–1019`) | **Still Open** | Route `Probe()` through `EvaluateDevice`, and wrap the `VkFence` in `SubmitImmediate` in a small RAII guard. |
| **C6 (P3)** — Live `SetRenderSetting` & `HDCLAUDE_REPUBLISH_AT` | `SetRenderSetting` does not update env-backed members (`render_delegate.cpp:486–501`); `HDCLAUDE_REPUBLISH_AT` relies on `_frameLogIndex` (`render_pass.cpp:1305–1310`) | **Still Open** | Re-apply changed keys to cached members in `SetRenderSetting`, and count frames independently of `HDCLAUDE_LOG_FRAMES`. |

---

## 4. Recommended Architectural, Performance & Tooling Adjustments

### A1 — Gate the 100 B/pixel per-call guide and pick readbacks on active consumer demand

- **Location:** [src/gpu/path_tracer.cpp](../src/gpu/path_tracer.cpp) (lines 4902–5027) and [src/hydra/render_pass.cpp](../src/hydra/render_pass.cpp).
- **Observation:** Every `PathTracer::RenderFrame` call unconditionally executes five device-to-host `vkCmdCopyBuffer` transfers—`guideDepth` (4 B), `guideMotion` (8 B), `guideSurface` (48 B), `guideSpecularRay` (32 B), and `guidePick` (8 B), totalling **100 bytes/pixel** (~207 MB/call at 1080p, ~830 MB/call at 4K)—and then runs CPU loops unpacking them into `_lastDepth`, `_lastMotion`, `_lastNormalRoughness`, `_lastDiffuseAlbedo`, `_lastSpecularAlbedo`, `_lastSpecularHitDistance`, and `_lastPick`.
  - In **interactive DLSS mode**, `reconstruct_inputs.comp.glsl` already reads those guides directly on the GPU; unless Hydra bound `depth`, `primId`, or `instanceId` AOVs, the host copies are unused.
  - In **progressive / `usdrecord` reference mode** (`color` AOV only), none of those five guide buffers are consumed by Hydra at all (OIDN uses `_denoiseGuides`, which is already properly gated by `settings.readDenoiseGuides` at line 4928!).
- **Adjustment:** Replace `bool readDenoiseGuides` in `RenderSettings` with a bitmask (e.g. `readDepth`, `readPick`, `readMotion`, `readSurfaceGuides`, `readDenoiseGuides`) populated from bound Hydra AOVs and test callers. Skipping unused copies eliminates hundreds of megabytes per frame of PCIe traffic and host `std::vector` churn.

### A2 — Guard `film.comp.glsl` against non-finite (`NaN` / `Inf`) path samples while surfacing an atomic diagnostic count

- **Location:** [shaders/film.comp.glsl](../shaders/film.comp.glsl) (lines 58–77) and [src/hydra/render_delegate.cpp](../src/hydra/render_delegate.cpp) (`GetRenderStats`).
- **Observation:** `reconstruct_inputs.comp.glsl:120` excludes `isnan`/`isinf` pixels from exposure reduction so one bad sample cannot blank out DLSS, with a comment noting non-finite estimator defects should remain visible rather than silently repaired. In progressive reference mode, however, `accumulation.values[pixel] += vec4(rgb, 1.0)` has no non-finite check, so a single rare `NaN` at sample 700 permanently poisons that pixel across all 1024 samples and spreads into a multi-pixel black/NaN patch once OIDN runs.
- **Adjustment:** In `film.comp.glsl`, test `any(isnan(rgb)) || any(isinf(rgb))`: when triggered, atomically increment a `counters.nonFiniteSamples` counter (reported in `GetRenderStats()`, logged via `TF_WARN`, and asserted `== 0` in GPU tests / `hdClaudeImageDiff --scan`) while skipping the poisoned addition into `accumulation`. That makes rare non-finite events *more* detectable in tests and stats than a single pixel hidden by tone mapping, without ruining long renders for end users.

### A3 — Use `WorkingColorSpace::luminance` instead of fixed Rec.709 weights in ACEScg renders

- **Location:** [shaders/reconstruct_inputs.comp.glsl](../shaders/reconstruct_inputs.comp.glsl) (lines 118–119) and [src/hydra/render_pass.cpp](../src/hydra/render_pass.cpp) (lines 1342–1344).
- **Observation:** Both `reconstruct_inputs.comp.glsl` (DLSS auto-exposure luminance reduction) and `render_pass.cpp` (photometric `DomeLight` delivered-lux dot product) weight `colour.rgb` / `pending.color * irradiance` with hardcoded Rec.709 coefficients `(0.2126, 0.7152, 0.0722)` even when `workingColorSpace` is `acescg`, whose AP1 luminance weights (`WorkingColorSpace::luminance` in `src/core/color_space.cpp:115`) are `(0.2722, 0.6741, 0.0537)`.
- **Adjustment:** Push `workingSpace.luminance` in `reconstruct_inputs`'s push constants and use `_workingColorSpace->luminance` in `render_pass.cpp:1342` so `lin_rec709` and `acescg` agree on photometric dome scaling and exposure.

### A4 — Locate Visual Studio via `vswhere.exe` in `compile.py`

- **Location:** [compile.py](../compile.py) (lines 42–43, 107–120).
- **Observation:** `VSDEVCMD` is hardcoded to `C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat`. Running `python compile.py` outside an active developer prompt fails on machines with Visual Studio `Professional`, `Enterprise`, `BuildTools`, or newer Visual Studio versions installed.
- **Adjustment:** Query `%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find Common7\Tools\VsDevCmd.bat`, falling back to `VSDEVCMD` only if `vswhere.exe` is absent.

### A5 — Align `README.md` denoising wording with shipped backends

- **Location:** [README.md](../README.md) (line 51) vs. [docs/denoising.md](../docs/denoising.md).
- **Observation:** `README.md:51` states under current capabilities that *"A native spatiotemporal filter works on any Vulkan 1.3 ray-query device; NVIDIA DLSS Super Resolution and Ray Reconstruction are optional interactive backends."* At `9c518d7`, the shipped portable denoiser is Intel Open Image Denoise on converged frames (`docs/denoising.md`), while the native Vulkan spatiotemporal filter remains an unstarted roadmap item (Phase 11).
- **Adjustment:** Update `README.md:51` to describe the shipped Open Image Denoise final-frame denoiser alongside optional interactive NVIDIA DLSS Super Resolution / Ray Reconstruction, noting the native Vulkan spatiotemporal filter as planned roadmap work.

---

## 5. Suggested Implementation Order

1. **Correctness & Progressive Convergence (P1):**
   - Fix caustic invalidation on accumulation reset / camera cuts (**B1**).
   - Separate `displaceReadsTime`, trigger scene time updates on frame changes, and fold frame time + texture identity into `_displacedPositions` cache keys (**B2**).
   - Align `etaI`/`etaT` with `insideDenseMedium` in `mx_dielectric_bsdf.glsl` and add `insideDenseMedium` + `thinSheet` handling to `mx_generalized_schlick_bsdf.glsl` (**B3**).
2. **Loader & Memory Hardening (P1/P2):**
   - Widen `paths` to `VkDeviceSize` in `PathTracer::EnsureResolution` (**B6**).
   - Close the DDS/EXR dimension & `dataWindow` integer overflows (**C1**) and `UploadTextures` exception-safety move hazard (**C2**).
3. **Lighting, Camera Medium & AOV Fidelity (P2/P3):**
   - Honour `map.topDown` in `EnvironmentUpperHemisphereIrradiance` (**B4**) and `WorkingColorSpace::luminance` in dome lux / DLSS exposure (**A3**).
   - Terminate meniscus-swallowed rays before bounce-0 `extend_closest` and guard `reach == 0` in `extend_near_plane` (**B5**).
   - Propagate `_alphaRead` across eager texture decode and `SetMaxEdge` (**B8**), and handle `_timestampPool` growth / `Reconstruct()` fallback sizing (**C3**, **C4**).
4. **Performance & Ergonomics:**
   - Remove `triangleMaterials` from `MeshPrototype::Fingerprint()` and drop dead `_segmentMaterials` BLAS uploads (**B7**).
   - Gate the 100 B/pixel guide/pick readbacks on active AOVs (**A1**), add the `film.comp.glsl` non-finite counter/guard (**A2**), adopt `vswhere.exe` in `compile.py` (**A4**), and refresh `README.md` (**A5**).
