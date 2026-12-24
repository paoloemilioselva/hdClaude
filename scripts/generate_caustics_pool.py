"""Write the water of gallery/caustics_pool.usda.

    python scripts/generate_caustics_pool.py

Run in an OpenUSD environment. A closed body of water, in metres and Y up, whose
top is a sum of sines: gentle enough that a wave focuses sunlight about as deep as
the pool is, which is what makes a net of bright lines on the floor. The scene's
`surface` variant has the flat surface tests/render_tests.cpp checks.
"""

import math
import pathlib
import random

from pxr import Gf, Usd, UsdGeom, Vt

OUTPUT = (pathlib.Path(__file__).resolve().parent.parent / "gallery" /
          "caustics_pool_water.usdc")
HALF = 3.05        # half way into the pool's walls, which are 0.1 thick
BOTTOM = -0.05     # in the floor
LEVEL = 1.0
CELLS = 180
# The waves: how many, their lengths, and the curvature they add up to. Water
# turns a ray by about a quarter of the surface's slope, so a curvature of four
# over the depth is focused on the floor.
WAVES = 28
SHORTEST, LONGEST = 0.35, 1.1
CURVATURE = 1.8


def waves():
    rng = random.Random(7)
    out = []
    for i in range(WAVES):
        length = SHORTEST * (LONGEST / SHORTEST) ** ((i + rng.random()) / WAVES)
        k = 2 * math.pi / length
        angle = rng.random() * 2 * math.pi
        # The same share of the curvature, a k^2 / sqrt(2), from each.
        amplitude = CURVATURE * math.sqrt(2 / WAVES) / (k * k)
        out.append((k * math.cos(angle), k * math.sin(angle), amplitude,
                    rng.random() * 2 * math.pi))
    return out


def main():
    field = waves()
    points, normals = [], []
    side = CELLS + 1
    step = 2 * HALF / CELLS
    for j in range(side):
        for i in range(side):
            x, z = -HALF + i * step, -HALF + j * step
            height = dx = dz = 0.0
            for kx, kz, amplitude, phase in field:
                angle = kx * x + kz * z + phase
                height += amplitude * math.sin(angle)
                slope = amplitude * math.cos(angle)
                dx += slope * kx
                dz += slope * kz
            points.append(Gf.Vec3f(x, LEVEL + height, z))
            normals.append(Gf.Vec3f(-dx, 1, -dz).GetNormalized())

    # Outward faces counter-clockwise. The sides share the top's edge points, so
    # the body is closed, and have normals of their own.
    faces, corners = [], []
    for j in range(CELLS):
        for i in range(CELLS):
            a = j * side + i
            quad = (a, a + side, a + side + 1, a + 1)
            faces.extend(quad)
            corners.extend(normals[k] for k in quad)
    edges = [([i for i in range(side)], Gf.Vec3f(0, 0, -1)),
             ([j * side + CELLS for j in range(side)], Gf.Vec3f(1, 0, 0)),
             ([CELLS * side + CELLS - i for i in range(side)], Gf.Vec3f(0, 0, 1)),
             ([(CELLS - j) * side for j in range(side)], Gf.Vec3f(-1, 0, 0))]
    below = {}
    for edge, _ in edges:
        for index in edge:
            if index not in below:
                below[index] = len(points)
                points.append(Gf.Vec3f(points[index][0], BOTTOM, points[index][2]))
    for edge, normal in edges:
        for a, b in zip(edge, edge[1:]):
            faces.extend((a, b, below[b], below[a]))
            corners.extend([normal] * 4)
    counts = [4] * (len(faces) // 4)
    rim = [below[index] for edge, _ in edges for index in edge[:-1]]
    faces.extend(rim)
    counts.append(len(rim))
    corners.extend([Gf.Vec3f(0, -1, 0)] * len(rim))

    # Closed, and wound one way: every edge is used once in each direction.
    used, at = set(), 0
    for count in counts:
        loop = faces[at:at + count]
        at += count
        for a, b in zip(loop, loop[1:] + loop[:1]):
            assert (a, b) not in used, "an edge is used twice the same way"
            used.add((a, b))
    assert all((b, a) in used for a, b in used), "the water is not closed"

    stage = Usd.Stage.CreateNew(str(OUTPUT))
    UsdGeom.SetStageMetersPerUnit(stage, 1)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    mesh = UsdGeom.Mesh.Define(stage, "/Water")
    stage.SetDefaultPrim(mesh.GetPrim())
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    mesh.CreatePointsAttr(Vt.Vec3fArray(points))
    mesh.CreateFaceVertexCountsAttr(Vt.IntArray(counts))
    mesh.CreateFaceVertexIndicesAttr(Vt.IntArray(faces))
    mesh.CreateNormalsAttr(Vt.Vec3fArray(corners))
    mesh.SetNormalsInterpolation(UsdGeom.Tokens.faceVarying)
    mesh.CreateExtentAttr(UsdGeom.PointBased.ComputeExtent(mesh.GetPointsAttr().Get()))
    stage.Save()
    heights = [p[1] for p in points[:side * side]]
    print(f"{OUTPUT}: {len(points)} points, surface from {min(heights):.3f} to "
          f"{max(heights):.3f}")


if __name__ == "__main__":
    main()
