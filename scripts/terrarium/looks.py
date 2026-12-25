"""Materials for the terrarium: MaterialX networks written through UsdShade, and
the few pictures they read.

Every surface is an `open_pbr_surface`. What varies over one comes from three
places: noise in the object's own space, which has detail at any distance and
costs no disk; the two numbers painted on a mesh's points (shapes.Mesh.st); and,
for leaves, a texture.
"""

import os

import numpy as np
from PIL import Image
from pxr import Gf, Sdf, UsdShade

import shapes as g

COLOR = Sdf.ValueTypeNames.Color3f
FLOAT = Sdf.ValueTypeNames.Float
VECTOR2 = Sdf.ValueTypeNames.Float2
VECTOR3 = Sdf.ValueTypeNames.Float3


class Look:
    """One material being written. Methods return outputs to connect."""

    def __init__(self, stage, path):
        self.stage, self.path, self.count, self.made = stage, path, 0, {}
        self.material = UsdShade.Material.Define(stage, path)

    def node(self, kind, out, name=None, **inputs):
        self.count += 1
        shader = UsdShade.Shader.Define(
            self.stage, "%s/%s" % (self.path, name or "n%02d" % self.count))
        shader.CreateIdAttr(kind)
        for key, value in inputs.items():
            self.set(shader, key, value)
        return shader.CreateOutput("out", out)

    @staticmethod
    def set(shader, key, value):
        if isinstance(value, UsdShade.Output):
            shader.CreateInput(key, value.GetTypeName()).ConnectToSource(value)
        elif isinstance(value, Sdf.AssetPath):
            shader.CreateInput(key, Sdf.ValueTypeNames.Asset).Set(value)
        elif isinstance(value, bool):
            shader.CreateInput(key, Sdf.ValueTypeNames.Bool).Set(value)
        elif isinstance(value, int):
            shader.CreateInput(key, Sdf.ValueTypeNames.Int).Set(value)
        elif isinstance(value, float):
            shader.CreateInput(key, FLOAT).Set(value)
        elif isinstance(value, str):
            shader.CreateInput(key, Sdf.ValueTypeNames.String).Set(value)
        elif isinstance(value, Gf.Vec3f):
            shader.CreateInput(key, VECTOR3).Set(value)
        elif isinstance(value, Gf.Vec2f):
            shader.CreateInput(key, VECTOR2).Set(value)
        else:
            shader.CreateInput(key, COLOR).Set(Gf.Vec3f(*value))

    # --- What a point is ---------------------------------------------------

    def once(self, key, make):
        if key not in self.made:
            self.made[key] = make()
        return self.made[key]

    def position(self):
        return self.once("position", lambda: self.node(
            "ND_position_vector3", VECTOR3, space="object"))

    def st(self):
        return self.once("st", lambda: self.node("ND_texcoord_vector2", VECTOR2))

    def painted(self, index):
        return self.once(("painted", index), lambda: self.node(
            "ND_extract_vector2", FLOAT, **{"in": self.st(), "index": index}))

    def height(self):
        """The point's height in its own object."""
        return self.once("height", lambda: self.node(
            "ND_extract_vector3", FLOAT, **{"in": self.position(), "index": 1}))

    def noise(self, frequency, octaves=4, low=0.0, high=1.0, stretch=(1, 1, 1)):
        """Fractal noise from `low` to `high`, mostly."""
        f = Gf.Vec3f(*[float(frequency * s) for s in stretch])
        p = self.node("ND_multiply_vector3", VECTOR3, in1=self.position(), in2=f)
        n = self.node("ND_fractal3d_float", FLOAT, position=p, octaves=octaves,
                      amplitude=float(0.8 * (high - low)))
        return self.node("ND_add_float", FLOAT, in1=n, in2=float(0.5 * (high + low)))

    def cells(self, frequency):
        """Distance to the nearest of scattered points."""
        p = self.node("ND_multiply_vector3FA", VECTOR3, in1=self.position(),
                      in2=float(frequency))
        return self.node("ND_worleynoise3d_float", FLOAT, position=p)

    # --- Arithmetic --------------------------------------------------------

    def step(self, x, low, high):
        """0 below `low`, 1 above `high`; the other way round when low > high."""
        if low > high:
            return self.node("ND_subtract_float", FLOAT, in1=1.0,
                             in2=self.step(x, high, low))
        return self.node("ND_smoothstep_float", FLOAT, low=float(low), high=float(high),
                         **{"in": x})

    def mix(self, a, b, t):
        """`a` where `t` is 0 and `b` where it is 1."""
        colour = not (isinstance(a, float) or
                      (isinstance(a, UsdShade.Output) and a.GetTypeName() == FLOAT))
        return self.node("ND_mix_color3" if colour else "ND_mix_float",
                         COLOR if colour else FLOAT, bg=a, fg=b, mix=t)

    def times(self, a, b):
        if isinstance(a, UsdShade.Output) and a.GetTypeName() == COLOR:
            scalar = isinstance(b, float) or (isinstance(b, UsdShade.Output)
                                              and b.GetTypeName() == FLOAT)
            return self.node("ND_multiply_color3FA" if scalar else "ND_multiply_color3",
                             COLOR, in1=a, in2=b)
        return self.node("ND_multiply_float", FLOAT, in1=a, in2=b)

    def plus(self, a, b):
        return self.node("ND_add_float", FLOAT, in1=a, in2=b)

    def image(self, path):
        """An 8-bit colour picture, read as sRGB."""
        out = self.node("ND_image_color3", COLOR, file=Sdf.AssetPath(path),
                        texcoord=self.st())
        shader = UsdShade.Shader(out.GetPrim())
        shader.GetInput("file").GetAttr().SetColorSpace("srgb_texture")
        return out

    def surface(self, **inputs):
        out = self.node("ND_open_pbr_surface_surfaceshader", Sdf.ValueTypeNames.Token,
                        name="surface", **inputs)
        self.material.CreateSurfaceOutput("mtlx").ConnectToSource(out)
        return self.material


# --- Leaf textures -------------------------------------------------------------


def srgb(c):
    c = np.clip(c, 0, 1)
    return np.where(c <= 0.0031308, 12.92 * c, 1.055 * c ** (1 / 2.4) - 0.055)


def save(path, linear):
    picture = (srgb(linear) * 255 + 0.5).astype(np.uint8)
    Image.fromarray(picture[::-1]).save(path, quality=93, subsampling=0)


def lerp(a, b, t):
    return np.asarray(a, np.float32) + (np.asarray(b, np.float32) - np.asarray(a, np.float32)) * t[..., None]


def leaf_picture(path, dark, light, vein, veins=9, slope=0.9, aspect=0.5, width=768,
                 height=1536, parallel=False, blotch=0.35, brown=0.0, brown_colour=(0.16, 0.08, 0.02),
                 edge=None, seed=0, net=26.0):
    """A blade drawn in the coordinates shapes.leaf gives it, so that its veins lie
    on the ones in the geometry."""
    v, u = np.meshgrid((np.arange(height) + 0.5) / height, (np.arange(width) + 0.5) / width,
                       indexing="ij")
    s = (u * 2 - 1).astype(np.float32)
    t = v.astype(np.float32)
    flat = np.stack([s * net * aspect, t * net, np.full_like(s, seed * 7.1)], -1).reshape(-1, 3)
    shape = s.shape
    wide = g.fbm(flat * 0.12, 4, seed).reshape(shape)
    fine = g.fbm(flat * 2.6, 3, seed + 5).reshape(shape)
    if parallel:
        a = np.abs(s)
        ribs = np.abs(np.sin(s * np.pi * veins)) ** 6
        lines = np.abs(np.sin(s * np.pi * veins * 5)) ** 3
        mask = 0.45 * ribs + 0.16 * lines + np.exp(-(a / 0.035) ** 2)
        cell = 0
    else:
        a, d = g.vein_pattern(s, t, veins, slope, aspect)
        warped = d + 0.05 * fine
        side = np.exp(-(warped / (0.055 * (1.15 - 0.8 * a))) ** 2) * (1 - a ** 4)
        middle = np.exp(-(a / (0.028 * (1.25 - t))) ** 2)
        f1, f2 = g.worley(flat + 0.35 * np.stack([fine, wide, fine], -1).reshape(-1, 3), seed + 9)
        mesh = 1 - g.smoothstep(0.0, 0.16, (f2 - f1).reshape(shape))
        f1, f2 = g.worley(flat * 2.7, seed + 13)
        small = 1 - g.smoothstep(0.0, 0.2, (f2 - f1).reshape(shape))
        mask = np.maximum(middle, side * 0.85)
        cell = 0.2 * mesh + 0.08 * small
    tone = np.clip(0.5 + blotch * wide * 2 + 0.12 * fine, 0, 1)
    colour = lerp(dark, light, tone)
    colour = colour + (np.asarray(vein, np.float32) - colour) * np.clip(mask + cell, 0, 1)[..., None]
    if edge is not None:
        colour = colour + (np.asarray(edge, np.float32) - colour) * (
            g.smoothstep(0.93, 1.0, a) * 0.7)[..., None]
    if brown > 0:
        spots = g.fbm(flat * 0.35 + 40, 5, seed + 21).reshape(shape) + 0.35 * a ** 3 + 0.25 * t ** 6
        # Yellow first, as a leaf dies from its edge, then brown.
        halo = g.smoothstep(0.40 - 0.45 * brown, 0.66 - 0.45 * brown, spots)
        patch = g.smoothstep(0.54 - 0.45 * brown, 0.70 - 0.45 * brown, spots)
        yellow = colour * np.array([2.6, 1.25, 0.7], np.float32)
        colour = colour + (yellow - colour) * (0.6 * halo)[..., None]
        colour = colour + (np.asarray(brown_colour, np.float32) - colour) * (0.9 * patch)[..., None]
    save(path, np.clip(colour, 0, 1))


PICTURES = {
    "leaf_broad": dict(dark=(0.012, 0.072, 0.010), light=(0.045, 0.19, 0.022),
                       vein=(0.24, 0.40, 0.11), veins=9, slope=0.9, aspect=0.55,
                       brown=0.02, seed=1),
    "leaf_mangrove": dict(dark=(0.014, 0.066, 0.012), light=(0.042, 0.145, 0.022),
                          vein=(0.20, 0.30, 0.09), veins=14, slope=0.35, aspect=0.45,
                          brown=0.08, width=512, height=1024, edge=(0.30, 0.34, 0.09), seed=2),
    "leaf_blade": dict(dark=(0.022, 0.115, 0.012), light=(0.07, 0.25, 0.028),
                       vein=(0.17, 0.38, 0.075), veins=5, parallel=True, aspect=0.12,
                       width=256, height=2048, brown=0.02, seed=3),
    "leaf_round": dict(dark=(0.026, 0.14, 0.015), light=(0.09, 0.30, 0.035),
                       vein=(0.24, 0.45, 0.12), veins=5, slope=0.7, aspect=0.95,
                       width=512, height=512, seed=4, net=14.0),
    "leaf_dry": dict(dark=(0.12, 0.05, 0.018), light=(0.38, 0.19, 0.075),
                     vein=(0.42, 0.27, 0.13), veins=10, slope=0.7, aspect=0.5, width=512,
                     height=1024, brown=0.5, brown_colour=(0.05, 0.022, 0.01), seed=5),
    "leaf_red": dict(dark=(0.17, 0.035, 0.02), light=(0.36, 0.10, 0.035),
                     vein=(0.45, 0.2, 0.09), veins=8, slope=0.8, aspect=0.45, width=512,
                     height=1024, brown=0.3, seed=6),
}


def write_picture(folder, name):
    os.makedirs(folder, exist_ok=True)
    leaf_picture(os.path.join(folder, name + ".jpg"), **PICTURES[name])


# --- The materials -------------------------------------------------------------
#
# Under water nothing may be a solid that light goes into: the renderer does not
# nest one medium in another (docs/camera-medium.md), so what stands in the water
# is opaque or a thin sheet.

WATER_LEVEL = 11.0


def leaf_solid(look, picture, tint=1.0, depth=0.035, roughness=0.32, coat=0.0):
    """A leaf with an inside. Light goes in, scatters and comes out of either
    face, so the thick ribs show dark when it is lit from behind."""
    colour = look.image("../../textures/%s.jpg" % picture)
    if tint != 1.0:
        colour = look.times(colour, float(tint))
    # Part of the light turns back in the skin, which is where the veins and spots
    # are drawn; the rest goes deeper and comes out blurred, lighter and yellower.
    deep = look.times(look.node("ND_power_color3FA", COLOR, in1=colour, in2=0.88),
                      look.node("ND_constant_color3", COLOR, value=(1.2, 1.0, 0.5)))
    look.surface(base_color=colour, subsurface_weight=0.62, subsurface_color=deep,
                 subsurface_radius=float(depth),
                 subsurface_radius_scale=(0.75, 1.0, 0.45),
                 specular_roughness=look.noise(3.0, 3, roughness - 0.08, roughness + 0.12),
                 specular_ior=1.45, coat_weight=float(coat), coat_roughness=0.18)


def leaf_sheet(look, picture, tint=(1, 1, 1), roughness=0.35):
    """A leaf too thin to have an inside: part of the light goes straight through
    and leaves the other side in all directions."""
    colour = look.times(look.image("../../textures/%s.jpg" % picture),
                        look.node("ND_constant_color3", COLOR, value=tint))
    look.surface(base_color=colour, subsurface_weight=1.0, subsurface_color=colour,
                 geometry_thin_walled=True, specular_roughness=float(roughness),
                 specular_ior=1.42)


def plain_sheet(look, dark, light, frequency=2.0, roughness=0.45):
    colour = look.mix(dark, light, look.noise(frequency, 3))
    look.surface(base_color=colour, subsurface_weight=1.0, subsurface_color=colour,
                 geometry_thin_walled=True, specular_roughness=float(roughness))


def wet(look, colour, roughness, strength=0.45):
    """What the water has reached: darker and shinier, up to a ragged line a
    little over its level."""
    line = look.plus(look.height(), look.noise(0.9, 3, -0.8, 0.8))
    dry = look.step(line, WATER_LEVEL + 0.2, WATER_LEVEL + 1.4)
    return (look.times(colour, look.mix(float(strength), 1.0, dry)),
            look.mix(0.18, roughness, dry))


def write_look(stage, name):
    look = Look(stage, "/" + name)
    if name == "glass":
        # Float glass: clear through a pane, green through the length of one.
        look.surface(transmission_weight=1.0, transmission_color=(0.70, 0.91, 0.84),
                     transmission_depth=9.0, specular_ior=1.52, specular_roughness=0.0,
                     base_color=(1, 1, 1))
    elif name == "water":
        look.surface(transmission_weight=1.0, transmission_color=(0.74, 0.90, 0.80),
                     transmission_depth=45.0, transmission_scatter=(0.05, 0.055, 0.045),
                     transmission_scatter_anisotropy=0.8, specular_ior=1.333,
                     specular_roughness=0.0, base_color=(1, 1, 1))
    elif name == "droplet":
        look.surface(transmission_weight=1.0, transmission_color=(1, 1, 1),
                     specular_ior=1.333, specular_roughness=0.0, base_color=(1, 1, 1))
    elif name == "silicone":
        look.surface(base_color=(0.42, 0.45, 0.45), subsurface_weight=1.0,
                     subsurface_color=(0.72, 0.78, 0.78), subsurface_radius=0.2,
                     specular_roughness=0.3)
    elif name == "leaf_broad":
        leaf_solid(look, "leaf_broad")
    elif name == "leaf_mangrove":
        leaf_solid(look, "leaf_mangrove", depth=0.02, roughness=0.26)
    elif name == "leaf_round":
        leaf_solid(look, "leaf_round", depth=0.025, roughness=0.3)
    elif name == "leaf_blade":
        leaf_sheet(look, "leaf_blade")
    elif name == "leaf_fern":
        leaf_sheet(look, "leaf_round", (0.62, 0.72, 0.6), 0.45)
    elif name == "leaf_water":
        leaf_sheet(look, "leaf_blade", (0.55, 0.62, 0.7), 0.3)
    elif name == "leaf_dry":
        leaf_sheet(look, "leaf_dry", roughness=0.55)
    elif name == "leaf_red":
        leaf_sheet(look, "leaf_red", roughness=0.5)
    elif name == "grass":
        leaf_sheet(look, "leaf_blade", (0.95, 1.0, 0.7), 0.4)
    elif name == "moss":
        plain_sheet(look, (0.045, 0.11, 0.012), (0.17, 0.27, 0.035), 3.0, 0.6)
    elif name == "moss_gold":
        plain_sheet(look, (0.13, 0.12, 0.02), (0.34, 0.29, 0.06), 3.0, 0.6)
    elif name == "duckweed":
        plain_sheet(look, (0.10, 0.28, 0.03), (0.24, 0.48, 0.06), 6.0, 0.3)
    elif name == "stem":
        colour = look.mix((0.10, 0.22, 0.035), (0.24, 0.20, 0.06), look.noise(1.1, 3))
        look.surface(base_color=colour, specular_roughness=0.35)
    elif name == "mushroom":
        colour = look.mix((0.72, 0.52, 0.32), (0.90, 0.80, 0.64), look.painted(1))
        look.surface(base_color=colour, subsurface_weight=1.0, subsurface_color=colour,
                     subsurface_radius=0.12, subsurface_radius_scale=(1.0, 0.6, 0.35),
                     specular_roughness=0.4)
    elif name in ("bark_mangrove", "bark_old"):
        old = name == "bark_old"
        crest, crack = (((0.17, 0.115, 0.075), (0.022, 0.013, 0.009)) if old else
                        ((0.25, 0.185, 0.13), (0.045, 0.028, 0.019)))
        colour = look.mix(crack, crest, look.step(look.painted(0), 0.05, 0.8))
        colour = look.mix(colour, (0.30, 0.13, 0.055) if old else (0.29, 0.15, 0.085),
                          look.step(look.noise(0.7, 4), 0.55, 0.85))
        # Lichen on the crests, and algae where the water stands.
        lichen = look.times(look.step(look.noise(1.6, 5), 0.62, 0.74),
                            look.step(look.painted(0), 0.35, 0.8))
        colour = look.mix(colour, (0.30, 0.33, 0.24), look.times(lichen, 0.8))
        algae = look.times(look.step(look.plus(look.height(), look.noise(1.2, 3, -1.0, 1.0)),
                                     WATER_LEVEL + 0.3, WATER_LEVEL - 1.5),
                           look.step(look.noise(2.2, 4), 0.35, 0.7))
        colour = look.mix(colour, (0.06, 0.085, 0.025), look.times(algae, 0.75))
        colour = look.times(colour, look.noise(9.0, 3, 0.75, 1.25))
        colour, rough = wet(look, colour, 0.68, 0.55)
        look.surface(base_color=colour, specular_roughness=rough)
    elif name == "driftwood":
        colour = look.mix((0.13, 0.05, 0.02), (0.52, 0.27, 0.12),
                          look.step(look.painted(0), 0.0, 0.7))
        colour = look.mix(colour, (0.62, 0.40, 0.23), look.step(look.noise(0.9, 4), 0.5, 0.9))
        colour = look.times(colour, look.noise(7.0, 3, 0.72, 1.25))
        look.surface(base_color=colour, specular_roughness=0.6)
    elif name == "chip":
        colour = look.mix((0.09, 0.032, 0.014), (0.44, 0.19, 0.085), look.noise(1.6, 5))
        colour = look.times(colour, look.noise(10.0, 3, 0.55, 1.3, (1, 1, 0.2)))
        look.surface(base_color=colour, specular_roughness=0.6)
    elif name == "soil":
        grain = look.noise(7.0, 4)
        dark = look.mix((0.012, 0.007, 0.0045), (0.075, 0.045, 0.027), grain)
        sand = look.mix((0.065, 0.045, 0.026), (0.25, 0.185, 0.115), look.noise(9.0, 4))
        # Painted: sand along the shore and under water, soil on the land.
        colour = look.mix(dark, sand, look.painted(0))
        colour = look.times(colour, look.mix(0.45, 1.1, look.painted(1)))
        colour, rough = wet(look, colour, 0.85, 0.6)
        look.surface(base_color=colour, specular_roughness=rough)
    elif name == "crumb":
        colour = look.mix((0.010, 0.006, 0.004), (0.085, 0.05, 0.03), look.noise(4.0, 4))
        look.surface(base_color=colour, specular_roughness=0.8)
    elif name.startswith("stone"):
        a, b, speck = {
            "stone_grey": ((0.10, 0.10, 0.10), (0.30, 0.29, 0.27), (0.50, 0.48, 0.45)),
            "stone_warm": ((0.24, 0.14, 0.08), (0.52, 0.37, 0.24), (0.66, 0.55, 0.42)),
            "stone_pale": ((0.22, 0.19, 0.15), (0.46, 0.41, 0.34), (0.15, 0.125, 0.10)),
            "stone_dark": ((0.022, 0.026, 0.03), (0.085, 0.095, 0.10), (0.22, 0.23, 0.22)),
        }[name]
        colour = look.mix(a, b, look.noise(1.4, 5))
        colour = look.mix(colour, speck, look.step(look.noise(8.0, 3), 0.68, 0.8))
        look.surface(base_color=colour, specular_roughness=look.noise(2.5, 3, 0.25, 0.6))
    elif name == "shell":
        band = look.step(look.noise(2.4, 3, 0.0, 1.0, (0.4, 3.5, 0.4)), 0.45, 0.6)
        colour = look.mix((0.45, 0.30, 0.13), (0.06, 0.035, 0.02), band)
        look.surface(base_color=colour, specular_roughness=0.22, coat_weight=0.5,
                     coat_roughness=0.08)
    elif name == "lamp_black":
        look.surface(base_color=(0.018, 0.018, 0.02), specular_roughness=0.38)
    elif name == "lamp_reflector":
        look.surface(base_color=(0.86, 0.86, 0.86), base_metalness=1.0,
                     specular_roughness=0.3)
    elif name == "table":
        weave = look.noise(6.0, 4, 0.75, 1.25)
        colour = look.times(look.mix((0.045, 0.048, 0.055), (0.075, 0.08, 0.09),
                                     look.noise(0.12, 4)), weave)
        look.surface(base_color=colour, specular_roughness=0.55, specular_weight=0.6)
    elif name == "foam":
        look.surface(base_color=(0.012, 0.012, 0.013), specular_roughness=0.8)
    else:
        raise KeyError(name)


LOOKS = ["glass", "water", "droplet", "silicone", "leaf_broad", "leaf_mangrove",
         "leaf_round", "leaf_blade", "leaf_fern", "leaf_water", "leaf_dry", "leaf_red",
         "grass", "moss", "moss_gold", "duckweed", "stem", "mushroom", "bark_mangrove",
         "bark_old", "driftwood", "chip", "soil", "crumb", "stone_grey", "stone_warm",
         "stone_pale", "stone_dark", "shell", "lamp_black", "lamp_reflector", "table",
         "foam"]
