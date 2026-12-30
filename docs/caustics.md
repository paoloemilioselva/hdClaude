# Caustics

Light that water, glass or a mirror focuses onto something else: the net of
light on the floor of a pool, the bright pattern a sea throws on a ceiling.
`gallery/caustics_pool.usda` is the example, `gallery/pixar_kitchen_flooded.usda`
a larger one, and `gallery/terrarium.usda` one lit by a lamp instead of a sun.

## 1. The problem

A path starts at the camera, and it has two ways to find a light. Neither works
for a sun seen through water:

- **Next-event estimation** aims a ray at the sun from each surface. The water is
  in the way, and a ray that is bent there does not reach what it was aimed at.
- **Chance**: a scattered ray refracts through the surface and happens to leave
  towards the sun. The real one covers half a degree, one direction of a hemisphere in
  90,000. With `lightGeometry` off, the default, a distant light is not there
  to be hit at all.

So a sun lit nothing behind a smooth surface, and with `lightGeometry` on it left
a few white dots. A lamp is the same problem, only less extreme: the smaller it is
and the further away, the closer it comes to the sun's.

## 2. What the renderer does

It traces that light from the light. Each sample goes in this order:

1. **Send photons.** `causticPhotons` rays leave the lights and go through
   the same `extend` and `shade` kernels as the camera's paths, so they meet the
   same geometry, cut-outs, media and MaterialX closures.
2. **Store them.** Once a photon has crossed or bounced off at least one smooth
   surface, it is stored where it meets one that is not smooth, or where it
   collides in a scattering medium. The first is light on the pool's floor, the
   second a shaft of light in the water.
3. **Collect them.** The camera's paths then run as usual. At each surface that is
   not smooth, and at each collision in a medium, they add the photons around
   them.

What photons deliver is one class of path: from the light, one or more smooth
scatterings, then a lobe that is not smooth. The camera's paths leave that class
alone, both where a ray reaches the light and where a smooth lobe is sampled
towards it, so nothing is counted twice. Every other kind of light is found as
before, and a scene with nothing smooth in it renders the same to the last bit.

### Settings

| setting | variable | meaning |
|---|---|---|
| `caustics` | `HDCLAUDE_CAUSTICS` | on by default |
| `causticLamps` | `HDCLAUDE_CAUSTIC_LAMPS` | on by default. Off, only distant lights send photons, and a lamp's caustics are left to chance |
| `causticPhotons` | `HDCLAUDE_CAUSTIC_PHOTONS` | photons a sample, 262,144 by default. More settle sooner and cost more |
| `causticRadius` | `HDCLAUDE_CAUSTIC_RADIUS` | how far around a point they are collected, in **pixels**, 3 by default. Smaller is sharper and noisier |

A photon is 100 bytes on the device, 52 as it is stored and 48 again once sorted,
with room for a quarter more than are sent: 33 MB by default, and 8 MB for the grid
they are found in.

## 3. How

- **Smooth, lobe by lobe.** `isDelta` describes a closure as a whole, and water
  made of a reflecting lobe over a transmitting one is not a delta closure as a
  whole. So the sampled lobe says whether a scattering was smooth, and
  `hdclaude_rough_only` asks a material for the response of its other lobes alone.
- **Wavelengths.** A photon has four of its own, spread evenly over the range, and
  carries what happened to the light on the way, not the light's spectrum. That is
  put in when it is collected, at the path's own wavelengths. A path takes photons
  whose wavelengths are within 29 nm of its own, so only the colour of the way is
  blurred across the spectrum, and by no more than that.
- **Where to send them.** A light has a grid across the scene, seen along the
  light. The camera's paths ask for the cells they are in, and for the cells the
  photons they collect came from, in proportion to what those carried. The last
  262,144 requests decide where the next sample's photons go: 60% to the cells
  asked for and those next to them, 25% within six cells, and 15% anywhere. The
  first sample is preceded by one that only asks.
- **From a lamp.** A sphere, disk, rectangle or cylinder light's photons are aimed
  at a sphere around it, which all of its light crosses once on the way out. Its
  grid is over that sphere, or over the part the light's shape and cone let it
  reach, by Lambert's equal-area map. A photon goes from a point on the lamp to a
  point in the cell asked for. What the cone and the focus leave of the light is in
  what it carries.
- **Sorting them.** Once all are traced, the photons of each cell are copied next to
  each other, and where each is and its wavelength are kept apart from the rest. A
  path turns most of the photons it looks at down on those two, so it reads little
  else, and in order. A bit for each cell says whether it holds any at all.
- **Finding them.** Photons are filed in a hash grid whose cell follows the
  collecting radius, which grows with the distance from the camera. In a medium
  the radius is four times as large, because the light there is smoother and far
  fewer photons are stored for each unit of volume.

## 4. Limits

- **Not a dome.** A sun painted into a sky picture is still only found by chance.
  Use an overcast or sunless picture and a `DistantLight`. Nor a mesh that emits.
- **At most four lights**, of those that cast shadows and have no shadow link: the
  distant ones first, then the most powerful lamps.
- **A lamp shines in air.** Its photons start outside every medium, so one put
  inside a solid piece of glass or under water sends them as if it were not.
- **Smooth surfaces only**, meaning a roughness of 0. Slightly rough water or glass
  is left to the camera's paths, which find a small sun through it slowly.
- **Not in fog volumes.** Fog neither stores nor collects photons, so a photon that
  collides in it is lost and there are no shafts of focused light in it.
- **Collecting blurs.** A caustic is no sharper than the radius, and it fades within
  a radius of an edge, a corner, or the surface of a scattering medium. The picture
  in the tests is 128 pixels high, where that is at its worst: murky water read 9%
  low at 3 pixels and 3% low at 0.7.
- **Dispersion is softened** by the 29 nm above: a prism's spectrum is a little less
  pure.
- **A photon ends after eight surfaces.**
- **A lamp's cost what a sun's do.** In a medium that scatters, under a lamp seen
  through clear glass, the photons are most of the work: a sample of the honey shader
  ball takes 89 ms of GPU time instead of 31. The OpenPBR Playground takes 39 instead
  of 32, the gold and the glass balls a seventh longer, and a scene with nothing smooth
  in it the same. Set
  `causticLamps` off to have the old time and the old noise.
- **Two runs do not agree to the bit,** since photons are filed in whatever order the
  device finishes them. The grain of the pool differs by an rms of 0.0115 from run to
  run, over the gallery's limit of 0.01, so its gate can fail with nothing wrong.
- **A small picture pays more for them.** Photons are traced as many at a time as the
  picture has pixels, so the 262,144 of a sample are sixteen passes at 128 by 128
  and one from about 512 by 512 up. A lit slab of a scattering medium at 128 pixels
  took 6 s without them and more than five minutes with. Send fewer there.
- **The grid that aims photons spans the whole scene**, 256 cells across. In one that
  goes on far beyond what is looked at, such as a sea out to the horizon, a sun's
  cells are small where the camera is and grow with the distance from there. That
  goes by how far the camera is from the scene's middle, so a pool at the far end of
  a large ground plane still has large cells and takes longer to settle. So has a
  lamp's, whose cells are even over the directions it shines in.
- **When none are stored** in a call, photons are not sent for the next fifteen, so
  that a scene with a sun and nothing smooth does not pay for them. The answer is
  good for the picture it was given in: a reference render asks again whenever its
  film restarts, which cost 4 ms of a 40 ms frame while a camera moved over such a
  scene at 1280 by 720. An interactive one asks again when the camera moves off a
  view that wanted no photons, such as the sky, and otherwise waits the fifteen
  frames out.


## 5. Tests

`render_tests.cpp`, "Caustics". A sun over a pool, a grey floor one unit down:

- **Clear and absorbing water, the sun overhead and 40 degrees off:** the floor's
  brightness against the closed form (Fresnel at both crossings, Beer-Lambert, and
  `1 / n^2`), within 1% in all four.
- **A sun 40 degrees wide**, which chance can find: photons against ordinary paths
  with the light's disc in the scene. Within 1% in clear water, and 4% in murky
  water, where the collecting radius accounts for it.
- **The same with the disc hidden:** no different, since photons do not need it.
- **Small lamps**, a sphere, a disk, a rectangle and a cylinder, with and without a
  cone: the pool's floor against the closed form for a point, within 2.5%, and 6%
  for the cylinder, whose ends the closed form leaves out.
- **A large lamp near the water**, which chance finds: photons against ordinary
  paths, as for the wide sun. Within 3% in clear water and 5% in murky.
- **Nothing smooth in the scene:** the same image, bit for bit, with caustics on and
  off.
- **The pool after the sky:** a scene first seen from a camera on the sky, which
  asks for no photons, and then on the pool: the same floor as when the pool is seen
  first, in one call or sixteen, and photons in a viewport's first frame of it.

`usd_caustics_view` does the last through `UsdImagingGL.Engine` on
`gallery/caustics_pool.usda`, moving the camera as a viewport does. It takes a few
seconds, so it is the test to run first after a change to water.
