#!/usr/bin/env python3
"""The water in gallery/pixar_kitchen_flooded.usda: an FFT sea 1.1 m deep.

Writes two layers beside the stage:

  pixar_kitchen_flooded_water.usdc   The water body. The surface is one tile of
                                     an FFT wave field, instanced TILES by TILES,
                                     and a hull (skirt and floor) closes it. Tens
                                     of megabytes, so git ignores it: run this
                                     script before opening the stage.
  pixar_kitchen_flooded_looks.usda   generate_underwater.py's measured water
                                     types, with their depths in centimetres.

Everything is in the Kitchen Set's own units and axes: centimetres, Z up.

The waves are a random field with a k^-4 elevation spectrum, the equilibrium
range of wind waves, from PEAK_WAVELENGTH down to SHORTEST_WAVELENGTH. In that
range every octave carries the same share of the slope, so the short waves are
as steep as the long ones. Its overall height is set by the mean square slope
Cox and Munk (1954) measured for a wind of WIND m/s, 0.003 + 0.00512 WIND.
Points also move sideways (Tessendorf's choppy waves), which sharpens crests.

docs/camera-medium.md section 3 says what a tiled water body needs, and this
keeps to it: the field is periodic, displacements are rounded to 2^-10 cm so
that a tile's edge, moved by a whole number of periods, is the next tile's edge
bit for bit in single precision, the hull starts from those same positions, and
the normals come from the field and not from the faces.

Usage: python generate_flooded_kitchen.py [output directory]
Runs in the OpenUSD environment (setup_usd_env), and needs numpy.
"""

import math
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import generate_underwater as underwater  # noqa: E402

from pxr import Gf, Usd, UsdGeom, Vt  # noqa: E402

PERIOD = 1024             # cm, a power of two so that moving a tile is exact
RESOLUTION = 1024         # cells along a tile: 1 cm each
TILES = 9                 # an odd number, along each side: 92 m of water
CENTRE = (64, -64)        # the middle tile holds the whole kitchen, seam-free
LEVEL, FLOOR = 110, -50   # cm; the kitchen's floor is at 0

WIND = 3.0                # m/s, for the slope
WIND_HEADING = 25.0       # degrees from +X
PEAK_WAVELENGTH = 160.0   # cm
SHORTEST_WAVELENGTH = 4.0
CHOPPINESS = 1.0
SEED = 7
GRAIN = 1024.0            # displacements are multiples of 1 / GRAIN cm


def wave_field(resolution=RESOLUTION):
    """Points and unit normals of one tile, (n + 1, n + 1, 3), rows along +Y,
    the last row and column being the first ones a period on."""
    n = resolution
    cell = PERIOD / n
    k1 = 2.0 * math.pi * np.fft.fftfreq(n, cell)
    kx, ky = np.meshgrid(k1, k1)
    k = np.hypot(kx, ky)
    k[0, 0] = 1.0
    ux, uy = kx / k, ky / k

    heading = math.radians(WIND_HEADING)
    along = ux * math.cos(heading) + uy * math.sin(heading)
    peak = 2.0 * math.pi / PEAK_WAVELENGTH
    shortest = 2.0 * math.pi / SHORTEST_WAVELENGTH
    spectrum = (k ** -4.0 * np.exp(-1.25 * (peak / k) ** 4)
                * np.exp(-(k / shortest) ** 4) * (0.3 + along ** 2))
    spectrum[0, 0] = 0.0
    # A Nyquist wave has no direction, so it cannot be moved sideways.
    spectrum[n // 2, :] = spectrum[:, n // 2] = 0.0

    # The transform of real noise has the symmetry that makes the field real.
    noise = np.fft.fft2(np.random.default_rng(SEED).standard_normal((n, n)))
    waves = noise * np.sqrt(spectrum)

    def field(factor):
        return np.fft.ifft2(waves * factor).real

    slope = np.mean(field(1j * kx) ** 2 + field(1j * ky) ** 2)
    waves *= math.sqrt((0.003 + 0.00512 * WIND) / slope)

    # A crest cos(kx) moves its points by -sin(kx), towards itself.
    c = CHOPPINESS
    height, dx, dy = field(1.0), c * field(1j * ux), c * field(1j * uy)
    hx, hy = field(1j * kx), field(1j * ky)
    xx, xy, yy = (1.0 + c * field(-ux * kx), c * field(-ux * ky),
                  1.0 + c * field(-uy * ky))
    jacobian = xx * yy - xy * xy
    if jacobian.min() <= 0.0:
        raise SystemExit(f"the waves fold over (Jacobian {jacobian.min():.3f}): "
                         "lower CHOPPINESS or WIND")

    line = np.arange(n) * cell - PERIOD / 2
    x, y = np.meshgrid(line, line)
    points = np.stack([x + np.round(dx * GRAIN) / GRAIN,
                       y + np.round(dy * GRAIN) / GRAIN,
                       np.round(height * GRAIN) / GRAIN], -1)
    # (xx, xy, hx) cross (xy, yy, hy)
    normals = np.stack([xy * hy - hx * yy, hx * xy - xx * hy, jacobian], -1)
    normals /= np.linalg.norm(normals, axis=-1, keepdims=True)

    points = np.pad(points, ((0, 1), (0, 1), (0, 0)), mode="wrap")
    normals = np.pad(normals, ((0, 1), (0, 1), (0, 0)), mode="wrap")
    points[:, -1, 0] += PERIOD
    points[-1, :, 1] += PERIOD
    print(f"  waves: height rms {height.std():.2f} cm, from {height.min():.1f} to "
          f"{height.max():.1f}; rms slope {math.degrees(math.atan(math.sqrt(np.mean(hx**2 + hy**2)))):.1f} "
          f"degrees; least Jacobian {jacobian.min():.2f}")
    return points, normals


def grid_faces(n):
    """Quads of an n by n grid, counter-clockwise seen from +Z."""
    i, j = np.meshgrid(np.arange(n), np.arange(n))
    a = (j * (n + 1) + i).ravel()
    return np.stack([a, a + 1, a + n + 2, a + n + 1], -1)


def tile_offsets():
    half = TILES // 2
    return [(CENTRE[0] + i * PERIOD, CENTRE[1] + j * PERIOD)
            for j in range(-half, half + 1) for i in range(-half, half + 1)]


def hull(tile):
    """Skirt and floor under the outer edge of the tiles, whose positions it
    repeats: (points, normals, face counts, face indices)."""
    n = tile.shape[0] - 1
    half = TILES // 2

    def side(edge, axis, tile_index):
        out = []
        for t in range(-half, half + 1):
            shift = np.zeros(3)
            shift[axis], shift[1 - axis] = t * PERIOD, tile_index * PERIOD
            out.append(edge[:-1] + shift)
        return np.concatenate(out)

    # Counter-clockwise from above, each side without its last corner.
    middle = np.array([CENTRE[0], CENTRE[1], 0.0])
    end = np.array([[PERIOD * TILES, 0.0, 0.0], [0.0, PERIOD * TILES, 0.0]])
    south, west = side(tile[0], 0, -half), side(tile[:, 0], 1, -half)
    corner = south[:1]
    sides = [south, west + end[0],
             np.concatenate([corner + end[0] + end[1], (south + end[1])[:0:-1]]),
             np.concatenate([corner + end[1], west[:0:-1]])]
    points, normals, counts, indices = [], [], [], []
    base = 0
    for s, normal in enumerate([(0, -1, 0), (1, 0, 0), (0, 1, 0), (-1, 0, 0)]):
        top = np.concatenate([sides[s], sides[(s + 1) % 4][:1]]) + middle
        m = len(top)
        bottom = top.copy()
        top[:, 2] += LEVEL
        bottom[:, 2] = FLOOR
        points += [top, bottom]
        normals.append(np.tile(np.array(normal, float), (2 * m, 1)))
        a = base + np.arange(m - 1)
        indices.append(np.stack([a, a + m, a + m + 1, a + 1], -1).ravel())
        counts.append(np.full(m - 1, 4))
        base += 2 * m
    rim = np.concatenate(sides) + middle
    rim[:, 2] = FLOOR
    m = len(rim)
    points += [rim, np.array([[CENTRE[0], CENTRE[1], FLOOR]], float)]
    normals.append(np.tile(np.array([0.0, 0.0, -1.0]), (m + 1, 1)))
    a = np.arange(m)
    indices.append(np.stack([np.full(m, base + m), base + (a + 1) % m, base + a], -1).ravel())
    counts.append(np.full(m, 3))
    return (np.concatenate(points), np.concatenate(normals),
            np.concatenate(counts), np.concatenate(indices))


def check_seams(tile, hull_points):
    """Edges that must meet do, in the single precision the renderer reads."""
    single = tile.astype(np.float32)
    single[..., 2] += np.float32(LEVEL)
    if not np.array_equal(single.astype(float), tile + np.array([0, 0, LEVEL])):
        raise SystemExit("the tile's points are not exact in single precision")
    placed = {}
    for offset in tile_offsets():
        placed[offset] = single + np.array([*offset, 0], np.float32)
    rim = set()
    for (x, y), points in placed.items():
        for other, mine, theirs in (((x + PERIOD, y), points[:, -1], 0),
                                    ((x, y + PERIOD), points[-1], 1)):
            if other in placed:
                edge = placed[other][:, 0] if theirs == 0 else placed[other][0]
                if not np.array_equal(mine, edge):
                    raise SystemExit(f"tiles at {(x, y)} and {other} do not meet")
        for other, mine in (((x + PERIOD, y), points[:, -1]), ((x - PERIOD, y), points[:, 0]),
                            ((x, y + PERIOD), points[-1]), ((x, y - PERIOD), points[0])):
            if other not in placed:
                rim.update(map(tuple, mine.tolist()))
    top = hull_points.astype(np.float32)
    top = set(map(tuple, top[top[:, 2] != FLOOR].tolist()))
    if top != rim:
        raise SystemExit(f"the hull misses the surface's edge: {len(top ^ rim)} points")


def set_mesh(mesh, points, normals, counts, indices):
    mesh.CreatePointsAttr(Vt.Vec3fArray.FromNumpy(points.astype(np.float32)))
    mesh.CreateNormalsAttr(Vt.Vec3fArray.FromNumpy(normals.astype(np.float32)))
    mesh.SetNormalsInterpolation(UsdGeom.Tokens.vertex)
    mesh.CreateFaceVertexCountsAttr(Vt.IntArray.FromNumpy(counts.astype(np.int32)))
    mesh.CreateFaceVertexIndicesAttr(Vt.IntArray.FromNumpy(indices.astype(np.int32)))
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    mesh.CreateExtentAttr(UsdGeom.PointBased.ComputeExtent(mesh.GetPointsAttr().Get()))


def write_water(path, resolution=RESOLUTION):
    tile, normals = wave_field(resolution)
    hull_mesh = hull(tile)
    check_seams(tile, hull_mesh[0])

    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.z)
    UsdGeom.SetStageMetersPerUnit(stage, 0.01)
    body = UsdGeom.Xform.Define(stage, "/Body")
    stage.SetDefaultPrim(body.GetPrim())
    surface = UsdGeom.PointInstancer.Define(stage, "/Body/Surface")
    mesh = UsdGeom.Mesh.Define(stage, "/Body/Surface/Tile")
    faces = grid_faces(resolution)
    set_mesh(mesh, tile.reshape(-1, 3), normals.reshape(-1, 3),
             np.full(len(faces), 4), faces.ravel())
    offsets = tile_offsets()
    surface.CreatePrototypesRel().SetTargets([mesh.GetPath()])
    surface.CreateProtoIndicesAttr([0] * len(offsets))
    surface.CreatePositionsAttr([Gf.Vec3f(x, y, LEVEL) for x, y in offsets])
    surface.CreateExtentAttr(surface.ComputeExtentAtTime(0, 0))
    set_mesh(UsdGeom.Mesh.Define(stage, "/Body/Hull"), *hull_mesh)
    stage.Save()
    print(f"{path}: {len(offsets)} tiles of {len(faces)} quads, closed by "
          f"{len(hull_mesh[2])} faces")


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "gallery")
    write_water(os.path.join(out, "pixar_kitchen_flooded_water.usdc"))
    underwater.write_looks(os.path.join(out, "pixar_kitchen_flooded_looks.usda"),
                           units_per_metre=100.0, script=os.path.basename(__file__))


if __name__ == "__main__":
    main()
