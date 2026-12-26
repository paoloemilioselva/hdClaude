# A camera inside a medium

How hdClaude decides that the camera is under water (or inside glass, honey,
any closed transmissive body), and what a water mesh has to look like for it
to decide correctly.

## 1. The problem

A path learns that it is inside a medium by *refracting into one*: the shade
kernel records the interior when a transmission crosses a surface from its
front (`shaders/shade.comp.glsl`, "Crossing into or out of an interior
medium"). A camera ray that starts inside never crosses that surface, so
before this existed it started in vacuum and

- the water between the lens and the first surface was perfectly clear, and
- the underside of the water surface shaded as glass seen *from the air*: the
  relative index the dielectric reads was the wrong way round, so there was no
  total internal reflection and no Snell's window.

Every path that went out through the surface and came back in was right. Only
the stretch from the camera to its first surface was wrong.

## 2. What the renderer does

Once per render call, before the first camera ray:

1. **Probe** (`extend`, mode 2, one invocation). Six rays leave the camera
   position along a fixed, slightly rotated frame. Each walks through every
   surface in its path, up to 64 crossings, and notes, for each *material*,
   whether the first surface of that material it meets is met from behind,
   with the geometric normal facing away from the camera.
2. **Decide.** A material encloses the camera when its first surface is met
   from behind in **all six** directions. Among the enclosing materials, the
   innermost wins, meaning the one met first along the first direction.
3. **Ask the material** (`shade`, mode 1, one invocation of that material's
   pipeline). The surface is sampled as a ray arriving from outside at normal
   incidence would sample it. The first sample that transmits inwards names
   the interior, exactly as a refraction into it would record it. A material
   that never transmits (an opaque room) or is thin-walled has no interior,
   and the camera stays in vacuum.
4. **Start every camera ray in it** (`raygen`). From there the medium walk,
   the relative index, total internal reflection and shadow-ray attenuation
   are the ones a path that had refracted in would get.

The host reads the answer back after each call. The render pass reports it on
the console each time it changes:

    hdClaude: the camera is inside hdclaude_<material>, and its rays start in that material's medium
    hdClaude: the camera is no longer inside a medium

If you expect to be under water and don't see the first line, the water body
is not closed in the sense of section 3.

### Why every direction and per material

- **Every direction:** an open sheet encloses nothing. A single-sided window
  pane behind the camera, or an ocean surface that was never closed, is met
  from behind along some directions and not at all along others. Requiring all
  six keeps such a sheet from putting the whole frame inside glass.
- **Per material, not per mesh:** a large body of water is rarely one mesh. A
  tiled ocean is many instances, closed by a skirt and a floor that are other
  meshes again. Being bound to one material is what makes them one boundary.

## 3. Requirements for a water mesh

A water body is a **closed boundary of one material** whose geometric normals
**face out of the water**. For an FFT ocean built from tiled surface instances,
that means:

1. **Close it.** The tiled surface alone is an open sheet, and the camera under
   it is in vacuum. Add:
   - a **skirt**: vertical walls around the edge of the tiled area, from the
     surface down to the floor;
   - a **floor** below the deepest point the camera can reach, and below the
     seabed if there is one.

   Together with the surface tiles these must leave no gap. The tiles can stay
   instances; the skirt and floor can be one extra mesh.
2. **One material.** Bind the surface tiles, the skirt and the floor to the
   **same material prim**. Two material prims with identical networks are two
   materials, and neither one closes.
3. **Winding outward.** The *geometric* normal (from the triangle winding and
   the mesh's `orientation`) must point out of the water: up on the surface,
   outward on the skirt, down on the floor. Authored `normals` don't count.
   They shade, but don't decide which side is inside, so an inside-out mesh
   shades plausibly and puts every path on the wrong side.
4. **Watertight seams.** The probe and every path crossing the surface step
   through the mesh exactly.
   - Adjacent tiles must share their edge vertices **bit for bit** after their
     transforms. That means a periodic FFT, tiles translated by exactly the
     period, and no T-junctions.
   - The skirt's top edge must use the **same positions** as the surface tiles'
     boundary vertices, sampled from the same displaced heights.

   A crack leaks paths, which shows as speckles. It can also hide the boundary
   from one probe direction, which drops the whole frame back to vacuum.
5. **Author the normals.** A mesh without `normals` gets smooth normals
   computed from its own faces (`Hd_SmoothNormals`). A tile's edge vertices
   then only see the triangles on their side, and every seam shows as a crease
   in the reflections and in the Snell's window. Author vertex normals from the
   periodic field itself, so the two sides of a seam get the same normal.
6. **No overlap.** Tiles must meet edge to edge, not overlap. Two surfaces of
   the same water stacked on each other are two interfaces.
7. **Bake the waves into the points.** If the surface is displaced at render
   time, the skirt cannot follow it, and the seam between them opens. Author
   the FFT heights as mesh points, per frame for an animated ocean.
8. **Not thin-walled.** A thin-walled material has no inside by definition
   (`geometry_thin_walled` on OpenPBR, `thin_walled` on standard_surface).
9. **Things in the water are separate meshes with their own materials.** The
   seabed, rocks and fish are just surfaces inside the volume. Don't make the
   water's floor out of the seabed's material. Put the water floor below the
   seabed instead; where an opaque seabed covers it, it is never seen.
10. **Air pockets are water surfaces too.** A bubble, or the air inside a
   diving bell, is a closed surface **of the water material wound inward**,
   with the normal pointing into the air. A ray from the water meets it from
   behind and leaves the water; a ray from inside the bubble meets it from the
   front and enters the water.

### The material

Any transmissive, non-thin-walled material with an interior.

`open_pbr_surface` works on every MaterialX hdClaude is built against. Until
2026-12-24 it was wrong on 1.39.4, the Linux workstation's version, whose
library gives it a second graph written for rasterisers; hdClaude now uses the
reference graph there too (docs/implementation-notes.md, 2026-12-24).

**`standard_surface` has no interior in MaterialX.** Its node graph
declares `transmission_depth` and `transmission_scatter` and never reads them,
and the generated transmission is one `dielectric_bsdf` tinted by
`transmission_color`. So the probe finds the camera inside, and the index,
total internal reflection and the Snell's window are right. But the colour is
applied once per surface crossing, not per distance: the seabed seen straight
through the water is untinted however far away it is. It is also much noisier
than the plain graph at the same sample count, with or without this feature.

With `open_pbr_surface`:

| input | value | meaning |
|---|---|---|
| `transmission_weight` | 1 | the surface is a dielectric interface |
| `specular_ior` | 1.33 | water |
| `transmission_color` | e.g. (0.55, 0.85, 0.80) | the colour left after `transmission_depth` |
| `transmission_depth` | e.g. 4 | in **scene units** (docs/roadmap.md, 2026-11-03) |
| `transmission_scatter` | optional | in-scatter, for murk |
| `geometry_thin_walled` | 0 | |

### Measured water, and an example

`gallery/underwater.usda` is a complete example: a closed, waved body of water
built by `scripts/generate_underwater.py`, with one camera above it, one
below and one half in the water. Its `waterType` variant on `/World/Water/Looks/Water` selects one of
Jerlov's optical water types, from absorption and scattering measured by
Williamson and Hollins (2022, doi:10.1364/AO.470464):

| `waterType` | water | `transmission_color` | `transmission_depth` (m) | `transmission_scatter` |
|---|---|---|---|---|
| `IB` | clear ocean | 0.368, 0.652, 0.672 | 2.344 | 0.227, 0.287, 0.314 |
| `II` (default) | ocean | 0.368, 0.598, 0.587 | 2.105 | 0.320, 0.372, 0.413 |
| `III` | turbid ocean | 0.368, 0.530, 0.489 | 1.708 | 0.453, 0.490, 0.532 |
| `1C` | clear coastal | 0.368, 0.486, 0.434 | 1.38 | 0.557, 0.590, 0.632 |
| `3C` | coastal | 0.368, 0.442, 0.390 | 1.057 | 0.648, 0.683, 0.729 |
| `5C` | murky coastal | 0.396, 0.431, 0.368 | 0.624 | 0.710, 0.746, 0.797 |

The depths are metres, so a stage in other units has to scale them. The
scattering anisotropy, 0.92, is a stand-in for the forward peak of sea water and
is not from the paper.

`gallery/pixar_kitchen_flooded.usda` is the tiled kind: Pixar's Kitchen Set in
1.1 m of water, on a stage in centimetres. Its surface is one FFT tile with a
point every centimetre, instanced 9 by 9 over 92 m and closed by a hull.
`scripts/generate_flooded_kitchen.py` writes the mesh, which is too large for
git, and stops if the tiles' edges do not meet bit for bit. It has no camera, so
in usdview give the free camera a near distance (Camera, Free Camera Settings, Override
Near; 20 is a glass of about 20 cm) to see a frame split by the water.
`gallery/pixar_kitchen_flooded_camera.usda` adds the one the gallery's picture is
taken with.

The same script puts the water in motion: `--frames 120` writes five seconds of it,
25 MB a frame, and `gallery/pixar_kitchen_flooded_animated.usda` is the stage with
it. Each wave runs at the speed of a wave of its length in 1.1 m of water, rounded
so that the frames loop, and frame 1 is the still's water. `render_sequence.bat`
renders the frames as the gallery renders its images and makes an H.264 video of them;
given again, the command goes on from the last frame done:

```cmd
python scripts\generate_flooded_kitchen.py --frames 120
render_sequence.bat gallery\pixar_kitchen_flooded_animated.usda flooded_kitchen --camera split --frames 1:120 --samples 2048 --up-axis Z --meniscus 3.9 --loops 4
```

The underwater camera is exposed one and a quarter stops above the one in the
air, for the light the water absorbs. With `cameraNearClip` off it would need
0.82 of a stop less ("Brightness under water", below).

The sky is overcast on purpose. A path under water finds the sky only by
scattering or refracting into it, and that works for a sky that is bright
everywhere. In a clear one, a few texels of sun hold most of the light (77% of it
in the brightest 0.01% of one map measured), and at 4,096 samples the water was
still blotchy and still getting brighter. For a sun, add a `DistantLight`: its
light is traced through the water from the light itself
([caustics.md](caustics.md)).

### Brightness under water

Radiance grows by the square of the index of refraction when light enters a
denser medium, because the same light is squeezed into a narrower cone. So a
camera in water (`n` 1.33) sees the sky 1.77 times brighter than one in the air,
less what the water absorbs and reflects. A lamp in the water, seen from in the
water, reads the radiance it was authored with; seen from the air it reads 1/1.77
of it, less the reflection.

That is the radiance in the water. A housed camera has air behind its port and
sees 1/1.77 of it everywhere, which is one exposure for the whole picture and not
a balance between things in it. hdClaude's camera is a housed one by default (next
section). With `cameraNearClip` off it reads the radiance of the medium it is in.

A path carries radiance divided by `n^2`, which refraction does not change, and
the kernels multiply it in at the camera and divide it out where light is emitted
in a medium. Nothing that is entered and left again is affected, so glass in the
air renders as it did.

### Half in, half out

With the `cameraNearClip` render setting on, which is the default
(`HDCLAUDE_CAMERA_NEAR_CLIP`), a perspective camera's rays start on its near
clipping plane, and each starts in the medium its own point of that plane is in. The plane is then the
glass at the front of an underwater housing, and a water surface that crosses it
is a line across the picture. The `split` camera in `gallery/underwater.usda` is
set up for it.

- **The near distance is the size of the glass.** It is `near * aperture /
  focal length` across: 0.4 m for a near of 0.2 m, an aperture of 36 mm and a
  focal length of 18 mm. The camera has to be within half its height of the
  water, and a wider one shows more of the wave.
- **Nothing nearer than the plane is seen**, water included: the light absorbed
  is what the water beyond the glass absorbs. That holds for every scene, as it
  does in Storm. A camera that authors no `clippingRange` has USD's near of 1
  unit, which is a metre in a stage in metres.
- **Both halves are read in air**, the air behind the glass. A camera wholly
  under water therefore reads 1/1.77 of what it does with the setting off, and
  crossing the surface does not change the exposure of either half.
- **The glass does not bend light**, as a dome port does not. A flat port would
  magnify what is under water by a third.
- The line is as sharp as the water is: there is no lens blur. The rim of water
  that climbs the glass is off unless it is asked for (next section).

The far end of the same `clippingRange` hides what is beyond it, by
`cameraFarClip` (`HDCLAUDE_CAMERA_FAR_CLIP`), also on by default. A camera ray that
reaches the far plane has the sky behind it, and the water or fog it was in ends
there. Only what is seen directly is cut: beyond the plane things still light the
scene, cast shadows and are reflected.

How it is decided: the probe of section 2 is repeated from a 5 by 5 grid of
points on the plane. A material that encloses the eye and not all of the points,
or some of the points and not the eye, crosses the plane. Up to four such
materials are asked for an interior, so that a rock or a wall cut by the plane
does not hide the water, and the first that has one is used. Each ray then
follows the segment from the eye to its own starting point, and the last of that
material's surfaces it crosses says which side it is on (`extend`, mode 3).

hdClaude says when it happens:

    hdClaude: the surface of hdclaude_<material> crosses the camera's near plane, and the rays on its inner side start in that material's medium

### The meniscus

Water climbs clean glass by a few millimetres, and that rim is a lens: it draws
the thin band along the water line of a picture taken half in the water. Two
render settings add it:

| setting | variable | meaning |
|---|---|---|
| `meniscusHeight` | `HDCLAUDE_MENISCUS_HEIGHT` | how far the water climbs, in **millimetres** whatever the stage's units; 0, the default, for none |
| `meniscusContactAngle` | `HDCLAUDE_MENISCUS_CONTACT_ANGLE` | the angle of its surface with the glass, in degrees from 0 (clean glass, the default) to 80 (dirty or coated) |

- **Real water** climbs `3.86 * sqrt(1 - sin(angle))` mm: 3.9 on clean glass, 1.4
  at 60 degrees. The two settings are separate so that the band can be made larger
  than life; at a given height a larger angle is a wider, shallower rim.
- **Its size in the picture** is the height over the height of the glass. In the
  `split` camera, whose glass is 225 mm high, 3.9 mm is 19 pixels of 1,080. A
  shorter near distance is a smaller glass and a thicker band.
- **What it shows.** Low in the rim the surface is too flat for light to get out,
  and it reflects the water below. Higher up, it bends the view down onto the
  surface in front. Towards the sides of a wide frame part of the rim sends the
  view back through the glass, into the housing, and is black.

The shape is the exact one for a flat wall, surface tension against gravity
(`shaders/meniscus.glsl`). It follows the slope of the wave and the tilt and roll
of the camera: glass leaning over the water draws it up further, glass leaning
back less. It is not geometry. Camera rays that start near the line are followed
through it before the first bounce, and nothing else in the scene sees it.

- It needs `cameraNearClip`, and the material whose surface crosses the plane.
- The waves are taken as flat across the few millimetres of the rim.
- An object that reaches into the rim is seen, but the water does not climb it.
- The interface is clear: a `standard_surface` tint applied at each crossing is
  not applied by the rim.
- There are no drops on the glass and no film running down it.
- The stage's units come from its lights, as they do for photometric ones. A stage
  with no light uses the `metersPerUnit` setting, and hdClaude says so.

## 4. Limits

- **One medium per camera with `cameraNearClip` off.** Without it, all
  camera rays start in the same medium: whatever the camera's position, not its
  lens, is inside. A wave crest passing through the camera flips the whole
  frame. With it, one medium's surface can cross the frame, not two. An
  orthographic camera is always judged at its position.
- **A crest smaller than a quarter of the near plane** can fall between the
  points the probe tries, when nothing else of the water reaches the plane. It
  is then missed until it grows.
- **No nesting.** A glass bottle under water is entered from the water and
  left into vacuum, not back into the water (the scope `shade.comp.glsl`
  states: "nesting media is a scope this does not claim"). The camera's own
  medium is the innermost enclosing one.
- **An emitter in water, seen past something made of glass in the same water,
  is `n^2` too bright** (1.77 times). It follows from having no nesting: a path
  that leaves the glass is recorded as being in vacuum.
- **An open pane counts what is behind it as inside it.** A transmissive
  surface that is not closed and not thin-walled is entered and never left, so
  a lamp behind it, but not the sky, is dimmed by its `n^2`. Close the mesh or
  make it thin-walled.
- **Probe budget.** 64 crossings per direction and 8 candidate materials. A
  dense field of instances between the camera and the water boundary (a kelp
  forest of thousands of instances in one probe direction) can use up the
  crossings before the boundary is reached, and the camera then stays in
  vacuum.
- **Lobe choice.** A material with two interiors (subsurface and transmission
  both weighted) gives the camera whichever lobe the probe's first inward
  sample took, for the whole call.
- **Cut-outs** count as present or absent along the probe exactly as they do
  for a ray; a cut-out hole in the water surface is a hole in the boundary.

## 5. Tests

`render_tests.cpp`, "A camera inside a closed transmissive body is in its
medium". The eye is at the centre of a cube of water in a white furnace:

- **Closed box, looking along (1, 1, 1):** every wall is met past water's
  critical angle, so the ray is trapped and reads 0. A camera in vacuum
  would see the walls transmit instead, as the open sheet below does.
- **The same box as a lid plus a hull**, two meshes sharing one material:
  also 0.
- **The lid alone:** encloses nothing, so the ray leaves (0.72).
- **An absorbing box with σ = ln 4 / 2, looking straight out two units:**
  reads a quarter of the clear box (0.2435 against 0.25).
- **The clear box, open to a furnace of 1 outside:** reads 1.791 against the
  closed form 1.769, which is `n^2`.
- **An emitter:** reads its own radiance with the eye in the air and with both
  in the water; an emitter in the water seen from the air reads 0.554, which is
  `(1 - F) / n^2`.
- **A lamp lighting a card, all in dense water:** the same at an index of 1.33
  as at one, since neither end crosses the surface.
- **A lamp behind rough water:** the same whether shadow rays find it alone or
  share it with scattered rays, so both scale by the same index.

"A water surface across the near plane", with the eye level and the top of a box
of water crossing the plane, once just above the eye and once just below it:

- **Air half:** reads the furnace, 1 (1.017).
- **Water half:** 1 where the water is clear (0.999), and `exp(-sigma d)` where
  it absorbs, with `d` measured from the plane and not from the eye (0.399
  against 0.407).
- **A wall between the eye and the plane:** not seen, and does not hide the
  water. With the setting off, it is all that is seen.

"The meniscus on the near plane", the same camera in front of water that lets
nothing through, where a level ray is totally reflected in the rim wherever its
surface leans by less than 41.2 degrees:

- **Clean glass:** the lower half of the rim is black, as the closed form has it
  (the height at which the surface leans by 41.2 degrees is 0.50 of the whole).
- **A contact angle of 60 degrees:** all of it is black.
- **Above the rim:** the same to the bit as with no meniscus.
- **Clear water in a furnace:** 1 throughout, so the rim loses no light.
