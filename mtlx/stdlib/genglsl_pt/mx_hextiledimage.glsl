// hdClaude genglsl_pt override of hextiledimage_color3 and _color4.
//
// Overridden for the reason every image node is: the stock body takes a
// `sampler2D`, and in this target a filename is an `HdclaudeTexture` handle
// (see lib/mx_hdclaude_image.glsl), so the stock call does not compile --
// "no matching overloaded function found" for mx_hextiledimage_color3. The
// tiling and the blend are upstream's, through lib/mx_hdclaude_hextile.glsl;
// the three taps go through `hdclaude_sample_image`, which is also what makes
// `default` mean what the nodedef says, the value read when there is no file.
//
// A UDIM set behind a hex-tiled node reads its default wherever a rotated,
// offset tile coordinate leaves the set's tiles, which is nearly everywhere.
// MaterialX defines no UDIM behaviour for this node, and stock genglsl cannot
// read a UDIM set through it at all.

#include "lib/mx_hdclaude_image.glsl"
#include "lib/mx_hdclaude_hextile.glsl"
#include "lib/$fileTransformUv"

void mx_hextiledimage_color3(
    HdclaudeTexture tex_sampler,
    vec3 default_value,
    vec2 tex_coord,
    vec2 tiling,
    float rotation,
    vec2 rotation_range,
    float scale,
    vec2 scale_range,
    float offset,
    vec2 offset_range,
    float falloff,
    float falloff_contrast,
    vec3 lumacoeffs,
    out vec3 result
)
{
    vec2 coord = mx_transform_uv(tex_coord, tiling, vec2(0.0));

    HdclaudeHextile tile = hdclaude_hextile_coord(coord, rotation, rotation_range, scale, scale_range, offset, offset_range);

    vec4 fallback = vec4(default_value, 1.0);
    vec3 c1 = hdclaude_sample_image(tex_sampler, tile.coords[0], fallback).rgb;
    vec3 c2 = hdclaude_sample_image(tex_sampler, tile.coords[1], fallback).rgb;
    vec3 c3 = hdclaude_sample_image(tex_sampler, tile.coords[2], fallback).rgb;

    // luminance as weights
    vec3 cw = vec3(dot(c1, lumacoeffs), dot(c2, lumacoeffs), dot(c3, lumacoeffs));
    cw = mix(vec3(1.0), cw, vec3(falloff_contrast));

    vec3 w = hdclaude_hextile_blend_weights(cw, tile.weights, falloff);

    // blend
    result = w.x * c1 + w.y * c2 + w.z * c3;
}

void mx_hextiledimage_color4(
    HdclaudeTexture tex_sampler,
    vec4 default_value,
    vec2 tex_coord,
    vec2 tiling,
    float rotation,
    vec2 rotation_range,
    float scale,
    vec2 scale_range,
    float offset,
    vec2 offset_range,
    float falloff,
    float falloff_contrast,
    vec3 lumacoeffs,
    out vec4 result
)
{
    vec2 coord = mx_transform_uv(tex_coord, tiling, vec2(0.0));

    HdclaudeHextile tile = hdclaude_hextile_coord(coord, rotation, rotation_range, scale, scale_range, offset, offset_range);

    vec4 c1 = hdclaude_sample_image(tex_sampler, tile.coords[0], default_value);
    vec4 c2 = hdclaude_sample_image(tex_sampler, tile.coords[1], default_value);
    vec4 c3 = hdclaude_sample_image(tex_sampler, tile.coords[2], default_value);

    // luminance as weights
    vec3 cw = vec3(dot(c1.rgb, lumacoeffs), dot(c2.rgb, lumacoeffs), dot(c3.rgb, lumacoeffs));
    cw = mix(vec3(1.0), cw, vec3(falloff_contrast));

    vec3 w = hdclaude_hextile_blend_weights(cw, tile.weights, falloff);
    vec3 aw = hdclaude_hextile_blend_weights(vec3(1.0), tile.weights, falloff);

    // blend; alpha by tile weight alone, as 1.39.5 does (1.39.4 averaged it)
    result.rgb = w.x * c1.rgb + w.y * c2.rgb + w.z * c3.rgb;
    result.a = aw.x * c1.a + aw.y * c2.a + aw.z * c3.a;
}
