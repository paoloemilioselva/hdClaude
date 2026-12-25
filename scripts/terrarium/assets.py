"""The terrarium's assets, one function each.

A function returns the asset's parts as (name, mesh, look, sheet), where a sheet
is seen from both sides. Lengths are centimetres, Y is up, and an asset stands on
its own origin, but for the ones cut to fit this tank (`tank`, `water`, `ground`
and the wood), which are drawn where they stand: their materials know the water's
level, and the roots know the ground.
"""

import numpy as np

import shapes as g

# The tank's inside, the thickness of its glass, and the water.
X, Z, TOP, GLASS = 30.0, 18.0, 40.0, 0.6
WATER = 11.0
LAMP = (-2.0, 5.0)
GOLDEN = 2.399963


# --- The ground ----------------------------------------------------------------


def inland(x, z):
    """How far a place is from the shore: positive on land."""
    x, z = np.asarray(x, np.float32), np.asarray(z, np.float32)
    p = np.stack([x * 0.11, z * 0.11, np.full_like(x, 3.3)], -1).reshape(-1, 3)
    wobble = g.fbm(p, 3, 11).reshape(x.shape)
    return 0.811 * (x + 3.0) - 0.586 * z + 4.0 * wobble


def ground_height(x, z, detail=True):
    x, z = np.asarray(x, np.float32), np.asarray(z, np.float32)
    d = inland(x, z)
    table = np.array([[-34, 2.4], [-22, 2.7], [-14, 3.6], [-9, 5.4], [-5, 7.8], [-2, 9.9],
                      [0, 10.9], [1.6, 11.6], [4, 12.6], [8, 14.4], [15, 16.6], [24, 19.0],
                      [40, 21.5]])
    fine = np.linspace(-40, 45, 851)
    level = np.interp(fine, table[:, 0], table[:, 1])
    level = np.convolve(np.pad(level, 15, "edge"), np.ones(31) / 31, "valid")
    h = np.interp(d, fine, level)
    p = np.stack([x, z * 0 + 1.7, z], -1).reshape(-1, 3)
    land = g.smoothstep(-6, 5, d)
    h = h + g.fbm(p * 0.16, 4, 3).reshape(x.shape) * (0.9 + 2.2 * land)
    if detail:
        first, _ = g.worley(p * 3.2, 5)
        second, _ = g.worley(p * 7.0, 6)
        h = h + (0.5 - first.reshape(x.shape)) * 0.16 + (0.5 - second.reshape(x.shape)) * 0.06
        h = h + g.fbm(p * 1.1, 4, 8).reshape(x.shape) * 0.45 * land
    return h.astype(np.float32)


def ground():
    ex, ez, step = X - 0.14, Z - 0.14, 0.09
    xs = np.linspace(-ex, ex, int(2 * ex / step) + 1)
    zs = np.linspace(-ez, ez, int(2 * ez / step) + 1)
    x, zz = np.meshgrid(xs, zs)
    h = ground_height(x, zz)
    d = inland(x, zz)
    nx, nz = len(xs), len(zs)
    smooth = ground_height(x, zz, False)
    p = np.stack([x, h, zz], -1).reshape(-1, 3)
    patch = g.fbm(p * [0.35, 0.35, 0.35], 4, 21).reshape(x.shape)
    sand = 1 - g.smoothstep(0.2, 4.5, d + 5 * patch)
    st = np.stack([sand, np.clip(0.5 + (h - smooth) * 2.5, 0, 1)], -1).reshape(-1, 2)
    top = g.Mesh(p, g.grid_quads(nz, nx)[:, ::-1], None, st)
    # The sides, pressed against the glass: grains and gaps.
    parts, rows = [top], 130
    for along, fixed, axis, side in ((xs, zs[-1], 0, 1), (xs, zs[0], 0, -1),
                                     (zs, xs[-1], 1, 1), (zs, xs[0], 1, -1)):
        edge = {(0, 1): h[-1], (0, -1): h[0], (1, 1): h[:, -1], (1, -1): h[:, 0]}[(axis, side)]
        v = np.linspace(0, 1, rows)[:, None]
        y = 0.1 + (edge[None] - 0.1) * v
        a = np.broadcast_to(along[None], y.shape)
        q = np.stack([a, y, np.full_like(y, 9.1 * side + axis)], -1).reshape(-1, 3)
        f1, _ = g.worley(q * 2.6, 31)
        f2, _ = g.worley(q * 6.0, 32)
        dent = (f1 * 0.16 + f2 * 0.07 + 0.10 * np.clip(g.fbm(q * 0.6, 4, 33), 0, 1)).reshape(y.shape)
        dent = dent * np.minimum(1, (1 - v) * 12)
        w = fixed - side * dent
        points = np.stack([a, y, w] if axis == 0 else [w, y, a], -1).reshape(-1, 3)
        layer = g.fbm(q * [0.09, 0.8, 0.09], 4, 34).reshape(y.shape)
        dd = inland(*((a, np.full_like(a, fixed)) if axis == 0 else (np.full_like(a, fixed), a)))
        near_top = 1 - g.smoothstep(0.6, 2.4, edge[None] - y)
        s = (1 - g.smoothstep(0.2, 4.5, dd)) * np.maximum(near_top, 0.0)
        s = np.clip(s + 0.35 * g.smoothstep(0.12, 0.3, layer), 0, 1)
        quads = g.grid_quads(rows, len(along))
        out = side if axis == 0 else -side
        if out < 0:
            quads = quads[:, ::-1]
        parts.append(g.Mesh(points, quads, None,
                            np.stack([s, np.clip(1 - 3 * dent, 0, 1)], -1).reshape(-1, 2)))
    parts.append(g.box([-ex, 0.08, -ez], [ex, 0.1, ez]))
    return [("ground", g.merge(parts), "soil", False)]


# --- Water, glass and lamp -----------------------------------------------------


def ripples(x, z):
    """Rings from a drip, over a surface that is never quite still."""
    rng = np.random.default_rng(4)
    h = np.zeros_like(x)
    r = np.hypot(x + 17.0, z - 7.0)
    h += 0.055 * np.cos(2 * np.pi * r / 2.3 - 0.8) * np.exp(-r / 9.0) * np.minimum(r / 1.5, 1)
    for _ in range(22):
        length = rng.uniform(1.8, 7.5)
        heading = rng.uniform(0, 2 * np.pi)
        h += (0.0042 * length ** 0.75 * rng.uniform(0.5, 1.2)
              * np.sin(2 * np.pi / length * (x * np.cos(heading) + z * np.sin(heading))
                       + rng.uniform(0, 6.28)))
    return h


def water():
    ex, ez, floor = X - 0.07, Z - 0.07, 0.04

    def axis(e):
        # Even, with closer lines at the glass, where the water climbs it.
        count = int(2 * e / 0.13)
        near = np.array([0, 0.02, 0.05, 0.09, 0.14, 0.2, 0.28, 0.38])
        return np.concatenate([-e + near, np.linspace(-e + 0.5, e - 0.5, count), e - near[::-1]])
    xs, zs = axis(ex), axis(ez)
    x, z = np.meshgrid(xs, zs)

    def level(x, z):
        gap = np.minimum(ex - np.abs(x), ez - np.abs(z))
        return WATER + ripples(x, z) + 0.2 * np.exp(-np.maximum(gap, 0) / 0.17)
    y = level(x, z)
    nx, nz = len(xs), len(zs)
    top = g.Mesh(np.stack([x, y, z], -1), g.grid_quads(nz, nx)[:, ::-1])
    p = top.points.reshape(nz, nx, 3)
    parts = [top]
    # Walls that take their upper edge from the surface, point for point.
    for rim in (p[-1], p[0, ::-1], p[::-1, -1], p[:, 0]):
        low = rim.copy()
        low[:, 1] = floor
        parts.append(g.Mesh(np.concatenate([low, rim]), g.grid_quads(2, len(rim))))
    c = np.array([[-ex, floor, -ez], [ex, floor, -ez], [ex, floor, ez], [-ex, floor, ez]])
    # The floor is a fan from its middle to every point of the walls' lower edge.
    ring = np.concatenate([p[-1, :-1], p[::-1, -1][:-1], p[0, ::-1][:-1], p[:-1, 0]]).copy()
    ring[:, 1] = floor
    k = np.arange(len(ring))
    parts.append(g.Mesh(np.concatenate([ring, [[0, floor, 0]]]), None,
                        np.stack([(k + 1) % len(ring), k, np.full(len(ring), len(ring))], 1)))
    return [("body", g.merge(parts), "water", False)]


def plate_with_hole(low, high, y0, y1, centre, radius, count=192):
    """A flat plate with a round hole, its faces flat and its hole smooth."""
    a = np.linspace(0, 2 * np.pi, count, endpoint=False)
    for corner in np.array([[low[0], low[1]], [high[0], low[1]], [high[0], high[1]], [low[0], high[1]]]):
        t = np.arctan2(corner[1] - centre[1], corner[0] - centre[0]) % (2 * np.pi)
        a[np.argmin(np.abs((a - t + np.pi) % (2 * np.pi) - np.pi))] = t
    a = np.sort(a)
    c, s = np.cos(a), np.sin(a)
    reach = np.minimum(
        np.where(c > 0, (high[0] - centre[0]) / np.maximum(c, 1e-9), (low[0] - centre[0]) / np.minimum(c, -1e-9)),
        np.where(s > 0, (high[1] - centre[1]) / np.maximum(s, 1e-9), (low[1] - centre[1]) / np.minimum(s, -1e-9)))
    inner = np.stack([centre[0] + radius * c, centre[1] + radius * s], 1)
    outer = np.stack([centre[0] + reach * c, centre[1] + reach * s], 1)

    def ring(p, y):
        return np.stack([p[:, 0], np.full(len(p), y), p[:, 1]], 1)

    def band(first, second):
        return g.Mesh(np.concatenate([first, second]), g.grid_quads(2, len(a), True))
    parts = [band(ring(outer, y1), ring(inner, y1)), band(ring(inner, y0), ring(outer, y0)),
             band(ring(inner, y1), ring(inner, y0))]
    # The outer edge face by face, so that its four sides stay flat.
    n = len(a)
    for k in range(n):
        e = np.array([outer[k], outer[(k + 1) % n]])
        parts.append(g.Mesh(np.concatenate([ring(e, y0), ring(e, y1)]), [0, 1, 3, 2]))
    plate = g.merge(parts)
    return g.Mesh(plate.points, plate.quads[:, ::-1])


def tank():
    e, t, gap = 0.05, GLASS, 0.04
    panes = [g.box([-X - t, -t, Z], [X + t, TOP, Z + t], e),
             g.box([-X - t, -t, -Z - t], [X + t, TOP, -Z], e),
             g.box([X, -t, -Z + gap], [X + t, TOP, Z - gap], e),
             g.box([-X - t, -t, -Z + gap], [-X, TOP, Z - gap], e),
             g.box([-X + gap, -t, -Z + gap], [X - gap, 0, Z - gap], e)]
    lid = plate_with_hole((-X - 1.0, -Z - 1.0), (X + 1.0, Z + 1.0), TOP + 0.3, TOP + 0.9,
                          LAMP, 4.6)
    beads = []
    r = 0.22
    for sx in (-1, 1):
        for sz in (-1, 1):
            corner = np.array([sx * (X + 0.02), 0, sz * (Z + 0.02)])
            a, b = np.array([-sx * r, 0, 0]), np.array([0, 0, -sz * r])
            p = [corner + v + [0, y, 0] for y in (0.02, TOP - 0.05) for v in (0 * a, a, 0.42 * (a + b), b)]
            q = np.array([[0, 1, 5, 4], [1, 2, 6, 5], [2, 3, 7, 6], [3, 0, 4, 7]])
            beads.append(g.Mesh(p, q if sx * sz < 0 else q[:, ::-1],
                                [[0, 2, 1], [0, 3, 2], [4, 5, 6], [4, 6, 7]] if sx * sz < 0 else
                                [[0, 1, 2], [0, 2, 3], [4, 6, 5], [4, 7, 6]]))
    pads = [g.box([sx * (X - 3) - 1, TOP + 0.005, sz * (Z + 0.3) - 0.28],
                  [sx * (X - 3) + 1, TOP + 0.295, sz * (Z + 0.3) + 0.28], 0.04)
            for sx in (-1, 1) for sz in (-1, 1)]
    return [("panes", g.merge(panes), "glass", False), ("lid", lid, "glass", False),
            ("beads", g.merge(beads + pads), "silicone", False)]


def lamp():
    """A round lamp that rests on the lid and reaches down through its hole. The
    light itself is the scene's, at (0, 0.62, 0) in here and facing down."""
    outer = [(3.62, 0.0), (4.1, 0.0), (4.2, 0.08), (4.2, 0.72), (5.5, 0.74), (5.62, 0.84), (5.62, 1.9),
             (5.5, 2.02)]
    y = 2.02
    for _ in range(5):
        outer += [(4.3, y), (4.3, y + 0.26), (5.3, y + 0.28), (5.36, y + 0.34), (5.36, y + 0.44), (5.3, y + 0.5)]
        y += 0.5
    outer += [(2.0, y + 0.05), (1.9, y + 0.7), (0.0, y + 0.72)]
    # Points doubled where the outline turns, so that its edges stay sharp.
    def crisp(profile):
        p = np.repeat(np.asarray(profile, float), 2, axis=0)[1:-1]
        parts = [g.lathe(p[i:i + 2], 128) for i in range(0, len(p), 2)]
        return g.merge(parts)
    body = crisp(outer)
    cup = crisp([(0.0, 0.74), (3.15, 0.74), (3.2, 0.7), (3.62, 0.0)])
    neck = g.tube(g.spline([[0, y + 0.6, 0], [0.4, y + 3, -1], [3, y + 6.5, -8], [6, y + 5, -18],
                            [7, -6, -26], [7, -30, -27]], 90), 0.32, 20)
    return [("body", g.merge([body, neck]), "lamp_black", False),
            ("cup", cup, "lamp_reflector", False)]


def table():
    top = -GLASS - 0.5
    return [("top", g.box([-130, top - 4, -70], [130, top, 95], 0.5), "table", False),
            ("mat", g.box([-X - 0.4, top + 0.001, -Z - 0.4], [X + 0.4, -GLASS - 0.01, Z + 0.4], 0.05),
             "foam", False)]


# --- Wood ----------------------------------------------------------------------


def _bark(scale, stretch, amount, cracks, seed):
    """A bark for shapes.grow: ridges along the limb, cut across by cracks."""
    def bark(q, radius, index):
        size = np.clip(radius / 1.0, 0.25, 2.2)
        p = q * np.array([scale, scale, scale * stretch], np.float32)
        warp = g.fbm(p * 0.5, 3, seed + 40)[:, None]
        ridge = g.ridged(p + warp * 0.8, 4, seed)
        first, second = g.worley(q * np.array([0.9, 0.9, 0.5], np.float32) * scale + warp, seed + 7)
        plate = g.smoothstep(0.0, 0.22, second - first)
        lump = g.fbm(q * np.array([0.7, 0.7, 0.35], np.float32), 3, seed + 3)
        h = amount * size * ((ridge - 0.5) + cracks * (plate - 0.8)) + 0.16 * size * lump
        return h.astype(np.float32), np.clip(0.5 + lump, 0, 1)
    return bark


MANGROVE = (-3.0, 0.0, -2.5)


def mangrove_limbs():
    """The tree's skeleton, and where its twigs end with the way each points."""
    rng = np.random.default_rng(12)
    base = np.array(MANGROVE)
    limbs, tips = [], []
    trunk = g.spline([[0.3, 15.6, 0.2], [0, 17.5, 0], [0.7, 20.3, -0.5], [-0.4, 23.2, -1.3], [0.2, 26.2, -2.2],
                      [1.6, 28.8, -2.9]], 60)
    trunk_radius = np.interp(np.linspace(0, 1, 60), [0, 0.12, 0.35, 0.8, 1], [0.8, 1.25, 1.05, 0.62, 0.3])
    limbs.append(g.Limb(trunk, trunk_radius))

    def on_trunk(f):
        return trunk[int(f * 59)], trunk_radius[int(f * 59)]

    def root(start, heading, reach, rise, radius, fork):
        out = np.array([np.cos(heading), 0, np.sin(heading)])
        side = np.array([-out[2], 0, out[0]]) * rng.uniform(-0.22, 0.22) * reach
        end = start + out * reach + side
        floor = float(ground_height(end[0] + base[0], end[2] + base[2], False))
        drop = start[1] - floor
        path = np.array([start - out * 0.25, start + out * reach * 0.2 + [0, rise, 0],
                         start + out * reach * 0.55 + side * 0.4 + [0, rise * 0.4 - drop * 0.2, 0],
                         start + out * reach * 0.85 + side * 0.8 + [0, -drop * 0.62, 0],
                         [end[0], floor, end[2]],
                         [end[0] + out[0] * 0.3, floor - 1.6, end[2] + out[2] * 0.3]])
        path = g.spline(path, 44)
        path[2:-2] += 0.10 * np.stack([g.perlin(path[2:-2] * 0.6 + 9 * k, 60 + k) for k in range(3)], 1)
        radii = radius * np.interp(np.linspace(0, 1, 44), [0, 0.1, 0.5, 1], [1.35, 1.0, 0.82, 0.62])
        limbs.append(g.Limb(path, radii))
        if fork:
            k = rng.integers(14, 24)
            root(path[k], heading + rng.choice([-1, 1]) * rng.uniform(0.6, 1.1),
                 reach * rng.uniform(0.3, 0.5), 0.15, radius * 0.66, False)
    for i in range(17):
        start, r = on_trunk(rng.uniform(0.03, 0.42) if i > 5 else rng.uniform(0.02, 0.12))
        heading = i * GOLDEN + rng.uniform(-0.3, 0.3)
        high = (start[1] - 15) / 8
        root(start + 0.3 * r * np.array([np.cos(heading), 0, np.sin(heading)]), heading,
             rng.uniform(3.2, 5.4) + 4.2 * high, rng.uniform(0.0, 0.6), rng.uniform(0.27, 0.46), i % 2 == 0)

    def branch(start, heading, pitch, length, radius, depth):
        d = np.array([np.cos(heading) * np.cos(pitch), np.sin(pitch), np.sin(heading) * np.cos(pitch)])
        side = np.array([-np.sin(heading), 0, np.cos(heading)])
        p = [start, start + d * length * 0.35 + side * rng.uniform(-0.1, 0.1) * length,
             start + d * length * 0.7 + [0, length * 0.06, 0] + side * rng.uniform(-0.16, 0.16) * length,
             start + d * length + [0, length * 0.2, 0]]
        p = g.spline(p, 26)
        p[:, 1] = np.minimum(p[:, 1], 32.0 + 0.15 * (p[:, 1] - 32.0))
        limbs.append(g.Limb(p, np.linspace(radius * 1.15, radius * 0.5, 26)))
        if depth == 0:
            tips.append((p[-1], p[-1] - p[-4]))
            return
        for k in range(depth + 1):
            at = p[int(rng.uniform(0.4, 0.92) * 25)]
            branch(at, heading + rng.choice([-1, 1]) * rng.uniform(0.4, 1.1),
                   pitch + rng.uniform(-0.25, 0.4), length * rng.uniform(0.38, 0.6), radius * 0.55, depth - 1)
        tips.append((p[-1], p[-1] - p[-4]))
    for i, f in enumerate((0.55, 0.62, 0.7, 0.77, 0.84, 0.9, 0.98)):
        start, r = on_trunk(f)
        branch(start, 2.2 + i * GOLDEN + rng.uniform(-0.2, 0.2), rng.uniform(0.2, 0.65),
               rng.uniform(5.5, 8.5) * (1.1 - 0.25 * f), r * 0.52, 2 if i < 5 else 1)
    # A few roots that hang from the branches and have not reached the ground.
    for i in range(7):
        limb = limbs[rng.integers(len(limbs) - 40, len(limbs))]
        p = limb.path[13].astype(float)
        fall = rng.uniform(3, 8)
        path = g.spline([p, p + [0.15, -fall * 0.4, 0.1], p + [0.0, -fall, rng.uniform(-0.4, 0.4)]], 20)
        limbs.append(g.Limb(path, np.linspace(0.1, 0.07, 20)))
    return limbs, tips


def mangrove():
    limbs, _ = mangrove_limbs()
    mesh = g.grow(limbs, 0.072, _bark(2.6, 0.35, 0.16, 0.5, 70), blend=0.45)
    return [("wood", mesh, "bark_mangrove", False)]


def old_trunk():
    """A thick dead trunk that leans across the back."""
    rng = np.random.default_rng(5)
    path = g.spline([[19, 13, -9], [15.5, 18.5, -11], [11, 26, -12.4], [6.5, 32.5, -13.0], [3.8, 36.6, -13.2]], 60)
    limbs = [g.Limb(path, np.interp(np.linspace(0, 1, 60), [0, 0.15, 0.6, 1], [3.3, 2.5, 2.1, 1.7]))]
    for i in range(6):
        heading = 0.4 + i * 1.05
        start = path[4 + i]
        out = np.array([np.cos(heading), 0, np.sin(heading)])
        end = start + out * rng.uniform(4, 7.5)
        end[0], end[2] = np.clip(end[0], -28, 27.4), np.clip(end[2], -15.6, 16)
        floor = float(ground_height(end[0], end[2], False))
        p = g.spline([start, start + out * 2.2 + [0, -0.8, 0], [end[0], floor + 0.25, end[2]],
                      [end[0] + out[0], floor - 1.5, end[2] + out[2]]], 34)
        limbs.append(g.Limb(p, np.linspace(1.25, 0.4, 34)))
    limbs.append(g.Limb(g.spline([path[36], path[36] + [-1.5, 1.6, 1.8], path[36] + [-2.4, 2.4, 3.6]], 16),
                        np.linspace(0.8, 0.5, 16)))
    mesh = g.grow(limbs, 0.095, _bark(1.25, 0.28, 0.62, 0.6, 90), blend=0.5, margin=0.8)
    return [("wood", mesh, "bark_old", False)]


def driftwood():
    """Pale, stripped branches that arch out of the back corner and down."""
    rng = np.random.default_rng(23)
    main = g.spline([[7, 32.5, -12], [11, 33.6, -8.5], [16.5, 31.5, -4], [20.5, 26, 0.5], [22.5, 20, 4],
                     [23.8, 13.6, 7]], 90)
    second = g.spline([[9.4, 33.2, -9.8], [10.5, 28.5, -5], [14, 25.3, 0], [19, 24.2, 3.4], [23.4, 22.6, 5.6],
                       [26.6, 21.8, 7]], 70)
    third = g.spline([[2, 24, -13], [4, 27.5, -10.5], [6, 30.5, -10], [8, 32.8, -11.2]], 40)
    limbs = [g.Limb(main, np.interp(np.linspace(0, 1, 90), [0, 0.3, 1], [1.0, 0.72, 0.36])),
             g.Limb(second, np.linspace(0.62, 0.16, 70)), g.Limb(third, np.linspace(0.35, 0.7, 40))]
    for line, count in ((main, 15), (second, 12)):
        for k in np.linspace(8, len(line) - 8, count).astype(int):
            d = rng.normal(size=3)
            along = line[k + 1] - line[k]
            along /= np.linalg.norm(along)
            d -= along * np.dot(d, along) * 0.6
            d /= np.linalg.norm(d)
            size = rng.choice([0.7, 1.0, 1.4, 4.2], p=[0.4, 0.3, 0.2, 0.1])
            end = line[k] + d * size * 1.5
            p = g.spline([line[k], line[k] + d * size * 0.7 + along * 0.2, end + along * size * 0.4], 12)
            limbs.append(g.Limb(p, np.linspace(0.24, 0.05 + 0.02 * size, 12)))
    mesh = g.grow(limbs, 0.07, _bark(2.2, 0.16, 0.13, 0.25, 110), blend=0.5)
    return [("wood", mesh, "driftwood", False)]


# --- Plants --------------------------------------------------------------------


def _on_stem(mesh, path, heading, pitch, scale=1.0, roll=0.0):
    return g.turned(mesh, heading, pitch, roll, scale, path[-1])


def broad(seed, count, size):
    """A rosette of large ribbed leaves on long stalks. Each leaf is its own."""
    rng = np.random.default_rng(seed)
    leaves, stems = [], []
    for i in range(count):
        age = i / (count - 1.0)
        heading = i * GOLDEN + rng.uniform(-0.25, 0.25)
        pitch = 1.42 - 1.0 * (1 - age) + rng.uniform(-0.1, 0.1)
        reach = size * rng.uniform(0.62, 1.0) * (0.75 + 0.35 * age)
        d = np.array([np.sin(heading) * np.cos(pitch), np.sin(pitch), np.cos(heading) * np.cos(pitch)])
        flat = np.array([np.sin(heading), 0, np.cos(heading)])
        path = g.spline([flat * 0.15, d * reach * 0.5 + flat * 0.05 * reach, d * reach * 0.95 + flat * 0.22 * reach], 22)
        stems.append(g.tube(path, np.linspace(0.24, 0.13, 22) * size / 8, 12, 0.85))
        length = size * rng.uniform(0.95, 1.25) * (0.7 + 0.35 * (1 - abs(age - 0.4)))
        blade = g.leaf(length, length * rng.uniform(0.5, 0.6), 100, 44, widest=0.38, base=0.55, tip=1.05,
                       thickness=0.045, midrib=0.17, veins=9, slope=0.9, relief=0.07,
                       quilt=rng.uniform(0.07, 0.14), fold=rng.uniform(0.25, 0.55),
                       start=rng.uniform(0.35, 0.75) * (0.6 + age), bend=rng.uniform(0.9, 1.6),
                       twist=rng.uniform(-0.45, 0.45), wave=rng.uniform(0.02, 0.05), waves=rng.uniform(1.5, 3),
                       seed=seed * 31 + i)
        leaves.append(_on_stem(blade, path, heading, 0.0))
    return [("leaves", g.merge(leaves), "leaf_broad", False), ("stems", g.merge(stems), "stem", False)]


def blades(seed, count, size, look="leaf_blade", width=0.085, lift=1.45, bend=2.0, sector=np.pi):
    """A fountain of long narrow leaves, or a fan of them that keeps to `sector`
    either side of +Z, for a plant that stands against the glass."""
    rng = np.random.default_rng(seed)
    parts = []
    for i in range(count):
        out = i / (count - 1.0)
        length = size * rng.uniform(0.6, 1.0)
        m = g.leaf(length, length * width * rng.uniform(0.8, 1.2), 64, 11, widest=0.35, base=0.35, tip=0.9,
                   fold=0.45, start=lift - 0.55 * out + rng.uniform(-0.1, 0.1), bend=bend * rng.uniform(0.5, 1.1) * (0.5 + 0.7 * out),
                   twist=rng.uniform(-0.7, 0.7), wave=0.05, waves=2.5, veins=3, quilt=0.0,
                   seed=seed * 57 + i, closed=False, grow_curve=1.7)
        heading = ((i * GOLDEN + rng.uniform(-0.3, 0.3) + np.pi) % (2 * np.pi) - np.pi) * sector / np.pi
        r = 0.35 * np.sqrt(out) * size / 16
        parts.append(g.turned(m, heading, 0, 0, 1.0, (np.sin(heading) * r, -0.1, np.cos(heading) * r)))
    return [("leaves", g.merge(parts), look, True)]


def fern(seed, fronds=9, size=9.0):
    rng = np.random.default_rng(seed)
    leaves, stems = [], []
    for i in range(fronds):
        heading = i * GOLDEN + rng.uniform(-0.3, 0.3)
        length = size * rng.uniform(0.7, 1.1)
        angle = 1.25 - 1.55 * np.linspace(0, 1, 60) ** 1.4 * rng.uniform(0.7, 1.1)
        step = length / 59
        z = np.concatenate([[0], np.cumsum(np.cos(angle[:-1]) * step)])
        y = np.concatenate([[0], np.cumsum(np.sin(angle[:-1]) * step)])
        path = np.stack([0.4 * np.sin(np.linspace(0, 2, 60) + i), y, z], 1)
        path[:, 0] -= path[0, 0]
        parts = []
        pairs = 24
        for k in range(pairs):
            t = 0.14 + 0.85 * k / (pairs - 1)
            at = path[int(t * 59)]
            reach = length * 0.21 * np.sin(np.pi * min(1, 0.12 + t * 0.95)) ** 0.8 * (1.15 - 0.55 * t) + 0.12
            for side in (-1, 1):
                m = g.leaf(reach, reach * 0.3 + 0.05, 14, 5, widest=0.25, base=0.4, tip=0.9, fold=0.2,
                           start=0.12, bend=rng.uniform(0.3, 0.8), wave=0.05, waves=4, quilt=0,
                           seed=k * 2 + side + 1, closed=False)
                m = m.moved(g.rotation([0, 1, 0], side * (1.35 - 0.5 * t)))
                m = m.moved(g.rotation([1, 0, 0], -angle[int(t * 59)]), at)
                parts.append(m)
        m = g.rotation([0, 1, 0], heading)
        leaves.append(g.merge(parts).moved(m))
        stems.append(g.tube(path, np.linspace(0.07, 0.015, 60), 7).moved(m))
    return [("leaves", g.merge(leaves), "leaf_fern", True), ("stems", g.merge(stems), "stem", False)]


def creeper(seed, stems=13, size=3.2):
    """Low ground cover with round leaves, each on its own thin stalk."""
    rng = np.random.default_rng(seed)
    leaves, stalks = [], []
    for i in range(stems):
        heading = i * GOLDEN
        r = 1.5 * np.sqrt(i / stems)
        foot = np.array([np.cos(heading) * r, -0.15, np.sin(heading) * r])
        tall = size * rng.uniform(0.45, 1.0)
        lean = rng.uniform(0.15, 0.6)
        tip = foot + [np.cos(heading) * tall * lean, tall, np.sin(heading) * tall * lean]
        path = g.spline([foot, foot + [0.1, tall * 0.5, 0.05], tip], 14)
        stalks.append(g.tube(path, np.linspace(0.05, 0.03, 14), 7))
        for k in range(rng.integers(2, 5)):
            wide = rng.uniform(0.7, 1.35)
            at = path[-1 - 3 * k] if k else path[-1]
            m = g.leaf(wide, wide * 1.02, 22, 18, widest=0.5, base=0.5, tip=0.5, thickness=0.035, midrib=0.05,
                       veins=5, slope=0.7, relief=0.04, quilt=0.25, fold=0.15, start=rng.uniform(0.1, 0.6),
                       bend=0.7, wave=0.03, seed=seed + i * 7 + k)
            leaves.append(g.turned(m, rng.uniform(0, 6.28), 0, rng.uniform(-0.2, 0.2), 1.0, at))
    return [("leaves", g.merge(leaves), "leaf_round", False), ("stems", g.merge(stalks), "stem", False)]


def trailer(seed, stems=5, size=9.0):
    """Stems that hang from a branch, with a round leaf to either side in turn."""
    rng = np.random.default_rng(seed)
    leaves, stalks = [], []
    for i in range(stems):
        heading = i * GOLDEN
        out = np.array([np.cos(heading), 0, np.sin(heading)])
        long = size * rng.uniform(0.45, 1.0)
        sway = rng.uniform(-0.6, 0.6, 3) * [1, 0, 1]
        path = g.spline([[0, -0.1, 0], out * 0.7 + [0, 0.35, 0], out * 1.35 + [0, -0.8, 0],
                         out * 1.5 + sway + [0, -0.55 * long, 0], out * 1.3 + 2 * sway + [0, -long, 0]], 60)
        stalks.append(g.tube(path, np.linspace(0.05, 0.022, 60), 7))
        count = int(long / 0.62)
        for k in range(count):
            t = (k + 0.7) / (count + 0.2)
            wide = (1.05 - 0.6 * t) * rng.uniform(0.8, 1.15)
            m = g.leaf(wide * 1.15, wide, 20, 16, widest=0.42, base=0.5, tip=0.8, thickness=0.035, midrib=0.045,
                       veins=5, slope=0.8, relief=0.035, quilt=0.2, fold=0.2, start=rng.uniform(-0.5, 0.1),
                       bend=0.8, wave=0.03, seed=seed + i * 31 + k)
            leaves.append(g.turned(m, heading + k * np.pi + rng.uniform(-0.6, 0.6), 0, rng.uniform(-0.2, 0.2), 1.0,
                                   path[int(t * 59)]))
    return [("leaves", g.merge(leaves), "leaf_round", False), ("stems", g.merge(stalks), "stem", False)]


def tuft(seed, count, size, look="grass", width=0.03):
    rng = np.random.default_rng(seed)
    parts = []
    for i in range(count):
        length = size * rng.uniform(0.5, 1.0)
        m = g.leaf(length, length * width + 0.045, 16, 3, widest=0.25, base=0.3, tip=0.8, fold=0.35,
                   start=rng.uniform(1.0, 1.5), bend=rng.uniform(0.3, 1.7), twist=rng.uniform(-0.6, 0.6),
                   wave=0, quilt=0, seed=i, closed=False)
        a, r = rng.uniform(0, 6.28), 0.35 * np.sqrt(rng.uniform())
        parts.append(g.turned(m, rng.uniform(0, 6.28), 0, 0, 1.0, (r * np.cos(a), -0.08, r * np.sin(a))))
    return [("blades", g.merge(parts), look, True)]


def moss(seed, look):
    """A cushion of stems, each set round with tiny leaves."""
    rng = np.random.default_rng(seed)
    points, quads = [], []
    base = 0
    for _ in range(70):
        a, r = rng.uniform(0, 6.28), 0.45 * np.sqrt(rng.uniform())
        foot = np.array([r * np.cos(a), -0.05, r * np.sin(a)])
        lean = np.array([np.cos(a) * r * 1.3, 1, np.sin(a) * r * 1.3]) + rng.normal(size=3) * 0.25
        lean /= np.linalg.norm(lean)
        tall = rng.uniform(0.22, 0.52) * (1.15 - r)
        for k in range(13):
            f = (k + 1) / 13
            at = foot + lean * tall * f
            h = k * GOLDEN + a
            side = np.array([np.cos(h), 0, np.sin(h)])
            out = side * (0.9 - 0.5 * f) + lean * (0.45 + 0.8 * f)
            out /= np.linalg.norm(out)
            across = np.cross(out, lean)
            across /= max(np.linalg.norm(across), 1e-6)
            size = 0.105 * (1.1 - 0.45 * f)
            points += [at, at + out * size * 0.5 + across * size * 0.17, at + out * size + lean * 0.012,
                       at + out * size * 0.5 - across * size * 0.17]
            quads.append([base, base + 1, base + 2, base + 3])
            base += 4
    return [("cushion", g.Mesh(points, quads), look, True)]


def mangrove_leaf(seed):
    rng = np.random.default_rng(seed)
    m = g.leaf(3.3, 1.5, 44, 20, widest=0.5, base=0.62, tip=0.62, thickness=0.04, midrib=0.09, veins=14,
               slope=0.35, relief=0.05, quilt=0.04, fold=rng.uniform(0.15, 0.4), start=0.15,
               bend=rng.uniform(0.3, 0.9), twist=rng.uniform(-0.3, 0.3), wave=0.02, seed=seed)
    stalk = g.tube(g.spline([[0, 0, -0.55], [0, 0.02, -0.2], [0, 0.0, 0.06]], 8), 0.05, 8)
    return [("blade", m, "leaf_mangrove", False), ("stalk", stalk, "stem", False)]


def seedling(seed, tall):
    """A mangrove's seedling: a green rod, standing where it fell, with its first leaves."""
    rng = np.random.default_rng(seed)
    path = g.spline([[0, -1.2, 0], [0.1, tall * 0.4, 0.1], [rng.uniform(-0.8, 0.8), tall, rng.uniform(-0.8, 0.8)]], 40)
    radii = np.interp(np.linspace(0, 1, 40), [0, 0.15, 0.6, 0.94, 1], [0.12, 0.27, 0.2, 0.11, 0.09])
    leaves = []
    for k in range(5):
        size = (3.1 - 0.3 * k) * rng.uniform(0.8, 1.1)
        m = g.leaf(size, size * 0.4, 40, 18, widest=0.5, base=0.6, tip=0.7, thickness=0.035, midrib=0.08,
                   veins=14, slope=0.35, fold=0.3, start=0.15 + 0.2 * k + rng.uniform(-0.15, 0.15),
                   bend=rng.uniform(0.6, 1.3), twist=rng.uniform(-0.4, 0.4), seed=seed + k)
        leaves.append(g.turned(m, k * np.pi / 2 * 1.02 + (k % 2) * np.pi / 2 + seed, 0, 0, 1.0,
                               path[-1] + [0, -0.25 + 0.06 * k, 0]))
    return [("rod", g.tube(path, radii, 16), "stem", False),
            ("leaves", g.merge(leaves), "leaf_mangrove", False)]


def duckweed(seed):
    rng = np.random.default_rng(seed)
    parts = []
    for k in range(rng.integers(2, 4)):
        a = k * 2.1 + rng.uniform(-0.2, 0.2)
        n = 14
        t = np.arange(n) * 2 * np.pi / n
        r = 0.13 * rng.uniform(0.8, 1.15)
        c = np.array([np.cos(a), 0, np.sin(a)]) * 0.12
        rim = c + np.stack([r * np.cos(t), np.full(n, 0.0), 0.8 * r * np.sin(t)], 1)
        ring = c + np.stack([0.6 * r * np.cos(t), np.full(n, 0.018), 0.48 * r * np.sin(t)], 1)
        j = np.arange(n)
        parts.append(g.Mesh(np.concatenate([rim, ring, [c + [0, 0.022, 0]]]),
                            np.stack([j, j + n, (j + 1) % n + n, (j + 1) % n], 1),
                            np.stack([j + n, np.full(n, 2 * n), (j + 1) % n + n], 1)))
    return [("fronds", g.merge(parts), "duckweed", True)]


def lily(seed, size):
    """A floating pad: a disc with a slit, its rim turned up a little."""
    rng = np.random.default_rng(seed)
    rows, columns = 26, 90
    r = np.linspace(0.0, 1, rows)[:, None]
    a = np.linspace(0.13, 2 * np.pi - 0.13, columns)[None]
    wave = 0.02 * np.sin(5 * a + 1) + 0.012 * np.sin(11 * a)
    R = size * r * (1 + wave * r) + 0.02
    ribs = np.abs(np.sin(a * 9))
    y = 0.055 + 0.1 * size * r ** 7 * (0.55 + 0.45 * np.sin(3 * a + rng.uniform(0, 6))) + 0.022 * ribs * r * (1 - r ** 6)
    p = np.stack([R * np.cos(a), np.broadcast_to(y, (rows, columns)), R * np.sin(a)], -1)
    under = p.copy()
    under[..., 1] -= 0.035
    st = np.stack([0.5 + 0.47 * np.sin(a * 9) * np.ones_like(r), np.broadcast_to(0.1 + 0.8 * r, (rows, columns))], -1).reshape(-1, 2)
    q = g.grid_quads(rows, columns)
    n = rows * columns
    rim = np.concatenate([np.arange(columns), np.arange(1, rows) * columns + columns - 1,
                          (rows - 1) * columns + np.arange(columns - 2, -1, -1), np.arange(rows - 2, 0, -1) * columns])
    following = np.roll(rim, -1)
    wall = np.stack([rim, rim + n, following + n, following], 1)
    return [("pad", g.Mesh(np.concatenate([p.reshape(-1, 3), under.reshape(-1, 3)]),
                           np.concatenate([q, q[:, ::-1] + n, wall]), None, np.concatenate([st, st])),
             "leaf_round", False)]


def mushrooms(seed):
    rng = np.random.default_rng(seed)
    parts = []
    for i in range(7):
        s = rng.uniform(0.45, 1.0) * (1.25 if i == 0 else 0.8)
        a, r = i * GOLDEN, 0.75 * np.sqrt(i / 7)
        foot = np.array([r * np.cos(a), -0.2, r * np.sin(a)])
        lean = foot * [0.6, 0, 0.6] + rng.normal(size=3) * 0.1
        path = g.spline([foot, foot + [0, s * 0.6, 0], foot + lean + [0, s * 1.35, 0]], 18)
        stem = g.tube(path, np.linspace(0.11, 0.075, 18) * s, 12, st=(0, 0.9))
        t = np.linspace(0, 1, 22)
        cap = np.concatenate([np.stack([0.07 + 0.55 * t, 0.10 - 0.1 * t], 1),
                              np.stack([0.64 * np.cos(t * np.pi / 2) ** 0.8 + 0.0, 0.03 + 0.36 * np.sin(t * np.pi / 2)], 1)])
        cap = np.concatenate([[[0.0, 0.10]], cap])
        cap[-1, 0] = 0
        m = g.lathe(cap * s, 40)
        m.st[:, 1] = np.clip(np.linalg.norm(m.points[:, [0, 2]], axis=1) / (0.64 * s), 0, 1)
        m = m.moved(g.rotation([np.cos(a), 0, np.sin(a)], rng.uniform(-0.35, 0.35)), path[-1] - [0, 0.05 * s, 0])
        parts += [stem, m]
    return [("cluster", g.merge(parts), "mushroom", False)]


# --- What lies about -----------------------------------------------------------


def stone(seed, look, level=26, flat=0.65, rough=0.10):
    rng = np.random.default_rng(seed)
    m = g.sphere(level)
    p = m.points
    size = np.array([1.0, flat, rng.uniform(0.7, 0.95)])
    bump = 0.30 * g.fbm(p * 0.9 + seed * 3.1, 3, seed) + rough * g.fbm(p * 3 + seed, 4, seed + 4)
    return [("stone", g.Mesh(p * (1 + bump)[:, None] * size, m.quads, None, m.st), look, False)]


def rock(seed, look):
    rng = np.random.default_rng(seed)
    m = g.sphere(110)
    p = m.points.copy()
    # Broken faces: the ball cut by planes.
    r = np.ones(len(p))
    for _ in range(16):
        n = rng.normal(size=3)
        n /= np.linalg.norm(n)
        d = p @ n
        r = np.minimum(r, np.where(d > 0.05, rng.uniform(0.6, 0.92) / np.maximum(d, 0.05), 9))
    r = r + 0.10 * (g.ridged(p * 1.7 + seed, 5, seed) - 0.5) + 0.05 * g.fbm(p * 7, 4, seed + 3)
    return [("rock", g.Mesh(p * r[:, None] * [1.0, 0.72, 0.85], m.quads, None, m.st), look, False)]


def crumb(seed):
    m = g.sphere(7)
    p = m.points
    bump = 0.7 * g.fbm(p * 1.5 + seed * 5, 3, seed)
    return [("crumb", g.Mesh(p * (1 + bump)[:, None] * [1, 0.8, 0.9], m.quads), "crumb", False)]


def chip(seed):
    """A flake of bark, split along its grain."""
    rng = np.random.default_rng(seed)
    m = g.sphere(30)
    p = m.points
    q = np.sign(p) * np.abs(p) ** 0.55
    q = q / np.maximum(np.abs(q).max(1, keepdims=True), 1e-6) * np.minimum(np.abs(q).max(1, keepdims=True) * 1.05, 1)
    size = np.array([rng.uniform(0.35, 0.6), rng.uniform(0.09, 0.14), 1.0])
    s = q * size
    ragged = g.fbm(np.stack([s[:, 0] * 5, s[:, 0] * 0 + seed, np.sign(s[:, 2])], 1), 4, seed)
    s[:, 2] *= 1 + 0.35 * ragged
    s[:, 0] *= 1 + 0.25 * g.fbm(np.stack([s[:, 2] * 2.2, np.sign(s[:, 0]), s[:, 2] * 0 + seed], 1), 3, seed + 1)
    s[:, 1] += 0.05 * g.ridged(s * [11, 2, 1.2] + seed, 4, seed + 2) * np.sign(s[:, 1])
    s[:, 1] += 0.16 * s[:, 2] ** 2 * rng.choice([-1, 1]) + 0.25 * s[:, 0] ** 2
    return [("chip", g.Mesh(s, m.quads, None, m.st), "chip", False)]


def dead_leaf(seed, look):
    rng = np.random.default_rng(seed)
    m = g.leaf(3.4, 1.6, 40, 22, widest=0.42, base=0.6, tip=1.2, fold=rng.uniform(-0.2, 0.6), start=0.3,
               bend=rng.uniform(-1.2, 1.4), twist=rng.uniform(-1.0, 1.0), wave=0.16, waves=2.2, quilt=0.3,
               veins=9, seed=seed, closed=False)
    m = m.moved(None, -m.points.mean(0) * [1, 1, 1])
    m.points[:, 1] -= np.percentile(m.points[:, 1], 25)
    return [("leaf", m, look, True)]


def twig(seed):
    rng = np.random.default_rng(seed)
    line = g.spline(np.stack([rng.uniform(-0.25, 0.25, 5), rng.uniform(-0.1, 0.15, 5), np.linspace(-2, 2, 5)], 1), 30)
    parts = [g.Limb(line, np.linspace(0.13, 0.06, 30))]
    for k in (9, 17, 22):
        d = np.array([rng.choice([-1, 1]) * 0.8, 0.3, 0.7]) * rng.uniform(0.5, 1.1)
        parts.append(g.Limb(g.spline([line[k], line[k] + d * 0.5, line[k] + d], 8), np.linspace(0.08, 0.04, 8)))
    return [("twig", g.grow(parts, 0.03, _bark(5, 0.2, 0.05, 0.4, seed), margin=0.15), "bark_old", False)]


def snail():
    """An empty nerite's shell: a tube that widens as it winds."""
    n, sides = 260, 40
    t = np.linspace(0, 1, n)
    a = t * 2 * np.pi * 3.4
    grow = np.exp((t - 1) * 3.1)
    path = np.stack([np.cos(a) * 0.52 * grow, 0.62 * (1 - grow), np.sin(a) * 0.52 * grow], 1)
    radii = 0.42 * grow
    ring = np.arange(sides) * 2 * np.pi / sides
    out = np.stack([np.cos(a), 0 * a, np.sin(a)], 1)
    up = np.array([0, 1.0, 0])
    ribs = 1 + 0.018 * np.sin(a * 26)
    p = path[:, None] + (radii * ribs)[:, None, None] * (np.cos(ring)[None, :, None] * out[:, None]
                                                        + np.sin(ring)[None, :, None] * up * 0.92)
    return [("shell", g.Mesh(p, g.grid_quads(n, sides, True)[:, ::-1]), "shell", True)]


def droplet(seed):
    """A drop on glass, which is its flat side, at z = 0."""
    rng = np.random.default_rng(seed)
    rows, columns = 14, 28
    e = np.linspace(0, 1, rows)[:, None]
    a = (np.arange(columns) * 2 * np.pi / columns)[None]
    edge = 1 + 0.10 * np.sin(2 * a + rng.uniform(0, 6)) + 0.06 * np.sin(3 * a + rng.uniform(0, 6))
    r = np.sin(e * np.pi / 2) * edge
    x, y = r * np.cos(a), r * np.sin(a)
    z = 0.42 * np.cos(e * np.pi / 2) ** 0.9 * np.ones_like(a) * (1 - 0.25 * y)
    dome = np.stack([x, y * 1.1, z], -1).reshape(-1, 3)
    rim = dome[-columns:].copy()
    j = np.arange(columns)
    back = g.Mesh(np.concatenate([rim, [[0, 0, 0]]]), None, np.stack([(j + 1) % columns, j, np.full(columns, columns)], 1))
    return [("drop", g.merge([g.Mesh(dome, g.grid_quads(rows, columns, True)[:, ::-1]), back]), "droplet", False)]


ASSETS = {
    "tank": tank, "water": water, "ground": ground, "lamp": lamp, "table": table,
    "mangrove": mangrove, "oldTrunk": old_trunk, "driftwood": driftwood,
    "mangroveLeafA": lambda: mangrove_leaf(1), "mangroveLeafB": lambda: mangrove_leaf(2),
    "mangroveLeafC": lambda: mangrove_leaf(3),
    "seedlingA": lambda: seedling(1, 11.0), "seedlingB": lambda: seedling(2, 8.0),
    "broadleafA": lambda: broad(3, 10, 8.0), "broadleafB": lambda: broad(8, 7, 6.0),
    "bladeplantA": lambda: blades(4, 34, 16.0, sector=0.8), "bladeplantB": lambda: blades(5, 22, 11.0),
    "bladeplantC": lambda: blades(22, 26, 12.0, width=0.06, lift=1.2, bend=2.7),
    "trailerA": lambda: trailer(24), "trailerB": lambda: trailer(25, 4, 6.0),
    "fernA": lambda: fern(6), "fernB": lambda: fern(7, 7, 6.5),
    "creeperA": lambda: creeper(9), "creeperB": lambda: creeper(10, 9, 2.4),
    "grassA": lambda: tuft(11, 26, 3.4), "grassB": lambda: tuft(12, 18, 2.2),
    "mossA": lambda: moss(13, "moss"), "mossB": lambda: moss(14, "moss_gold"),
    "eelgrassA": lambda: blades(15, 30, 9.0, "leaf_water", 0.035, 1.52, 1.5),
    "eelgrassB": lambda: blades(16, 24, 6.0, "leaf_water", 0.045, 1.5, 1.6),
    "duckweedA": lambda: duckweed(17), "duckweedB": lambda: duckweed(18),
    "lilyA": lambda: lily(19, 1.9), "lilyB": lambda: lily(20, 1.4),
    "mushroomA": lambda: mushrooms(21),
    "pebbleA": lambda: stone(31, "stone_grey"), "pebbleB": lambda: stone(32, "stone_warm", flat=0.55),
    "pebbleC": lambda: stone(33, "stone_pale", flat=0.75), "pebbleD": lambda: stone(34, "stone_dark", flat=0.6),
    "rockA": lambda: rock(41, "stone_dark"), "rockB": lambda: rock(42, "stone_grey"),
    "crumbA": lambda: crumb(51), "crumbB": lambda: crumb(52),
    "chipA": lambda: chip(61), "chipB": lambda: chip(62), "chipC": lambda: chip(63),
    "deadLeafA": lambda: dead_leaf(71, "leaf_dry"), "deadLeafB": lambda: dead_leaf(72, "leaf_dry"),
    "deadLeafC": lambda: dead_leaf(73, "leaf_red"),
    "twigA": lambda: twig(81), "snailShell": snail,
    "dropletA": lambda: droplet(91), "dropletB": lambda: droplet(92),
}
