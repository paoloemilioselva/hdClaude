"""Geometry for the terrarium: noise, meshes, limbs that blend, leaves.

Numpy alone, because that is all the OpenUSD environment is sure to have.
Lengths are centimetres and Y is up. Everything takes its random numbers from a
seed, so a generated asset is the same file every time.
"""

import numpy as np

# --- Noise ---------------------------------------------------------------------


def _hash(x, y, z, seed):
    h = (x.astype(np.uint32) * np.uint32(73856093)
         ^ y.astype(np.uint32) * np.uint32(19349663)
         ^ z.astype(np.uint32) * np.uint32(83492791)
         ^ np.uint32((seed * 2654435761) & 0xFFFFFFFF))
    h ^= h >> np.uint32(16)
    h *= np.uint32(2246822519)
    h ^= h >> np.uint32(13)
    h *= np.uint32(3266489917)
    h ^= h >> np.uint32(16)
    return h


def _unit(h):
    return (h >> np.uint32(8)).astype(np.float32) * np.float32(1.0 / 16777216.0)


_GRADIENTS = np.array(
    [[1, 1, 0], [-1, 1, 0], [1, -1, 0], [-1, -1, 0], [1, 0, 1], [-1, 0, 1],
     [1, 0, -1], [-1, 0, -1], [0, 1, 1], [0, -1, 1], [0, 1, -1], [0, -1, -1],
     [1, 1, 0], [-1, 1, 0], [0, -1, 1], [0, -1, -1]], np.float32)


def perlin(p, seed=0):
    """Gradient noise at the points `p` (n, 3), about -1 to 1."""
    p = np.asarray(p, np.float32)
    cell = np.floor(p).astype(np.int32)
    f = p - cell
    u = f * f * f * (f * (f * 6 - 15) + 10)
    total = np.zeros(len(p), np.float32)
    for corner in range(8):
        o = np.array([corner & 1, corner >> 1 & 1, corner >> 2 & 1], np.int32)
        g = _GRADIENTS[_hash(cell[:, 0] + o[0], cell[:, 1] + o[1],
                             cell[:, 2] + o[2], seed) & np.uint32(15)]
        w = np.prod(np.where(o == 1, u, 1 - u), axis=1)
        total += w * np.einsum("ij,ij->i", g, f - o)
    return total


def fbm(p, octaves=4, seed=0, gain=0.5, lacunarity=2.03):
    p = np.asarray(p, np.float32)
    total, amplitude, norm = np.zeros(len(p), np.float32), 1.0, 0.0
    for i in range(octaves):
        total += amplitude * perlin(p + 17.3 * i, seed + i)
        norm += amplitude
        amplitude *= gain
        p = p * lacunarity
    return total / norm


def ridged(p, octaves=4, seed=0, gain=0.55):
    """0 to 1, with sharp crests: bark, cracks, veins of rock."""
    p = np.asarray(p, np.float32)
    total, amplitude, norm = np.zeros(len(p), np.float32), 1.0, 0.0
    for i in range(octaves):
        total += amplitude * (1 - np.abs(perlin(p + 31.7 * i, seed + i)) * 1.7)
        norm += amplitude
        amplitude *= gain
        p = p * 2.07
    return np.clip(total / norm, 0, 1)


def worley(p, seed=0):
    """Distances to the nearest and second nearest feature point."""
    p = np.asarray(p, np.float32)
    cell = np.floor(p).astype(np.int32)
    first = np.full(len(p), 9.0, np.float32)
    second = first.copy()
    for x in (-1, 0, 1):
        for y in (-1, 0, 1):
            for z in (-1, 0, 1):
                c = cell + np.array([x, y, z], np.int32)
                h = _hash(c[:, 0], c[:, 1], c[:, 2], seed)
                at = np.stack([_unit(h), _unit(_hash(c[:, 0], c[:, 1], c[:, 2], seed + 101)),
                               _unit(_hash(c[:, 0], c[:, 1], c[:, 2], seed + 202))], 1)
                d = np.linalg.norm(c + at - p, axis=1)
                nearer = d < first
                second = np.where(nearer, first, np.minimum(second, d))
                first = np.where(nearer, d, first)
    return first, second


def smoothstep(low, high, x):
    t = np.clip((np.asarray(x, np.float32) - low) / (high - low), 0, 1)
    return t * t * (3 - 2 * t)


# --- Meshes --------------------------------------------------------------------


class Mesh:
    """Points, faces of three or four, and a `st` for each point.

    `st` is a texture coordinate where the material has a texture, and otherwise
    two numbers painted on the points for the material to read: the renderer
    hands materials no other varying primvar.
    """

    def __init__(self, points, quads=None, triangles=None, st=None):
        self.points = np.asarray(points, np.float32).reshape(-1, 3)
        self.quads = np.asarray([] if quads is None else quads, np.int64).reshape(-1, 4)
        self.triangles = np.asarray([] if triangles is None else triangles,
                                    np.int64).reshape(-1, 3)
        self.st = (np.zeros((len(self.points), 2), np.float32) if st is None
                   else np.asarray(st, np.float32).reshape(-1, 2))

    def faces(self):
        """Every face as triangles."""
        return np.concatenate([self.quads[:, [0, 1, 2]], self.quads[:, [0, 2, 3]],
                               self.triangles])

    def normals(self):
        f = self.faces()
        a, b, c = (self.points[f[:, i]].astype(np.float64) for i in range(3))
        n = np.cross(b - a, c - a)
        out = np.zeros((len(self.points), 3))
        for i in range(3):
            for axis in range(3):
                out[:, axis] += np.bincount(f[:, i], n[:, axis], len(self.points))
        length = np.linalg.norm(out, axis=1, keepdims=True)
        return np.where(length > 1e-20, out / np.maximum(length, 1e-20),
                        [0, 1, 0]).astype(np.float32)

    def displaced(self, amount):
        return Mesh(self.points + self.normals() * np.asarray(amount)[:, None],
                    self.quads, self.triangles, self.st)

    def moved(self, matrix=None, offset=(0, 0, 0)):
        p = self.points if matrix is None else self.points @ np.asarray(matrix, np.float32).T
        return Mesh(p + np.asarray(offset, np.float32), self.quads, self.triangles, self.st)


def merge(meshes):
    base, points, quads, triangles, st = 0, [], [], [], []
    for m in meshes:
        points.append(m.points)
        quads.append(m.quads + base)
        triangles.append(m.triangles + base)
        st.append(m.st)
        base += len(m.points)
    return Mesh(np.concatenate(points), np.concatenate(quads),
                np.concatenate(triangles), np.concatenate(st))


def grid_quads(rows, columns, wrap=False):
    """Faces of a rows x columns grid of points, counter-clockwise when the
    column direction crossed with the row direction points at the viewer."""
    r = np.arange(rows - 1)[:, None]
    c = np.arange(columns if wrap else columns - 1)[None, :]
    n = (c + 1) % columns
    return np.stack([r * columns + c, r * columns + n, (r + 1) * columns + n,
                     (r + 1) * columns + c], -1).reshape(-1, 4)


def rotation(axis, angle):
    axis = np.asarray(axis, float) / np.linalg.norm(axis)
    x, y, z = axis
    c, s = np.cos(angle), np.sin(angle)
    return np.array([[c + x * x * (1 - c), x * y * (1 - c) - z * s, x * z * (1 - c) + y * s],
                     [y * x * (1 - c) + z * s, c + y * y * (1 - c), y * z * (1 - c) - x * s],
                     [z * x * (1 - c) - y * s, z * y * (1 - c) + x * s, c + z * z * (1 - c)]])


def spline(points, count):
    """A smooth line through `points` (any number of columns), evenly spaced."""
    p = np.asarray(points, float)
    q = np.concatenate([[2 * p[0] - p[1]], p, [2 * p[-1] - p[-2]]])
    t = np.linspace(0, len(p) - 1, max(count * 8, 64))
    i = np.minimum(t.astype(int), len(p) - 2)
    f = (t - i)[:, None]
    a, b, c, d = q[i], q[i + 1], q[i + 2], q[i + 3]
    dense = 0.5 * (2 * b + (c - a) * f + (2 * a - 5 * b + 4 * c - d) * f ** 2
                   + (3 * b - a - 3 * c + d) * f ** 3)
    length = np.concatenate([[0], np.cumsum(np.linalg.norm(np.diff(dense[:, :3], axis=0), axis=1))])
    at = np.linspace(0, length[-1], count)
    return np.stack([np.interp(at, length, dense[:, k]) for k in range(dense.shape[1])], 1)


def frames(path):
    """Tangents, and two normals carried along the path without twisting."""
    path = np.asarray(path, float)
    t = np.gradient(path, axis=0)
    t /= np.maximum(np.linalg.norm(t, axis=1, keepdims=True), 1e-12)
    n = np.zeros_like(t)
    start = np.array([1.0, 0, 0]) if abs(t[0][0]) < 0.8 else np.array([0, 0, 1.0])
    n[0] = np.cross(t[0], start)
    n[0] /= np.linalg.norm(n[0])
    for i in range(1, len(path)):
        v = n[i - 1] - t[i] * np.dot(n[i - 1], t[i])
        n[i] = v / max(np.linalg.norm(v), 1e-12)
    return t, n, np.cross(t, n)


def tube(path, radii, sides=12, ellipse=1.0, st=None):
    """A closed tube along `path`, its ends rounded off."""
    path = np.asarray(path, float)
    radii = np.broadcast_to(np.asarray(radii, float), len(path)).copy()
    _, n, b = frames(path)
    a = np.arange(sides) * 2 * np.pi / sides
    ring = (np.cos(a)[None, :, None] * n[:, None] + np.sin(a)[None, :, None] * b[:, None] * ellipse)
    p = path[:, None] + ring * radii[:, None, None]
    count = len(path)
    points = np.concatenate([p.reshape(-1, 3), [path[0], path[-1]]])
    quads = grid_quads(count, sides, True)
    j = np.arange(sides)
    first = np.stack([np.full(sides, count * sides), (j + 1) % sides, j], 1)
    last = np.stack([np.full(sides, count * sides + 1), (count - 1) * sides + j,
                     (count - 1) * sides + (j + 1) % sides], 1)
    if st is None:
        along = np.repeat(np.linspace(0, 1, count), sides)
        st = np.stack([np.tile(j / sides, count), along], 1)
        st = np.concatenate([st, [[0.5, 0], [0.5, 1]]])
    else:
        st = np.tile(np.asarray(st, float), (len(points), 1))
    return Mesh(points, quads, np.concatenate([first, last]), st)


def lathe(profile, sides=96, st=None):
    """A solid of revolution about Y from (radius, height), going up the outside."""
    profile = np.asarray(profile, float)
    a = np.arange(sides) * 2 * np.pi / sides
    p = np.stack([profile[:, :1] * np.cos(a), np.broadcast_to(profile[:, 1:2], (len(profile), sides)),
                  -profile[:, :1] * np.sin(a)], -1)
    mesh = Mesh(p.reshape(-1, 3), grid_quads(len(profile), sides, True))
    along = np.repeat(np.linspace(0, 1, len(profile)), sides)
    mesh.st = np.stack([np.tile(np.arange(sides) / sides, len(profile)), along], 1).astype(np.float32)
    return mesh


def sphere(level):
    """A cube blown up to a unit sphere: even quads, no poles."""
    n = level + 1
    a = np.tan(np.linspace(-np.pi / 4, np.pi / 4, n))
    u, v = np.meshgrid(a, a)
    one = np.ones_like(u)
    sides = [(u, v, one), (-u, v, -one), (one, v, -u), (-one, v, u), (u, one, -v), (u, -one, v)]
    p = np.concatenate([np.stack(s, -1).reshape(-1, 3) for s in sides])
    p /= np.linalg.norm(p, axis=1, keepdims=True)
    q = np.concatenate([grid_quads(n, n) + i * n * n for i in range(6)])
    # The sides meet point for point, so points in the same place are one.
    key = np.round(p * 1e5).astype(np.int64)
    _, first, inverse = np.unique(key, axis=0, return_index=True, return_inverse=True)
    return Mesh(p[first], inverse.reshape(-1)[q])


def box(low, high, bevel=0.0):
    """A closed box, its twelve edges ground off by `bevel`, with flat faces.

    Points are not shared between faces, so its normals are flat."""
    low, high = np.asarray(low, float), np.asarray(high, float)
    centre, half = (low + high) / 2, (high - low) / 2
    inner = half - bevel
    points, quads, triangles = [], [], []

    def face(corners, out):
        corners = np.asarray(corners, float)
        n = np.cross(corners[1] - corners[0], corners[2] - corners[0])
        if np.dot(n, out) < 0:
            corners = corners[::-1]
        base = sum(len(q) for q in points)
        points.append(corners)
        (quads if len(corners) == 4 else triangles).append(np.arange(len(corners)) + base)

    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        for side in (-1, 1):
            c = np.zeros((4, 3))
            c[:, axis] = side * half[axis]
            c[:, u] = np.array([-1, 1, 1, -1]) * inner[u]
            c[:, v] = np.array([-1, -1, 1, 1]) * inner[v]
            out = np.zeros(3)
            out[axis] = side
            face(c, out)
        if bevel > 0:
            for su in (-1, 1):
                for sv in (-1, 1):
                    c = np.zeros((4, 3))
                    c[:, axis] = np.array([-1, 1, 1, -1]) * inner[axis]
                    c[:2, u], c[:2, v] = su * half[u], sv * inner[v]
                    c[2:, u], c[2:, v] = su * inner[u], sv * half[v]
                    out = np.zeros(3)
                    out[u], out[v] = su, sv
                    face(c, out)
    if bevel > 0:
        for s in np.array(np.meshgrid([-1, 1], [-1, 1], [-1, 1])).reshape(3, -1).T:
            c = np.array([[half[0], inner[1], inner[2]], [inner[0], half[1], inner[2]],
                          [inner[0], inner[1], half[2]]]) * s
            face(c, s)
    return Mesh(np.concatenate(points) + centre, quads, triangles)


# --- Limbs: wood whose branches grow out of each other -------------------------


class Limb:
    """A strand of wood: a path with a radius at each point."""

    def __init__(self, path, radii, bark=1.0):
        self.path = np.asarray(path, np.float32)
        self.radii = np.broadcast_to(np.asarray(radii, np.float32), len(path)).copy()
        self.along = np.concatenate(
            [[0], np.cumsum(np.linalg.norm(np.diff(self.path, axis=0), axis=1))]).astype(np.float32)
        _, n, b = frames(path)
        self.n, self.b = n.astype(np.float32), b.astype(np.float32)
        self.bark = bark


def _near(limb, p):
    """For each point: distance to the limb's surface, its radius there, and the
    point's place in the limb's own frame (across, across, along)."""
    a, b = limb.path[:-1], limb.path[1:]
    ab = b - a
    t = np.einsum("nsk,sk->ns", p[:, None] - a[None], ab) / np.maximum(
        np.einsum("sk,sk->s", ab, ab), 1e-12)
    t = np.clip(t, 0, 1)
    offset = p[:, None] - (a[None] + t[..., None] * ab[None])
    r = limb.radii[:-1] + t * np.diff(limb.radii)
    d = np.sqrt(np.einsum("nsk,nsk->ns", offset, offset)) - r
    s = np.argmin(d, axis=1)
    k = np.arange(len(p))
    t, offset = t[k, s], offset[k, s]
    n = limb.n[s] + (limb.n[s + 1] - limb.n[s]) * t[:, None]
    c = limb.b[s] + (limb.b[s + 1] - limb.b[s]) * t[:, None]
    along = limb.along[s] + t * (limb.along[s + 1] - limb.along[s])
    return d[k, s], r[k, s], np.stack([np.einsum("ij,ij->i", offset, n),
                                       np.einsum("ij,ij->i", offset, c), along], 1)


def grow(limbs, voxel, bark, blend=0.35, margin=0.5, extra=None):
    """The skin of a set of limbs, as one mesh.

    A signed distance to every limb is blended where they meet and pushed in and
    out by `bark(q, radius, limb index)`, which returns a height in centimetres
    and a number to paint; the surface is where the sum is zero. `st` is that
    height over its own range, and the painted number.
    """
    low = np.min([l.path.min(0) - l.radii.max() for l in limbs], 0) - margin - 2 * voxel
    high = np.max([l.path.max(0) + l.radii.max() for l in limbs], 0) + margin + 2 * voxel
    B = 12
    blocks = np.ceil((high - low) / (voxel * B)).astype(int)
    shape = blocks * B
    field = np.full(shape, 9.0, np.float32)
    height = np.zeros(shape, np.float32)
    paint = np.zeros(shape, np.float32)
    # Which limbs reach which blocks.
    centres = (np.stack(np.meshgrid(*[np.arange(n) for n in blocks], indexing="ij"), -1)
               .reshape(-1, 3) + 0.5) * B * voxel + low
    reach = 0.5 * np.sqrt(3) * B * voxel + margin
    touching = {}
    for index, limb in enumerate(limbs):
        for start in range(0, len(centres), 20000):
            d, _, _ = _near(limb, centres[start:start + 20000].astype(np.float32))
            for block in np.nonzero(d < reach)[0] + start:
                touching.setdefault(int(block), []).append(index)
    local = np.stack(np.meshgrid(*[np.arange(B)] * 3, indexing="ij"), -1).reshape(-1, 3)
    for block, indices in touching.items():
        at = np.array(np.unravel_index(block, blocks)) * B
        p = ((local + at) * voxel + low).astype(np.float32)
        found = [_near(limbs[i], p) for i in indices]
        d = np.stack([f[0] for f in found])
        r = np.stack([f[1] for f in found])
        # As wide a fillet as the thinner of the two limbs is thick.
        k = np.maximum(blend * r.min(0), 0.3 * voxel)
        w = np.exp(-np.clip((d - d.min(0)) / k, 0, 40))
        total = w.sum(0)
        value = d.min(0) - k * np.log(total) * 0.9
        w /= total
        near = np.abs(value) < margin
        h = np.zeros(len(p), np.float32)
        c = np.zeros(len(p), np.float32)
        if near.any():
            for j, i in enumerate(indices):
                use = near & (w[j] > 0.03)
                if use.any():
                    hh, cc = bark(found[j][2][use] + np.array([0, 0, 13.7 * i], np.float32),
                                  r[j][use], i)
                    h[use] += w[j][use] * hh * limbs[i].bark
                    c[use] += w[j][use] * cc
        s = tuple(slice(o, o + B) for o in at)
        field[s] = (value - h).reshape(B, B, B)
        height[s] = h.reshape(B, B, B)
        paint[s] = c.reshape(B, B, B)
    if extra is not None:
        field = extra(field, low, voxel)
    points, quads = surface_nets(field)
    i = np.clip(np.round(points).astype(int), 0, np.array(shape) - 1)
    h = height[i[:, 0], i[:, 1], i[:, 2]]
    lo, hi = np.percentile(h, [2, 98])
    st = np.stack([np.clip((h - lo) / max(hi - lo, 1e-6), 0, 1),
                   paint[i[:, 0], i[:, 1], i[:, 2]]], 1)
    return Mesh(points * voxel + low, quads, None, st)


def surface_nets(field):
    """The zero surface of a grid, one point a cell and one face an edge."""
    inside = field < 0
    count = np.zeros(np.array(field.shape) - 1, np.uint8)
    n = [s - 1 for s in field.shape]
    for c in range(8):
        x, y, z = c & 1, c >> 1 & 1, c >> 2 & 1
        count += inside[x:x + n[0], y:y + n[1], z:z + n[2]]
    cells = np.argwhere((count > 0) & (count < 8))
    index = np.full(count.shape, -1, np.int64)
    index[cells[:, 0], cells[:, 1], cells[:, 2]] = np.arange(len(cells))
    total = np.zeros((len(cells), 3), np.float64)
    crossings = np.zeros(len(cells))
    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        for a in (0, 1):
            for b in (0, 1):
                o = np.zeros(3, int)
                o[u], o[v] = a, b
                e = o.copy()
                e[axis] = 1
                f0 = field[tuple((cells + o).T)]
                f1 = field[tuple((cells + e).T)]
                cross = (f0 < 0) != (f1 < 0)
                t = np.where(cross, f0 / np.where(cross, f0 - f1, 1), 0)
                p = np.tile(o.astype(float), (len(cells), 1))
                p[:, axis] = t
                total += p * cross[:, None]
                crossings += cross
    points = cells + total / crossings[:, None]
    quads = []
    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        first = [slice(1, -1)] * 3
        first[axis] = slice(0, -1)
        second = list(first)
        second[axis] = slice(1, None)
        s0, s1 = inside[tuple(first)], inside[tuple(second)]
        edges = np.argwhere(s0 != s1)
        out = s0[tuple(edges.T)]
        base = edges + 1
        base[:, axis] -= 1
        ring = []
        for a, b in ((0, 0), (1, 0), (1, 1), (0, 1)):
            c = base.copy()
            c[:, u] -= a
            c[:, v] -= b
            ring.append(index[tuple(c.T)])
        q = np.stack(ring, 1)
        q[~out] = q[~out][:, ::-1]
        quads.append(q)
    return points, np.concatenate(quads)


# --- Leaves --------------------------------------------------------------------


def outline(t, widest=0.4, base=0.6, tip=1.0):
    """Half the width along a leaf from 0 to 1, for a widest of 1.

    `base` and `tip` are how blunt each end is: 0.5 is round, 1 a straight
    taper, more a drawn-out point."""
    t = np.clip(np.asarray(t, float), 0, 1)
    return np.where(t < widest,
                    np.clip(np.sin(0.5 * np.pi * np.minimum(t, widest) / widest), 0, 1) ** base,
                    np.clip(np.cos(0.5 * np.pi * (np.maximum(t, widest) - widest) / (1 - widest)),
                            0, 1) ** tip)


def leaf(length, width, rows=90, columns=40, widest=0.4, base=0.6, tip=1.2,
         thickness=0.05, midrib=0.12, veins=9, slope=0.9, relief=0.05, quilt=0.05,
         fold=0.25, bend=0.8, start=0.6, twist=0.0, wave=0.05, waves=3.0, seed=0,
         closed=True, stalk=0.0, stalk_radius=0.1, grow_curve=1.5):
    """A leaf from the origin, along +Z and up, its upper side up.

    `start` is the angle it leaves at above the horizon and `bend` how far it
    curls down by its tip, in radians. Side veins stand out underneath
    (`relief`) and the blade bulges up between them (`quilt`). `st` is across and
    along the blade, which is what the leaf textures are drawn in. Closed, it is
    a solid with an inside for light to scatter in; otherwise a sheet.
    """
    rng = np.random.default_rng(seed)
    t = np.linspace(0, 1, rows)
    s = np.sin(np.linspace(-0.5 * np.pi, 0.5 * np.pi, columns))
    angle = start - bend * t ** grow_curve
    step = length / (rows - 1)
    z = np.concatenate([[0], np.cumsum(np.cos(angle[:-1]) * step)])
    y = np.concatenate([[0], np.cumsum(np.sin(angle[:-1]) * step)])
    half = np.maximum(outline(t, widest, base, tip) * width / 2, 0.004 * width)
    T, S = np.meshgrid(t, s, indexing="ij")
    H = half[:, None]
    # The blade's own frame at each step along it, turned by the twist.
    turn = twist * t
    up = np.stack([np.zeros(rows), np.cos(angle), -np.sin(angle)], 1)
    side = np.tile([1.0, 0, 0], (rows, 1))
    across = side * np.cos(turn)[:, None] + up * np.sin(turn)[:, None]
    normal = up * np.cos(turn)[:, None] - side * np.sin(turn)[:, None]
    lift = np.abs(S) * H * np.sin(fold) - (np.abs(S) ** 2) * H * np.sin(fold) * 0.45
    phase = rng.uniform(0, 6.28, 4)
    edge = np.abs(S) ** 2.2
    lift += wave * width * edge * (np.sin(6.283 * waves * T + phase[0] + (S > 0) * phase[1])
                                   + 0.5 * np.sin(6.283 * waves * 2.3 * T + phase[2]))
    v = vein_pattern(S, T, veins, slope, width / length)
    lift += quilt * width * 0.12 * (1 - np.exp(-(v[1] / 0.25) ** 2)) * (1 - np.abs(S) ** 6)
    flat = np.cos(fold) + (1 - np.cos(fold)) * np.abs(S)
    middle = (np.stack([np.zeros(rows), y, z], 1)[:, None]
              + across[:, None] * (S * H * flat)[..., None] + normal[:, None] * lift[..., None])
    st = np.stack([0.5 + 0.5 * S, T], -1).reshape(-1, 2)
    if not closed:
        return Mesh(middle.reshape(-1, 3), grid_quads(rows, columns)[:, ::-1], None, st)
    taper = np.sqrt(np.maximum(1 - S ** 8, 0)) * smoothstep(0, 0.02, T) ** 0.5
    body = thickness * (0.25 + 0.75 * taper)
    rib = midrib * (1 - 0.8 * T) * np.exp(-(S * H / (0.5 * midrib)) ** 2)
    side_rib = relief * width * 0.1 * np.exp(-(v[1] / 0.09) ** 2) * (1 - np.abs(S) ** 3) * (1 - 0.6 * T)
    top = middle + normal[:, None] * (0.5 * body - 0.25 * rib - 0.3 * side_rib)[..., None]
    under = middle - normal[:, None] * (0.5 * body + rib + side_rib)[..., None]
    n = rows * columns
    q = grid_quads(rows, columns)[:, ::-1]
    rim = np.concatenate([np.arange(columns), np.arange(1, rows) * columns + columns - 1,
                          (rows - 1) * columns + np.arange(columns - 2, -1, -1),
                          np.arange(rows - 2, 0, -1) * columns])
    following = np.roll(rim, -1)
    wall = np.stack([rim, following, following + n, rim + n], 1)
    mesh = Mesh(np.concatenate([top.reshape(-1, 3), under.reshape(-1, 3)]),
                np.concatenate([q, q[:, ::-1] + n, wall]), None, np.concatenate([st, st]))
    return mesh


def vein_pattern(s, t, veins, slope, aspect):
    """How far (0 to 1) a point of a blade is from the midrib and from the
    nearest side vein, for veins that leave the midrib and curve to the tip."""
    a = np.abs(s)
    along = t - slope * a * aspect * (0.55 + 0.45 * a)
    phase = along * (veins + 1) + np.where(s > 0, 0.18, 0.0)
    nearest = np.abs(phase - np.round(phase)) * 2
    return a, nearest


def turned(mesh, heading=0.0, pitch=0.0, roll=0.0, scale=1.0, offset=(0, 0, 0)):
    m = rotation([0, 1, 0], heading) @ rotation([1, 0, 0], pitch) @ rotation([0, 0, 1], roll)
    return mesh.moved(m * scale, offset)
