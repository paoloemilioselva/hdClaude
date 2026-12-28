"""Materials read the primvars they name, wherever those lie on the geometry.

A sheet of small surfaces, one to a cell. Each has a material that emits what
it reads and reflects nothing, so a pixel's radiance is the primvar's value
there, and every expectation below is worked out by hand from what is authored:

  every interpolation   constant (inherited), uniform, vertex, face-varying,
                        and one value per instance, of a PointInstancer and of
                        native instances
  every reader          geompropvalue, UsdPrimvarReader, texcoord with an
                        index, geomcolor, and one inside a NodeGraph whose name
                        comes from the graph's own interface
  every program         the surface, the opacity a shadow ray also reads, and
                        displacement
  every geometry        triangles, a refined subdivision surface, and curves --
                        segments, swept tubes and ribbons
  absent and mistyped   the node's default, and a warning for the second only
  edits                 another primvar named, another material bound, another
                        value authored, live, in a frame that has already drawn

The sheet is drawn three ways, since three code paths carry a primvar onto the
geometry: as authored with curves as segments; refined uniformly with curves
swept into meshes; and refined face by face.

Usage: python primvars.py <output directory>
Runs in the OpenUSD environment, like material_edits.py.
"""

import math
import os
import subprocess
import sys

CONFIGURATIONS = {
    "plain": {"HDCLAUDE_CURVE_GEOMETRY": "implicit"},
    "refined": {"HDCLAUDE_CURVE_GEOMETRY": "swept",
                "HDCLAUDE_SUBDIVISION_LEVEL": "2"},
    "per-face": {"HDCLAUDE_CURVE_GEOMETRY": "swept",
                 "HDCLAUDE_PER_FACE_SUBDIVISION": "1",
                 "HDCLAUDE_SUBDIVISION_LEVEL": "3"},
}

COLUMNS, ROWS = 7, 5
CELL = 2.0
WIDTH = 560
HEIGHT = WIDTH * ROWS // COLUMNS
FOCAL_LENGTH = 100.0
APERTURE = 36.0
CAMERA_Z = COLUMNS * CELL * FOCAL_LENGTH / APERTURE
SKY = 0.5
# Radiance is spectral, so even a flat emitter has noise in its colour.
SAMPLES = 256
TOLERANCE = 0.03
HALF = 0.8          # of a card


def solid_png(path, rgb):
    from PySide6.QtGui import QColor, QImage
    image = QImage(8, 8, QImage.Format_RGB32)
    image.fill(QColor(*rgb))
    image.save(path)


def build(path):
    from pxr import Gf, Sdf, Usd, UsdGeom, UsdLux, UsdShade
    types = Sdf.ValueTypeNames

    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    camera = UsdGeom.Camera.Define(stage, "/camera")
    camera.AddTranslateOp().Set(Gf.Vec3d(0, 0, CAMERA_Z))
    camera.CreateFocalLengthAttr(FOCAL_LENGTH)
    camera.CreateHorizontalApertureAttr(APERTURE)
    camera.CreateVerticalApertureAttr(APERTURE * ROWS / COLUMNS)
    camera.CreateClippingRangeAttr(Gf.Vec2f(0.1, 1000.0))
    UsdLux.DomeLight.Define(stage, "/Sky").CreateIntensityAttr(SKY)

    probes = []         # name, x, y, z, expected rgb, tolerance
    cells = iter([(-CELL * (COLUMNS - 1) / 2 + CELL * c,
                   CELL * (ROWS - 1) / 2 - CELL * r)
                  for r in range(ROWS) for c in range(COLUMNS)])

    def expect(name, x, y, rgb, z=0.0, tolerance=TOLERANCE):
        probes.append((name, x, y, z, tuple(rgb), tolerance))

    def primvar(prim, name, type_name, interpolation, value, indices=None):
        made = UsdGeom.PrimvarsAPI(prim).CreatePrimvar(name, type_name, interpolation)
        made.Set(value)
        if indices is not None:
            made.SetIndices(indices)
        return made

    def node(root, name, identifier, output, inputs):
        made = UsdShade.Shader.Define(stage, root + "/" + name)
        made.CreateIdAttr(identifier)
        for key, (type_name, value) in inputs.items():
            wanted = made.CreateInput(key, type_name)
            if isinstance(value, UsdShade.Output) or isinstance(value, UsdShade.Input):
                wanted.ConnectToSource(value)
            else:
                wanted.Set(value)
        return made.CreateOutput("out", output)

    def emitter(name, colour, extra=None, displacement=None):
        """A material emitting `colour(root)`, an output, and nothing else."""
        root = "/Looks/" + name
        material = UsdShade.Material.Define(stage, root)
        inputs = {"base": (types.Float, 0.0), "specular": (types.Float, 0.0),
                  "emission": (types.Float, 1.0),
                  "emission_color": (types.Color3f, colour(root))}
        if extra is not None:
            inputs.update(extra(root))
        material.CreateSurfaceOutput("mtlx").ConnectToSource(node(
            root, "Surface", "ND_standard_surface_surfaceshader", types.Token,
            inputs))
        if displacement is not None:
            material.CreateDisplacementOutput("mtlx").ConnectToSource(
                displacement(root))
        return material

    def reads(name, kind="color3", type_name=None, default=None, label="Read"):
        """A geompropvalue of `name`, for emitter()."""
        type_name = type_name or types.Color3f

        def make(root):
            inputs = {"geomprop": (types.String, name)}
            if default is not None:
                inputs["default"] = (type_name, default)
            return node(root, label, "ND_geompropvalue_" + kind, type_name, inputs)
        return make

    def grey(make):
        """`make`, a float, as a colour."""
        return lambda root: node(root, "Grey", "ND_convert_float_color3",
                                 types.Color3f, {"in": (types.Float, make(root))})

    def flat(make):
        """`make`, a vector2, as red and green."""
        def split(root):
            source = make(root)
            parts = [node(root, "Extract%d" % i, "ND_extract_vector2", types.Float,
                          {"in": (types.Float2, source), "index": (types.Int, i)})
                     for i in (0, 1)]
            return node(root, "Combine", "ND_combine3_color3", types.Color3f,
                        {"in1": (types.Float, parts[0]),
                         "in2": (types.Float, parts[1]),
                         "in3": (types.Float, 0.0)})
        return split

    def bind(prim, material):
        UsdShade.MaterialBindingAPI.Apply(prim.GetPrim()).Bind(material)

    def card(path, x, y, half=HALF):
        """Two faces side by side, six points, facing the camera."""
        mesh = UsdGeom.Mesh.Define(stage, path)
        mesh.CreatePointsAttr([(x + half * i, y + half * j, 0)
                               for j in (-1, 1) for i in (-1, 0, 1)])
        mesh.CreateFaceVertexCountsAttr([4, 4])
        mesh.CreateFaceVertexIndicesAttr([0, 1, 4, 3, 1, 2, 5, 4])
        mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.none)
        return mesh

    red, green, blue = (0.9, 0.1, 0.2), (0.2, 0.8, 0.1), (0.1, 0.2, 0.7)
    left, right = -0.5 * HALF, 0.5 * HALF
    # Of a value going 0 to 1 across the card.
    ramp = [0.0, 0.5, 1.0, 0.0, 0.5, 1.0]
    uniform, vertex = UsdGeom.Tokens.uniform, UsdGeom.Tokens.vertex
    varying = UsdGeom.Tokens.varying
    corners, constant = UsdGeom.Tokens.faceVarying, UsdGeom.Tokens.constant

    # --- Interpolations -------------------------------------------------------
    x, y = next(cells)
    group = UsdGeom.Xform.Define(stage, "/World/Inherited")
    primvar(group, "level", types.Float, constant, 0.375)
    mesh = card("/World/Inherited/Card", x, y)
    bind(mesh, emitter("Level", grey(reads("level", "float", types.Float))))
    expect("constant, inherited", x, y + 0.2, (0.375,) * 3)

    x, y = next(cells)
    mesh = card("/World/Uniform", x, y)
    primvar(mesh, "tint", types.Color3fArray, uniform, [red, green])
    primvar(mesh, "other", types.Color3fArray, uniform, [blue, red])
    tint = emitter("Tint", reads("tint"))
    bind(mesh, tint)
    expect("uniform, left", x + left, y, red)
    expect("uniform, right", x + right, y, green)

    x, y = next(cells)
    mesh = card("/World/Vertex", x, y)
    primvar(mesh, "tint", types.Color3fArray, vertex, [(v, 1 - v, 0.3) for v in ramp])
    bind(mesh, tint)
    expect("vertex, left", x + left, y, (0.25, 0.75, 0.3))
    expect("vertex, right", x + right, y, (0.75, 0.25, 0.3))

    x, y = next(cells)
    mesh = card("/World/Corners", x, y)
    # Each face has a ramp of its own, and they do not meet at the middle.
    primvar(mesh, "tint", types.Color3fArray, corners,
            [(v, 0.2, 0.2) for v in (0.0, 0.4, 0.4, 0.0, 0.6, 1.0, 1.0, 0.6)])
    bind(mesh, tint)
    expect("face-varying, left", x + left, y, (0.2, 0.2, 0.2))
    expect("face-varying, right", x + right, y, (0.8, 0.2, 0.2))

    x, y = next(cells)
    mesh = card("/World/Indexed", x, y)
    # USD's indexed primvar, which Hydra flattens.
    primvar(mesh, "tint", types.Color3fArray, corners, [blue, red],
            [1, 1, 1, 1, 0, 0, 0, 0])
    bind(mesh, tint)
    expect("indexed, left", x + left, y, red)
    expect("indexed, right", x + right, y, blue)

    # --- Several sets of texture coordinates ----------------------------------
    first = [(0.9, 0.9)] * 6
    for path, name, second, look in (
            ("SecondByName", "map1", "map1",
             flat(reads("map1", "vector2", types.Float2))),
            ("SecondByIndex", "st1", "st1", flat(lambda root: node(
                root, "Read", "ND_texcoord_vector2", types.Float2,
                {"index": (types.Int, 1)})))):
        x, y = next(cells)
        mesh = card("/World/" + path, x, y)
        primvar(mesh, "st", types.TexCoord2fArray, vertex, first)
        primvar(mesh, second, types.TexCoord2fArray, corners,
                [(v, 0.25) for v in (0.0, 0.5, 0.5, 0.0, 0.5, 1.0, 1.0, 0.5)])
        bind(mesh, emitter(path, look))
        expect(path + ", left", x + left, y, (0.25, 0.25, 0.0))
        expect(path + ", right", x + right, y, (0.75, 0.25, 0.0))

    # --- Other types and readers ----------------------------------------------
    x, y = next(cells)
    mesh = card("/World/Integer", x, y)
    primvar(mesh, "part", types.IntArray, uniform, [1, 3])

    def quarter(root):
        number = node(root, "AsFloat", "ND_convert_integer_float", types.Float,
                      {"in": (types.Int, reads("part", "integer", types.Int)(root))})
        return node(root, "Quarter", "ND_multiply_float", types.Float,
                    {"in1": (types.Float, number), "in2": (types.Float, 0.25)})
    bind(mesh, emitter("Integer", grey(quarter)))
    expect("integer, left", x + left, y, (0.25,) * 3)
    expect("integer, right", x + right, y, (0.75,) * 3)

    x, y = next(cells)
    mesh = card("/World/Unbound", x, y)
    primvar(mesh, "displayColor", types.Color3fArray, vertex,
            [(v, 1 - v, 0.3) for v in ramp])
    # Diffuse under a sky of SKY: its albedo times that.
    expect("displayColor, left", x + left, y,
           [SKY * v for v in (0.25, 0.75, 0.3)])
    expect("displayColor, right", x + right, y,
           [SKY * v for v in (0.75, 0.25, 0.3)])

    x, y = next(cells)
    mesh = card("/World/GeomColor", x, y)
    primvar(mesh, "displayColor", types.Color3fArray, uniform, [red, blue])
    bind(mesh, emitter("GeomColor", lambda root: node(
        root, "Read", "ND_geomcolor_color3", types.Color3f,
        {"index": (types.Int, 0)})))
    expect("geomcolor, left", x + left, y, red)
    expect("geomcolor, right", x + right, y, blue)

    x, y = next(cells)
    mesh = card("/World/Preview", x, y)
    primvar(mesh, "glow", types.Float3Array, vertex, [(v, 0.5, 0.0) for v in ramp])
    material = UsdShade.Material.Define(stage, "/Looks/Preview")
    surface = UsdShade.Shader.Define(stage, "/Looks/Preview/Surface")
    surface.CreateIdAttr("UsdPreviewSurface")
    surface.CreateInput("diffuseColor", types.Color3f).Set((0, 0, 0))
    surface.CreateInput("useSpecularWorkflow", types.Int).Set(1)
    surface.CreateInput("specularColor", types.Color3f).Set((0, 0, 0))
    reader = UsdShade.Shader.Define(stage, "/Looks/Preview/Read")
    reader.CreateIdAttr("UsdPrimvarReader_float3")
    reader.CreateInput("varname", types.String).Set("glow")
    surface.CreateInput("emissiveColor", types.Color3f).ConnectToSource(
        reader.CreateOutput("result", types.Float3))
    material.CreateSurfaceOutput().ConnectToSource(
        surface.CreateOutput("surface", types.Token))
    bind(mesh, material)
    expect("UsdPrimvarReader, left", x + left, y, (0.25, 0.5, 0.0))
    expect("UsdPrimvarReader, right", x + right, y, (0.75, 0.5, 0.0))

    x, y = next(cells)
    mesh = card("/World/InGraph", x, y)
    primvar(mesh, "tint", types.Color3fArray, uniform, [green, blue])

    def graph(root):
        made = UsdShade.NodeGraph.Define(stage, root + "/Graph")
        which = made.CreateInput("which", types.String)
        which.Set("tint")
        inner = node(root + "/Graph", "Read", "ND_geompropvalue_color3",
                     types.Color3f, {"geomprop": (types.String, which)})
        out = made.CreateOutput("out", types.Color3f)
        out.ConnectToSource(inner)
        return out
    bind(mesh, emitter("InGraph", graph))
    expect("in a graph, left", x + left, y, green)
    expect("in a graph, right", x + right, y, blue)

    # --- Defaults -------------------------------------------------------------
    x, y = next(cells)
    mesh = card("/World/Absent", x, y)
    bind(mesh, emitter("Absent", reads("nowhere", default=(0.1, 0.6, 0.3))))
    expect("absent: the default", x, y + 0.2, (0.1, 0.6, 0.3))

    x, y = next(cells)
    mesh = card("/World/Mistyped", x, y)
    primvar(mesh, "wrongType", types.FloatArray, uniform, [0.9, 0.9])
    bind(mesh, emitter("Mistyped", reads("wrongType", default=(0.6, 0.1, 0.3))))
    expect("mistyped: the default", x, y + 0.2, (0.6, 0.1, 0.3))

    # --- Instances ------------------------------------------------------------
    x, y = next(cells)
    instancer = UsdGeom.PointInstancer.Define(stage, "/World/Instancer")
    proto = card("/World/Instancer/Protos/Card", 0, 0, 0.35)
    instancer.CreatePrototypesRel().SetTargets([proto.GetPath()])
    instancer.CreatePositionsAttr([(x + left, y, 0), (x + right, y, 0)])
    instancer.CreateProtoIndicesAttr([0, 0])
    primvar(instancer, "tint", types.Color3fArray, vertex, [blue, green])
    bind(proto, tint)
    expect("instancer, first", x + left, y + 0.1, blue)
    expect("instancer, second", x + right, y + 0.1, green)

    x, y = next(cells)
    prototype = stage.CreateClassPrim("/_class_/Card")
    bind(card("/_class_/Card/Mesh", 0, 0, 0.35), tint)
    for name, at, colour in (("A", left, red), ("B", right, blue)):
        copy = UsdGeom.Xform.Define(stage, "/World/Copy" + name)
        copy.GetPrim().GetReferences().AddInternalReference(prototype.GetPath())
        copy.GetPrim().SetInstanceable(True)
        copy.AddTranslateOp().Set(Gf.Vec3d(x + at, y, 0))
        primvar(copy, "tint", types.Color3f, constant, colour)
        expect("native instance " + name, x + at, y + 0.1, colour)

    # --- Opacity and displacement ---------------------------------------------
    x, y = next(cells)
    mesh = card("/World/Cutout", x, y)
    primvar(mesh, "solid", types.Color3fArray, uniform, [(1, 1, 1), (0, 0, 0)])
    bind(mesh, emitter(
        "Cutout", lambda root: node(root, "Colour", "ND_constant_color3",
                                    types.Color3f, {"value": (types.Color3f, red)}),
        extra=lambda root: {"opacity": (types.Color3f, reads("solid")(root))}))
    expect("cutout, solid", x + left, y, red)
    expect("cutout, open", x + right, y, (SKY,) * 3)

    x, y = next(cells)
    lift = 12.0
    mesh = card("/World/Displaced", x, y, 0.5)
    primvar(mesh, "lift", types.FloatArray, vertex, [lift] * 6)
    bind(mesh, emitter(
        "Displaced", lambda root: node(
            root, "Colour", "ND_constant_color3", types.Color3f,
            {"value": (types.Color3f, green)}),
        displacement=lambda root: node(
            root, "Move", "ND_displacement_float", types.Token,
            {"displacement": (types.Float,
                              reads("lift", "float", types.Float)(root)),
             "scale": (types.Float, 1.0)})))
    # Nearer the camera it covers more of the picture: this is beside where it
    # would be if nothing had moved it.
    expect("displaced", x + 0.43, y, green, z=lift)

    # --- Subdivision surfaces -------------------------------------------------
    # A cube, whose limit is well inside it. `where` is each point's own
    # position, so refined as the points are it is the surface's position, and
    # what the material emits is a quarter wherever the two agree.
    cube_points = [(-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1),
                   (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)]
    cube_faces = [0, 3, 2, 1, 4, 5, 6, 7, 0, 1, 5, 4,
                  2, 3, 7, 6, 1, 2, 6, 5, 3, 0, 4, 7]
    front = range(4, 8)

    def cube(path, x, y):
        mesh = UsdGeom.Mesh.Define(stage, path)
        mesh.CreatePointsAttr([(0.8 * a, 0.8 * b, 0.8 * c) for a, b, c in cube_points])
        mesh.CreateFaceVertexCountsAttr([4] * 6)
        mesh.CreateFaceVertexIndicesAttr(cube_faces)
        mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.catmullClark)
        mesh.AddTranslateOp().Set(Gf.Vec3d(x, y, 0))
        return mesh

    def distance(first, second):
        """A quarter, plus ten times how far `first` is from `second`."""
        def make(root):
            apart = node(root, "Apart", "ND_subtract_vector3", types.Float3,
                         {"in1": (types.Float3, first(root)),
                          "in2": (types.Float3, second(root))})
            size = node(root, "Size", "ND_magnitude_vector3", types.Float,
                        {"in": (types.Float3, apart)})
            many = node(root, "Many", "ND_multiply_float", types.Float,
                        {"in1": (types.Float, size), "in2": (types.Float, 10.0)})
            return node(root, "Offset", "ND_add_float", types.Float,
                        {"in1": (types.Float, many), "in2": (types.Float, 0.25)})
        return grey(make)

    x, y = next(cells)
    mesh = cube("/World/SubdVertex", x, y)
    primvar(mesh, "where", types.Float3Array, vertex,
            [(0.8 * a, 0.8 * b, 0.8 * c) for a, b, c in cube_points])
    bind(mesh, emitter("SubdVertex", distance(
        reads("where", "vector3", types.Float3),
        lambda root: node(root, "Position", "ND_position_vector3", types.Float3,
                          {"space": (types.String, "object")}))))
    for name, at in (("centre", (0, 0)), ("off centre", (0.25, 0.2))):
        expect("subd vertex, " + name, x + at[0], y + at[1], (0.25,) * 3, z=0.7)

    x, y = next(cells)
    mesh = cube("/World/SubdCorners", x, y)
    sheet = [(0, 0), (1, 0), (1, 1), (0, 1)] * 6
    primvar(mesh, "st", types.TexCoord2fArray, corners, sheet)
    primvar(mesh, "sheet", types.Float3Array, corners, [(u, v, 0) for u, v in sheet])

    def coordinates(root):
        return node(root, "Coordinates", "ND_convert_vector2_vector3", types.Float3,
                    {"in": (types.Float2, node(
                        root, "St", "ND_texcoord_vector2", types.Float2, {}))})
    bind(mesh, emitter("SubdCorners", distance(
        reads("sheet", "vector3", types.Float3), coordinates)))
    expect("subd face-varying", x + 0.2, y + 0.1, (0.25,) * 3, z=0.7)

    x, y = next(cells)
    mesh = cube("/World/SubdFaces", x, y)
    # Vertex coordinates beside a face-varying colour: two channels of the
    # refiner and not one.
    primvar(mesh, "st", types.TexCoord2fArray, vertex, [(0.5, 0.5)] * 8)
    primvar(mesh, "tint", types.Color3fArray, corners,
            [c for c in (blue, red, blue, green, green, blue) for _ in range(4)])
    bind(mesh, tint)
    expect("subd face-varying, st vertex", x + 0.2, y + 0.1, red, z=0.7)

    x, y = next(cells)
    mesh = cube("/World/SubdVarying", x, y)
    # One on the front face's vertices and nought behind: linear across the
    # face is one all over it, where a vertex primvar's limit would be less.
    primvar(mesh, "tint", types.Color3fArray, varying,
            [(1, 0.5, 0) if i in front else (0, 0, 0) for i in range(8)])
    bind(mesh, tint)
    expect("subd varying", x + 0.1, y + 0.1, (1.0, 0.5, 0.0), z=0.7)

    x, y = next(cells)
    # The same on a pentagon, which refines as five quads meeting at its middle.
    mesh = UsdGeom.Mesh.Define(stage, "/World/SubdPentagon")
    ring = [(0.8 * math.cos(math.radians(90 + 72 * i)),
             0.8 * math.sin(math.radians(90 + 72 * i))) for i in range(5)]
    mesh.CreatePointsAttr([(a, b, z) for z in (-0.8, 0.8) for a, b in ring])
    mesh.CreateFaceVertexCountsAttr([5, 5] + [4] * 5)
    mesh.CreateFaceVertexIndicesAttr(
        [4, 3, 2, 1, 0, 5, 6, 7, 8, 9] +
        [i for k in range(5) for i in (k, (k + 1) % 5, (k + 1) % 5 + 5, k + 5)])
    mesh.CreateSubdivisionSchemeAttr(UsdGeom.Tokens.catmullClark)
    mesh.AddTranslateOp().Set(Gf.Vec3d(x, y, 0))
    primvar(mesh, "tint", types.Color3fArray, varying,
            [(0, 0, 0)] * 5 + [(0.3, 1, 0.6)] * 5)
    bind(mesh, tint)
    for name, at in (("centre", (0, 0)), ("up", (0, 0.25)), ("side", (0.2, -0.1))):
        expect("subd varying pentagon, " + name, x + at[0], y + at[1],
               (0.3, 1.0, 0.6), z=0.7)

    # --- Curves ---------------------------------------------------------------
    # Along x, thin, coloured by where along: so by where in the picture.
    radius = 0.16

    def curves(path, y, points, curve_type, basis=None):
        made = UsdGeom.BasisCurves.Define(stage, path)
        made.CreatePointsAttr(points)
        made.CreateCurveVertexCountsAttr([len(points)])
        made.CreateTypeAttr(curve_type)
        if basis:
            made.CreateBasisAttr(basis)
        made.CreateWidthsAttr([2 * radius])
        made.SetWidthsInterpolation(constant)
        return made

    def along(x):
        return [(x + HALF * (-1 + 0.5 * i), 0.25 * i, 0) for i in range(5)]

    x, y = next(cells)
    strand = curves("/World/Linear", y, [(px, y, 0) for px, _, _ in along(x)],
                    UsdGeom.Tokens.linear)
    primvar(strand, "tint", types.Color3fArray, vertex,
            [(v, 1 - v, 0.3) for _, v, _ in along(x)])
    bind(strand, tint)
    for f in (0.3, 0.8):
        expect("linear curve at %.1f" % f, x + HALF * (2 * f - 1), y,
               (f, 1 - f, 0.3), z=radius)

    x, y = next(cells)
    # Seven points, of which a B-spline draws the middle span.
    wide = [(-1.5 + 0.5 * i) for i in range(7)]
    strand = curves("/World/Cubic", y, [(x + HALF * w, y, 0) for w in wide],
                    UsdGeom.Tokens.cubic, UsdGeom.Tokens.bspline)
    primvar(strand, "tint", types.Color3fArray, vertex,
            [(0.5 + 0.5 * w, 0.5 - 0.5 * w, 0.3) for w in wide])
    bind(strand, tint)
    for f in (0.3, 0.7):
        expect("cubic curve at %.1f" % f, x + HALF * (2 * f - 1), y,
               (f, 1 - f, 0.3), z=radius)

    x, y = next(cells)
    strand = curves("/World/Ribbon", y, [(px, y, 0) for px, _, _ in along(x)],
                    UsdGeom.Tokens.linear)
    strand.CreateNormalsAttr([(0, 0, 1)])
    strand.SetNormalsInterpolation(constant)
    primvar(strand, "tint", types.Color3fArray, varying,
            [(v, 1 - v, 0.3) for _, v, _ in along(x)])
    bind(strand, tint)
    for f in (0.3, 0.8):
        expect("ribbon at %.1f" % f, x + HALF * (2 * f - 1), y, (f, 1 - f, 0.3))

    x, y = next(cells)
    pair = UsdGeom.BasisCurves.Define(stage, "/World/Pair")
    pair.CreatePointsAttr([(x + HALF * i, y + j, 0) for j in (-0.4, 0.4)
                           for i in (-1, 0, 1)])
    pair.CreateCurveVertexCountsAttr([3, 3])
    pair.CreateTypeAttr(UsdGeom.Tokens.linear)
    pair.CreateWidthsAttr([2 * radius])
    pair.SetWidthsInterpolation(constant)
    # Where each strand grows, one coordinate a curve, as a groom has it.
    primvar(pair, "st", types.TexCoord2fArray, uniform, [(0.2, 0.7), (0.8, 0.4)])
    bind(pair, emitter("RootUv", flat(lambda root: node(
        root, "St", "ND_texcoord_vector2", types.Float2, {}))))
    expect("curve st, first", x + 0.3, y - 0.4, (0.2, 0.7, 0.0), z=radius)
    expect("curve st, second", x + 0.3, y + 0.4, (0.8, 0.4, 0.0), z=radius)

    # --- A colour into a vector ------------------------------------------------
    #
    # A normal map as every UsdPreviewSurface has one: a texture's `rgb`, which
    # is a colour, into `normal`, which is not. Tilted by sixty degrees, a white
    # surface sees (1 + cos 60) / 2 of the sky that it would see flat.
    x, y = next(cells)
    mesh = card("/World/NormalMap", x, y)
    primvar(mesh, "st", types.TexCoord2fArray, vertex,
            [(a, b) for b in (0, 1) for a in (0, 0.5, 1)])
    texture = os.path.join(os.path.dirname(path), "tilted.png")
    solid_png(texture, (238, 128, 191))
    material = UsdShade.Material.Define(stage, "/Looks/NormalMap")
    surface = UsdShade.Shader.Define(stage, "/Looks/NormalMap/Surface")
    surface.CreateIdAttr("UsdPreviewSurface")
    surface.CreateInput("diffuseColor", types.Color3f).Set((1, 1, 1))
    surface.CreateInput("useSpecularWorkflow", types.Int).Set(1)
    surface.CreateInput("specularColor", types.Color3f).Set((0, 0, 0))
    surface.CreateInput("roughness", types.Float).Set(1.0)
    st = UsdShade.Shader.Define(stage, "/Looks/NormalMap/St")
    st.CreateIdAttr("UsdPrimvarReader_float2")
    st.CreateInput("varname", types.String).Set("st")
    image = UsdShade.Shader.Define(stage, "/Looks/NormalMap/Image")
    image.CreateIdAttr("UsdUVTexture")
    image.CreateInput("file", types.Asset).Set(texture)
    image.CreateInput("sourceColorSpace", types.Token).Set("raw")
    image.CreateInput("scale", types.Float4).Set((2, 2, 2, 1))
    image.CreateInput("bias", types.Float4).Set((-1, -1, -1, 0))
    image.CreateInput("st", types.Float2).ConnectToSource(
        st.CreateOutput("result", types.Float2))
    surface.CreateInput("normal", types.Normal3f).ConnectToSource(
        image.CreateOutput("rgb", types.Float3))
    material.CreateSurfaceOutput().ConnectToSource(
        surface.CreateOutput("surface", types.Token))
    bind(mesh, material)
    expect("normal map", x, y + 0.2, (0.75 * SKY,) * 3, tolerance=0.05)

    # The same between MaterialX's own nodes is a mistake: its specification
    # connects only equal types. So it is dropped, and said, and the surface
    # emits its default, which is white.
    x, y = next(cells)
    mesh = card("/World/WrongRole", x, y)
    primvar(mesh, "glow", types.Float3Array, vertex, [(0.2, 0.2, 0.2)] * 6)
    bind(mesh, emitter("WrongRole", reads("glow", "vector3", types.Float3)))
    expect("vector into a colour", x, y + 0.2, (1.0, 1.0, 1.0))

    # Bound to nothing until an edit below.
    # (It reads a primvar the prims it will be bound to do not load yet.)
    emitter("Other", reads("other"))
    stage.GetRootLayer().Save()
    return stage, probes


def edits(stage):
    """Live edits, each a label, what it does, and the probes it changes."""
    from pxr import UsdGeom, UsdShade
    looks = lambda name: stage.GetPrimAtPath("/Looks/" + name)
    red, green, blue = (0.9, 0.1, 0.2), (0.2, 0.8, 0.1), (0.1, 0.2, 0.7)

    def rename():
        UsdShade.Shader(looks("Absent/Read")).GetInput("geomprop").Set("tint")
        UsdGeom.PrimvarsAPI(stage.GetPrimAtPath("/World/Absent")).CreatePrimvar(
            "tint", stage.GetPrimAtPath("/World/Uniform").GetAttribute(
                "primvars:tint").GetTypeName(), "uniform").Set([red, red])

    def rename_alone():
        UsdShade.Shader(looks("Mistyped/Read")).GetInput("geomprop").Set("other")

    def rebind():
        UsdShade.MaterialBindingAPI(stage.GetPrimAtPath("/World/Uniform")).Bind(
            UsdShade.Material(looks("Other")))

    def revalue():
        stage.GetPrimAtPath("/World/Instancer").GetAttribute(
            "primvars:tint").Set([green, red])

    def move():
        stage.GetPrimAtPath("/World/Instancer").GetAttribute(
            "protoIndices").Set([0, 0])
        stage.GetPrimAtPath("/World/Instancer").GetAttribute(
            "invisibleIds").Set([0]) if stage.GetPrimAtPath(
                "/World/Instancer").HasAttribute("invisibleIds") else \
            UsdGeom.PointInstancer(stage.GetPrimAtPath(
                "/World/Instancer")).CreateInvisibleIdsAttr([0])

    return [
        ("a primvar added, and named", rename, {"absent: the default": red}),
        ("another primvar named", rename_alone, {}),
        ("another material bound", rebind,
         {"uniform, left": blue, "uniform, right": red}),
        ("instance values changed", revalue,
         {"instancer, first": green, "instancer, second": red}),
        ("an instance hidden", move, {"instancer, first": (SKY,) * 3}),
    ]


def measure(image, probes, half=4):
    """Whether each probe's radiance in `image` is what it should be."""
    tool = os.environ.get("HDCLAUDE_IMAGE_DIFF", "hdClaudeImageDiff")
    running = []
    for name, x, y, z, expected, tolerance in probes:
        scale = CAMERA_Z / (CAMERA_Z - z)
        u = 0.5 + x * scale / (COLUMNS * CELL)
        v = 0.5 - y * scale / (ROWS * CELL)
        window = [u - half / WIDTH, u + half / WIDTH,
                  v - half / HEIGHT, v + half / HEIGHT]
        running.append(subprocess.Popen(
            [tool, "--window", image] + ["%.6f" % w for w in window],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
    failures = 0
    for (name, _, _, _, expected, tolerance), process in zip(probes, running):
        output, errors = process.communicate()
        if process.returncode != 0:
            raise SystemExit("FAIL: could not read %s: %s" % (image, errors))
        green, red, blue = (float(v) for v in output.split()[:3])
        got = (red, green, blue)
        if max(abs(a - b) for a, b in zip(got, expected)) > tolerance:
            failures += 1
            print("FAIL  %-30s %s, should be %s" % (
                name, tuple(round(v, 3) for v in got),
                tuple(round(v, 3) for v in expected)))
    return failures


def record(out):
    """Draw and check the sheet under the settings this process was given."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from pxr import Usd, UsdAppUtils, UsdGeom
    from material_edits import gl_context
    os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = str(SAMPLES)

    context = gl_context()
    stage, probes = build(os.path.join(out, "primvars.usda"))
    recorder = UsdAppUtils.FrameRecorder("HdClaudeRendererPlugin", True)
    recorder.SetImageWidth(WIDTH)
    recorder.SetCameraLightEnabled(False)
    recorder.SetColorCorrectionMode("disabled")
    recorder.SetDomeLightVisibility(True)
    recorder.SetIncludedPurposes(["default", "render"])
    camera = UsdGeom.Camera(stage.GetPrimAtPath("/camera"))

    def frame(label):
        path = os.path.join(out, label.replace(" ", "_").replace(",", "") + ".exr")
        if not recorder.Record(stage, camera, Usd.TimeCode.Default(), path):
            raise SystemExit("FAIL: the frame was not recorded")
        return path

    failures = measure(frame("sheet"), probes)
    print("%d of %d as authored" % (len(probes) - failures, len(probes)))
    for label, edit, changed in edits(stage):
        edit()
        probes = [(p[0], p[1], p[2], p[3], changed.get(p[0], p[4]), p[5])
                  for p in probes]
        wrong = measure(frame(label), probes)
        print("%s  %s" % ("FAIL" if wrong else "ok  ", label))
        failures += wrong
    del recorder
    del context
    return failures


def main():
    out = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "primvars")
    if len(sys.argv) > 2:
        os.makedirs(out, exist_ok=True)
        return 1 if record(out) else 0

    failures = 0
    runs = {}
    for name, settings in CONFIGURATIONS.items():
        environment = dict(os.environ, HDCLAUDE_RECONSTRUCTION="off", **settings)
        runs[name] = subprocess.Popen(
            [sys.executable, os.path.abspath(__file__), os.path.join(out, name),
             "record"], env=environment, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True)
    for name, run in runs.items():
        log = run.communicate()[0]
        print("--- %s\n%s" % (name, "\n".join(
            line for line in log.splitlines()
            if line.startswith(("FAIL", "ok ", "Trace")) or " of " in line
            or "primvar" in line)))
        if run.returncode != 0:
            failures += 1
            print(log[-3000:])
        if "'emission_color' does not match" not in log:
            failures += 1
            print("FAIL  a vector connected to a colour should be reported")
        # The mistyped one is said, and nothing else is.
        said = [line for line in log.splitlines()
                if "hdClaude: <" in line and "primvar" in line]
        if len(said) != 1 or "/World/Mistyped" not in said[0]:
            failures += 1
            print("FAIL  one primvar should be reported, and %d were" % len(said))
    print("usd primvars: " + ("passed" if failures == 0 else "%d failed" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
