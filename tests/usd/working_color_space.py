"""The working colour space follows the stage's renderingColorSpace.

UsdRenderSettings.renderingColorSpace is OpenUSD's statement of "a renderer's
working (linear) colorSpace where all the renderer/shader math is expected to
happen". hdClaude's working space sets the primaries of the colour it writes,
so the test is the colour of one card, under one white dome, as the stage and
the environment say different things:

  - no render settings prim: linear Rec.709, the default;
  - an active prim whose renderingColorSpace is lin_ap1_scene: ACEScg, which
    must be the Rec.709 render converted by the ACEScg matrix -- the card's
    colour is inside Rec.709, so only the film's primaries change;
  - the same prim, not active -- the stage does not name it in
    renderSettingsPrimPath -- which says nothing: Rec.709;
  - an active prim asking for srgb_rec709_scene, an encoded space no renderer
    does its maths in: reported, and Rec.709;
  - no prim, and HDCLAUDE_WORKING_COLOR_SPACE=acescg: ACEScg, the setting
    being the renderer's own default that the schema leaves to it.

Usage: python working_color_space.py <output directory>
Runs in the OpenUSD environment, and tests the plugin HDCLAUDE_PLUGIN_DIR
names -- the build tree's, under ctest -- or else what compile.py last
installed.
"""

import os
import subprocess
import sys

from pxr import Gf, Sdf, Usd, UsdGeom, UsdLux, UsdRender, UsdShade

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
if os.name == "nt":
    RENDER = ["cmd", "/c", os.path.join(ROOT, "render_claude.bat")]
else:
    RENDER = ["bash", os.path.join(ROOT, "render_claude.sh")]

COLOUR = (0.6, 0.3, 0.1)
# Linear Rec.709 to ACEScg, Bradford-adapted (hdclaude/core/color_space.h).
TO_ACESCG = ((0.61312, 0.33952, 0.04737),
             (0.07019, 0.91636, 0.01345),
             (0.02062, 0.10957, 0.86981))


def build_stage(path, rendering_color_space=None, active=True):
    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    stage.SetMetadata("metersPerUnit", 1.0)

    cam = UsdGeom.Camera.Define(stage, "/camera")
    cam.AddTranslateOp().Set(Gf.Vec3d(0.0, 0.0, 2.2))
    cam.CreateFocalLengthAttr(24.0)
    cam.CreateHorizontalApertureAttr(36.0)
    cam.CreateVerticalApertureAttr(24.0)
    cam.CreateClippingRangeAttr(Gf.Vec2f(0.1, 100.0))

    mesh = UsdGeom.Mesh.Define(stage, "/World/Card")
    mesh.CreatePointsAttr([(-2, -2, 0), (2, -2, 0), (2, 2, 0), (-2, 2, 0)])
    mesh.CreateFaceVertexCountsAttr([4])
    mesh.CreateFaceVertexIndicesAttr([0, 1, 2, 3])
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    material = UsdShade.Material.Define(stage, "/World/Material")
    surface = UsdShade.Shader.Define(stage, "/World/Material/surface")
    surface.CreateIdAttr("UsdPreviewSurface")
    surface.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(1.0)
    surface.CreateInput("specularColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(0, 0, 0))
    surface.CreateInput("useSpecularWorkflow", Sdf.ValueTypeNames.Int).Set(1)
    surface.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(*COLOUR))
    material.CreateSurfaceOutput().ConnectToSource(
        surface.CreateOutput("surface", Sdf.ValueTypeNames.Token))
    UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(material)
    UsdLux.DomeLight.Define(stage, "/Lights/Sky").CreateIntensityAttr(1.0)

    if rendering_color_space is not None:
        settings = UsdRender.Settings.Define(stage, "/Render/Settings")
        settings.CreateRenderingColorSpaceAttr().Set(rendering_color_space)
        if active:
            stage.SetMetadata("renderSettingsPrimPath", "/Render/Settings")
    stage.GetRootLayer().Save()


def render(stage_path, output, working_space=None):
    environment = dict(os.environ)
    environment["HDCLAUDE_SAMPLES_PER_PIXEL"] = "32"
    environment["HDCLAUDE_RECONSTRUCTION"] = "off"
    environment.pop("HDCLAUDE_WORKING_COLOR_SPACE", None)
    if working_space:
        environment["HDCLAUDE_WORKING_COLOR_SPACE"] = working_space
    result = subprocess.run(
        [*RENDER, "--camera", "/camera", "--imageWidth", "96", stage_path, output],
        capture_output=True, text=True, env=environment)
    if result.returncode != 0 or not os.path.exists(output):
        print(result.stdout[-2000:], result.stderr[-2000:])
        raise SystemExit(f"FAIL: could not render {stage_path}")
    return result.stdout + result.stderr


def window_mean(image):
    tool = os.environ.get("HDCLAUDE_IMAGE_DIFF", "hdClaudeImageDiff")
    result = subprocess.run([tool, "--window", image, "0.3", "0.7", "0.3", "0.7"],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"FAIL: could not read {image}: {result.stderr}")
    green, red, blue = (float(x) for x in result.stdout.split()[:3])
    return red, green, blue


def to_acescg(rgb):
    return tuple(sum(row[i] * rgb[i] for i in range(3)) for row in TO_ACESCG)


def close(a, b, tolerance=0.01):
    return all(abs(x - y) <= tolerance * max(abs(y), 1e-3) for x, y in zip(a, b))


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "working_color_space")
    os.makedirs(out, exist_ok=True)

    cases = {}
    logs = {}
    for name, space, active, env in (
            ("default", None, True, None),
            ("stage_acescg", "lin_ap1_scene", True, None),
            ("inactive", "lin_ap1_scene", False, None),
            ("stage_encoded", "srgb_rec709_scene", True, None),
            ("environment", None, True, "acescg")):
        stage = os.path.join(out, f"{name}.usda")
        build_stage(stage, space, active)
        logs[name] = render(stage, os.path.join(out, f"{name}.exr"), env)
        cases[name] = window_mean(os.path.join(out, f"{name}.exr"))
        print(f"  {name:14s} {cases[name][0]:.4f} {cases[name][1]:.4f} {cases[name][2]:.4f}")

    failures = 0
    expected_aces = to_acescg(cases["default"])
    for name, expected in (("stage_acescg", expected_aces),
                           ("inactive", cases["default"]),
                           ("stage_encoded", cases["default"]),
                           ("environment", expected_aces)):
        if not close(cases[name], expected):
            print(f"FAIL: {name} is {cases[name]}, expected {expected}")
            failures += 1
    if "srgb_rec709_scene" not in logs["stage_encoded"]:
        print("FAIL: an encoded renderingColorSpace was not reported")
        failures += 1
    if failures:
        raise SystemExit(f"working color space: {failures} failed")
    print("working color space: passed")


if __name__ == "__main__":
    main()
