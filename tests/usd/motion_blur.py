"""What moves while the camera's shutter is open is averaged over it.

A black card in front of a dome of one brightness, so that how dark a pixel is
says how long the card was over it. Where the card is at any time is known, so
the whole picture is: it is worked out here on a grid of points and moments, and
compared with what is rendered, the mean of every 5 by 5 pixels with the
same, which leaves little of the noise.

  carried   by its own transform, by its parent's, by an instancer's, and turned
            by 125 degrees in one exposure
  changed   its points moving between two frames, and refined while they do
  velocity  points, and instances, that author how fast they go and nothing else
  camera    the camera moving past it, and with it
  still     a card that stays is as sharp as with no shutter
  closed    to the bit, so is a moving one with a closed shutter, the setting off, or a
            camera that says nothing about one
  few       fewer moments than asked for, where there are not the samples

Usage: python motion_blur.py <output directory>
Runs in the OpenUSD environment, like material_time.py.
"""

import math
import os
import sys

import numpy as np
from pxr import Gf, Sdf, Usd, UsdAppUtils, UsdGeom, UsdLux, UsdShade, Vt

from material_time import gl_context

# After that import, which sets its own.
os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = "512"
os.environ["HDCLAUDE_SAMPLES_PER_FRAME"] = "16"
os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"
os.environ["HDCLAUDE_DENOISER"] = "off"
for name in ("HDCLAUDE_MOTION_BLUR", "HDCLAUDE_MOTION_SAMPLES"):
    os.environ.pop(name, None)

WIDTH, HEIGHT = 120, 80
DISTANCE = 9.0
PIXELS_A_UNIT = WIDTH * 35.0 / 36.0 / DISTANCE
FRAME = 1.0
# A card that is easily told from its mirror image, and off the middle.
LEFT, RIGHT, LOW, HIGH = -0.9, 0.5, -0.6, 1.1
CARD = [(LEFT, LOW, 0), (RIGHT, LOW, 0), (RIGHT, HIGH, 0), (LEFT, HIGH, 0)]
FAILURES = []


def make_stage(shutter):
    stage = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    stage.SetTimeCodesPerSecond(24.0)
    camera = UsdGeom.Camera.Define(stage, "/Rig/camera")
    camera.AddTranslateOp().Set(Gf.Vec3d(0, 0, DISTANCE))
    camera.CreateFocalLengthAttr(35.0)
    camera.CreateHorizontalApertureAttr(36.0)
    camera.CreateVerticalApertureAttr(24.0)
    camera.CreateClippingRangeAttr(Gf.Vec2f(0.1, 100.0))
    if shutter is not None:
        camera.CreateShutterOpenAttr(shutter[0])
        camera.CreateShutterCloseAttr(shutter[1])
    UsdGeom.Xform.Define(stage, "/Rig")
    UsdLux.DomeLight.Define(stage, "/Sky").CreateIntensityAttr(0.6)
    material = UsdShade.Material.Define(stage, "/Black")
    node = UsdShade.Shader.Define(stage, "/Black/s")
    node.CreateIdAttr("ND_standard_surface_surfaceshader")
    node.CreateInput("base", Sdf.ValueTypeNames.Float).Set(0.0)
    node.CreateInput("specular", Sdf.ValueTypeNames.Float).Set(0.0)
    node.CreateOutput("out", Sdf.ValueTypeNames.Token)
    material.CreateSurfaceOutput("mtlx").ConnectToSource(node.ConnectableAPI(), "out")
    return stage


def card(stage, path, scheme=UsdGeom.Tokens.none):
    mesh = UsdGeom.Mesh.Define(stage, path)
    mesh.CreatePointsAttr(CARD)
    mesh.CreateFaceVertexCountsAttr([4])
    mesh.CreateFaceVertexIndicesAttr([0, 1, 2, 3])
    mesh.CreateSubdivisionSchemeAttr(scheme)
    UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(
        UsdShade.Material(stage.GetPrimAtPath("/Black")))
    return mesh


def on_card(x, y):
    return (x > LEFT) & (x < RIGHT) & (y > LOW) & (y < HIGH)


def expected(covers, shutter, still):
    """How much of each pixel the card covers, over the shutter."""
    sub = 4
    across = (np.arange(WIDTH * sub) + 0.5) / sub - WIDTH / 2
    down = HEIGHT / 2 - (np.arange(HEIGHT * sub) + 0.5) / sub
    x, y = np.meshgrid(across / PIXELS_A_UNIT, down / PIXELS_A_UNIT)
    moments = 256
    total = np.zeros_like(x)
    for m in range(1 if still else moments):
        t = 0.0 if still else shutter[0] + (shutter[1] - shutter[0]) * (m + 0.5) / moments
        total += covers(x, y, t)
    total /= 1 if still else moments
    return total.reshape(HEIGHT, sub, WIDTH, sub).mean((1, 3))


def rendered(stage, out, name):
    from PySide6.QtGui import QImage
    path = os.path.join(out, name.replace(" ", "_").replace(",", "") + ".png")
    recorder = UsdAppUtils.FrameRecorder("HdClaudeRendererPlugin", True)
    recorder.SetImageWidth(WIDTH)
    recorder.SetColorCorrectionMode("disabled")
    recorder.SetDomeLightVisibility(True)
    camera = UsdGeom.Camera(stage.GetPrimAtPath("/Rig/camera"))
    if not recorder.Record(stage, camera, Usd.TimeCode(FRAME), path):
        raise SystemExit("FAIL: the frame was not recorded")
    image = QImage(path).convertToFormat(QImage.Format_RGBA8888)
    pixels = np.frombuffer(image.constBits(), np.uint8).reshape(
        HEIGHT, image.bytesPerLine())[:, :WIDTH * 4].reshape(
            HEIGHT, WIDTH, 4)[:, :, :3].astype(float).mean(2)
    # The top of the picture is never covered.
    return 1.0 - pixels / pixels[:6].mean()


def smooth(image):
    """The mean of the 5 by 5 pixels about each that has them."""
    sums = np.pad(image, ((1, 0), (1, 0))).cumsum(0).cumsum(1)
    return (sums[5:, 5:] - sums[:-5, 5:] - sums[5:, :-5] + sums[:-5, :-5]) / 25.0


def off(got, want):
    return math.sqrt((smooth(got - want) ** 2).mean())


def check(out, name, stage, covers, shutter, still=False, limit=0.02):
    want = expected(covers, shutter or (0, 0), still)
    got = rendered(stage, out, name)
    error = off(got, want)
    sharp = off(expected(covers, (0, 0), True), want)
    ok = error < limit and (still or sharp > 3 * limit)
    print("  %-5s %-34s off by %.4f; %.4f without blur"
          % ("ok" if ok else "FAIL", name, error, sharp))
    if not ok:
        FAILURES.append(name)
    return got


def slide(dx, dy):
    return lambda x, y, t: on_card(x - dx * t, y - dy * t)


def animate_translate(prim, per_frame):
    op = UsdGeom.Xformable(prim).AddTranslateOp()
    for frame in (0.0, 1.0, 2.0):
        op.Set(Gf.Vec3d(*per_frame) * (frame - FRAME), frame)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    context = gl_context()
    half = (0.0, 0.5)
    about = (-0.25, 0.25)
    move = (3.0, 1.2, 0.0)

    for name, shutter in (("its own transform", half),
                          ("its own transform, shutter about the frame", about)):
        stage = make_stage(shutter)
        animate_translate(card(stage, "/Card"), move)
        check(out, name, stage, slide(*move[:2]), shutter)

    stage = make_stage(half)
    animate_translate(UsdGeom.Xform.Define(stage, "/Group"), move)
    card(stage, "/Group/Card")
    check(out, "its parent's transform", stage, slide(*move[:2]), half)

    # Turned about a point beside it, 250 degrees a frame: what a propeller does.
    stage = make_stage(half)
    op = UsdGeom.Xformable(card(stage, "/Card")).AddRotateZOp()
    for frame in (0.0, 1.0, 2.0):
        op.Set(250.0 * (frame - FRAME), frame)

    def turned(x, y, t):
        a = math.radians(-250.0 * t)
        return on_card(x * math.cos(a) - y * math.sin(a),
                       x * math.sin(a) + y * math.cos(a))
    check(out, "turned by 125 degrees", stage, turned, half)

    # Points that go different ways, from one frame to the next.
    def stretched(x, y, t):
        return ((x > LEFT - 2.0 * t) & (x < RIGHT + 3.0 * t) & (y > LOW) & (y < HIGH))
    for name, scheme, level in (("points that move", UsdGeom.Tokens.none, "0"),
                                ("points that move, refined",
                                 UsdGeom.Tokens.bilinear, "2")):
        os.environ["HDCLAUDE_SUBDIVISION_LEVEL"] = level
        stage = make_stage(half)
        points = card(stage, "/Card", scheme).GetPointsAttr()
        for frame in (1.0, 2.0):
            t = frame - FRAME
            points.Set([(LEFT - 2 * t, LOW, 0), (RIGHT + 3 * t, LOW, 0),
                        (RIGHT + 3 * t, HIGH, 0), (LEFT - 2 * t, HIGH, 0)], frame)
        check(out, name, stage, stretched, half)
    os.environ.pop("HDCLAUDE_SUBDIVISION_LEVEL")

    # Points that go round, as the card does above: each on its own arc.
    stage = make_stage(half)
    points = card(stage, "/Card").GetPointsAttr()
    for step in range(0, 33):
        t = step / 64.0
        a = math.radians(250.0 * t)
        points.Set([(x * math.cos(a) - y * math.sin(a),
                     x * math.sin(a) + y * math.cos(a), 0) for x, y, _ in CARD],
                   FRAME + t)
    check(out, "points that turn by 125 degrees", stage, turned, half)

    # A velocity is a distance a second, and a frame is a 24th of one.
    speed = Gf.Vec3f(*move) * 24.0
    stage = make_stage(half)
    mesh = card(stage, "/Card")
    mesh.GetPointsAttr().Set(CARD, FRAME)
    mesh.CreateVelocitiesAttr().Set([speed] * 4, FRAME)
    check(out, "velocities of points", stage, slide(*move[:2]), half)

    # Half of an acceleration times the time squared, so there and back.
    def thrown(x, y, t):
        return on_card(x - 2.0 * t, y - 6.0 * t * t)
    stage = make_stage(half)
    mesh = card(stage, "/Card")
    mesh.GetPointsAttr().Set(CARD, FRAME)
    mesh.CreateVelocitiesAttr().Set([Gf.Vec3f(2.0 * 24.0, 0, 0)] * 4, FRAME)
    mesh.CreateAccelerationsAttr().Set([Gf.Vec3f(0, 12.0 * 24.0 * 24.0, 0)] * 4, FRAME)
    check(out, "accelerations of points", stage, thrown, half)

    # A mesh that is another one at every frame, with other points and faces: what it
    # does in the shutter is told by its own points, or by how fast they go.
    strips = {FRAME - 1: 1, FRAME: 3, FRAME + 1: 2}
    for name in ("another mesh each frame, points", "another mesh each frame, speeds"):
        stage = make_stage(half)
        mesh = card(stage, "/Card")
        for attribute in (mesh.GetPointsAttr(), mesh.GetFaceVertexCountsAttr(),
                          mesh.GetFaceVertexIndicesAttr()):
            attribute.Clear()
        for frame, count in strips.items():
            # The card in `count` strips; before and after the frame it is elsewhere.
            away = (frame - FRAME) * 3.0
            edge = [LEFT + away + (RIGHT - LEFT) * k / count for k in range(count + 1)]
            mesh.GetFaceVertexCountsAttr().Set([4] * count, frame)
            mesh.GetFaceVertexIndicesAttr().Set(
                [v for k in range(count) for v in (2 * k, 2 * k + 2, 2 * k + 3, 2 * k + 1)],
                frame)
            own = [(x, y, 0) for x in edge for y in (LOW, HIGH)]
            if name.endswith("speeds"):
                mesh.GetPointsAttr().Set(own, frame)
                mesh.CreateVelocitiesAttr().Set([speed] * len(own), frame)
                continue
            for step in range(0, 9):
                a = math.radians(250.0 * step / 16.0)
                mesh.GetPointsAttr().Set(
                    [(x * math.cos(a) - y * math.sin(a),
                      x * math.sin(a) + y * math.cos(a), 0) for x, y, _ in own],
                    frame + step / 16.0)
        check(out, name, stage,
              slide(*move[:2]) if name.endswith("speeds") else turned, half)

    stage = make_stage(half)
    swarm = UsdGeom.PointInstancer.Define(stage, "/Swarm")
    card(stage, "/Swarm/Card")
    swarm.CreatePrototypesRel().SetTargets(["/Swarm/Card"])
    swarm.CreateProtoIndicesAttr([0, 0])
    places = [Gf.Vec3f(-2.4, 0, 0), Gf.Vec3f(1.6, 0.4, 0)]
    speeds = [Gf.Vec3f(0, 2.0, 0) * 24.0, Gf.Vec3f(2.0, -1.0, 0) * 24.0]
    swarm.CreatePositionsAttr().Set(places, FRAME)
    swarm.CreateVelocitiesAttr().Set(speeds, FRAME)

    def swarmed(x, y, t):
        return (on_card(x + 2.4, y - 2.0 * t) |
                on_card(x - 1.6 - 2.0 * t, y - 0.4 + 1.0 * t))
    check(out, "velocities of instances", stage, swarmed, half)

    stage = make_stage(half)
    swarm = UsdGeom.PointInstancer.Define(stage, "/Swarm")
    card(stage, "/Swarm/Card")
    swarm.CreatePrototypesRel().SetTargets(["/Swarm/Card"])
    swarm.CreateProtoIndicesAttr([0])
    swarm.CreatePositionsAttr([Gf.Vec3f(0, 0, 0)])
    animate_translate(swarm, move)
    check(out, "its instancer's transform", stage, slide(*move[:2]), half)

    stage = make_stage(half)
    card(stage, "/Card")
    animate_translate(stage.GetPrimAtPath("/Rig"), move)
    check(out, "the camera's transform", stage, slide(-move[0], -move[1]), half)

    stage = make_stage(half)
    animate_translate(card(stage, "/Card"), move)
    animate_translate(stage.GetPrimAtPath("/Rig"), move)
    check(out, "the camera going with it", stage, slide(0, 0), half, still=True)

    stage = make_stage(half)
    card(stage, "/Card")
    stays = check(out, "a card that stays", stage, slide(0, 0), half, still=True)

    for name, shutter, blur in (("a closed shutter", (0.25, 0.25), None),
                                ("a camera with no shutter", None, None),
                                ("the setting off", half, "0")):
        if blur is not None:
            os.environ["HDCLAUDE_MOTION_BLUR"] = blur
        stage = make_stage(shutter)
        animate_translate(card(stage, "/Card"), move)
        got = check(out, name, stage, slide(*move[:2]), half, still=True)
        if not (got == stays).all():
            print("  FAIL  %s: not the picture of a card that stays" % name)
            FAILURES.append(name)
        os.environ.pop("HDCLAUDE_MOTION_BLUR", None)

    # Four frames of samples are four moments, and the card's edges four steps.
    os.environ["HDCLAUDE_SAMPLES_PER_FRAME"] = "128"
    stage = make_stage(half)
    animate_translate(card(stage, "/Card"), (0.4, 0.0, 0.0))

    def four(x, y, t):
        return sum(on_card(x - 0.4 * (m + 0.5) / 8, y) for m in range(4)) / 4.0
    got = rendered(stage, out, "few")
    error = off(got, expected(four, half, True))
    ok = error < 0.02
    print("  %-5s %-34s off by %.4f" % ("ok" if ok else "FAIL",
                                       "four moments of a slow card", error))
    if not ok:
        FAILURES.append("few")

    del context
    print("usd motion blur: " +
          ("passed" if not FAILURES else "%d failed" % len(FAILURES)))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
