#!/usr/bin/env python3
"""Write gallery/terrarium: a planted glass tank, half of it under water.

    python scripts/generate_terrarium.py [--only NAME ...] [--layout] [--check]

Runs in the OpenUSD environment (setup_usd_env), with numpy and Pillow. All of it
is made here, from seeds, so there is nothing third-party in it and it comes out
the same every time:

    gallery/terrarium/textures/*.jpg          the leaves' pictures
    gallery/terrarium/assets/looks/*.usda     one material each
    gallery/terrarium/assets/geometry/*.usdc  one asset's meshes each
    gallery/terrarium/assets/*.usda           the assets: meshes, bound to looks
    gallery/terrarium/library.usda            every asset as a class, /_class_/<asset>
    gallery/terrarium/layout.usdc             where things stand, all of it
                                              inheriting from those classes

`gallery/terrarium.usda` is written by hand: it puts the last two together with
the lamp's light and the cameras. `--only` rebuilds the named assets, `--layout`
the library and the layout alone, and `--check` proves the solids closed and the
right way out without writing anything.
"""

import argparse
import multiprocessing
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "terrarium"))

import numpy as np  # noqa: E402
from pxr import Gf, Kind, Sdf, Usd, UsdGeom, UsdShade, Vt  # noqa: E402

import assets as a  # noqa: E402
import looks  # noqa: E402
import shapes as g  # noqa: E402

ROOT = os.path.normpath(os.path.join(HERE, "..", "gallery", "terrarium"))
ASSETS = os.path.join(ROOT, "assets")
CLASSES = Sdf.Path("/_class_")


# --- Files ---------------------------------------------------------------------


def new_stage(path, root, kind=UsdGeom.Xform):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    layer = Sdf.Layer.FindOrOpen(path) if os.path.exists(path) else None
    if layer:
        layer.Clear()
    else:
        layer = Sdf.Layer.CreateNew(path)
    stage = Usd.Stage.Open(layer)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    UsdGeom.SetStageMetersPerUnit(stage, 0.01)
    if root:
        prim = kind.Define(stage, "/" + root).GetPrim() if kind else stage.DefinePrim("/" + root)
        stage.SetDefaultPrim(prim)
    return stage


def write_mesh(stage, path, mesh, sheet):
    out = UsdGeom.Mesh.Define(stage, path)
    counts = np.concatenate([np.full(len(mesh.quads), 4), np.full(len(mesh.triangles), 3)])
    indices = np.concatenate([mesh.quads.reshape(-1), mesh.triangles.reshape(-1)])
    out.CreatePointsAttr(Vt.Vec3fArray.FromNumpy(mesh.points))
    out.CreateFaceVertexCountsAttr(Vt.IntArray.FromNumpy(counts.astype(np.int32)))
    out.CreateFaceVertexIndicesAttr(Vt.IntArray.FromNumpy(indices.astype(np.int32)))
    # No normals: the renderer makes smooth ones, which is what these are for,
    # and the files are a third smaller. An edge that is meant to be sharp has
    # its points doubled.
    out.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
    out.CreateDoubleSidedAttr(bool(sheet))
    out.CreateExtentAttr(Vt.Vec3fArray.FromNumpy(
        np.stack([mesh.points.min(0), mesh.points.max(0)]).astype(np.float32)))
    if mesh.st.any():
        UsdGeom.PrimvarsAPI(out).CreatePrimvar(
            "st", Sdf.ValueTypeNames.TexCoord2fArray, UsdGeom.Tokens.vertex).Set(
                Vt.Vec2fArray.FromNumpy(mesh.st))


def write_asset(name, parts):
    stage = new_stage(os.path.join(ASSETS, "geometry", name + ".usdc"), "geometry")
    for part, mesh, _, sheet in parts:
        write_mesh(stage, "/geometry/" + part, mesh, sheet)
    stage.Save()

    stage = new_stage(os.path.join(ASSETS, name + ".usda"), name)
    root = stage.GetDefaultPrim()
    Usd.ModelAPI(root).SetKind(Kind.Tokens.component)
    Usd.ModelAPI(root).SetAssetName(name)
    Usd.ModelAPI(root).SetAssetIdentifier(Sdf.AssetPath("./%s.usda" % name))
    geometry = stage.DefinePrim("/%s/geometry" % name)
    geometry.GetReferences().AddReference("./geometry/%s.usdc" % name)
    for look in sorted({p[2] for p in parts}):
        UsdGeom.Scope.Define(stage, "/%s/looks" % name)
        stage.DefinePrim("/%s/looks/%s" % (name, look)).GetReferences().AddReference(
            "./looks/%s.usda" % look)
    for part, _, look, _ in parts:
        prim = stage.OverridePrim("/%s/geometry/%s" % (name, part))
        UsdShade.MaterialBindingAPI.Apply(prim).Bind(
            UsdShade.Material(stage.GetPrimAtPath("/%s/looks/%s" % (name, look))))
    stage.Save()


def build(job):
    kind, name = job
    start = time.time()
    if kind == "picture":
        looks.write_picture(os.path.join(ROOT, "textures"), name)
        return job, None, time.time() - start
    if kind == "look":
        stage = new_stage(os.path.join(ASSETS, "looks", name + ".usda"), None)
        looks.write_look(stage, name)
        stage.SetDefaultPrim(stage.GetPrimAtPath("/" + name))
        stage.Save()
        return job, None, time.time() - start
    parts = a.ASSETS[name]()
    if kind == "asset":
        write_asset(name, parts)
    problems = [w for p in parts for w in check(name, *p)]
    size = sum(len(p[1].faces()) for p in parts)
    return job, (size, problems), time.time() - start


def check(name, part, mesh, look, sheet):
    """What is wrong with a mesh, as sentences."""
    where = "%s/%s" % (name, part)
    if not np.isfinite(mesh.points).all():
        yield where + " has points that are not numbers"
    if sheet or name in ("table",):
        return
    # Points doubled for a sharp edge are one place.
    key = np.round(mesh.points.astype(np.float64) * 2e4).astype(np.int64)
    _, inverse = np.unique(key, axis=0, return_inverse=True)
    f = inverse.reshape(-1)[mesh.faces()]
    f = f[(f[:, 0] != f[:, 1]) & (f[:, 1] != f[:, 2]) & (f[:, 2] != f[:, 0])]
    edges = np.concatenate([f[:, [0, 1]], f[:, [1, 2]], f[:, [2, 0]]])
    n = len(mesh.points) + 1
    there, back = np.sort(edges[:, 0] * n + edges[:, 1]), np.sort(edges[:, 1] * n + edges[:, 0])
    open_edges = len(np.setdiff1d(there, back))
    # Only what light goes into has to be closed.
    if look in ("glass", "water", "droplet", "leaf_broad", "leaf_mangrove", "leaf_round", "mushroom") and open_edges:
        yield "%s has %d open edges of %d" % (where, open_edges, len(edges))
    p = mesh.points.astype(np.float64)
    p0, p1, p2 = (p[mesh.faces()[:, i]] for i in range(3))
    volume = np.einsum("ij,ij->", p0, np.cross(p1, p2)) / 6
    if volume <= 0 and look not in ("lamp_reflector",):
        yield "%s is inside out (volume %.4g)" % (where, volume)


# --- Placing things ------------------------------------------------------------


def quaternions(heading, normal=None, pitch=None):
    """Rotations about Y by `heading`, then of Y onto `normal`; (w, x, y, z)."""
    heading = np.asarray(heading, float)
    q = np.stack([np.cos(heading / 2), 0 * heading, np.sin(heading / 2), 0 * heading], 1)
    if pitch is not None:
        p = np.asarray(pitch, float)
        q = multiply(q, np.stack([np.cos(p / 2), np.sin(p / 2), 0 * p, 0 * p], 1))
    if normal is not None:
        n = np.asarray(normal, float)
        n = n / np.linalg.norm(n, axis=1, keepdims=True)
        t = np.stack([1 + n[:, 1], n[:, 2], 0 * n[:, 0], -n[:, 0]], 1)
        t[t[:, 0] < 1e-6] = [0, 1, 0, 0]
        q = multiply(t / np.linalg.norm(t, axis=1, keepdims=True), q)
    return q


def multiply(p, q):
    w, x, y, z = p.T
    a_, b, c, d = q.T
    return np.stack([w * a_ - x * b - y * c - z * d, w * b + x * a_ + y * d - z * c,
                     w * c - x * d + y * a_ + z * b, w * d + x * c - y * b + z * a_], 1)


def ground_normal(x, z):
    e = 0.35
    return np.stack([a.ground_height(x - e, z, False) - a.ground_height(x + e, z, False),
                     np.full(len(x), 2 * e), a.ground_height(x, z - e, False) - a.ground_height(x, z + e, False)], 1)


def scatter(rng, count, weight, apart=0.0, margin=0.6, tries=30):
    """Places on the ground, about `count` of them, as thick as `weight(x, z, inland)`."""
    x = rng.uniform(-a.X + margin, a.X - margin, count * tries)
    z = rng.uniform(-a.Z + margin, a.Z - margin, count * tries)
    keep = rng.uniform(size=len(x)) < weight(x, z, a.inland(x, z))
    x, z = x[keep], z[keep]
    if apart > 0:
        chosen, cells = [], {}
        for i in range(len(x)):
            c = (int(x[i] // apart), int(z[i] // apart))
            near = [j for u in (-1, 0, 1) for v in (-1, 0, 1) for j in cells.get((c[0] + u, c[1] + v), ())]
            if all((x[i] - x[j]) ** 2 + (z[i] - z[j]) ** 2 > apart ** 2 for j in near):
                cells.setdefault(c, []).append(i)
                chosen.append(i)
                if len(chosen) == count:
                    break
        x, z = x[chosen], z[chosen]
    return x[:count], z[:count]


def on_mesh(rng, mesh, count, weight):
    """Places on a mesh, with their normals, as thick as `weight(p, n)`."""
    f = mesh.faces()
    p0, p1, p2 = (mesh.points[f[:, i]].astype(float) for i in range(3))
    cross = np.cross(p1 - p0, p2 - p0)
    area = np.linalg.norm(cross, axis=1)
    normal = cross / np.maximum(area, 1e-20)[:, None]
    chance = area * weight((p0 + p1 + p2) / 3, normal)
    pick = rng.choice(len(f), count, p=chance / chance.sum())
    u, v = rng.uniform(size=(2, count))
    flip = u + v > 1
    u, v = np.where(flip, 1 - u, u), np.where(flip, 1 - v, v)
    smooth = mesh.normals()[f[pick, 0]]
    return p0[pick] + (p1 - p0)[pick] * u[:, None] + (p2 - p0)[pick] * v[:, None], smooth


class Layout:
    def __init__(self, stage):
        self.stage, self.count, self.placed, self.points, self.wrong = stage, {}, 0, {}, []

    def cloud(self, asset):
        """Some of the asset's points."""
        if asset not in self.points:
            stage = Usd.Stage.Open(os.path.join(ASSETS, "geometry", asset + ".usdc"))
            p = np.concatenate([np.array(UsdGeom.Mesh(m).GetPointsAttr().Get())
                                for m in stage.GetDefaultPrim().GetChildren()])
            self.points[asset] = p[::max(1, len(p) // 1500)]
        return self.points[asset]

    def bounds(self, asset, heading, scale):
        p = self.cloud(asset) @ g.rotation([0, 1, 0], heading).T * scale
        return p.min(0), p.max(0)

    def outside(self, asset, positions, orientations, scales):
        """Which placements of `asset` would pass through a pane."""
        q, p = np.asarray(orientations, float), self.cloud(asset)
        out = np.zeros(len(positions), bool)
        for start in range(0, len(positions), 2000):
            s = slice(start, start + 2000)
            w, v = q[s, None, :1], q[s, None, 1:]
            local = p[None] * scales[s, None, None]
            t = 2 * np.cross(np.broadcast_to(v, local.shape), local)
            world = local + w * t + np.cross(np.broadcast_to(v, t.shape), t) + positions[s, None]
            out[s] = ((np.abs(world[..., 0]) > a.X - 0.02) | (np.abs(world[..., 2]) > a.Z - 0.02)
                      | (world[..., 1] > a.TOP)).any(1)
        return out

    def path(self, name):
        self.count[name] = self.count.get(name, 0) + 1
        return "/World/%s%03d" % (name, self.count[name])

    def one(self, asset, at=(0, 0, 0), heading=0.0, scale=1.0, tilt=None):
        """One placement: an instance of its class and nothing more."""
        if asset not in ("tank", "table", "lamp"):
            if self.outside(asset, np.array([at], float), quaternions(np.array([heading])), np.array([scale]))[0]:
                self.wrong.append("%s at %.1f, %.1f goes through the glass" % (asset, at[0], at[2]))
        prim = self.stage.DefinePrim(self.path(asset), "Xform")
        prim.GetInherits().AddInherit(CLASSES.AppendChild(asset))
        prim.SetInstanceable(True)
        x = UsdGeom.Xformable(prim)
        if any(at):
            x.AddTranslateOp().Set(Gf.Vec3d(*map(float, at)))
        if tilt is not None:
            x.AddRotateXYZOp().Set(Gf.Vec3f(float(tilt[0]), float(np.degrees(heading)), float(tilt[1])))
        elif heading:
            x.AddRotateYOp().Set(float(np.degrees(heading)))
        if scale != 1.0:
            x.AddScaleOp().Set(Gf.Vec3f(float(scale)))
        self.placed += 1

    def many(self, name, prototypes, positions, orientations, scales, indices):
        """A PointInstancer whose prototypes are the classes' heirs too."""
        positions, orientations, scales, indices = map(np.asarray, (positions, orientations, scales, indices))
        if name != "droplets":
            keep = np.ones(len(positions), bool)
            for i, asset in enumerate(prototypes):
                k = np.nonzero(indices == i)[0]
                keep[k] = ~self.outside(asset, positions[k], orientations[k], scales[k].astype(float))
            positions, orientations, scales, indices = (v[keep] for v in (positions, orientations, scales, indices))
        path = self.path(name)
        instancer = UsdGeom.PointInstancer.Define(self.stage, path)
        for asset in prototypes:
            prim = self.stage.DefinePrim("%s/prototypes/%s" % (path, asset), "Xform")
            prim.GetInherits().AddInherit(CLASSES.AppendChild(asset))
            instancer.GetPrototypesRel().AddTarget(prim.GetPath())
        scales = np.asarray(scales, np.float32)
        if scales.ndim == 1:
            scales = np.repeat(scales[:, None], 3, 1)
        q = np.asarray(orientations, np.float32)
        instancer.CreatePositionsAttr(Vt.Vec3fArray.FromNumpy(np.asarray(positions, np.float32)))
        instancer.CreateScalesAttr(Vt.Vec3fArray.FromNumpy(scales))
        # Gf stores a quaternion's real part last.
        instancer.CreateOrientationsAttr(Vt.QuathArray.FromNumpy(q[:, [1, 2, 3, 0]].astype(np.float16)))
        instancer.CreateProtoIndicesAttr(Vt.IntArray.FromNumpy(np.asarray(indices, np.int32)))
        extent = instancer.ComputeExtentAtTime(Usd.TimeCode.Default(), Usd.TimeCode.Default())
        if extent:
            instancer.CreateExtentAttr(extent)
        self.placed += len(positions)

    def strewn(self, rng, name, prototypes, x, z, scale, sink=0.0, tilt=0.0, share=None, level=None):
        """`many`, on the ground at x, z and turned with it."""
        n = len(x)
        s = np.asarray(scale if np.ndim(scale) else np.full(n, scale), float)
        y = a.ground_height(x, z) - sink * s if level is None else level
        normal = ground_normal(x, z) if level is None else np.tile([0, 1.0, 0], (n, 1))
        normal = normal / np.linalg.norm(normal, axis=1, keepdims=True) + rng.normal(size=(n, 3)) * tilt
        index = rng.choice(len(prototypes), n, p=share)
        self.many(name, prototypes, np.stack([x, y, z], 1), quaternions(rng.uniform(0, 6.28, n), normal), s, index)


def patches(x, z, size, seed):
    return g.fbm(np.stack([np.asarray(x) / size, np.asarray(z) * 0 + seed * 9.7, np.asarray(z) / size], 1), 4, seed)


def lay_out(stage, wood):
    out = Layout(stage)
    rng = np.random.default_rng(2026)
    step = g.smoothstep

    def at(x, z, sink=0.0):
        return (x, float(a.ground_height(np.array([x]), np.array([z]))[0]) - sink, z)

    # The tank, and what was cut to fit it.
    out.one("table")
    out.one("tank")
    out.one("lamp", (a.LAMP[0], a.TOP + 0.9 - 0.735, a.LAMP[1]))
    out.one("ground")
    out.one("water")
    out.one("oldTrunk")
    out.one("driftwood")
    out.one("mangrove", a.MANGROVE)

    # Plants.
    for name, x, z, heading, scale in (
            ("broadleafA", 9.5, 7.0, 0.6, 1.0), ("broadleafA", 21.0, -4.0, 2.4, 0.92),
            ("broadleafB", -9.5, -14.0, 1.0, 1.05), ("broadleafB", 17.5, 12.5, 3.9, 0.9),
            ("bladeplantA", -12.0, -16.6, 0.0, 0.95), ("bladeplantA", 27.0, -14.5, -0.95, 0.95),
            ("bladeplantB", 14.8, 4.2, 1.0, 0.9), ("bladeplantB", 2.0, -15.0, 4.0, 1.0),
            ("broadleafA", -15.5, -13.0, 5.2, 1.0), ("broadleafB", 26.0, 3.0, 4.4, 0.85),
            ("fernA", -4.5, -13.0, 2.0, 1.05),
            ("fernA", 4.6, -8.6, 0.4, 0.95), ("fernA", 25.5, 11.0, 2.7, 1.0),
            ("fernB", 14.5, -6.5, 1.4, 1.0), ("fernB", 5.8, 2.8, 5.2, 0.85), ("fernB", 21.5, 3.6, 3.0, 1.1),
            ("seedlingA", -13.0, 4.5, 0.3, 1.0), ("seedlingB", -8.0, 9.5, 1.9, 1.0),
            ("seedlingA", 2.2, 9.8, 2.9, 0.92), ("seedlingB", -19.0, -7.5, 4.4, 1.05),
            ("rockA", -12.5, 12.0, 0.4, 2.9), ("rockB", -21.0, 1.5, 2.0, 3.6), ("rockA", 5.2, 13.6, 3.4, 2.3),
            ("rockB", -25.0, 12.8, 5.0, 2.2), ("rockB", 17.0, 7.9, 1.0, 1.9), ("rockA", -20.5, -13.0, 2.2, 3.1),
            ("snailShell", -9.2, 13.4, 1.0, 0.9), ("snailShell", 1.4, 12.6, 3.6, 0.7),
            ("snailShell", -17.0, 7.4, 5.1, 0.75)):
        sink = {"rockA": 0.9, "rockB": 1.0, "snailShell": -0.25}.get(name, 0.05)
        # Moved in from the glass by as much as it would go through it.
        low, high = out.bounds(name, heading, scale)
        x = min(max(x, -a.X + 0.06 - low[0]), a.X - 0.06 - high[0])
        z = min(max(z, -a.Z + 0.06 - low[2]), a.Z - 0.06 - high[2])
        out.one(name, at(x, z, sink), heading, scale)

    # Plants that grow on the old trunk and the branch, high up.
    for name, on, count, low, high, size, apart in (
            ("bladeplantC", "oldTrunk", 3, 26, 34, 0.9, 4.0), ("fernB", "oldTrunk", 4, 19, 29, 0.75, 3.0),
            ("trailerA", "driftwood", 3, 27, 34, 0.95, 4.0), ("trailerB", "oldTrunk", 4, 22, 33, 1.0, 3.0),
            ("creeperB", "oldTrunk", 5, 17, 27, 0.8, 2.5)):
        p, n = on_mesh(rng, wood[on], 400, lambda p, n, low=low, high=high:
                       step(-0.1, 0.5, n[:, 1]) * step(-0.3, 0.3, n[:, 2]) * ((p[:, 1] > low) & (p[:, 1] < high)) + 1e-12)
        kept = []
        for i in range(len(p)):
            if len(kept) < count and all(np.linalg.norm(p[i] - p[j]) > apart for j in kept):
                heading, scale = rng.uniform(0, 6.28), size * rng.uniform(0.85, 1.1)
                pose = quaternions(np.array([heading]))
                if not out.outside(name, p[i][None], pose, np.array([scale]))[0]:
                    kept.append(i)
                    out.one(name, tuple(map(float, p[i] - n[i] * 0.1)), heading, scale)

    # The mangrove's leaves: a rosette at the end of each twig, and some below.
    _, tips = a.mangrove_limbs()
    p, q, s, k = [], [], [], []
    for tip, way in tips:
        if rng.uniform() < 0.3:
            continue
        way = way / np.linalg.norm(way)
        for i in range(rng.integers(4, 8)):
            h = i * a.GOLDEN + rng.uniform(-0.3, 0.3)
            size = rng.uniform(0.75, 1.15)
            back = 0.09 * i
            pose = quaternions(np.array([h]), way[None] * 0.9 + [[0, 0.35, 0]],
                               np.array([-(1.05 - 0.13 * i) + rng.uniform(-0.2, 0.2)]))[0]
            # The leaf's stalk starts 0.55 behind its own origin.
            w, v = pose[0], pose[1:]
            stalk = np.array([0, 0, 0.55 * size])
            stalk = stalk + 2 * np.cross(v, np.cross(v, stalk) + w * stalk)
            p.append(tip + np.array(a.MANGROVE) - way * back + stalk)
            q.append(pose)
            s.append(size)
            k.append(rng.integers(3))
    p, q, s, k = map(np.array, (p, q, s, k))
    keep = (p[:, 1] < a.TOP - 1.2) & (np.abs(p[:, 0]) < a.X - 3) & (np.abs(p[:, 2]) < a.Z - 3)
    out.many("mangroveLeaves", ["mangroveLeafA", "mangroveLeafB", "mangroveLeafC"], p[keep], q[keep], s[keep], k[keep])

    # Soil on the land, gravel along the water and under it.
    x, z = scatter(rng, 26000, lambda x, z, d: step(-0.5, 3.5, d + 5 * patches(x, z, 3, 21)))
    out.strewn(rng, "crumbs", ["crumbA", "crumbB"], x, z, 0.045 + 0.11 * rng.uniform(size=len(x)) ** 2.5, 0.2)
    stones = ["pebbleA", "pebbleB", "pebbleC", "pebbleD"]
    x, z = scatter(rng, 24000, lambda x, z, d: np.where(d < 1.5, 0.25 + 0.75 * step(-0.15, 0.25, patches(x, z, 4, 5)),
                                                       0.9 * step(6, 1, d) + 0.03), margin=0.35)
    out.strewn(rng, "gravel", stones, x, z, 0.08 + 0.2 * rng.uniform(size=len(x)) ** 2, 0.15, 0.3, [0.36, 0.3, 0.06, 0.28])
    x, z = scatter(rng, 520, lambda x, z, d: 0.16 + 0.84 * np.exp(-((d + 1.0) / 2.8) ** 2), 0.75, 1.0)
    out.strewn(rng, "pebbles", stones, x, z, 0.26 + 0.55 * rng.uniform(size=len(x)) ** 2.2, 0.22, 0.12, [0.35, 0.25, 0.15, 0.25])

    # Litter.
    x, z = scatter(rng, 420, lambda x, z, d: step(1.5, 5, d) * (0.15 + 0.85 * step(-0.1, 0.25, patches(x, z, 6, 8))), 0.55, 1.6)
    out.strewn(rng, "chips", ["chipA", "chipB", "chipC"], x, z, rng.uniform(0.45, 1.5, len(x)), -0.05, 0.22)
    x, z = scatter(rng, 62, lambda x, z, d: step(0.8, 4, d), 1.8, 2.0)
    out.strewn(rng, "deadLeaves", ["deadLeafA", "deadLeafB", "deadLeafC"], x, z, rng.uniform(0.6, 1.15, len(x)), -0.12, 0.2)
    x, z = scatter(rng, 34, lambda x, z, d: step(-1.5, -5, d) * (0.3 + step(-0.1, 0.2, patches(x, z, 7, 9))), 1.8, 2.0)
    out.strewn(rng, "sunkenLeaves", ["deadLeafA", "deadLeafB", "deadLeafC"], x, z, rng.uniform(0.5, 1.0, len(x)), -0.1, 0.15)
    x, z = scatter(rng, 14, lambda x, z, d: step(-1.5, -5, d), 1.5, 2.6)
    out.strewn(rng, "sunkenTwigs", ["twigA"], x, z, rng.uniform(0.6, 1.3, len(x)), -0.1, 0.1)
    x, z = scatter(rng, 46, lambda x, z, d: step(-1, 4, d), 1.5, 2.6)
    out.strewn(rng, "twigs", ["twigA"], x, z, rng.uniform(0.5, 1.2, len(x)), -0.1, 0.12)

    # Moss, on the ground in cushions and on whatever wood faces up.
    foot = np.array(a.MANGROVE)

    def mossy(x, z, d):
        near = np.exp(-((x - foot[0] - 3) ** 2 + (z - foot[2]) ** 2) / 45)
        return step(1.0, 3.0, d) * step(0.06, 0.2, patches(x, z, 5, 13) + 0.18 * near)
    x, z = scatter(rng, 6500, mossy, margin=0.7)
    gold = step(0.0, 0.2, patches(x, z, 4, 14)) * 0.7
    s = rng.uniform(0.75, 1.5, len(x))
    normal = ground_normal(x, z)
    normal = normal / np.linalg.norm(normal, axis=1, keepdims=True) + rng.normal(size=(len(x), 3)) * 0.15
    out.many("moss", ["mossA", "mossB"], np.stack([x, a.ground_height(x, z) - 0.02, z], 1),
             quaternions(rng.uniform(0, 6.28, len(x)), normal), s, (rng.uniform(size=len(x)) < gold).astype(int))
    for name, offset, count, low in (("oldTrunk", 0, 5200, 13), ("mangrove", foot, 2300, 13.4), ("driftwood", 0, 420, 24)):
        def upper(p, n, low=low, name=name):
            clump = g.fbm(p * 0.32 + 5, 4, 15)
            return step(-0.1 if name != "driftwood" else 0.35, 0.6, n[:, 1]) * step(0.02, 0.16, clump) * step(low, low + 1, p[:, 1]) + 1e-9
        p, n = on_mesh(rng, wood[name], count, upper)
        n = n + [0, 0.5, 0] + rng.normal(size=n.shape) * 0.2
        out.many("moss", ["mossA", "mossB"], p + offset, quaternions(rng.uniform(0, 6.28, count), n),
                 rng.uniform(0.5, 1.1, count), (rng.uniform(size=count) < 0.3).astype(int))

    # Low plants.
    x, z = scatter(rng, 260, lambda x, z, d: step(-1.8, 0.5, d) * step(-0.06, 0.15, patches(x, z, 6, 17)), 0.7, 1.0)
    out.strewn(rng, "grass", ["grassA", "grassB"], x, z, rng.uniform(0.7, 1.2, len(x)), 0.05, 0.1)
    x, z = scatter(rng, 85, lambda x, z, d: step(1.0, 3.5, d) * step(-0.12, 0.1, patches(x, z, 8, 19)), 1.6, 1.8)
    out.strewn(rng, "creepers", ["creeperA", "creeperB"], x, z, rng.uniform(0.75, 1.15, len(x)), 0.03, 0.05)

    def shelf(p, n):
        return np.exp(-((n[:, 1] - 0.45) / 0.3) ** 2) * step(0.0, 0.5, n[:, 2]) * step(17, 19, p[:, 1]) * step(30, 27, p[:, 1])
    p, n = on_mesh(rng, wood["oldTrunk"], 5, shelf)
    out.many("mushrooms", ["mushroomA"], p, quaternions(rng.uniform(0, 6.28, 5), n * 0.4 + [0, 0.8, 0]),
             rng.uniform(0.8, 1.25, 5), np.zeros(5, int))

    # In the water, and on it.
    x, z = scatter(rng, 17, lambda x, z, d: step(-5, -9, d) * step(-0.1, 0.2, patches(x, z, 7, 23) + 0.25 * step(-6, -14, z)), 2.4, 2.0, 120)
    out.strewn(rng, "eelgrass", ["eelgrassA", "eelgrassB"], x, z, rng.uniform(0.7, 1.0, len(x)), 0.05, 0.05)

    def drift(x, z, d):
        return step(-1.8, -3.0, d) * step(0.1, 0.28, patches(x, z, 5, 29) + 0.22 * step(-2, -14, z))
    x, z = scatter(rng, 380, drift, 0.42, 0.7, 60)
    out.strewn(rng, "duckweed", ["duckweedA", "duckweedB"], x, z, rng.uniform(0.7, 1.15, len(x)),
               level=a.WATER + a.ripples(x, z) + 0.012)
    x = np.array([-22.5, -24.8, -18.6, -26.0, -15.4, -21.2])
    z = np.array([-4.2, -8.0, -9.8, -12.6, -11.6, -14.6])
    out.strewn(rng, "lilies", ["lilyA", "lilyB"], x, z, rng.uniform(0.85, 1.2, 6), level=a.WATER + a.ripples(x, z) + 0.03)

    # Drops on the inside of the two panes that are looked through.
    n = 420
    front = rng.uniform(size=n) < 0.62
    u = np.where(front, rng.uniform(-a.X + 1, a.X - 1, n), rng.uniform(-a.Z + 1, a.Z - 1, n))
    v = a.WATER + 1.5 + (a.TOP - a.WATER - 3) * rng.uniform(size=n) ** 0.8
    keep = g.fbm(np.stack([u * 0.16, v * 0.16, front * 9.0], 1), 3, 31) > -0.02
    u, v, front = u[keep], v[keep], front[keep]
    n = len(u)
    gap = 0.004
    p = np.where(front[:, None], np.stack([u, v, np.full(n, a.Z - gap)], 1), np.stack([np.full(n, -a.X + gap), v, u], 1))
    # A drop's flat side is at its z = 0 and it stands out along +z.
    out.many("droplets", ["dropletA", "dropletB"], p, quaternions(np.where(front, np.pi, np.pi / 2)),
             0.035 + 0.13 * rng.uniform(size=n) ** 3, rng.integers(0, 2, n))
    return out


def write_library(names):
    stage = new_stage(os.path.join(ROOT, "library.usda"), None)
    stage.GetRootLayer().comment = ("Every asset of the terrarium, once, as a class. Nothing here is drawn: "
                                    "what stands in the scene inherits from it, so an opinion on a class "
                                    "reaches every one of its placements.")
    stage.CreateClassPrim(CLASSES)
    for name in names:
        stage.CreateClassPrim(CLASSES.AppendChild(name)).GetReferences().AddReference("./assets/%s.usda" % name)
    stage.Save()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--only", nargs="*", default=None)
    parser.add_argument("--layout", action="store_true")
    parser.add_argument("--check", action="store_true")
    options = parser.parse_args()
    if options.check:
        jobs = [("check", n) for n in a.ASSETS]
    elif options.layout:
        jobs = []
    elif options.only is not None:
        known = [("picture", n) for n in looks.PICTURES] + [("look", n) for n in looks.LOOKS] + [("asset", n) for n in a.ASSETS]
        jobs = [j for j in known if j[1] in options.only]
        missing = set(options.only) - {j[1] for j in jobs}
        if missing:
            parser.error("no such asset, look or picture: " + ", ".join(sorted(missing)))
    else:
        # The slow ones first, so that they do not finish alone.
        slow = ["driftwood", "mangrove", "oldTrunk", "ground"]
        jobs = ([("asset", n) for n in slow] + [("picture", n) for n in looks.PICTURES]
                + [("asset", n) for n in a.ASSETS if n not in slow] + [("look", n) for n in looks.LOOKS])
    bad = 0
    # An asset refers to its looks, so those are there before it is.
    for job in [j for j in jobs if j[0] == "look"]:
        build(job)
    jobs = [j for j in jobs if j[0] != "look"]
    if jobs:
        with multiprocessing.Pool(min(len(jobs), max(2, (os.cpu_count() or 4) // 3))) as pool:
            for (kind, name), result, seconds in pool.imap_unordered(build, jobs):
                if result:
                    print("  %-16s %8d triangles  %5.1f s" % (name, result[0], seconds), flush=True)
                    for problem in result[1]:
                        bad += 1
                        print("  WRONG: " + problem, flush=True)
                elif seconds > 5:
                    print("  %-16s %s  %5.1f s" % (name, kind, seconds), flush=True)
    if not options.check:
        write_library(a.ASSETS)
        stage = new_stage(os.path.join(ROOT, "layout.usdc"), "World")
        stage.GetRootLayer().subLayerPaths = ["./library.usda"]
        wood = {n: read_mesh(n) for n in ("oldTrunk", "mangrove", "driftwood")}
        out = lay_out(stage, wood)
        stage.GetRootLayer().subLayerPaths = []
        stage.Save()
        print("  layout: %d placements" % out.placed)
        for problem in out.wrong:
            bad += 1
            print("  WRONG: " + problem)
    return 1 if bad else 0


def read_mesh(name):
    stage = Usd.Stage.Open(os.path.join(ASSETS, "geometry", name + ".usdc"))
    mesh = UsdGeom.Mesh(stage.GetPrimAtPath("/geometry/wood"))
    return g.Mesh(np.array(mesh.GetPointsAttr().Get()), np.array(mesh.GetFaceVertexIndicesAttr().Get()).reshape(-1, 4))


if __name__ == "__main__":
    sys.exit(main())
