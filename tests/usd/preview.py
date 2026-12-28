"""A viewport's first look at a view is coarse, soon, and gone without trace.

With `previewDownsample` above one, as it is by default, the first
`previewSamples` samples after anything changes are traced at a part of the
resolution. Through a UsdImagingGL.Engine, whose camera is moved as a viewport's
is:

  default   a viewport that asks for nothing has one, a quarter each way
  moving    every update of a camera on the move is a preview, and traces the
            pixels a preview has
  shown     a preview fills the frame, in blocks, with the picture that is there
  picking   what is under the cursor in a preview can be picked
  settled   the finished frame is, bit for bit, the one rendered without
  resized   and it is when the window has changed size on the way
  batch     a host that says it is not interactive is given none
  limits    a value that cannot be used is replaced by one that can

Usage: python preview.py <output directory>
Runs in the OpenUSD environment, like caustics_view.py.
"""

import os
import sys

# Four into neither, so that a traced pixel is not four shown ones.
WIDTH, HEIGHT = 130, 90
SAMPLES = 6
FACTOR = 4

os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"
os.environ["HDCLAUDE_DENOISER"] = "off"
os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = str(SAMPLES)
os.environ["HDCLAUDE_SAMPLES_PER_FRAME"] = "2"
for name in ("HDCLAUDE_PREVIEW_DOWNSAMPLE", "HDCLAUDE_PREVIEW_SAMPLES"):
    os.environ.pop(name, None)

from pxr import Gf, Usd, UsdGeom, UsdImagingGL, UsdLux

FAILURES = 0


def check(ok, what):
    global FAILURES
    print("  %-5s %s" % ("ok" if ok else "FAIL", what))
    FAILURES += 0 if ok else 1


def gl_target(width, height):
    """An offscreen OpenGL context, and the framebuffer engines present to."""
    from PySide6.QtCore import QSize
    from PySide6.QtGui import QOffscreenSurface, QOpenGLContext, QSurfaceFormat
    from PySide6.QtOpenGL import (QOpenGLFramebufferObject,
                                  QOpenGLFramebufferObjectFormat)
    from PySide6.QtWidgets import QApplication

    application = QApplication.instance() or QApplication(sys.argv)
    surface = QOffscreenSurface()
    surface.setFormat(QSurfaceFormat())
    surface.create()
    context = QOpenGLContext()
    context.setFormat(QSurfaceFormat())
    context.create()
    context.makeCurrent(surface)
    target = QOpenGLFramebufferObject(QSize(width, height),
                                      QOpenGLFramebufferObjectFormat())
    target.bind()
    return application, surface, context, target


def make_stage():
    stage = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    # Dim, so that the noise of a few samples does not clip at white.
    UsdLux.DomeLight.Define(stage, "/sky").CreateIntensityAttr(0.2)
    box = UsdGeom.Cube.Define(stage, "/World/Box")
    box.CreateSizeAttr(1.5)
    box.AddTranslateOp().Set(Gf.Vec3d(-2.0, 0.0, 0.0))
    box.CreateDisplayColorAttr([Gf.Vec3f(0.8, 0.2, 0.1)])
    ball = UsdGeom.Sphere.Define(stage, "/World/Ball")
    ball.CreateRadiusAttr(0.9)
    ball.AddTranslateOp().Set(Gf.Vec3d(1.5, 0.5, 0.0))
    return stage


def frustum_at(x, width=WIDTH, height=HEIGHT):
    camera = Gf.Camera()
    camera.SetPerspectiveFromAspectRatioAndFieldOfView(
        width / height, 40.0, Gf.Camera.FOVVertical)
    camera.transform = Gf.Matrix4d().SetTranslate(Gf.Vec3d(x, 0.0, 9.0))
    return camera.frustum


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    gl = gl_target(WIDTH, HEIGHT)
    target = gl[-1]
    stage = make_stage()
    root = stage.GetPseudoRoot()
    params = UsdImagingGL.RenderParams()
    params.enableLighting = True
    params.clearColor = Gf.Vec4f(0, 0, 0, 1)

    def make_engine(**settings):
        engine = UsdImagingGL.Engine()
        if not engine.SetRendererPlugin("HdClaudeRendererPlugin"):
            raise SystemExit("FAIL: the hdClaude renderer plugin did not load")
        engine.SetRenderViewport(Gf.Vec4d(0, 0, WIDTH, HEIGHT))
        for name, value in settings.items():
            engine.SetRendererSetting(name, value)
        return engine

    def look(engine, frustum):
        engine.SetCameraState(frustum.ComputeViewMatrix(),
                              frustum.ComputeProjectionMatrix())

    def update(engine):
        """One update, as (previews, camera rays) it added."""
        before = engine.GetRenderStats()
        engine.Render(root, params)
        after = engine.GetRenderStats()
        return tuple(int(after.get(k, -1)) - int(before.get(k, 0))
                     for k in ("previewFrames", "cameraRays"))

    def settle(engine):
        """Updates until the frame is finished, and how many were previews."""
        previews = 0
        for _ in range(100):
            previews += update(engine)[0]
            if engine.IsConverged():
                return previews
        raise SystemExit("FAIL: the frame did not converge")

    def pixels(name):
        image = target.toImage()
        image.save(os.path.join(out, name + ".png"))
        return [[image.pixel(x, y) for x in range(image.width())]
                for y in range(image.height())]

    # Without a preview, and what the rest is held against.
    plain = make_engine(previewDownsample=1)
    look(plain, frustum_at(0.0))
    check(settle(plain) == 0, "no preview with a downsample of 1")
    reference = pixels("plain")
    del plain

    unasked = make_engine()
    look(unasked, frustum_at(0.0))
    first = update(unasked)
    check(first == (1, 2 * -(-WIDTH // 4) * -(-HEIGHT // 4)),
          "default: a quarter each way, %s" % (first,))
    # Four samples at two an update: one preview more, and then the frame.
    check(settle(unasked) == 1, "default: for four samples")
    check(pixels("default") == reference, "default: and the same frame")
    del unasked

    engine = make_engine(previewDownsample=FACTOR, previewSamples=2)
    part = -(-WIDTH // FACTOR) * -(-HEIGHT // FACTOR)
    moving = []
    for step in range(5):
        look(engine, frustum_at(-1.0 + 0.2 * step))
        moving.append(update(engine))
        check(not engine.IsConverged(), "step %d is not the finished frame" % step)
    check(all(m == (1, 2 * part) for m in moving),
          "moving: a preview each update, of %d rays: %s" % (2 * part, moving))

    # The frame the reference shows, first coarse.
    look(engine, frustum_at(0.0))
    check(update(engine)[0] == 1, "stopping: one preview more")
    coarse = pixels("coarse")
    flat = sum(coarse[y][x] == coarse[y][x + 1]
               for y in range(HEIGHT) for x in range(WIDTH - 1))
    changes = sum(any(coarse[y][x] != coarse[y][x + 1] for y in range(HEIGHT))
                  for x in range(WIDTH - 1))
    check(changes <= -(-WIDTH // FACTOR) - 1 and flat > 0,
          "shown: the picture changes at %d columns of %d" % (changes, WIDTH - 1))

    def green(image, x0, x1, y0, y1):
        cells = [(image[y][x] >> 8) & 255
                 for y in range(y0, y1) for x in range(x0, x1)]
        return sum(cells) / len(cells)

    # With enough samples to compare, it is the same picture in every quarter.
    many = make_engine(previewDownsample=FACTOR, previewSamples=128,
                       samplesPerFrame=128, samplesPerPixel=128)
    look(many, frustum_at(0.0))
    check(update(many)[0] == 1, "shown: a preview of 128 samples")
    smooth = pixels("smooth")
    settle(many)
    whole = pixels("whole")
    worst = 0.0
    for i in range(2):
        for j in range(2):
            window = (i * WIDTH // 2, (i + 1) * WIDTH // 2,
                      j * HEIGHT // 2, (j + 1) * HEIGHT // 2)
            worst = max(worst, abs(green(smooth, *window) - green(whole, *window)))
    check(worst < 2.0, "shown: each quarter within %.2f of 255" % worst)
    del many

    frustum = frustum_at(0.0)
    to_ndc = frustum.ComputeViewMatrix() * frustum.ComputeProjectionMatrix()

    def pick(world):
        ndc = to_ndc.Transform(Gf.Vec3d(*world))
        size = Gf.Vec2d(1.0 / WIDTH, 1.0 / HEIGHT)
        narrowed = frustum.ComputeNarrowedFrustum(Gf.Vec2d(ndc[0], ndc[1]), size)
        hit = engine.TestIntersection(narrowed.ComputeViewMatrix(),
                                      narrowed.ComputeProjectionMatrix(), root, params)
        return str(hit[2]) if hit is not None else None

    check(pick((-2.0, 0.0, 0.0)) == "/World/Box", "picking: the box in a preview")
    check(pick((1.5, 0.5, 0.0)) == "/World/Ball", "picking: the ball in a preview")

    look(engine, frustum)
    settle(engine)
    check(pixels("settled") == reference, "settled: the frame there would have been")

    # A window that changes size takes its room with it, both ways.
    for width, height in ((WIDTH // 2, HEIGHT), (WIDTH, HEIGHT)):
        engine.SetRenderViewport(Gf.Vec4d(0, 0, width, height))
        look(engine, frustum_at(0.0, width, height))
        check(settle(engine) == 1, "resized: %dx%d has a preview" % (width, height))
    check(pixels("resized") == reference, "resized: and ends the same")
    del engine

    batch = make_engine(enableInteractive=False)
    look(batch, frustum)
    check(settle(batch) == 0, "batch: none for a host that is not interactive")
    check(pixels("batch") == reference, "batch: and the same frame")
    del batch

    # Past either limit, and each is said (as warnings, in the log).
    for given, used in ((99, 16), (0, None), (-3, None)):
        odd = make_engine(previewDownsample=given, previewSamples=0)
        look(odd, frustum)
        first = update(odd)
        expected = ((1, -(-WIDTH // used) * -(-HEIGHT // used)) if used
                    else (0, 2 * WIDTH * HEIGHT))
        check(first == expected, "limits: %d gives %s" % (given, first))
        del odd

    print("usd preview: " +
          ("passed" if FAILURES == 0 else "%d failed" % FAILURES))
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
