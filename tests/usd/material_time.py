"""MaterialX's `frame` and `time` nodes follow the host's time, compiled once.

A flipbook reads the frame to pick its tile, and the frame is the one input that
changes every frame by definition. So hdClaude does not bake it: the generated
program reads it from the frame block, which the host's current time code
fills (HdSceneGlobalsSchema), and a new frame is a new picture with nothing
recompiled. This stage has three cards, one material each:

  frame     base_color = frame / 4         (ND_frame_float)
  time      base_color = time              (ND_time_float, 24 codes a second)
  cut-out   opacity    = frame > 2 ? 1 : 0 (traversal reads the frame too)

rendered at frames 1 and 3 (time 1/24 and 3/24 for the second card scaled by
24 below, so it reads as frame / 4 as well). What is checked:

  the frame card is brighter at frame 3 than at frame 1, by about 3x
  the time card likewise
  the cut-out card is absent at frame 1 (the bright dome shows) and present,
  and dark, at frame 3
  frame 3 compiles nothing: no material, no MaterialX generation, no
  traversal library -- the time is a value, not code

A second stage holds a card displaced along its normal by the frame number and
a card that is not displaced. The first moves towards the camera, so its width
in pixels says where it is:

  it is as wide as the projection says at frames 1, 3, 1 and 3, 1, 3, in one
  recorder that scrubs through them
  the other card does not change, and its acceleration structure is kept
  a frame of it compiles nothing either

The same card is displaced by a 16-bit height map holding 98 of 65535, which
eight bits round to nothing: a PNG and a TIFF, and the PNG with texture
compression off as well as on.

Usage: python material_time.py <output directory>
Runs in the OpenUSD environment, like material_programs.py.
"""

import os
import sys

os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = "8"
os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"

from pxr import Gf, Sdf, Usd, UsdAppUtils, UsdGeom, UsdImagingGL, UsdLux, UsdShade

WIDTH = 240
HEIGHT = 160
# Card centres along the middle row: x = -3, 0, 3 at 25.9 pixels a unit.
CENTRES = [(42, 80), (120, 80), (198, 80)]


def shader(stage, path, identifier):
    node = UsdShade.Shader.Define(stage, path)
    node.CreateIdAttr(identifier)
    return node


def card(stage, index, x):
    mesh = UsdGeom.Mesh.Define(stage, "/World/Card%d" % index)
    mesh.CreatePointsAttr([(x - 1.0, -1.0, 0), (x + 1.0, -1.0, 0),
                           (x + 1.0, 1.0, 0), (x - 1.0, 1.0, 0)])
    mesh.CreateFaceVertexCountsAttr([4])
    mesh.CreateFaceVertexIndicesAttr([0, 1, 2, 3])
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    return mesh


def surface(stage, root, colour_source=None, opacity_source=None, grey=0.8):
    node = shader(stage, root + "/Surface", "ND_standard_surface_surfaceshader")
    node.CreateInput("base", Sdf.ValueTypeNames.Float).Set(1.0)
    node.CreateInput("specular", Sdf.ValueTypeNames.Float).Set(0.0)
    colour = node.CreateInput("base_color", Sdf.ValueTypeNames.Color3f)
    if colour_source is not None:
        colour.ConnectToSource(colour_source.ConnectableAPI(), "out")
    else:
        colour.Set(Gf.Vec3f(grey, grey, grey))
    if opacity_source is not None:
        node.CreateInput("opacity", Sdf.ValueTypeNames.Color3f).ConnectToSource(
            opacity_source.ConnectableAPI(), "out")
    node.CreateOutput("out", Sdf.ValueTypeNames.Token)
    material = UsdShade.Material(stage.GetPrimAtPath(root))
    material.CreateSurfaceOutput("mtlx").ConnectToSource(node.ConnectableAPI(), "out")


def grey_of(stage, root, source, scale):
    """convert(source * scale) as a colour."""
    product = shader(stage, root + "/Scale", "ND_multiply_float")
    product.CreateInput("in1", Sdf.ValueTypeNames.Float).ConnectToSource(
        source.ConnectableAPI(), "out")
    product.CreateInput("in2", Sdf.ValueTypeNames.Float).Set(scale)
    product.CreateOutput("out", Sdf.ValueTypeNames.Float)
    colour = shader(stage, root + "/Grey", "ND_convert_float_color3")
    colour.CreateInput("in", Sdf.ValueTypeNames.Float).ConnectToSource(
        product.ConnectableAPI(), "out")
    colour.CreateOutput("out", Sdf.ValueTypeNames.Color3f)
    return colour


def make_stage(path):
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    stage.SetTimeCodesPerSecond(24.0)
    stage.SetStartTimeCode(1)
    stage.SetEndTimeCode(3)
    camera = UsdGeom.Camera.Define(stage, "/camera")
    camera.AddTranslateOp().Set(Gf.Vec3d(0, 0, 9))
    camera.CreateFocalLengthAttr(35.0)
    camera.CreateHorizontalApertureAttr(36.0)
    camera.CreateVerticalApertureAttr(24.0)
    camera.CreateClippingRangeAttr(Gf.Vec2f(0.1, 100.0))
    UsdLux.DomeLight.Define(stage, "/World/Sky").CreateIntensityAttr(1.0)

    # frame / 4
    root = "/World/Looks/Frame"
    UsdShade.Material.Define(stage, root)
    frame = shader(stage, root + "/FrameNode", "ND_frame_float")
    frame.CreateOutput("out", Sdf.ValueTypeNames.Float)
    surface(stage, root, colour_source=grey_of(stage, root, frame, 0.25))
    UsdShade.MaterialBindingAPI.Apply(card(stage, 0, -3.0).GetPrim()).Bind(
        UsdShade.Material(stage.GetPrimAtPath(root)))

    # time * 24 / 4, which is frame / 4 at 24 codes a second
    root = "/World/Looks/Time"
    UsdShade.Material.Define(stage, root)
    time = shader(stage, root + "/TimeNode", "ND_time_float")
    time.CreateOutput("out", Sdf.ValueTypeNames.Float)
    surface(stage, root, colour_source=grey_of(stage, root, time, 6.0))
    UsdShade.MaterialBindingAPI.Apply(card(stage, 1, 0.0).GetPrim()).Bind(
        UsdShade.Material(stage.GetPrimAtPath(root)))

    # opacity = frame > 2 ? 1 : 0
    root = "/World/Looks/Cutout"
    UsdShade.Material.Define(stage, root)
    frame = shader(stage, root + "/FrameNode", "ND_frame_float")
    frame.CreateOutput("out", Sdf.ValueTypeNames.Float)
    gate = shader(stage, root + "/Gate", "ND_ifgreater_float")
    gate.CreateInput("value1", Sdf.ValueTypeNames.Float).ConnectToSource(
        frame.ConnectableAPI(), "out")
    gate.CreateInput("value2", Sdf.ValueTypeNames.Float).Set(2.0)
    gate.CreateInput("in1", Sdf.ValueTypeNames.Float).Set(1.0)
    gate.CreateInput("in2", Sdf.ValueTypeNames.Float).Set(0.0)
    gate.CreateOutput("out", Sdf.ValueTypeNames.Float)
    opacity = shader(stage, root + "/Opacity", "ND_convert_float_color3")
    opacity.CreateInput("in", Sdf.ValueTypeNames.Float).ConnectToSource(
        gate.ConnectableAPI(), "out")
    opacity.CreateOutput("out", Sdf.ValueTypeNames.Color3f)
    # Dark, so it is told from the white dome behind it.
    surface(stage, root, opacity_source=opacity, grey=0.05)
    UsdShade.MaterialBindingAPI.Apply(card(stage, 2, 3.0).GetPrim()).Bind(
        UsdShade.Material(stage.GetPrimAtPath(root)))
    return stage


DISPLACED_WIDTH = 2.0
STILL_AT = -3.5


# A height that eight bits round to nothing.
HEIGHT_VALUE = 98
HEIGHT_MOVE = 2.0


def height_map(directory, extension):
    """A 16-bit image, HEIGHT_VALUE of 65535 everywhere."""
    from PySide6.QtGui import QImage
    image = QImage(16, 16, QImage.Format_Grayscale16)
    for y in range(16):
        image.scanLine(y)[:] = HEIGHT_VALUE.to_bytes(2, sys.byteorder) * 16
    path = os.path.join(directory, "height16." + extension)
    if not image.save(path):
        raise SystemExit("FAIL: the height map was not written")
    return path


def make_displaced_stage(path, height=None):
    """The card displaced by the frame, or by HEIGHT_MOVE through `height`."""
    stage = make_stage(path)
    for name in ("Card0", "Card1", "Card2", "Looks"):
        stage.RemovePrim("/World/" + name)

    root = "/World/Looks/Moving"
    UsdShade.Material.Define(stage, root)
    surface(stage, root, grey=0.02)
    if height is None:
        frame = shader(stage, root + "/FrameNode", "ND_frame_float")
    else:
        frame = shader(stage, root + "/Height", "ND_image_float")
        frame.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(height)
    frame.CreateOutput("out", Sdf.ValueTypeNames.Float)
    move = shader(stage, root + "/Move", "ND_displacement_float")
    move.CreateInput("displacement", Sdf.ValueTypeNames.Float).ConnectToSource(
        frame.ConnectableAPI(), "out")
    move.CreateInput("scale", Sdf.ValueTypeNames.Float).Set(
        1.0 if height is None else HEIGHT_MOVE * 65535.0 / HEIGHT_VALUE)
    move.CreateOutput("out", Sdf.ValueTypeNames.Token)
    material = UsdShade.Material(stage.GetPrimAtPath(root))
    material.CreateDisplacementOutput("mtlx").ConnectToSource(
        move.ConnectableAPI(), "out")
    UsdShade.MaterialBindingAPI.Apply(card(stage, 0, 0.0).GetPrim()).Bind(material)

    root = "/World/Looks/Still"
    UsdShade.Material.Define(stage, root)
    surface(stage, root, grey=0.02)
    UsdShade.MaterialBindingAPI.Apply(
        card(stage, 1, STILL_AT).GetPrim()).Bind(
            UsdShade.Material(stage.GetPrimAtPath(root)))
    return stage


def projected_width(z):
    """Pixels across a card at `z`, for make_stage's camera at z = 9."""
    return WIDTH * 35.0 / 36.0 * DISPLACED_WIDTH / (9.0 - z)


def dark_widths(recorder, stage, directory, name, frame):
    """The still card's width and the displaced one's: the dark pixels of each
    half of the middle rows, the median over seven of them."""
    from PySide6.QtGui import QImage
    path = os.path.join(directory, "%s.png" % name)
    camera = UsdGeom.Camera(stage.GetPrimAtPath("/camera"))
    if not recorder.Record(stage, camera, Usd.TimeCode(frame), path):
        raise SystemExit("FAIL: the frame was not recorded")
    image = QImage(path)
    split = 66    # between the still card and the displaced one at its widest
    counts = ([], [])
    for y in range(HEIGHT // 2 - 3, HEIGHT // 2 + 4):
        dark = [x for x in range(WIDTH) if image.pixelColor(x, y).green() < 100]
        counts[0].append(sum(1 for x in dark if x < split))
        counts[1].append(sum(1 for x in dark if x >= split))
    return tuple(sorted(c)[3] for c in counts)


def check_displacement(out, expect):
    path = os.path.join(out, "material_time_displaced.usda")
    if os.path.exists(path):
        os.remove(path)
    stage = make_displaced_stage(path)

    still = projected_width(0.0)
    for order in ((1, 3, 1), (3, 1, 3)):
        recorder = make_recorder()
        for step, frame in enumerate(order):
            name = "displaced_%d%d%d_%d" % (order + (step,))
            widths = dark_widths(recorder, stage, out, name, frame)
            expected = projected_width(frame)
            expect("displaced by the frame, %s, step %d: frame %d"
                   % (" ".join(map(str, order)), step + 1, frame),
                   abs(widths[1] - expected) <= 1.5 and
                   abs(widths[0] - still) <= 1.5,
                   "%d px, expected %.1f; the still card %d px, expected %.1f"
                   % (widths[1], expected, widths[0], still))
        del recorder

    engine = make_engine()
    before = stats_at(engine, stage, 1)
    after = stats_at(engine, stage, 3)
    expect("a new frame of it compiles nothing",
           all(after[key] == before[key]
               for key in ("materialsCompiled", "materialGenerations",
                           "traversalBuilds", "shadePipelines")))
    expect("a new frame of it keeps the still card's structure",
           after["blasReused"] >= 1, "%d kept" % after["blasReused"])


def make_recorder():
    recorder = UsdAppUtils.FrameRecorder("HdClaudeRendererPlugin", True)
    recorder.SetImageWidth(WIDTH)
    recorder.SetColorCorrectionMode("disabled")
    # The dome drawn, as render_claude does: FrameRecorder sends Hydra's
    # domeLightCameraVisibility off unless asked, and hdClaude honours it.
    recorder.SetDomeLightVisibility(True)
    return recorder


def make_engine():
    engine = UsdImagingGL.Engine()
    if not engine.SetRendererPlugin("HdClaudeRendererPlugin"):
        raise SystemExit("FAIL: the hdClaude renderer plugin did not load")
    engine.SetCameraPath(Sdf.Path("/camera"))
    engine.SetRenderViewport(Gf.Vec4d(0, 0, WIDTH, HEIGHT))
    return engine


def gl_context():
    """An offscreen OpenGL context, as usdrecord makes one."""
    from PySide6.QtCore import QSize
    from PySide6.QtGui import QOffscreenSurface, QOpenGLContext, QSurfaceFormat
    from PySide6.QtOpenGL import (QOpenGLFramebufferObject,
                                  QOpenGLFramebufferObjectFormat)
    from PySide6.QtWidgets import QApplication

    application = QApplication.instance() or QApplication(sys.argv)
    surface_ = QOffscreenSurface()
    surface_.setFormat(QSurfaceFormat())
    surface_.create()
    surface_._application = application
    surface_._context = QOpenGLContext()
    surface_._context.setFormat(QSurfaceFormat())
    surface_._context.create()
    surface_._context.makeCurrent(surface_)
    surface_._fbo = QOpenGLFramebufferObject(QSize(1, 1),
                                             QOpenGLFramebufferObjectFormat())
    surface_._fbo.bind()
    return surface_


KEYS = ("materialsCompiled", "materialsReused", "materialGenerations",
        "traversalBuilds", "shadePipelines", "blasReused")


def stats_at(engine, stage, frame):
    params = UsdImagingGL.RenderParams()
    params.enableLighting = True
    params.frame = Usd.TimeCode(frame)
    for _ in range(200):
        engine.Render(stage.GetPseudoRoot(), params)
        if engine.IsConverged():
            break
    stats = engine.GetRenderStats()
    return {key: float(stats.get(key, 0.0)) for key in KEYS}


def colours_at(recorder, stage, directory, frame):
    from PySide6.QtGui import QImage
    path = os.path.join(directory, "frame_%d.png" % frame)
    camera = UsdGeom.Camera(stage.GetPrimAtPath("/camera"))
    if not recorder.Record(stage, camera, Usd.TimeCode(frame), path):
        raise SystemExit("FAIL: the frame was not recorded")
    image = QImage(path)
    result = []
    for cx, cy in CENTRES:
        total = 0
        count = 0
        for y in range(cy - 6, cy + 7):
            for x in range(cx - 6, cx + 7):
                colour = image.pixelColor(x, y)
                total += colour.red() + colour.green() + colour.blue()
                count += 3
        result.append(total / count)
    return result


def check_height_map(out, expect):
    """A height map keeps its sixteen bits, with texture compression on too."""
    path = os.path.join(out, "material_time_height.usda")
    names = ("HDCLAUDE_TEXTURE_COMPRESSION", "HDCLAUDE_TEXTURE_QUALITY")
    asked = [os.environ.get(name) for name in names]
    # A PNG goes through hdClaude's own reader and a TIFF through OpenUSD's; the
    # last is reduced from 16 texels across to 8.
    for extension, compression, quality in (
            ("png", "0", "high"), ("png", "1", "high"), ("tif", "1", "high"),
            ("tif", "1", "8")):
        if os.path.exists(path):
            os.remove(path)
        stage = make_displaced_stage(path, height_map(out, extension))
        os.environ.update(zip(names, (compression, quality)))
        recorder = make_recorder()
        widths = dark_widths(
            recorder, stage, out,
            "height_%s_%s_%s" % (extension, compression, quality), 1)
        del recorder, stage
        expected = projected_width(HEIGHT_MOVE)
        expect("displaced by a 16-bit %s, texture compression %s, quality %s"
               % (extension, "on" if compression == "1" else "off", quality),
               abs(widths[1] - expected) <= 1.5,
               "%d px, expected %.1f; %.1f is no displacement"
               % (widths[1], expected, projected_width(0.0)))
    for name, value in zip(names, asked):
        if value is None:
            del os.environ[name]
        else:
            os.environ[name] = value


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, "material_time.usda")
    if os.path.exists(path):
        os.remove(path)
    context = gl_context()
    stage = make_stage(path)

    failures = []

    def expect(label, ok, detail=""):
        print("  %-5s %s%s" % ("ok" if ok else "FAIL", label,
                                (": " + detail) if detail else ""))
        if not ok:
            failures.append(label)

    # One recorder across both frames, as a viewport scrubbing would be.
    recorder = make_recorder()
    first = colours_at(recorder, stage, out, 1)
    third = colours_at(recorder, stage, out, 3)
    del recorder
    print("  frame 1: %s; frame 3: %s" % (["%.0f" % c for c in first],
                                          ["%.0f" % c for c in third]))
    # Encoded 8-bit values of a linear grey 0.25 and 0.75, roughly; the ratio
    # is what says the value moved, not its exact encoding.
    for index, label in ((0, "frame"), (1, "time")):
        expect("the %s card follows the %s" % (label, label),
               first[index] > 5 and third[index] > 1.4 * first[index],
               "%.0f at frame 1, %.0f at frame 3" % (first[index], third[index]))
    expect("the cut-out card appears when frame > 2",
           first[2] > third[2] + 80,
           "%.0f at frame 1, %.0f at frame 3" % (first[2], third[2]))

    engine = make_engine()
    before = stats_at(engine, stage, 1)
    after = stats_at(engine, stage, 3)
    delta = {key: after[key] - before[key] for key in KEYS}
    print("  frame 1 -> 3: %d compiled, %d reused, %d generated, %d traversal "
          "builds, %d shade pipelines"
          % (delta["materialsCompiled"], delta["materialsReused"],
             delta["materialGenerations"], delta["traversalBuilds"],
             delta["shadePipelines"]))
    expect("a new frame compiles nothing",
           delta["materialsCompiled"] == 0 and delta["materialGenerations"] == 0
           and delta["traversalBuilds"] == 0,
           "%d compiled, %d generated, %d traversal builds"
           % (delta["materialsCompiled"], delta["materialGenerations"],
              delta["traversalBuilds"]))

    del engine
    check_displacement(out, expect)
    check_height_map(out, expect)
    del context

    print("usd material time: " +
          ("passed" if not failures else "%d failed" % len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
