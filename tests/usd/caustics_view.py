"""A pool's caustics do not depend on what the camera saw before it.

A call that finds no caustic photon stops sending them for a while, so that a
scene with a sun and nothing smooth in it does not pay for them. That is an
answer about one view, and it was once carried into the next: a viewport opened
on the sky and turned to a pool converged with the pool dark.

gallery/caustics_pool.usda, with its flat surface and clear water, through one
UsdImagingGL.Engine whose camera is moved as a viewport's is, with no edit to
the stage:

  fresh     the pool as the first view of a new engine
  off       the same with caustics off, which is what a pool left dark reads
  turned    the sky first, then the pool, in one update a frame and in several
  again     the sky and the pool once more, after the pool has been seen

The middle of the pool is compared by its mean, which photon noise moves by a
per cent or two and the missing sun by a factor.

Usage: python caustics_view.py <output directory>
Runs in the OpenUSD environment, like material_time.py.
"""

import os
import sys

WIDTH, HEIGHT = 128, 72
SAMPLES = 16
TOLERANCE = 0.05

os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"
os.environ["HDCLAUDE_LIGHT_GEOMETRY"] = "0"
os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = str(SAMPLES)

from pxr import Gf, Usd, UsdGeom, UsdImagingGL

HERE = os.path.dirname(os.path.abspath(__file__))
SCENE = os.path.normpath(
    os.path.join(HERE, "..", "..", "gallery", "caustics_pool.usda"))


def gl_target():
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
    target = QOpenGLFramebufferObject(QSize(WIDTH, HEIGHT),
                                      QOpenGLFramebufferObjectFormat())
    target.bind()
    return application, surface, context, target


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    gl = gl_target()
    target = gl[-1]

    stage = Usd.Stage.Open(SCENE)
    stage.SetEditTarget(stage.GetSessionLayer())
    water = stage.GetPrimAtPath("/World/Water")
    water.GetVariantSet("surface").SetVariantSelection("flat")
    stage.GetPrimAtPath("/World/Water/Look").GetVariantSet(
        "medium").SetVariantSelection("clear")

    pool = UsdGeom.Camera(stage.GetPrimAtPath("/World/camera")).GetCamera(
        Usd.TimeCode.Default()).frustum
    sky = Gf.Frustum(pool)
    sky.SetPosition(Gf.Vec3d(0, 10, 0))
    sky.SetRotation(Gf.Rotation(Gf.Vec3d(1, 0, 0), 90))   # -Z to +Y

    params = UsdImagingGL.RenderParams()
    params.enableLighting = True
    params.clearColor = Gf.Vec4f(0, 0, 0, 1)

    def make_engine(samples_per_frame, caustics=True):
        engine = UsdImagingGL.Engine()
        if not engine.SetRendererPlugin("HdClaudeRendererPlugin"):
            raise SystemExit("FAIL: the hdClaude renderer plugin did not load")
        engine.SetRenderViewport(Gf.Vec4d(0, 0, WIDTH, HEIGHT))
        engine.SetRendererSetting("samplesPerFrame", samples_per_frame)
        engine.SetRendererSetting("caustics", caustics)
        return engine

    def look(engine, frustum, name):
        """The mean green of the picture's middle, once it has converged."""
        engine.SetCameraState(frustum.ComputeViewMatrix(),
                              frustum.ComputeProjectionMatrix())
        for _ in range(200):
            engine.Render(stage.GetPseudoRoot(), params)
            if engine.IsConverged():
                break
        else:
            raise SystemExit("FAIL: %s did not converge" % name)
        image = target.toImage()
        image.save(os.path.join(out, name + ".png"))
        total = count = 0
        for y in range(HEIGHT // 4, HEIGHT - HEIGHT // 4):
            for x in range(WIDTH // 4, WIDTH - WIDTH // 4):
                total += image.pixelColor(x, y).green()
                count += 1
        return total / count

    fresh = look(make_engine(SAMPLES), pool, "fresh")
    off = look(make_engine(SAMPLES, caustics=False), pool, "off")
    print("  the pool: %.2f, and %.2f with caustics off" % (fresh, off))
    failures = 0
    if fresh < 1.5 * off:
        print("FAIL: the pool reads the same without its caustics, so nothing "
              "here can tell whether they are there")
        failures += 1

    for per_frame in (SAMPLES, 1):
        engine = make_engine(per_frame)
        for visit in ("turned", "again"):
            name = "%s_%d" % (visit, per_frame)
            look(engine, sky, name + "_sky")
            seen = look(engine, pool, name)
            ok = abs(seen - fresh) <= TOLERANCE * fresh
            print("  %-5s %s, %d sample(s) an update: %.2f"
                  % ("ok" if ok else "FAIL", visit, per_frame, seen))
            failures += 0 if ok else 1
        del engine

    print("usd caustics view: " +
          ("passed" if failures == 0 else "%d failed" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
