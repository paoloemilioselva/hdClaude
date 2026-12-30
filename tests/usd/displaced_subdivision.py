"""A displaced subdivision surface stays closed however its faces are refined.

Per-face refinement cuts neighbouring faces differently, and a displacement
moves every vertex along its normal. If the two faces on a side did not share
its vertices, each copy would have the normal of its own face's triangles, the
two would move apart, and the surface would open along the side.

So a closed surface is looked at from inside, with a bright sky outside and no
light within. It is black but for where it is open, and nothing has to be known
of its shape. Its cage has quads, triangles, corners of three to eight faces
and a pinch of very uneven sizes, and is off centre round the camera, so that
its rates are as different as they get.

Rendered with one level for the whole mesh and with a rate for each side, and
with a displacement checked to have moved it. And once more with as many faces
as are refined in several batches, with a creased ring across them: a batch has
only its part of the cage, and has to come to the same side as the next one. In
a batch the faces that are hardly cut get simpler patches than the others, and
have to come to the same side as those too.

Usage: python displaced_subdivision.py <output directory>
Runs in the OpenUSD environment, like primvars.py.
"""

import math
import os
import re
import subprocess
import sys

CONFIGURATIONS = {
    "uniform": {"HDCLAUDE_SUBDIVISION_LEVEL": "3"},
    "per-face": {"HDCLAUDE_PER_FACE_SUBDIVISION": "1",
                 "HDCLAUDE_SUBDIVISION_LEVEL": "3",
                 "HDCLAUDE_SUBDIVISION_EDGE_PIXELS": "6"},
}
CONFIGURATIONS["batches"] = dict(CONFIGURATIONS["per-face"],
                                 HDCLAUDE_SUBDIVISION_EDGE_PIXELS="3",
                                 HDCLAUDE_SUBDIVISION_OFFSCREEN_LEVEL="0")
# Faces round and from end to end. The second has 22,240, and a batch 16,384.
CAGES = {"batches": (160, 140)}
SIZE = 512
SKY = 100.0


def build(path, around, rings):
    from pxr import Gf, Sdf, Usd, UsdGeom, UsdLux, UsdShade
    types = Sdf.ValueTypeNames

    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    for name, turn in (("ahead", 0), ("behind", 180), ("outside", 0)):
        camera = UsdGeom.Camera.Define(stage, "/" + name)
        if name == "outside":
            camera.AddTranslateOp().Set(Gf.Vec3d(0, 0, 9))
        camera.AddRotateYOp().Set(turn)
        camera.CreateFocalLengthAttr(10.0)
        camera.CreateHorizontalApertureAttr(30.0)
        camera.CreateVerticalApertureAttr(30.0)
        camera.CreateClippingRangeAttr(Gf.Vec2f(0.001, 1000))

    sky = UsdLux.DomeLight.Define(stage, "/sky")
    sky.CreateIntensityAttr(SKY)

    # A ball of quads in rings with a fan of triangles at each end; every other
    # quad of one ring is cut in two, and in a large one some all over.
    points, counts, indices = [], [], []
    for ring in range(rings):
        tilt = math.pi * ((ring + 1) / (rings + 1)) ** 1.6
        for i in range(around):
            turn = 2 * math.pi * (i / around) ** 1.4
            points.append(Gf.Vec3f(0.6 + 2 * math.sin(tilt) * math.cos(turn),
                                   0.3 + 2 * math.cos(tilt),
                                   -0.9 + 2 * math.sin(tilt) * math.sin(turn)))
    top, bottom = len(points), len(points) + 1
    points += [Gf.Vec3f(0.6, 2.3, -0.9), Gf.Vec3f(0.6, -1.7, -0.9)]
    for i in range(around):
        j = (i + 1) % around
        counts += [3, 3]
        last = (rings - 1) * around
        indices += [top, j, i, bottom, last + i, last + j]
        for ring in range(rings - 1):
            a, b = ring * around + i, ring * around + j
            c, d = b + around, a + around
            if (ring == 2 and i % 2) or (
                    around > 100 and (ring * 7 + i * 3) % 11 == 0):
                counts += [3, 3]
                indices += [a, b, c, a, c, d]
            else:
                counts.append(4)
                indices += [a, b, c, d]
    mesh = UsdGeom.Mesh.Define(stage, "/ball")
    mesh.CreatePointsAttr(points)
    mesh.CreateFaceVertexCountsAttr(counts)
    mesh.CreateFaceVertexIndicesAttr(indices)
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.catmullClark)
    mesh.CreateDoubleSidedAttr(True)
    ring = 3 * around
    mesh.CreateCreaseIndicesAttr([ring + i for i in range(around)] + [ring])
    mesh.CreateCreaseLengthsAttr([around + 1])
    mesh.CreateCreaseSharpnessesAttr([2.5])
    # What the displacement reads, given as a value a point.
    UsdGeom.PrimvarsAPI(mesh).CreatePrimvar(
        "much", types.FloatArray, UsdGeom.Tokens.varying).Set(
            [(0.05 + 0.1 * (i % 3)) * min(1.0, 16 / around)
             for i in range(len(points))])

    material = UsdShade.Material.Define(stage, "/material")

    def node(name, kind, output, **inputs):
        shader = UsdShade.Shader.Define(stage, "/material/" + name)
        shader.CreateIdAttr(kind)
        for key, (type_, value) in inputs.items():
            made = shader.CreateInput(key, type_)
            if isinstance(value, UsdShade.Output):
                made.ConnectToSource(value)
            else:
                made.Set(value)
        return shader.CreateOutput("out", output)

    # Black, so that what is seen came straight through and off nothing.
    surface = node("surface", "ND_standard_surface_surfaceshader", types.Token,
                   base_color=(types.Color3f, Gf.Vec3f(0.0)),
                   specular=(types.Float, 0.0))
    much = node("much", "ND_geompropvalue_float", types.Float,
                geomprop=(types.String, "much"))
    where = node("where", "ND_position_vector3", types.Float3,
                 space=(types.String, "object"))
    scaled = node("scaled", "ND_multiply_vector3FA", types.Float3,
                  in1=(types.Float3, where), in2=(types.Float, 4.0))
    bumps = node("bumps", "ND_noise3d_float", types.Float,
                 position=(types.Float3, scaled))
    height = node("height", "ND_multiply_float", types.Float,
                  in1=(types.Float, bumps), in2=(types.Float, much))
    moved = node("moved", "ND_displacement_float", types.Token,
                 displacement=(types.Float, height), scale=(types.Float, 1.0))
    material.CreateSurfaceOutput("mtlx").ConnectToSource(surface)
    material.CreateDisplacementOutput("mtlx").ConnectToSource(moved)
    UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(material)
    stage.GetRootLayer().Save()


def main():
    output = sys.argv[1]
    os.makedirs(output, exist_ok=True)

    usdrecord = os.path.join(os.environ["USDROOT"], "bin", "usdrecord")
    tool = os.environ.get("HDCLAUDE_IMAGE_DIFF", "hdClaudeImageDiff")
    running = []
    for name, settings in CONFIGURATIONS.items():
        stage = os.path.join(output, "displaced_subdivision_%s.usda" % name)
        build(stage, *CAGES.get(name, (8, 6)))
        for camera in ("ahead", "behind", "outside"):
            image = os.path.join(output, "%s_%s.exr" % (name, camera))
            if os.path.exists(image):
                os.remove(image)
            environment = dict(os.environ, HDCLAUDE_SAMPLES_PER_PIXEL="16",
                               HDCLAUDE_DENOISER="off", HDCLAUDE_TRACE="1",
                               **settings)
            running.append((name, camera, image, subprocess.Popen(
                [sys.executable, usdrecord, "--renderer",
                 "Claude GPU Path Tracer", "--disableCameraLight",
                 "--enableDomeLightVisibility",
                 "--colorCorrectionMode", "disabled", "--camera", "/" + camera,
                 "--imageWidth", str(SIZE), stage, image],
                env=environment, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT, text=True)))
    failures = 0
    for name, camera, image, run in running:
        said = run.communicate()[0]
        if run.returncode != 0 or not os.path.exists(image):
            print(said[-3000:])
            raise SystemExit("FAIL: %s, %s: no picture" % (name, camera))
        read = subprocess.run([tool, "--window", image, "0", "1", "0", "1"],
                              capture_output=True, text=True)
        if read.returncode != 0:
            raise SystemExit("FAIL: could not read %s: %s" % (image, read.stderr))
        light = max(float(v) for v in read.stdout.split()[:3])
        wrong = []
        # The one outside is to see the sky, or black would mean nothing.
        if camera == "outside" and light < 0.1 * SKY:
            wrong.append("it should see the sky")
        if camera != "outside" and light > 0:
            wrong.append("the sky shows through")
        if "displaced '/ball' by" not in said:
            wrong.append("it was not displaced")
        if name != "uniform":
            gap = re.search(r"per-face, .* worst seam gap (\S+);", said)
            if gap is None:
                wrong.append("it was not refined face by face")
            elif float(gap.group(1)) > 1e-5:
                wrong.append("two faces are %s apart at their side" % gap.group(1))
        if name == "batches":
            full = re.search(r"patches: (\d+) of (\d+) faces in full", said)
            if full is None or not 0 < int(full.group(1)) < int(full.group(2)):
                wrong.append("not some of its faces in full and some not")
        failures += bool(wrong)
        print("%s  %s, %s: mean %g%s" % ("FAIL" if wrong else "ok  ", name, camera,
                                         light, "".join("; " + w for w in wrong)))
    print("usd displaced subdivision: " +
          ("passed" if failures == 0 else "%d failed" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
