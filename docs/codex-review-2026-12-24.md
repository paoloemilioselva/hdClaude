# hdClaude bugfix plan by Codex

Reviewed 24 December 2026 at `9c518d7` on `main`. This review changes only this document.

**Start with the three cases where a live viewport disagrees with a fresh render.** A time change can leave geometry frozen, a camera move can lose focused sunlight, and a texture edit can leave the old image in use. Each case reproduced with the existing Windows build. A regression test for each needs to keep the same engine alive across the change.

## Suggested order

| Order | Work | Evidence | Acceptance check |
| --- | --- | --- | --- |
| 1 | Refresh time-dependent displacement | Reproduced | Scrubbing in either direction matches a fresh render without recompiling the material |
| 2 | Restart photon sampling after an empty view | Reproduced twice | The first converged pool view after looking at the sky matches a fresh view |
| 3 | Refresh textures and retry failed reads | Reproduced | Reusing a filename shows the new pixels and recovers from a missing file |
| 4 | Reject invalid image references | Reproduced | The comparison fails on a non-finite value in either input |
| 5 | Respect the camera's far plane | Reproduced | Color, depth and picking agree on what the camera can see |
| 6 | Harden frame allocation and reconstruction fallback | Source review | Injected failures leave a usable frame and valid resources |

Items 1–3 affect the image a user can leave on screen. Item 4 is a small independent change worth landing before using image comparisons to approve fixes. Item 5 broadens the clipping behavior, so review its gallery impact separately.

## 1. Animated displacement freezes at the first rendered frame

I adapted [the material time fixture](../tests/usd/material_time.py#L88) to show one dark, two-unit-wide quad at the origin against the dome. Its MaterialX `ND_frame_float` feeds `ND_displacement_float` at scale 1. The 240-pixel-wide camera is at Z = 9 with focal length 35 and horizontal aperture 36. The expected projected width at frame *f* is `240 × 35 × 2 / (36 × (9 − f))` pixels.

| Frame | Expected width | Recorder started at frame 1 | Recorder started at frame 3 |
| --- | ---: | ---: | ---: |
| 1 | 58.3 px | 58 px | 78 px |
| 3 | 77.8 px | 58 px | 78 px |

I measured the median width over seven center rows using green below 100 on an 8-bit image. A small dome intensity edit at frame 3 also left the first recorder at 58 px. Fresh runs logged displacements of 1 and 3 units respectively.

Two decisions need to change together. The [render pass](../src/hydra/render_pass.cpp#L1157) restarts accumulation when the frame changes, but [scene upload](../src/hydra/render_pass.cpp#L1283) depends on scene revision and selection. Only that upload calls [SetSceneTime](../src/hydra/render_pass.cpp#L1402). Even on upload, the [position cache key](../src/gpu/path_tracer.cpp#L2021) covers geometry, program, space and texture slot numbers. A [cache hit](../src/gpu/path_tracer.cpp#L2080) bypasses the new time entirely.

**Fix.** Keep a separate [displacement time flag](../src/hydra/material_compiler.cpp#L1637) so the renderer can distinguish a moving surface from a change in shading alone. Refresh affected prototypes and acceleration structures when their effective frame or time changes. Include the time inputs and relevant texture revisions in the displaced-position key. Reuse the compiled pipeline and skip geometry work for changes to shading alone.

**Regression.** Extend `usd_material_time` with 1 → 3 → 1 and the reverse order. Require a width within one pixel of the projection, agreement with fresh frames, and no new program generation. Include an unchanged static quad.

## 2. A sky view can suppress caustics in the next view

I opened [caustics_pool.usda](../gallery/caustics_pool.usda) with the flat surface and clear medium. I used one `UsdImagingGL.Engine`, `SetCameraState`, 128 × 72 pixels, four samples in one update, 16,384 photons per sample and light geometry off. I looked straight up from (0, 10, 0), then switched to the authored pool view without changing the stage.

The first pool view converged with a **mean green value of 17.69 out of 255** in the central 64 × 36 pixels. A fresh engine measured **85.30** and an engine with caustics disabled measured **17.69**. Rendering the unchanged view again left the ray counters unchanged. Alternating the view translation by 0.0001 forced additional renders. Calls 1–15 stayed dark, call 16 reached 68.91 and call 17 reached 86.13. A second run showed the same delay. The stage-camera `FrameRecorder` route did not reproduce this, so keep the free-camera engine test.

An empty [request history](../shaders/caustics.comp.glsl#L99) can yield zero photons even when the scene contains water. [Zero stored photons](../src/gpu/path_tracer.cpp#L4971) suppress emission for [15 calls](../src/gpu/path_tracer.cpp#L4180). [Scene publication](../src/gpu/path_tracer.cpp#L2793) clears the delay and requests a new [pilot pass](../src/gpu/path_tracer.cpp#L4517). A camera move alone resets the film without doing either.

**Fix.** Distinguish an empty request history from a useful search that found nothing. When a view change invalidates a negative result, clear the delay and run a new pilot before accumulating samples. Keep the optimization for an unchanged view. Avoid discarding a useful populated guide on every small camera motion.

**Regression.** Compare sky → pool with fresh and disabled controls on the first converged update. Use a region mean with a tolerance for photon noise. Retain the [bitwise check for a diffuse scene](../tests/render_tests.cpp#L7565). Also check that grouping samples into updates does not change whether the floor receives light.

## 3. Texture slots retain old pixels and failed reads

Using [the material edit fixture](../tests/usd/material_edits.py#L293), I connected image A, switched to B, replaced A's 8 × 8 red PNG with blue pixels at the same path, then reconnected A. I repeated this with A initially missing. Texture compression was disabled.

| Plain cube, mean 8-bit RGB | Live recorder | Fresh recorder |
| --- | --- | --- |
| Overwritten file | (195, 5, 2) | (8, 7, 185) |
| Missing file created later | (234, 9, 222) | (8, 7, 185) |

[AcquireAll](../src/hydra/texture_loader.cpp#L740) reuses the slot for a path and color space. The GPU [reuses the image by identity](../src/gpu/path_tracer.cpp#L1666) and [remembers failed decodes](../src/gpu/path_tracer.cpp#L1707). Rebinding alone can preserve both states.

**Fix.** Provide an explicit asset reload and check for changed content on reacquisition where the resolver supplies a reliable version. Preserve slot numbers, replace affected image descriptions, clear obsolete errors and republish the scene. [SetMaxEdge](../src/hydra/texture_loader.cpp#L837) already replaces images in place. Propagate the new version to displacement and dome sampling. Avoid a filesystem scan per sample.

**Regression.** Add both sequences to `usd_material_edits`. Compare with a fresh recorder, verify the unchanged image stays resident and ensure no extra material program is compiled. Repeat with compression enabled and with a height map.

## 4. A NaN in the reference can hide an excessive image difference

I used [the test EXR writer](../tests/usd/exr_textures.py#L125) to make 64 × 32 float images. Comparing a constant 0.50 baseline with a constant 0.52 candidate failed as expected with RMS 0.02 against a 0.01 limit. Changing just the baseline pixel at (0, 0) to NaN made the same comparison **exit 0 and print `rms nan`**. Putting the invalid pixel in the candidate instead failed.

[The comparison loop](../tools/image_diff.cpp#L568) checks only the candidate. A NaN in the baseline reaches the squared sum and [the RMS comparison](../tools/image_diff.cpp#L619) evaluates false. This affects direct floating-point comparisons. The gallery also has a [separate linear-image check](../scripts/render_gallery.ps1#L556).

**Fix and test.** Reject non-finite RGB in either input with the input name and first bad coordinates. Require finite final metrics. Add a CLI test for NaN and infinity on either side, a valid identical pair and the 0.02 difference above. Check the exit status as well as the message.

## 5. Visible geometry survives the authored far clip

Using the same textured cube fixture, I changed the perspective camera's clipping range from (0.1, 100) to (0.1, 4). The cube near Z = 0 is outside a four-unit range from Z = 9. Its mean RGB stayed (195, 5, 2) in both live and fresh images. Moving the near plane to 12 instead exposed the dome at (209, 221, 205).

[Ray generation](../shaders/raygen.comp.glsl#L80) accounts for the near plane. [Closest-hit traversal](../shaders/extend.comp.glsl#L303) still uses `1.0e30` as its upper bound. [The guides](../shaders/guides.comp.glsl#L52) can retain a pick ID while clamping depth to 1. The color result was measured. The pick and depth implications follow from the code.

**Fix and test.** Derive the primary ray's endpoint from the actual projection and starting point. Apply the limit to geometry and visible finite lights, including paths through cull volumes. Preserve indirect and shadow rays. Extend [depth.py](../tests/usd/depth.py) and [picking.py](../tests/usd/picking.py) with objects just inside and outside the far plane for perspective, off-axis and orthographic cameras. Check color, depth and ID together.

## 6. Failure paths to test before changing them

These are source findings. I did not exhaust device memory or inject a reconstruction failure.

- **Make resizing atomic.** [EnsureResolution](../src/gpu/path_tracer.cpp#L3071) replaces [each live slot](../src/gpu/path_tracer.cpp#L3199) before the next slot and denoise placeholder finish allocating. Dimensions and the descriptor generation change last. A failure in the second slot followed by a return to the original size can bypass both resize and [descriptor rewriting](../src/gpu/path_tracer.cpp#L4202). Prepare both slots, film and placeholder before committing, or invalidate all affected state on failure. Inject a second-slot failure, return to the old size and render through both slots under Vulkan validation.
- **Check frame sizes before allocation.** [Path and byte counts](../src/gpu/path_tracer.cpp#L3077) use 32-bit products. At 8192 × 8192, [the 64-byte shadow queue](../src/gpu/path_tracer.cpp#L3153) computes zero bytes before conversion to `VkDeviceSize`. Use checked wide arithmetic, validate shader index and device limits, and test boundary sizes without allocating large images. Check both [direct](../src/gpu/path_tracer.cpp#L4432) and [indirect](../shaders/path_state.glsl#L458) dispatch counts.
- **Recover from a late upscaler failure.** [BeginFrame](../src/gpu/path_tracer.cpp#L4065) returns the smaller traced extent if reconstruction fails. [Hydra drops it](../src/hydra/render_pass.cpp#L1716) before [the diagnostic](../src/hydra/render_pass.cpp#L1801). Use a fake backend that accepts reduced sizing and then fails. Retry at native size with reconstruction disabled for that attempt. Require a current image at the requested size, consistent auxiliary buffers and a visible reason.

## Maintenance adjustments

- Match [USD test registration](../tests/CMakeLists.txt#L196) to enabled features. The denoising test requires OIDN. The cull-volume and ray-visibility fixtures use the optional schema. Check fresh builds with each option off and keep independent coverage active.
- Correct the [README's capability summary](../README.md#L37). [Dispersion is tested](../tests/render_tests.cpp#L3468), while [native reconstruction remains unstarted](roadmap.md#L45). Distinguish implemented dispersion from the remaining wavelength sampling work.
- Add a quick, explicitly selectable water regression using the pool fixture. The [gallery list](../scripts/render_gallery.ps1#L71) currently omits the new water scenes. A static gallery render alone would miss the camera transition in item 2.

## Verification scope

The checks used Windows, OpenUSD 26.03, Python 3.12.10 and an NVIDIA GeForce RTX 5060 Ti. I used the existing `build/dev` binaries and plugin with DLSS off. A Ninja dry run proposed 65 build steps, including shared dependency outputs. I left those outputs alone during concurrent reviews, so binary results apply to this local build. I did not run a clean build, the full gallery, Linux, Houdini or DLSS.

**19 of 35 registered tests were exercised and passed.** The five reproductions above used additional, temporary probes. They are candidates for permanent regression tests.

| Run | Result |
| --- | --- |
| Native CTest entries 1–9 | All nine passed, including 17,148 render checks with zero validation errors. The first Hydra launch stopped with DLL load error `0xc0000135` in the sandbox. The same executable passed all 370 checks on retry with the local environment available. |
| Selected OpenUSD scripts | All ten passed against `build/dev/plugin/usd` with separate output directories. I ran `material_time`, `exr_textures`, `depth`, `landing_page`, `houdini_parameters`, `material_programs`, `render_stats`, `material_edits`, `texture_quality` and `incremental_sync`. |

For each fix, first turn its reproduction into a failing test. Run the focused suite after the change, then run the full `dev` suite on a fresh build. For changes to rendered output, compare the affected scenes and run the [gallery checks](../gallery.md) before accepting any baseline changes.

I also retested the stage-unit concern from the [November review](repository-analysis-2026-11-15.md). In [the physical power fixture](../tests/usd/physical_brightness.py#L173), changing `metersPerUnit` from 0.01 to 0.02 changed luminance from 1581.12 to 395.28. The fresh recorder also read 395.28. I would keep this as a regression test and leave it off the confirmed bug list.
