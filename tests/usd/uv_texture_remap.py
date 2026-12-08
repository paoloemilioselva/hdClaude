"""A UsdUVTexture's scale and bias reach the material.

USD's specification declares `inputs:scale` and `inputs:bias` as `float4`;
MaterialX's `ND_UsdUVTexture`, which hdClaude shades the node through, declares
them `color4`. They used to be dropped over that difference of spelling, so a
UsdPreviewSurface normal map authored with a scale of 2 and a bias of -1 was
read without its remap, and so was every other texture that used them.

Three cards under one white dome:
  - a texture of one grey, read raw, with a scale and a bias;
  - a constant diffuse colour equal to what that remap gives;
  - the same texture without the remap.
The first two must render the same colour, channel by channel; the third must
not, which is what shows the remap is being applied rather than both being
some third thing.

Usage: python uv_texture_remap.py <output directory>
Runs in the OpenUSD environment, and tests the plugin HDCLAUDE_PLUGIN_DIR
names -- the build tree's, under ctest -- or else what compile.py last
installed.
"""

import os
import subprocess
import sys

from pxr import Gf, Sdf, Usd, UsdGeom, UsdLux, UsdShade

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
if os.name == "nt":
    RENDER = ["cmd", "/c", os.path.join(ROOT, "render_claude.bat")]
else:
    RENDER = ["bash", os.path.join(ROOT, "render_claude.sh")]

GREY = 128                      # the texel, read raw: 128 / 255
SCALE = (0.5, 0.5, 0.5, 1.0)
BIAS = (0.1, 0.2, 0.3, 0.0)
REMAPPED = tuple(GREY / 255.0 * s + b for s, b in zip(SCALE[:3], BIAS[:3]))


def write_grey(path, edge=16):
    """An uncompressed RGB TGA of one grey."""
    header = bytes([0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                    edge & 0xFF, edge >> 8, edge & 0xFF, edge >> 8, 24, 0])
    with open(path, "wb") as image:
        image.write(header + bytes([GREY] * (3 * edge * edge)))


def build_stage(path, texture, remap, constant=None):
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
    UsdGeom.PrimvarsAPI(mesh).CreatePrimvar(
        "st", Sdf.ValueTypeNames.TexCoord2fArray,
        UsdGeom.Tokens.varying).Set([(0, 0), (1, 0), (1, 1), (0, 1)])

    material = UsdShade.Material.Define(stage, "/World/Material")
    surface = UsdShade.Shader.Define(stage, "/World/Material/surface")
    surface.CreateIdAttr("UsdPreviewSurface")
    surface.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(1.0)
    surface.CreateInput("specularColor", Sdf.ValueTypeNames.Color3f).Set(
        Gf.Vec3f(0, 0, 0))
    surface.CreateInput("useSpecularWorkflow", Sdf.ValueTypeNames.Int).Set(1)
    if constant is not None:
        surface.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).Set(
            Gf.Vec3f(*constant))
    else:
        reader = UsdShade.Shader.Define(stage, "/World/Material/st")
        reader.CreateIdAttr("UsdPrimvarReader_float2")
        reader.CreateInput("varname", Sdf.ValueTypeNames.Token).Set("st")
        sampler = UsdShade.Shader.Define(stage, "/World/Material/texture")
        sampler.CreateIdAttr("UsdUVTexture")
        sampler.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(texture)
        sampler.CreateInput("sourceColorSpace", Sdf.ValueTypeNames.Token).Set("raw")
        if remap:
            # As USD's specification types them.
            sampler.CreateInput("scale", Sdf.ValueTypeNames.Float4).Set(Gf.Vec4f(*SCALE))
            sampler.CreateInput("bias", Sdf.ValueTypeNames.Float4).Set(Gf.Vec4f(*BIAS))
        sampler.CreateInput("st", Sdf.ValueTypeNames.Float2).ConnectToSource(
            reader.CreateOutput("result", Sdf.ValueTypeNames.Float2))
        surface.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).ConnectToSource(
            sampler.CreateOutput("rgb", Sdf.ValueTypeNames.Float3))
    material.CreateSurfaceOutput().ConnectToSource(
        surface.CreateOutput("surface", Sdf.ValueTypeNames.Token))
    UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(material)

    UsdLux.DomeLight.Define(stage, "/Lights/Sky").CreateIntensityAttr(1.0)
    stage.GetRootLayer().Save()


def render(stage_path, output):
    environment = dict(os.environ)
    environment["HDCLAUDE_SAMPLES_PER_PIXEL"] = "64"
    environment["HDCLAUDE_RECONSTRUCTION"] = "off"
    result = subprocess.run(
        [*RENDER, "--camera", "/camera", "--imageWidth", "160", stage_path, output],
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


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "uv_texture_remap")
    os.makedirs(out, exist_ok=True)
    texture = os.path.join(out, "grey.tga")
    write_grey(texture)

    means = {}
    for name, remap, constant in (("remapped", True, None),
                                  ("constant", False, REMAPPED),
                                  ("unremapped", False, None)):
        stage = os.path.join(out, f"{name}.usda")
        build_stage(stage, texture, remap, constant)
        log = render(stage, os.path.join(out, f"{name}.exr"))
        means[name] = window_mean(os.path.join(out, f"{name}.exr"))
        print(f"  {name:10s} {means[name][0]:.4f} {means[name][1]:.4f} {means[name][2]:.4f}")
        if name == "remapped" and "dropped" in log:
            print(log[-1500:])
            raise SystemExit("FAIL: the remapped texture's inputs were dropped")

    failures = 0
    for channel in range(3):
        a, b = means["remapped"][channel], means["constant"][channel]
        if abs(a - b) > 0.02 * max(b, 1e-6):
            print(f"FAIL: channel {channel}: remapped {a:.4f}, constant {b:.4f}")
            failures += 1
    # Without the remap the card is the texel's grey: neutral, and nothing
    # like the remapped colour's blue-over-red.
    plain = means["unremapped"]
    if abs(plain[2] - plain[0]) > 0.02 * plain[0]:
        print(f"FAIL: the unremapped grey is not neutral: {plain}")
        failures += 1
    remapped = means["remapped"]
    if not remapped[2] > 1.3 * remapped[0]:
        print(f"FAIL: the remap's blue-over-red is missing: {remapped}")
        failures += 1
    if failures:
        raise SystemExit(f"uv texture remap: {failures} failed")
    print("uv texture remap: passed")


if __name__ == "__main__":
    main()
