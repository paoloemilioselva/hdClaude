# Motion blur

What moves while the camera's shutter is open is averaged over the time it is open.

## Using it

The shutter is the camera prim's `shutter:open` and `shutter:close`, in frames from the
one being rendered, as [UsdGeomCamera](https://openusd.org/release/api/class_usd_geom_camera.html)
defines them. -0.25 and 0.25 is half a frame about the frame itself, a film camera's
180 degree shutter. USD's default is zero for both, which is a shutter that is open for
no time: such a camera blurs nothing.

| Setting | Environment | Default | |
|---|---|---|---|
| Motion blur | `HDCLAUDE_MOTION_BLUR` | on | Off renders the frame as if the shutter were closed |
| Motion samples | `HDCLAUDE_MOTION_SAMPLES` | 32 | How many moments of the shutter a frame is made of, 1 to 1024 |

The exposure is not changed by it. A camera's `exposure:time` decides how bright a
frame is, and its shutter what is blurred in it, as the schema has it.

A render has to be at a time code: `usdrecord --frames 12:12`, not its default time, at
which nothing has an earlier or a later.

## What is blurred

| | From |
|---|---|
| A mesh or curves that are carried | Time samples of their transform, or of any prim above |
| Instances | The instancer's transform, and its positions, orientations, scales or transforms |
| Instances that say how fast they go | `velocities`, `accelerations` and `angularVelocities` |
| A mesh that changes shape | Time samples of `points` |
| A mesh whose points change in number | `velocities` and `accelerations` |
| The camera | Time samples of its transform |

Velocities are turned into positions by OpenUSD's own scene index for it,
`HdsiVelocityMotionResolvingSceneIndex`, so they mean what they mean in any other
Hydra renderer: a distance a second, used where the frame's sample has them.

Not blurred:

- Curves whose points move, and points that a skeleton or another computation moves.
- Lights. A light is where it is at the frame.
- The camera's lens: its focal length and the rest are the frame's.
- The shading normals of a mesh that changes shape, which are the frame's. Those of one
  that is carried turn with it.
- Anything, with a reconstruction backend, which makes each frame of one moment. That
  is reported.

What does not go straight is followed by up to 33 places of it in the shutter, as many
as it needs for the straight lines between them to be close to its path: within a
thousandth for a transform, and for a mesh's points within a two hundredth of the
farthest any of them goes, which is as long as their blur is.

So a mesh that turns or swirls by moving its points blurs in arcs when its `points` have
time samples within the shutter, and not only at its ends. A simulation whose points
change in number from frame to frame can have them too: one file for each frame, with
that frame's mesh a little earlier and later along its own flow. `accelerations` beside
`velocities` bend the path as well, by a parabola.

## How it works

Nothing in the kernels knows the time. A pixel's samples are shared out over *motion
samples* moments evenly spaced in the shutter, and before each the scene is moved to
where it is then (`PoseScene`): the top level of the acceleration structure is updated
in place, and that of a mesh that changed shape is refitted. The film goes on
accumulating.

- Every moment is used once and holds as many samples as the others. They are not
  taken in order but by their radical inverse, so a film that is half done is already
  blurred over the whole shutter.
- A moment lasts at least one frame of `Samples per frame`. With 64 samples a pixel, 8
  a frame, there are 8 moments whatever is asked for, and what goes far in the shutter
  shows as 8 copies. Lower `Samples per frame`, or raise the samples.
- All of a pixel's samples in a moment are of that moment, so the blur is made of steps
  and not of noise: an object that crosses 100 pixels in the shutter needs about 100
  moments to leave none to be seen.
- The time it takes is that of moving the scene, once for each moment.

Times drawn per ray would need the acceleration structures to hold motion
(`VK_NV_ray_tracing_motion_blur`), which ray queries cannot trace, and ray queries are
how every kernel here traces.

The depth, id and guide buffers are of one moment and not averaged, as an id cannot be.

## How it is checked

`tests/usd/motion_blur.py` renders a black card before an even sky. How dark a pixel is
then says for how long the card was over it, which is worked out without the renderer
and compared: for the card carried by each of the things above, turned by 125 degrees by its
transform and by its points, thrown by an acceleration,
stretched, refined while it is stretched, and seen by a camera that moves past it or
with it. A closed shutter, the setting off and a card that stays give the same picture,
bit for bit.
