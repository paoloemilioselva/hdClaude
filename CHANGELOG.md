# Changelog

What changed for someone who uses hdClaude, in each version that was packaged for
Houdini. A version that was only tagged is part of the next packaged one. The
reasons and measurements are in
[docs/implementation-notes.md](docs/implementation-notes.md).

A change goes under *Unreleased* in the commit that makes it, and that section gets
the version's number when it is packaged: `scripts/package_houdini.py` refuses a
version that is not here.

## Unreleased

## 1.14.0 — 2027-01-02

### Added
- Motion blur: what moves while the camera's shutter is open is blurred, for objects,
  instances, meshes that change shape, authored velocities and the camera itself. A
  camera with `shutter:open` and `shutter:close` set, as Houdini's are, now blurs;
  what turns or is thrown, by its transform or by its points, blurs along its curve;
  `Motion blur` turns it off. See [docs/motion-blur.md](docs/motion-blur.md).

### Changed
- Sunlight in water that goes on to the horizon settles many times sooner: photons
  are aimed at what is near the camera, and not evenly at the whole sea.
- Materials that read many primvars compile and render much faster: one that
  reads forty starts in 53 s and not 240, and takes 298 ms a pass and not 475.

### Fixed
- A thin film on a surface that also lets light through, such as a soap bubble,
  gave back up to 13% more light than it got.
- A fog volume that thins out to nothing at its edge drew white or dark streaks
  there and all along the rays past it.

## 1.13.0 — 2026-12-30

### Added
- Meshes are refined while the viewport goes on drawing them: what is on screen
  stays until the finer one is done. `Background refinement`, on by default.

### Changed
- Large displaced subdivision surfaces, such as a whole tree with its bark, are
  refined in seconds and not minutes, with far less memory.
- Materials start faster: the four of a tree take 8 s and not 72.
- Per-face subdivision cuts long thin faces along their length, and not as finely
  across.

### Fixed
- A displaced surface no longer opens between faces that are refined differently.
- Black dashes on bumpy ground, from interpolated normals that faced away.

## 1.12.0 — 2026-12-29

### Added
- Materials read any primvar of the geometry by name: several sets of coordinates,
  a `displayColor` that varies from point to point, and whatever data a tool writes
  on a mesh, a curve or an instance.

### Fixed
- Normal maps wired as UsdPreviewSurface documents now take effect, so scenes that
  use them change.

## 1.11.0 — 2026-12-28

### Added
- A viewport follows the camera: after a change the first samples are traced at a
  quarter of the resolution each way, and the whole frame then starts anew.
  `Preview downsample` and `Preview samples` set how coarse and for how long; a
  downsample of 1 turns it off.

## 1.10.0 — 2026-12-27

Includes 1.9.1.

### Added
- Water, and cameras in it: a camera inside a closed body starts in that body's
  medium, a near plane that crosses water splits the frame, and a meniscus climbs
  the glass between them.
- Caustics from the sun and from lamps, traced with photons, on by default.
- Dome lights can be hidden from the camera.
- Displacement animated with the frame.
- MaterialX 1.39.4.
- Long stages report their progress on stderr.

### Changed
- Large scenes load in parallel, and pipelines whose program did not change are
  kept.
- Faster where materials scatter, where caustics are gathered and where a scene has
  many materials: the terrarium renders 2.7 times as fast.
- The camera's near and far planes are respected.
- Light in a medium is scaled by the square of its index.
- Sixteen-bit textures are kept at sixteen bits, and textures are read again when
  their files change.

### Fixed
- Samples that are not finite are left out of the picture and counted.
- Instance placements are read in any precision.
- A frame the device cannot hold is refused, and what a failure left is kept.

## 1.9.0 — 2026-12-09

### Added
- MaterialX colour spaces, resolved through the whole spectral pipeline, with a
  working colour space (`lin_rec709` or ACEScg) from a setting or the stage's
  `renderingColorSpace`. OpenUSD's and the Color Interop Forum's names are honoured.
- MaterialX 1.39.5's retroreflection, and the hex-tiled image nodes.
- OpenEXR textures under RenderMan's `.tex` extension.
- Builds against OpenUSD 26.08.

### Fixed
- A UsdUVTexture's scale and bias are kept.
- Domes stored top row first are drawn the right way up.

## 1.8.0 — 2026-12-07

### Added
- MaterialX's frame and time nodes follow the host's time, without recompiling.

### Changed
- A stage without lights is shaded by facing ratio against a grey background. The
  sun and sky are behind a setting.
- Textures are compressed by default, and those that do not fit on the device are
  reported.
- DDS BC1 to BC7 blocks are uploaded as authored.
- Materials that differ only in their texture files share one program.

### Fixed
- BC5S is read as the normal map it stands for.

## 1.7.1 — 2026-11-17

Includes 1.0.1 to 1.7.0.

### Added
- Render stats, live in Houdini and usdview.
- Final-frame denoising with Open Image Denoise.
- Texture compression, a texture memory limit, and textures uploaded as they are
  decoded.
- Fog volumes.
- Measured spectra on lights and on material colours, and light power in lumens and
  lux. The stage's `metersPerUnit` and up axis are read.
- Cut-out opacity, decided from each material's own graph for every kind of ray.
- Visibility for each kind of ray, from RenderMan's and Karma's primvars.
- Drawing by purpose and collection.
- DDS textures.
- Curves with normals, drawn as ribbons.
- Stages of any size: the whole Moana island renders.
- The camera's exposure.
- A build for Houdini with DLSS, from source.

### Changed
- Subdivision is off unless it is asked for: the default level is 0.
- What binds a material that cannot be used is shaded with its `displayColor`, and
  not grey.
- One shader cache for each user.
- Transmission follows the MaterialX specification.

### Fixed
- A hidden PointInstancer hides everything it places.
- MaterialX's `viewdirection` depended on where an object was, not on the view.
- Curves under a scaled instance were the wrong size.

## 1.0.0 — 2026-10-23

The first package, for Houdini 22.0.
