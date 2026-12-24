"""OpenEXR textures under an extension no image plugin claims.

A RenderMan `.tex` is an OpenEXR file under RenderMan's own extension; Hio
chooses a reader by extension and none claims `.tex`, so hdClaude reads such a
file by its content (src/hydra/exr_image.h). Three files are written by hand --
uncompressed OpenEXR is a short format, and this keeps the test free of an
OpenEXR Python module:

  - a tiled EXR, `.tex`, red over blue, whose `colorInteropID` says
    `lin_ap1_scene` while the material declares nothing (so reads it as
    linear Rec.709): it must render red on top and blue below -- the file is
    stored top row first, as every EXR is -- and the disagreement must be
    reported;
  - the same picture as a scanline EXR, `.tex`, with no `colorInteropID`;
  - a `.tex` that is not OpenEXR: reported as unreadable, as RenderMan's own
    older format is.

A fourth is a dome light's map with a sun in it, 32-bit float and brighter than
the largest half (65504): converted to half it was infinite, and every path
that met it a NaN. Written as `.exr` for OpenUSD's reader and as `.tex` for
hdClaude's, it lights a grey floor by what the map holds, to 3%.

Each EXR is rendered with texture compression off and on, because a texture
hdClaude compresses itself once lost the flag that says its rows are stored
top first, and rendered upside down.

Usage: python exr_textures.py <output directory>
Runs in the OpenUSD environment, and tests the plugin HDCLAUDE_PLUGIN_DIR
names -- the build tree's, under ctest -- or else what compile.py last
installed.
"""

import math
import os
import struct
import subprocess
import sys

from pxr import Gf, Sdf, Usd, UsdGeom, UsdLux, UsdShade

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
if os.name == "nt":
    RENDER = ["cmd", "/c", os.path.join(ROOT, "render_claude.bat")]
else:
    RENDER = ["bash", os.path.join(ROOT, "render_claude.sh")]

SIZE = 64
TILE = 16
RED = (0.8, 0.05, 0.05)
BLUE = (0.05, 0.05, 0.8)


def attribute(name, kind, value):
    return name.encode() + b"\0" + kind.encode() + b"\0" + struct.pack("<i", len(value)) + value


def pixel(x, y):
    """Row 0 is the top of the picture, as OpenEXR stores it."""
    return RED if y < SIZE // 2 else BLUE


def header(tiled, interop, width=SIZE):
    channels = b"".join(name + b"\0" + struct.pack("<iB3xii", 1, 0, 1, 1)
                        for name in (b"B", b"G", b"R")) + b"\0"
    box = struct.pack("<4i", 0, 0, width - 1, SIZE - 1)
    parts = [
        attribute("channels", "chlist", channels),
        attribute("compression", "compression", b"\x00"),
        attribute("dataWindow", "box2i", box),
        attribute("displayWindow", "box2i", box),
        attribute("lineOrder", "lineOrder", b"\x00"),
        attribute("pixelAspectRatio", "float", struct.pack("<f", 1.0)),
        attribute("screenWindowCenter", "v2f", struct.pack("<2f", 0.0, 0.0)),
        attribute("screenWindowWidth", "float", struct.pack("<f", 1.0)),
    ]
    if tiled:
        parts.append(attribute("tiles", "tiledesc", struct.pack("<IIB", TILE, TILE, 0)))
    if interop:
        parts.append(attribute("colorInteropID", "string", interop.encode()))
    version = 2 | (0x200 if tiled else 0)
    return b"\x76\x2f\x31\x01" + struct.pack("<I", version) + b"".join(parts) + b"\0"


def line(x0, width, y):
    """One line of one block: each channel in turn, B, G, R, as halves."""
    data = b""
    for channel in (2, 1, 0):
        data += b"".join(struct.pack("<e", pixel(x, y)[channel])
                         for x in range(x0, x0 + width))
    return data


def write_exr(path, tiled, interop=None):
    head = header(tiled, interop)
    chunks = []
    if tiled:
        for ty in range(SIZE // TILE):
            for tx in range(SIZE // TILE):
                data = b"".join(line(tx * TILE, TILE, ty * TILE + j) for j in range(TILE))
                chunks.append(struct.pack("<5i", tx, ty, 0, 0, len(data)) + data)
    else:
        for y in range(SIZE):
            data = line(0, SIZE, y)
            chunks.append(struct.pack("<2i", y, len(data)) + data)
    offset = len(head) + 8 * len(chunks)
    table = b""
    for chunk in chunks:
        table += struct.pack("<Q", offset)
        offset += len(chunk)
    with open(path, "wb") as out:
        out.write(head + table + b"".join(chunks))


SUN = 124161.0
SKY = 1.0
DOME_WIDTH, DOME_HEIGHT = 64, 32
SUN_AT = (20, 7)   # column, and row from the top: 48 degrees up


def dome_texel(x, y):
    return SUN if (x, y) == SUN_AT else SKY


def write_dome(path):
    """A latitude-longitude map in 32-bit floats, scanline, uncompressed."""
    channels = b"".join(name + b"\0" + struct.pack("<iB3xii", 2, 0, 1, 1)
                        for name in (b"B", b"G", b"R")) + b"\0"
    box = struct.pack("<4i", 0, 0, DOME_WIDTH - 1, DOME_HEIGHT - 1)
    head = b"\x76\x2f\x31\x01" + struct.pack("<I", 2) + b"".join([
        attribute("channels", "chlist", channels),
        attribute("compression", "compression", b"\x00"),
        attribute("dataWindow", "box2i", box),
        attribute("displayWindow", "box2i", box),
        attribute("lineOrder", "lineOrder", b"\x00"),
        attribute("pixelAspectRatio", "float", struct.pack("<f", 1.0)),
        attribute("screenWindowCenter", "v2f", struct.pack("<2f", 0.0, 0.0)),
        attribute("screenWindowWidth", "float", struct.pack("<f", 1.0)),
    ]) + b"\0"
    chunks = []
    for y in range(DOME_HEIGHT):
        data = b"".join(struct.pack("<f", dome_texel(x, y))
                        for x in range(DOME_WIDTH)) * 3
        chunks.append(struct.pack("<2i", y, len(data)) + data)
    offset = len(head) + 8 * len(chunks)
    table = b""
    for chunk in chunks:
        table += struct.pack("<Q", offset)
        offset += len(chunk)
    with open(path, "wb") as out:
        out.write(head + table + b"".join(chunks))


def dome_irradiance():
    """What the map puts on an upward-facing floor, as the sampler reads it:
    bilinear between texel centres."""
    fine = 8
    total = 0.0
    for j in range(DOME_HEIGHT // 2 * fine):
        theta = (j + 0.5) / (DOME_HEIGHT * fine) * math.pi
        row = (j + 0.5) / fine - 0.5
        ring = 0.0
        for i in range(DOME_WIDTH * fine):
            column = (i + 0.5) / fine - 0.5
            sun = (max(0.0, 1.0 - abs(column - SUN_AT[0])) *
                   max(0.0, 1.0 - abs(row - SUN_AT[1])))
            ring += SKY + (SUN - SKY) * sun
        total += ring * math.sin(theta) * math.cos(theta)
    return total * (math.pi / (DOME_HEIGHT * fine)) * (2.0 * math.pi / (DOME_WIDTH * fine))


def build_dome_stage(path, texture):
    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    stage.SetMetadata("metersPerUnit", 1.0)
    cam = UsdGeom.Camera.Define(stage, "/camera")
    cam.AddTranslateOp().Set(Gf.Vec3d(0.0, 3.0, 0.0))
    cam.AddRotateXOp().Set(-90.0)
    cam.CreateClippingRangeAttr(Gf.Vec2f(0.1, 100.0))
    mesh = UsdGeom.Mesh.Define(stage, "/World/Floor")
    mesh.CreatePointsAttr([(-9, 0, 9), (9, 0, 9), (9, 0, -9), (-9, 0, -9)])
    mesh.CreateFaceVertexCountsAttr([4])
    mesh.CreateFaceVertexIndicesAttr([0, 1, 2, 3])
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    material = UsdShade.Material.Define(stage, "/World/Material")
    surface = UsdShade.Shader.Define(stage, "/World/Material/surface")
    surface.CreateIdAttr("UsdPreviewSurface")
    surface.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(1.0)
    surface.CreateInput("ior", Sdf.ValueTypeNames.Float).Set(1.0)
    surface.CreateInput("specularColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(0, 0, 0))
    surface.CreateInput("useSpecularWorkflow", Sdf.ValueTypeNames.Int).Set(1)
    surface.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(0.5))
    material.CreateSurfaceOutput().ConnectToSource(
        surface.CreateOutput("surface", Sdf.ValueTypeNames.Token))
    UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(material)
    UsdLux.DomeLight.Define(stage, "/Lights/Sky").CreateTextureFileAttr(texture)
    stage.GetRootLayer().Save()


def build_stage(path, texture):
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
    reader = UsdShade.Shader.Define(stage, "/World/Material/st")
    reader.CreateIdAttr("UsdPrimvarReader_float2")
    reader.CreateInput("varname", Sdf.ValueTypeNames.Token).Set("st")
    sampler = UsdShade.Shader.Define(stage, "/World/Material/texture")
    sampler.CreateIdAttr("UsdUVTexture")
    sampler.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(texture)
    sampler.CreateInput("st", Sdf.ValueTypeNames.Float2).ConnectToSource(
        reader.CreateOutput("result", Sdf.ValueTypeNames.Float2))
    surface = UsdShade.Shader.Define(stage, "/World/Material/surface")
    surface.CreateIdAttr("UsdPreviewSurface")
    surface.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(1.0)
    surface.CreateInput("specularColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(0, 0, 0))
    surface.CreateInput("useSpecularWorkflow", Sdf.ValueTypeNames.Int).Set(1)
    surface.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).ConnectToSource(
        sampler.CreateOutput("rgb", Sdf.ValueTypeNames.Float3))
    material.CreateSurfaceOutput().ConnectToSource(
        surface.CreateOutput("surface", Sdf.ValueTypeNames.Token))
    UsdShade.MaterialBindingAPI.Apply(mesh.GetPrim()).Bind(material)
    UsdLux.DomeLight.Define(stage, "/Lights/Sky").CreateIntensityAttr(1.0)
    stage.GetRootLayer().Save()


def render(stage_path, output, compression, samples=16):
    environment = dict(os.environ)
    environment["HDCLAUDE_SAMPLES_PER_PIXEL"] = str(samples)
    # Few updates: at the default four samples each, 4096 take minutes.
    environment["HDCLAUDE_SAMPLES_PER_FRAME"] = str(min(samples, 64))
    environment["HDCLAUDE_RECONSTRUCTION"] = "off"
    environment["HDCLAUDE_TEXTURE_COMPRESSION"] = "1" if compression else "0"
    result = subprocess.run(
        [*RENDER, "--camera", "/camera", "--imageWidth", "96", stage_path, output],
        capture_output=True, text=True, env=environment)
    if result.returncode != 0 or not os.path.exists(output):
        print(result.stdout[-2000:], result.stderr[-2000:])
        raise SystemExit(f"FAIL: could not render {stage_path}")
    return result.stdout + result.stderr


def window_mean(image, v0, v1):
    tool = os.environ.get("HDCLAUDE_IMAGE_DIFF", "hdClaudeImageDiff")
    result = subprocess.run([tool, "--window", image, "0.35", "0.65", str(v0), str(v1)],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit(f"FAIL: could not read {image}: {result.stderr}")
    green, red, blue = (float(x) for x in result.stdout.split()[:3])
    return red, green, blue


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "exr_textures")
    os.makedirs(out, exist_ok=True)
    failures = 0

    files = {
        "tiled": (os.path.join(out, "tiled.tex"), True, "lin_ap1_scene"),
        "scanline": (os.path.join(out, "scanline.tex"), False, None),
    }
    for name, (path, tiled, interop) in files.items():
        write_exr(path, tiled, interop)
        stage = os.path.join(out, f"{name}.usda")
        build_stage(stage, path)
        for compression in (False, True):
            image = os.path.join(out, f"{name}_{'bc' if compression else 'raw'}.exr")
            log = render(stage, image, compression)
            # The image's top half is red; usdrecord's EXR is top row first,
            # so the upper window is v in [0.25, 0.4].
            top = window_mean(image, 0.25, 0.4)
            bottom = window_mean(image, 0.6, 0.75)
            print(f"  {name:8s} compression {'on ' if compression else 'off'}: "
                  f"top {top[0]:.3f} {top[1]:.3f} {top[2]:.3f}, "
                  f"bottom {bottom[0]:.3f} {bottom[1]:.3f} {bottom[2]:.3f}")
            if not (top[0] > 3 * top[2] and bottom[2] > 3 * bottom[0]):
                print(f"FAIL: {name} with compression "
                      f"{'on' if compression else 'off'} is not red over blue")
                failures += 1
            if "could not" in log and ".tex" in log:
                print(log[-1500:])
                print(f"FAIL: {name} was reported unreadable")
                failures += 1
            mentioned = "lin_ap1_scene" in log or "acescg" in log
            if interop and not mentioned:
                print(f"FAIL: {name}'s colorInteropID disagreement was not reported")
                failures += 1
            if not interop and mentioned:
                print(f"FAIL: {name} reported a disagreement it does not have")
                failures += 1

    # A dome whose sun is brighter than any half float.
    expected = 0.5 / math.pi * dome_irradiance()
    for name in ("sun.exr", "sun.tex"):
        path = os.path.join(out, name)
        write_dome(path)
        stage = os.path.join(out, name.replace(".", "_") + ".usda")
        build_dome_stage(stage, path)
        image = os.path.join(out, name.replace(".", "_") + "_render.exr")
        # Many samples, because nearly half of a one-texel sun's light is in
        # the neighbours the sampler blends it into, and the dome is sampled by
        # its texels: that part is found by scattered rays alone. At 16 samples
        # the floor reads 3 to 12% low, at 4096 within 0.4%.
        render(stage, image, True, samples=4096)
        floor = window_mean(image, 0.35, 0.65)
        print(f"  {name}: floor {floor[0]:.1f} {floor[1]:.1f} {floor[2]:.1f}, "
              f"the map gives {expected:.1f}")
        # Written so a NaN fails it.
        if not all(abs(c / expected - 1.0) < 0.03 for c in floor):
            print(f"FAIL: {name} does not light the floor by what it holds")
            failures += 1

    # A `.tex` that is not OpenEXR: still reported. And a data window no texture
    # has, which is refused for its size before room is made for it.
    junk = os.path.join(out, "native.tex")
    with open(junk, "wb") as handle:
        handle.write(b"\xce\xfa\x03\x00" + bytes(256))
    vast = os.path.join(out, "vast.tex")
    with open(vast, "wb") as handle:
        handle.write(header(False, None, width=100000) + bytes(4096))
    # A texture that fails reaches the render stats a host shows rather than
    # usdrecord's console, so the reason is read from the trace, which names
    # each failed image.
    environment = dict(os.environ)
    environment["HDCLAUDE_TRACE"] = "1"
    environment["HDCLAUDE_SAMPLES_PER_PIXEL"] = "4"
    for name, texture, reason in (("native", junk, "not OpenEXR"),
                                  ("vast", vast, "larger than any texture")):
        stage = os.path.join(out, f"{name}.usda")
        build_stage(stage, texture)
        result = subprocess.run([*RENDER, "--camera", "/camera", "--imageWidth", "32",
                                 stage, os.path.join(out, f"{name}_render.exr")],
                                capture_output=True, text=True, env=environment)
        log = result.stdout + result.stderr
        if reason not in log:
            print(log[-1500:])
            print(f"FAIL: {os.path.basename(texture)} was not reported as "
                  f"{reason}")
            failures += 1

    if failures:
        raise SystemExit(f"exr textures: {failures} failed")
    print("exr textures: passed")


if __name__ == "__main__":
    main()
