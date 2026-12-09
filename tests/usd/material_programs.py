"""Materials that differ only in their values share one program.

A generated program holds neither its texture files -- an image is a handle into
the material's own slots -- nor, once parameters move into a buffer, the
values that vary. So a set of cards with one graph and an image each is one
program, and a value animated over time should not recompile anything. This
stage is that set: four cut-out cards, each its own Material with the same
graph, its own colour image, and a gain authored with time samples that scales
its colour.

What is checked, by what the delegate reports (GetRenderStats) and by the
colour of each card:

  one program    the first frame compiles one material and reuses it for the
                 other three (materialsCompiled, materialsReused)
  own images     each card still shows its own image: a shared program with
                 the wrong files bound would show one card four times
  file swapped   swapping one card's image binds the new file without
                 compiling anything, and the card changes colour
  per frame      what each later frame, whose only change is the gain, costs:
                 MaterialX generations, glslang runs, traversal-library
                 builds, shade pipelines. Reported, and held to at most one
                 compile a frame -- one program for the four cards. Zero is
                 what the parameter buffer (docs/roadmap.md) will make it.

Usage: python material_programs.py <output directory>
Runs in the OpenUSD environment, like material_edits.py.
"""

import os
import sys

os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = "8"
os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"

from pxr import Gf, Sdf, Usd, UsdAppUtils, UsdGeom, UsdImagingGL, UsdLux, UsdShade

WIDTH = 240
HEIGHT = 160
CARDS = [("red", (220, 30, 30)), ("green", (30, 220, 30)),
         ("blue", (30, 30, 220)), ("yellow", (220, 220, 30))]
# Card centres along the middle row of the 240x160 frame, from the camera's
# 36 mm aperture and 35 mm lens at nine units: 25.9 pixels a unit.
CENTRES = [(42, 80), (94, 80), (146, 80), (198, 80)]
FRAMES = [1, 2, 3, 4]


def png(directory, name, rgb):
    from PySide6.QtGui import QColor, QImage
    image = QImage(8, 8, QImage.Format_RGB32)
    image.fill(QColor(*rgb))
    path = os.path.join(directory, name)
    image.save(path)
    return path


def shader(stage, path, identifier):
    node = UsdShade.Shader.Define(stage, path)
    node.CreateIdAttr(identifier)
    return node


def make_stage(path, directory):
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    stage.SetStartTimeCode(FRAMES[0])
    stage.SetEndTimeCode(FRAMES[-1])
    camera = UsdGeom.Camera.Define(stage, "/camera")
    camera.AddTranslateOp().Set(Gf.Vec3d(0, 0, 9))
    camera.CreateFocalLengthAttr(35.0)
    camera.CreateHorizontalApertureAttr(36.0)
    camera.CreateVerticalApertureAttr(24.0)
    camera.CreateClippingRangeAttr(Gf.Vec2f(0.1, 100.0))
    UsdLux.DomeLight.Define(stage, "/World/Sky").CreateIntensityAttr(1.0)

    mask = png(directory, "mask.png", (255, 255, 255))
    images = {}
    for index, (name, rgb) in enumerate(CARDS):
        images[name] = png(directory, name + ".png", rgb)
        card = UsdGeom.Mesh.Define(stage, "/World/Card%d" % index)
        x = -3.0 + 2.0 * index
        card.CreatePointsAttr([(x - 0.8, -0.8, 0), (x + 0.8, -0.8, 0),
                               (x + 0.8, 0.8, 0), (x - 0.8, 0.8, 0)])
        card.CreateFaceVertexCountsAttr([4])
        card.CreateFaceVertexIndicesAttr([0, 1, 2, 3])
        card.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
        UsdGeom.PrimvarsAPI(card).CreatePrimvar(
            "st", Sdf.ValueTypeNames.TexCoord2fArray,
            UsdGeom.Tokens.faceVarying).Set([(0, 0), (1, 0), (1, 1), (0, 1)])

        root = "/World/Looks/Card%d" % index
        material = UsdShade.Material.Define(stage, root)
        colour = shader(stage, root + "/Colour", "ND_image_color3")
        colour.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(images[name])
        colour.CreateOutput("out", Sdf.ValueTypeNames.Color3f)
        gain = shader(stage, root + "/Gain", "ND_multiply_color3FA")
        gain.CreateInput("in1", Sdf.ValueTypeNames.Color3f).ConnectToSource(
            colour.ConnectableAPI(), "out")
        animated = gain.CreateInput("in2", Sdf.ValueTypeNames.Float)
        for frame in FRAMES:
            animated.Set(0.7 + 0.1 * frame, Usd.TimeCode(frame))
        gain.CreateOutput("out", Sdf.ValueTypeNames.Color3f)
        # A cut-out, so the traversal library is built from these too.
        cutout = shader(stage, root + "/Mask", "ND_image_color3")
        cutout.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(mask)
        cutout.CreateOutput("out", Sdf.ValueTypeNames.Color3f)
        surface = shader(stage, root + "/Surface",
                         "ND_standard_surface_surfaceshader")
        surface.CreateInput("base", Sdf.ValueTypeNames.Float).Set(1.0)
        surface.CreateInput("specular", Sdf.ValueTypeNames.Float).Set(0.0)
        surface.CreateInput("base_color", Sdf.ValueTypeNames.Color3f).ConnectToSource(
            gain.ConnectableAPI(), "out")
        surface.CreateInput("opacity", Sdf.ValueTypeNames.Color3f).ConnectToSource(
            cutout.ConnectableAPI(), "out")
        surface.CreateOutput("out", Sdf.ValueTypeNames.Token)
        material.CreateSurfaceOutput("mtlx").ConnectToSource(
            surface.ConnectableAPI(), "out")
        UsdShade.MaterialBindingAPI.Apply(card.GetPrim()).Bind(material)
    return stage, images


def gl_context():
    """An offscreen OpenGL context, as usdrecord makes one."""
    from PySide6.QtCore import QSize
    from PySide6.QtGui import QOffscreenSurface, QOpenGLContext, QSurfaceFormat
    from PySide6.QtOpenGL import (QOpenGLFramebufferObject,
                                  QOpenGLFramebufferObjectFormat)
    from PySide6.QtWidgets import QApplication

    application = QApplication.instance() or QApplication(sys.argv)
    surface = QOffscreenSurface()
    surface.setFormat(QSurfaceFormat())
    surface.create()
    surface._application = application
    surface._context = QOpenGLContext()
    surface._context.setFormat(QSurfaceFormat())
    surface._context.create()
    surface._context.makeCurrent(surface)
    surface._fbo = QOpenGLFramebufferObject(QSize(1, 1),
                                            QOpenGLFramebufferObjectFormat())
    surface._fbo.bind()
    return surface


class Engine:
    """One imaging engine, rendered to convergence at a time, read by stats."""

    KEYS = ("materialsCompiled", "materialsReused", "materialGenerations",
            "materialSpirvCompiles", "materialSpirvCacheHits", "traversalBuilds",
            "shadePipelines", "materialGenerationMs", "traversalMs",
            "shadePipelineMs", "traversalPipelines", "traversalPipelineMs",
            "materialMs")

    def __init__(self, stage):
        self.stage = stage
        self.engine = UsdImagingGL.Engine()
        if not self.engine.SetRendererPlugin("HdClaudeRendererPlugin"):
            raise SystemExit("FAIL: the hdClaude renderer plugin did not load")
        self.engine.SetCameraPath(Sdf.Path("/camera"))
        self.engine.SetRenderViewport(Gf.Vec4d(0, 0, WIDTH, HEIGHT))

    def render(self, frame):
        params = UsdImagingGL.RenderParams()
        params.enableLighting = True
        params.frame = Usd.TimeCode(frame)
        root = self.stage.GetPseudoRoot()
        for _ in range(200):
            self.engine.Render(root, params)
            if self.engine.IsConverged():
                break
        stats = self.engine.GetRenderStats()
        return {key: float(stats.get(key, 0.0)) for key in self.KEYS}


def card_colours(stage, directory, label, frame):
    """The mean colour at each card's centre, from a fresh recorder."""
    from PySide6.QtGui import QImage
    recorder = UsdAppUtils.FrameRecorder("HdClaudeRendererPlugin", True)
    recorder.SetImageWidth(WIDTH)
    recorder.SetColorCorrectionMode("disabled")
    # The dome drawn, as render_claude does: FrameRecorder sends Hydra's
    # domeLightCameraVisibility off unless asked, and hdClaude honours it.
    recorder.SetDomeLightVisibility(True)
    path = os.path.join(directory, "%s.png" % label)
    camera = UsdGeom.Camera(stage.GetPrimAtPath("/camera"))
    if not recorder.Record(stage, camera, Usd.TimeCode(frame), path):
        raise SystemExit("FAIL: the frame was not recorded")
    del recorder
    image = QImage(path)
    colours = []
    for cx, cy in CENTRES:
        total = [0, 0, 0]
        count = 0
        for y in range(cy - 6, cy + 7):
            for x in range(cx - 6, cx + 7):
                colour = image.pixelColor(x, y)
                total[0] += colour.red()
                total[1] += colour.green()
                total[2] += colour.blue()
                count += 1
        colours.append(tuple(round(c / count) for c in total))
    return colours


def dominant(colour):
    r, g, b = colour
    if r > 2 * b and g > 2 * b and abs(r - g) < 0.35 * max(r, g):
        return "yellow"
    if r > 1.5 * g and r > 1.5 * b:
        return "red"
    if g > 1.5 * r and g > 1.5 * b:
        return "green"
    if b > 1.5 * r and b > 1.5 * g:
        return "blue"
    return "unclear"


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, "material_programs.usda")
    if os.path.exists(path):
        os.remove(path)
    context = gl_context()
    stage, images = make_stage(path, out)

    failures = []

    def expect(label, ok, detail=""):
        print("  %-5s %s%s" % ("ok" if ok else "FAIL", label,
                                (": " + detail) if detail else ""))
        if not ok:
            failures.append(label)

    engine = Engine(stage)
    first = engine.render(FRAMES[0])
    expect("one program for four cards",
           first["materialsCompiled"] == 1 and first["materialsReused"] == 3,
           "%d compiled, %d reused" % (first["materialsCompiled"],
                                       first["materialsReused"]))

    colours = card_colours(stage, out, "cards", FRAMES[0])
    seen = [dominant(c) for c in colours]
    expect("each card shows its own image",
           seen == [name for name, _ in CARDS],
           "%s from %s" % (seen, colours))

    # Every later frame changes only the gain.
    previous = first
    for frame in FRAMES[1:]:
        stats = engine.render(frame)
        delta = {key: stats[key] - previous[key] for key in Engine.KEYS}
        previous = stats
        print("  frame %d: %d compiled, %d reused, %d generated (%.0f ms), "
              "%d glslang, %d SPIR-V cache hits, %d traversal builds (%.0f ms), "
              "%d shade pipelines (%.0f ms), %d traversal pipelines (%.0f ms)"
              % (frame, delta["materialsCompiled"], delta["materialsReused"],
                 delta["materialGenerations"], delta["materialGenerationMs"],
                 delta["materialSpirvCompiles"], delta["materialSpirvCacheHits"],
                 delta["traversalBuilds"], delta["traversalMs"],
                 delta["shadePipelines"], delta["shadePipelineMs"],
                 delta["traversalPipelines"], delta["traversalPipelineMs"]))
        expect("frame %d compiles at most one program" % frame,
               delta["materialsCompiled"] <= 1,
               "%d compiled" % delta["materialsCompiled"])

    # One card's image swapped for another file: a new binding of the same
    # program, so nothing is compiled, and the card shows the new colour.
    before = engine.render(FRAMES[-1])
    colour = UsdShade.Shader(stage.GetPrimAtPath("/World/Looks/Card0/Colour"))
    colour.GetInput("file").Set(images["blue"])
    after = engine.render(FRAMES[-1])
    expect("a swapped file compiles nothing",
           after["materialsCompiled"] == before["materialsCompiled"] and
           after["materialsReused"] > before["materialsReused"],
           "%d compiled, %d reused" %
           (after["materialsCompiled"] - before["materialsCompiled"],
            after["materialsReused"] - before["materialsReused"]))
    swapped = card_colours(stage, out, "swapped", FRAMES[-1])
    expect("the swapped card shows its new image",
           dominant(swapped[0]) == "blue" and
           [dominant(c) for c in swapped[1:]] == [n for n, _ in CARDS[1:]],
           "%s" % [dominant(c) for c in swapped])

    del engine
    del context
    print("usd material programs: " +
          ("passed" if not failures else "%d failed" % len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
