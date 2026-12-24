"""The depth AOV is the depth a Hydra host expects, through its projection.

Hydra's depth AOV is window depth in (0, 1): the hit taken through the host's
own view and projection, NDC z mapped from [-1, 1]. That is how hdEmbree and
Storm write it, how usdview decodes it (HdxPickFromRenderBufferTask, depth
range (0, 1)), and what Houdini's `depthstyle "opengl"` declares.

This reads it back the way usdview does. `TestIntersection` on a delegate
other than Storm takes the primId and depth AOVs of the last frame and
unprojects the pixel nearest the pick through the render's camera; the point
it returns is the depth AOV, decoded. Each probe compares that with the
analytic scene -- a tilted panel, a ground plane, a far wall, all flat, so
hdClaude draws them exactly -- for three cameras:

  perspective    off-centre, with a near plane of 0.05 and a far one of 500,
                 so the depth is far from linear
  far            off-centre too, 900 units from the origin and turned about
                 two axes, where a projection taken back out of rounded
                 matrices is no longer exactly one; a card in front of its
                 near plane must not be seen
  orthographic   which has no eye: rays start on the near plane and are
                 parallel, and depth is linear in distance

Each camera is probed again with the `linear` depth style Houdini's viewport
reads -- the distance along the view axis in scene units -- and after a change
a viewer makes to a finished frame:

  buffers replaced   the perspective frame, after the viewer's AOV is
                     switched away and back, which replaces every buffer;
                     a finished frame must still be written into the new
                     ones, whose zeros would put every pick at the eye
  zoomed             the orthographic camera made smaller, which changes
                     only the projection and must start the frame again

Then each camera's far plane is brought in through the ground and in front of
the wall. A surface beyond it is not picked and shows the sky, in the colour as
well, and one short of it is where it was. With `cameraFarClip` off it is seen
again and picked, at the depth of the plane: window depth has no value beyond. A
light's own shape is hidden by the plane as a surface is, and still lights the
scene.

The decoded depth must lie within the range the analytic surface takes
across that pixel, since the frame traces jittered points inside it. Pixels
that straddle two surfaces are left out; so are probes Hydra resolves to a
pixel whose footprint is not all one surface.

Usage: python depth.py <output directory>
Runs in the OpenUSD environment, like picking.py, and
tests the plugin HDCLAUDE_PLUGIN_DIR names -- the build tree's, under
ctest -- or else what compile.py last installed.
"""

import math
import os
import sys

# Before the engine reads them: depth needs a frame, not a converged one.
os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = "4"
os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"

from pxr import Gf, Sdf, Usd, UsdGeom, UsdImagingGL, UsdLux

WIDTH = 320
HEIGHT = 200
STEP = 15            # probe spacing, pixels
# The panel: three units square, centred above the origin and turned to face
# the cameras obliquely, so its depth varies across it in both directions.
PANEL_CENTRE = Gf.Vec3d(0.0, 0.5, 0.0)
PANEL_HALF = 1.5
PANEL_ROTATION = Gf.Matrix4d().SetRotate(
    Gf.Rotation(Gf.Vec3d(1, 0, 0), 20.0) * Gf.Rotation(Gf.Vec3d(0, 1, 0), 35.0))
FAR_EYE = Gf.Vec3d(520.0, 420.0, 650.0)
SKY = 0.5
# The far plane each camera is given at the end: short of the wall, and across
# the ground.
FAR_PLANES = {"/persp": 14.0, "/far": 938.0, "/ortho": 10.0}
MINIMUM_PROBES = 100  # per camera, so the test cannot pass by checking nothing
# Window depth is a float32 AOV; a few units in its last place near 1.
TOLERANCE = 1e-6
# Linear depth, relative: taken back from that float32 window depth, which at
# 30 units under a 0.05 near plane is good to about 4e-5 of the distance.
LINEAR_TOLERANCE = 2e-4


def make_stage(path):
    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)

    persp = UsdGeom.Camera.Define(stage, "/persp")
    persp.AddTranslateOp().Set(Gf.Vec3d(1.0, 2.0, 9.0))
    persp.AddRotateXOp().Set(-10.0)
    persp.CreateFocalLengthAttr(30.0)
    persp.CreateHorizontalApertureAttr(36.0)
    persp.CreateVerticalApertureAttr(22.5)
    persp.CreateHorizontalApertureOffsetAttr(-4.0)
    persp.CreateVerticalApertureOffsetAttr(2.0)
    persp.CreateClippingRangeAttr(Gf.Vec2f(0.05, 500.0))

    # A view 14 units wide from far away. The card is a twentieth of the way
    # to the scene, well inside the near plane, and covers the whole frame.
    far = UsdGeom.Camera.Define(stage, "/far")
    placement = Gf.Matrix4d().SetLookAt(
        FAR_EYE, PANEL_CENTRE, Gf.Vec3d(0, 1, 0)).GetInverse()
    far.AddTransformOp().Set(placement)
    far.CreateFocalLengthAttr(2400.0)
    far.CreateHorizontalApertureAttr(36.0)
    far.CreateVerticalApertureAttr(22.5)
    far.CreateHorizontalApertureOffsetAttr(-4.0)
    far.CreateVerticalApertureOffsetAttr(2.0)
    far.CreateClippingRangeAttr(Gf.Vec2f(800.0, 1200.0))
    card = [placement.Transform(Gf.Vec3d(x, y, -45.0))
            for x, y in ((-5, -5), (5, -5), (5, 5), (-5, 5))]

    ortho = UsdGeom.Camera.Define(stage, "/ortho")
    ortho.AddTranslateOp().Set(Gf.Vec3d(0.5, 1.0, 20.0))
    ortho.AddRotateXOp().Set(-15.0)
    ortho.CreateProjectionAttr(UsdGeom.Tokens.orthographic)
    # Tenths of a scene unit: a view 12 units wide and 7.5 tall.
    ortho.CreateHorizontalApertureAttr(120.0)
    ortho.CreateVerticalApertureAttr(75.0)
    ortho.CreateClippingRangeAttr(Gf.Vec2f(1.0, 100.0))

    UsdLux.DomeLight.Define(stage, "/sky").CreateIntensityAttr(SKY)
    panel = [PANEL_CENTRE + PANEL_ROTATION.TransformDir(
                 Gf.Vec3d(x * PANEL_HALF, y * PANEL_HALF, 0.0))
             for x, y in ((-1, -1), (1, -1), (1, 1), (-1, 1))]
    quads = (("Panel", panel),("Ground", [(-40, -1, 40), (40, -1, 40), (40, -1, -40),
                         (-40, -1, -40)]),
             ("Wall", [(-60, -5, -30), (60, -5, -30), (60, 40, -30),
                       (-60, 40, -30)]),
             ("Card", card))
    for name, points in quads:
        mesh = UsdGeom.Mesh.Define(stage, "/" + name)
        mesh.CreatePointsAttr([Gf.Vec3f(*p) for p in points])
        mesh.CreateFaceVertexCountsAttr([4])
        mesh.CreateFaceVertexIndicesAttr([0, 1, 2, 3])
        mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
        mesh.CreateDoubleSidedAttr(True)
    stage.GetRootLayer().Save()
    return stage


def nearest_hit(ray):
    """The analytic scene's nearest hit along `ray`: (distance, prim path)."""
    o, d = ray.startPoint, ray.direction
    best = (math.inf, None)
    normal = PANEL_ROTATION.TransformDir(Gf.Vec3d(0, 0, 1))
    if abs(Gf.Dot(d, normal)) > 1e-12:
        t = Gf.Dot(PANEL_CENTRE - o, normal) / Gf.Dot(d, normal)
        local = PANEL_ROTATION.GetInverse().TransformDir(o + d * t - PANEL_CENTRE)
        if t > 0.0 and abs(local[0]) < PANEL_HALF and abs(local[1]) < PANEL_HALF:
            best = min(best, (t, "/Panel"))
    if abs(d[1]) > 1e-12:
        t = (-1.0 - o[1]) / d[1]
        p = o + d * t
        if t > 0.0 and abs(p[0]) < 40.0 and abs(p[2]) < 40.0:
            best = min(best, (t, "/Ground"))
    if abs(d[2]) > 1e-12:
        t = (-30.0 - o[2]) / d[2]
        p = o + d * t
        if t > 0.0 and abs(p[0]) < 60.0 and -5.0 < p[1] < 40.0:
            best = min(best, (t, "/Wall"))
    return best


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
    surface._fbo = QOpenGLFramebufferObject(QSize(WIDTH, HEIGHT),
                                            QOpenGLFramebufferObjectFormat())
    surface._fbo.bind()
    return surface


def check_camera(stage, camera_path, target):
    """Probes the depth one camera's frame leaves; returns the failure count."""
    engine = UsdImagingGL.Engine()
    if not engine.SetRendererPlugin("HdClaudeRendererPlugin"):
        print("FAIL: the hdClaude renderer plugin did not load")
        return 1
    engine.SetCameraPath(Sdf.Path(camera_path))
    engine.SetRenderViewport(Gf.Vec4d(0, 0, WIDTH, HEIGHT))
    params = UsdImagingGL.RenderParams()
    params.enableLighting = True
    params.clearColor = Gf.Vec4f(0, 0, 0, 1)
    root = stage.GetPseudoRoot()

    def probe(label, linear=False, clipped=False, seen=False):
        """Renders until converged and probes that frame's depth: window
        depth, or with `linear` the distance along the view axis. With
        `clipped`, what the far plane hides has to be sky that nothing is
        picked in, or with `seen` the surface that is there."""
        for _ in range(200):
            engine.Render(root, params)
            if engine.IsConverged():
                break

        frustum = UsdGeom.Camera(stage.GetPrimAtPath(camera_path)).GetCamera(
            Usd.TimeCode.Default()).frustum
        far = frustum.nearFar.max
        image = target.toImage()
        world_to_view = frustum.ComputeViewMatrix()
        world_to_clip = world_to_view * frustum.ComputeProjectionMatrix()

        def surface_at(x, y):
            """Analytic (prim, window depth) at window position x, y in pixels."""
            ray = frustum.ComputePickRay(Gf.Vec2d(2.0 * x / WIDTH - 1.0,
                                                  2.0 * y / HEIGHT - 1.0))
            t, prim = nearest_hit(ray)
            if prim is None:
                return None, None
            point = ray.startPoint + ray.direction * t
            if clipped and -world_to_view.Transform(point)[2] > far:
                return None, None
            if linear:
                return prim, -world_to_view.Transform(point)[2]
            clip = world_to_clip.Transform(point)
            return prim, (clip[2] + 1.0) * 0.5

        failures = checked = hidden = 0
        for py in range(STEP // 2, HEIGHT, STEP):
            for px in range(STEP // 2, WIDTH, STEP):
                prim, _ = surface_at(px + 0.5, py + 0.5)
                if prim is None:
                    behind = nearest_hit(frustum.ComputePickRay(Gf.Vec2d(
                        2.0 * (px + 0.5) / WIDTH - 1.0,
                        2.0 * (py + 0.5) / HEIGHT - 1.0)))[1]
                    if not clipped or behind is None:
                        continue
                    # Nor anything a few pixels away, which a pick would find.
                    if any(surface_at(px + 0.5 + u, py + 0.5 + v)[0]
                           for u in (-2, 0, 2) for v in (-2, 0, 2)):
                        continue
                ndc = Gf.Vec2d(2.0 * (px + 0.5) / WIDTH - 1.0,
                               2.0 * (py + 0.5) / HEIGHT - 1.0)
                narrowed = frustum.ComputeNarrowedFrustum(
                    ndc, Gf.Vec2d(1.0 / WIDTH, 1.0 / HEIGHT))
                result = engine.TestIntersection(
                    narrowed.ComputeViewMatrix(),
                    narrowed.ComputeProjectionMatrix(), root, params)
                nothing = not result or not result[2] or result[2].isEmpty
                if prim is None:
                    hidden += 1
                    # The mean of the pixels just looked at: the sky is even,
                    # and one pixel of it is not, each sample carrying four
                    # wavelengths. Everything here reflects under half of it.
                    around = [image.pixelColor(px + u, HEIGHT - 1 - py + v).redF()
                              for u in range(-2, 3) for v in range(-2, 3)]
                    red = sum(around) / len(around)
                    sky = red > 0.7 * SKY
                    right = (not nothing and str(result[2]) == behind and not sky
                             if seen else nothing and sky)
                    if not right:
                        failures += 1
                        print("FAIL  %s pixel (%d, %d): beyond the far plane, "
                              "but %s was picked and it reads %.3f"
                              % (label, px, py, "nothing" if nothing
                                 else str(result[2]), red))
                    continue
                if nothing:
                    failures += 1
                    print("FAIL  %s pixel (%d, %d): nothing picked, expected %s"
                          % (label, px, py, prim))
                    continue

                # The pixel Hydra read: it unprojects at the pixel's lower-left
                # corner (HdxPickResult), which is where the point projects back.
                clip = world_to_clip.Transform(Gf.Vec3d(result[0]))
                x = round((clip[0] + 1.0) * 0.5 * WIDTH)
                y = round((clip[1] + 1.0) * 0.5 * HEIGHT)
                depth = (clip[2] + 1.0) * 0.5

                footprint = [surface_at(x + u, y + v) for u, v in
                             ((0, 0), (1, 0), (0, 1), (1, 1), (0.5, 0.5))]
                prims = {p for p, _ in footprint}
                if len(prims) != 1:
                    continue
                expected = prims.pop()
                checked += 1
                # A linear distance is recovered from float32 window depth,
                # so its error grows with distance; window depth's does not.
                slack = (LINEAR_TOLERANCE * max(z for _, z in footprint)
                         if linear else TOLERANCE)
                low = min(z for _, z in footprint) - slack
                high = max(z for _, z in footprint) + slack
                picked = str(result[2])
                if picked != expected or not low <= depth <= high:
                    failures += 1
                    print("FAIL  %s pixel (%d, %d): picked %s at depth %.8f, "
                          "expected %s in [%.8f, %.8f]"
                          % (label, x, y, picked, depth, expected, low, high))

        wanted = 20 if clipped else MINIMUM_PROBES
        if checked < wanted or (clipped and hidden < wanted):
            failures += 1
            print("FAIL  %s: only %d probes checked and %d hidden, expected "
                  "at least %d" % (label, checked, hidden, wanted))
        print("%s  %-34s %d probes, %d hidden, %d failed"
              % ("ok  " if not failures else "FAIL", label, checked, hidden,
                 failures))
        return failures

    # Explicitly, not by default: under Houdini's USD, loading Houdini's own
    # Hydra plugins applies the user's Houdini packages to this process, and
    # hdClaude's package sets HDCLAUDE_DEPTH_STYLE to linear.
    engine.SetRendererSetting("depthStyle", "opengl")
    failures = probe(camera_path)
    # The style the Houdini package selects. The pick decodes the AOV as
    # window depth whatever it holds, so reprojecting the point it returns
    # gives back the raw value -- here a distance.
    engine.SetRendererSetting("depthStyle", "linear")
    failures += probe(camera_path + ", linear depth", linear=True)
    engine.SetRendererSetting("depthStyle", "opengl")
    if camera_path == "/persp":
        # Buffers replaced after the frame finished, as a viewer does when its
        # outputs change: the task controller creates new ones, and a
        # finished frame has to be written into them all the same. Unwritten,
        # their zeros put the pick -- and a tumble pivot -- at the eye.
        engine.SetRendererAov("normal")
        engine.Render(root, params)
        engine.SetRendererAov("color")
        failures += probe("/persp, buffers replaced")
    elif camera_path == "/ortho":
        # An orthographic zoom changes only the projection. The frame has to
        # start again, or the depth goes on describing the old view.
        camera = UsdGeom.Camera(stage.GetPrimAtPath(camera_path))
        camera.GetHorizontalApertureAttr().Set(80.0)
        camera.GetVerticalApertureAttr().Set(50.0)
        failures += probe("/ortho, zoomed in")

    # Not saved: the next camera's stage is this one.
    clipping = UsdGeom.Camera(stage.GetPrimAtPath(camera_path)).GetClippingRangeAttr()
    clipping.Set(Gf.Vec2f(clipping.Get()[0], FAR_PLANES[camera_path]))
    engine.SetRendererSetting("samplesPerPixel", 64)
    failures += probe(camera_path + ", far plane in", clipped=True)
    engine.SetRendererSetting("cameraFarClip", False)
    failures += probe(camera_path + ", far clip off", clipped=True,
                      seen=True)
    del engine
    return failures


def check_light(stage, target):
    """A light's own shape is hidden beyond the far plane, and lights on."""
    camera = UsdGeom.Camera.Define(stage, "/lamp_view")
    camera.AddTranslateOp().Set(Gf.Vec3d(0.0, 30.0, 0.0))
    light = UsdLux.SphereLight.Define(stage, "/lamp")
    light.AddTranslateOp().Set(Gf.Vec3d(0.0, 30.0, -20.0))
    light.CreateRadiusAttr(1.0)
    light.CreateIntensityAttr(20.0)
    engine = UsdImagingGL.Engine()
    engine.SetRendererPlugin("HdClaudeRendererPlugin")
    engine.SetCameraPath(camera.GetPath())
    engine.SetRenderViewport(Gf.Vec4d(0, 0, WIDTH, HEIGHT))
    engine.SetRendererSetting("lightGeometry", True)
    params = UsdImagingGL.RenderParams()
    params.enableLighting = True
    params.clearColor = Gf.Vec4f(0, 0, 0, 1)
    seen = []
    for far in (100.0, 15.0):
        camera.CreateClippingRangeAttr().Set(Gf.Vec2f(1.0, far))
        for _ in range(200):
            engine.Render(stage.GetPseudoRoot(), params)
            if engine.IsConverged():
                break
        seen.append(target.toImage().pixelColor(WIDTH // 2, HEIGHT // 2).redF())
    del engine
    ok = seen[0] > 0.99 and seen[1] < 0.99
    print("%s  a lamp 20 away reads %.3f, and %.3f with the far plane at 15"
          % ("ok  " if ok else "FAIL", seen[0], seen[1]))
    return 0 if ok else 1


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    stage = make_stage(os.path.join(out, "depth.usda"))
    context = gl_context()
    failures = sum(check_camera(stage, path, context._fbo)
                   for path in ("/persp", "/far", "/ortho"))
    failures += check_light(stage, context._fbo)
    del context
    print("depth: %s" % ("%d failed" % failures if failures else "all passed"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
