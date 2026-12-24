#!/usr/bin/env python3
"""The water in gallery/underwater.usda: its mesh, and its measured colours.

Writes two layers beside the stage:

  underwater_water.usdc    The water body, one closed mesh whose normals face
                           out of the water, as docs/camera-medium.md section 3
                           asks: a waved surface, a skirt and a floor that share
                           their edge positions bit for bit.
  underwater_looks.usda    The water material, one `open_pbr_surface` with a
                           `waterType` variant set: Jerlov's optical water types.

The water types are measured, not chosen by eye. `ABSORPTION` and `SCATTERING`
are a and b, in m^-1 every 20 nm from 400 to 700 nm, from

    C. A. Williamson and R. C. Hollins, "Measured IOPs of Jerlov water types",
    Appl. Opt. 61, 9951-9961 (2022), doi:10.1364/AO.470464

as transcribed by the `jerlov` package, 1.45.0
(https://github.com/tishibashi-cpu/jerlov). The 400 nm values lie outside the
412-715 nm the paper measured; they are its model's. The paper has no type I,
IA, 7C or 9C, so neither does this.

From a and b to OpenPBR's inputs, which are what OpenPBR defines them as:

    transmission_color    the colour D65 has left after `transmission_depth`
                          of water, exp(-(a + b) depth), in linear Rec.709
    transmission_depth    in scene units, so metres here. Chosen per type so
                          the darkest channel of that colour is exp(-1): there
                          the colour is inside the gamut, and it is the
                          distance hdClaude's own fit of an RGB extinction is
                          taken at (hdclaude_lane_extinction)
    transmission_scatter  scattering coefficient times that depth, the
                          scattering being the colour of b / (a + b) times the
                          extinction

The phase function is Henyey-Greenstein, whose one parameter cannot match the
sea's. ANISOTROPY is a stand-in for the strongly forward peak of measured ocean
water, and the one number here that is not from the paper.

Usage: python generate_underwater.py [output directory]
Runs in the OpenUSD environment (setup_usd_env).
"""

import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import cornell_box as box  # noqa: E402

from pxr import Gf, Sdf, Usd, UsdGeom, UsdShade, Vt  # noqa: E402

WAVELENGTHS = list(range(400, 701, 20))

ABSORPTION = {
    "IB": [0.0448, 0.043, 0.0423, 0.039, 0.037, 0.0398, 0.0515, 0.0572, 0.073,
           0.1, 0.227, 0.285, 0.314, 0.383, 0.436, 0.573],
    "II": [0.0745, 0.0697, 0.066, 0.0588, 0.0534, 0.0529, 0.0615, 0.065, 0.0792,
           0.105, 0.231, 0.288, 0.318, 0.386, 0.44, 0.575],
    "III": [0.13, 0.127, 0.121, 0.104, 0.0911, 0.0835, 0.0841, 0.0825, 0.0922,
            0.116, 0.241, 0.3, 0.33, 0.402, 0.462, 0.581],
    "1C": [0.186, 0.176, 0.163, 0.137, 0.116, 0.104, 0.1, 0.0952, 0.101, 0.124,
           0.248, 0.307, 0.338, 0.413, 0.477, 0.585],
    "3C": [0.236, 0.233, 0.22, 0.186, 0.16, 0.144, 0.136, 0.127, 0.127, 0.146,
           0.268, 0.328, 0.358, 0.437, 0.508, 0.598],
    "5C": [0.469, 0.414, 0.359, 0.283, 0.23, 0.199, 0.18, 0.163, 0.152, 0.166,
           0.285, 0.349, 0.382, 0.47, 0.558, 0.614],
}
SCATTERING = {
    "IB": [0.144, 0.14, 0.136, 0.133, 0.13, 0.128, 0.125, 0.123, 0.121, 0.12,
           0.118, 0.116, 0.115, 0.113, 0.112, 0.111],
    "II": [0.209, 0.203, 0.198, 0.193, 0.189, 0.185, 0.181, 0.178, 0.175, 0.172,
           0.17, 0.167, 0.165, 0.163, 0.161, 0.159],
    "III": [0.324, 0.318, 0.312, 0.307, 0.302, 0.297, 0.293, 0.289, 0.285,
            0.281, 0.278, 0.275, 0.272, 0.269, 0.267, 0.264],
    "1C": [0.474, 0.466, 0.459, 0.452, 0.446, 0.44, 0.435, 0.429, 0.425, 0.42,
           0.416, 0.411, 0.407, 0.404, 0.4, 0.396],
    "3C": [0.713, 0.702, 0.691, 0.681, 0.672, 0.664, 0.656, 0.648, 0.641, 0.634,
           0.627, 0.621, 0.615, 0.609, 0.604, 0.599],
    "5C": [1.32, 1.3, 1.28, 1.26, 1.24, 1.23, 1.21, 1.2, 1.19, 1.17, 1.16, 1.15,
           1.14, 1.13, 1.12, 1.11],
}
DEFAULT_TYPE = "II"
IOR = 1.33
ANISOTROPY = 0.92


# --- Spectra to OpenPBR ------------------------------------------------------

def colour(spectrum):
    """A reflectance-like spectrum's linear Rec.709 under D65, white at 1."""
    def project(values):
        xyz = [0.0, 0.0, 0.0]
        for wavelength in range(400, 701, 5):
            weight = box.d65(wavelength) * box.tabulated((WAVELENGTHS, values), wavelength)
            for i, bar in enumerate(box.cie_xyz_bar(wavelength)):
                xyz[i] += weight * bar
        return box.xyz_to_linear_srgb(*xyz)
    white = project([1.0] * len(WAVELENGTHS))
    return [c / w for c, w in zip(project(spectrum), white)]


def open_pbr_water(name):
    """(transmission_color, transmission_depth, transmission_scatter)."""
    a, b = ABSORPTION[name], SCATTERING[name]
    extinction = [x + y for x, y in zip(a, b)]

    def left(depth):
        return colour([math.exp(-c * depth) for c in extinction])

    low, high = 0.01, 50.0
    for _ in range(60):
        depth = 0.5 * (low + high)
        if min(left(depth)) > math.exp(-1.0):
            low = depth
        else:
            high = depth
    depth = round(low, 3)
    transmitted = left(depth)
    albedo = colour([y / c for y, c in zip(b, extinction)])
    scatter = [w * -math.log(t) for w, t in zip(albedo, transmitted)]
    return transmitted, depth, scatter


# --- The water body ----------------------------------------------------------

INNER, CELL, GROWTH, EDGE, FLOOR = 10.0, 0.125, 1.09, 300.0, -5.0

# Wavelength in metres, amplitude in metres, heading in degrees, phase.
WAVES = [(7.3, 0.034, 20.0, 0.3), (4.9, 0.026, -35.0, 1.9), (3.1, 0.017, 65.0, 4.1),
         (2.2, 0.011, -10.0, 2.7), (1.6, 0.007, 110.0, 5.5), (1.2, 0.005, 40.0, 0.9),
         (0.95, 0.0035, -70.0, 3.3)]


def axis():
    """Grid lines: even inside INNER, then growing to EDGE."""
    count = int(round(INNER / CELL))
    half = [i * CELL for i in range(count + 1)]
    step = CELL
    while half[-1] < EDGE:
        step *= GROWTH
        half.append(half[-1] + step)
    half[-1] = EDGE
    return [-x for x in reversed(half[1:])] + half


def height(x, z):
    """The surface. Each wave dies out where the grid is too coarse for it, so
    the far water is flat rather than aliased."""
    beyond = max(abs(x), abs(z)) - INNER
    cell = CELL + max(0.0, beyond) * (GROWTH - 1.0)
    y = 0.0
    for wavelength, amplitude, heading, phase in WAVES:
        t = min(1.0, max(0.0, (cell * 14.0 / wavelength - 1.0)))
        if t >= 1.0:
            continue
        k = 2.0 * math.pi / wavelength
        h = math.radians(heading)
        y += (1.0 - t * t * (3.0 - 2.0 * t)) * amplitude * math.sin(
            k * (x * math.cos(h) + z * math.sin(h)) + phase)
    return y


def surface_normal(x, z):
    e = 1.0e-3
    n = Gf.Vec3d(height(x - e, z) - height(x + e, z), 2.0 * e,
                 height(x, z - e) - height(x, z + e))
    return Gf.Vec3f(n.GetNormalized())


def write_water(path):
    lines = axis()
    n = len(lines)
    points = [Gf.Vec3f(x, height(x, z), z) for z in lines for x in lines]
    normals = [surface_normal(x, z) for z in lines for x in lines]
    counts, indices = [], []

    def quad(*corners):
        counts.append(4)
        indices.extend(corners)

    # Up: counter-clockwise from above, with x right and z towards the viewer.
    for j in range(n - 1):
        for i in range(n - 1):
            quad(j * n + i, (j + 1) * n + i, (j + 1) * n + i + 1, j * n + i + 1)

    # The skirt repeats the rim's own positions, so it meets it exactly, with
    # normals of its own. Each rim is walked so that the wall faces outwards.
    rims = [([(n - 1) * n + i for i in range(n)], (0, 0, 1)),
            ([n - 1 - i for i in range(n)], (0, 0, -1)),
            ([(n - 1 - j) * n + n - 1 for j in range(n)], (1, 0, 0)),
            ([j * n for j in range(n)], (-1, 0, 0))]
    for rim, normal in rims:
        base = len(points)
        for index in rim:
            p = points[index]
            points.extend([p, Gf.Vec3f(p[0], FLOOR, p[2])])
            normals.extend([Gf.Vec3f(*normal)] * 2)
        for k in range(n - 1):
            top = base + 2 * k
            quad(top, top + 1, top + 3, top + 2)

    # The floor, facing down, over the same grid lines so no edge has a
    # T-junction: a fan round the centre rather than one quad.
    base = len(points)
    points.extend(Gf.Vec3f(x, FLOOR, z) for z in lines for x in lines
                  if x in (lines[0], lines[-1]) or z in (lines[0], lines[-1]))
    ring = {(p[0], p[2]): base + k for k, p in enumerate(points[base:])}
    f = [Gf.Vec3f(v, 0, 0)[0] for v in lines]
    loop = ([ring[(x, f[0])] for x in f[:-1]] + [ring[(f[-1], z)] for z in f[:-1]] +
            [ring[(x, f[-1])] for x in reversed(f[1:])] +
            [ring[(f[0], z)] for z in reversed(f[1:])])
    centre = len(points)
    points.append(Gf.Vec3f(0, FLOOR, 0))
    normals.extend([Gf.Vec3f(0, -1, 0)] * (len(points) - len(normals)))
    for k, corner in enumerate(loop):
        counts.append(3)
        indices.extend([centre, corner, loop[(k + 1) % len(loop)]])

    check_closed_and_outward(points, counts, indices)

    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    UsdGeom.SetStageMetersPerUnit(stage, 1.0)
    mesh = UsdGeom.Mesh.Define(stage, "/Body")
    stage.SetDefaultPrim(mesh.GetPrim())
    mesh.CreatePointsAttr(Vt.Vec3fArray(points))
    mesh.CreateNormalsAttr(Vt.Vec3fArray(normals))
    mesh.SetNormalsInterpolation(UsdGeom.Tokens.vertex)
    mesh.CreateFaceVertexCountsAttr(Vt.IntArray(counts))
    mesh.CreateFaceVertexIndicesAttr(Vt.IntArray(indices))
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    mesh.CreateExtentAttr(UsdGeom.PointBased.ComputeExtent(mesh.GetPointsAttr().Get()))
    stage.Save()
    print(f"{path}: {len(points)} points, {len(counts)} faces, closed and outward")


def check_closed_and_outward(points, counts, indices):
    """Every edge is walked once each way by position, and the signed volume is
    positive: what docs/camera-medium.md needs of a water body."""
    key = {}
    ids = [key.setdefault(tuple(p), len(key)) for p in points]
    edges = {}
    volume, start = 0.0, 0
    for count in counts:
        face = [indices[start + k] for k in range(count)]
        start += count
        for k in range(count):
            a, b = ids[face[k]], ids[face[(k + 1) % count]]
            edges[(a, b)] = edges.get((a, b), 0) + 1
        p0 = Gf.Vec3d(points[face[0]])
        for k in range(1, count - 1):
            volume += p0 * Gf.Cross(Gf.Vec3d(points[face[k]]), Gf.Vec3d(points[face[k + 1]])) / 6.0
    open_edges = sum(1 for (a, b), c in edges.items() if c != 1 or edges.get((b, a)) != 1)
    if open_edges or volume <= 0.0:
        raise SystemExit(f"water body is wrong: {open_edges} open edges, volume {volume}")


# --- The material ------------------------------------------------------------

def write_looks(path, units_per_metre=1.0, script="generate_underwater.py"):
    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    material = UsdShade.Material.Define(stage, "/Water")
    prim = material.GetPrim()
    stage.SetDefaultPrim(prim)
    prim.SetDocumentation(f"Written by scripts/{script}, which says "
                          "where the numbers come from.")
    shader = UsdShade.Shader.Define(stage, "/Water/surface")
    shader.CreateIdAttr("ND_open_pbr_surface_surfaceshader")
    colour3, scalar = Sdf.ValueTypeNames.Color3f, Sdf.ValueTypeNames.Float
    shader.CreateInput("transmission_weight", scalar).Set(1.0)
    shader.CreateInput("specular_ior", scalar).Set(IOR)
    shader.CreateInput("specular_roughness", scalar).Set(0.0)
    shader.CreateInput("transmission_scatter_anisotropy", scalar).Set(ANISOTROPY)
    material.CreateSurfaceOutput("mtlx").ConnectToSource(shader.ConnectableAPI(), "out")

    variants = prim.GetVariantSets().AddVariantSet("waterType")
    for name in ABSORPTION:
        transmitted, depth, scatter = open_pbr_water(name)
        variants.AddVariant(name)
        variants.SetVariantSelection(name)
        with variants.GetVariantEditContext():
            shader.CreateInput("transmission_color", colour3).Set(Gf.Vec3f(*transmitted))
            shader.CreateInput("transmission_depth", scalar).Set(depth * units_per_metre)
            shader.CreateInput("transmission_scatter", colour3).Set(Gf.Vec3f(*scatter))
        print(f"  {name:>3}: color ({', '.join(f'{c:.3f}' for c in transmitted)}) "
              f"depth {depth} m  scatter ({', '.join(f'{c:.3f}' for c in scatter)})")
    variants.SetVariantSelection(DEFAULT_TYPE)
    stage.Save()
    print(path)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "gallery")
    write_water(os.path.join(out, "underwater_water.usdc"))
    write_looks(os.path.join(out, "underwater_looks.usda"))


if __name__ == "__main__":
    main()
