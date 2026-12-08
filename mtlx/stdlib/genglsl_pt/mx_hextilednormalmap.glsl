// hdClaude genglsl_pt override of hextilednormalmap_vector3.
//
// For the same reason as mx_hextiledimage.glsl beside it: the stock body takes
// a `sampler2D` and a filename here is an `HdclaudeTexture` handle. The tiling
// comes from lib/mx_hdclaude_hextile.glsl; the normal reconstruction and the
// gradient blend are upstream's, the latter from the stock lib/mx_geometry.glsl,
// which is identical in every MaterialX that declares this node.

#include "lib/mx_hdclaude_image.glsl"
#include "lib/mx_hdclaude_hextile.glsl"
#include "lib/$fileTransformUv"
#include "lib/mx_geometry.glsl"

void mx_hextilednormalmap_vector3(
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
    float strength,
    bool flip_g,
    vec3 N,
    vec3 T,
    vec3 B,
    out vec3 result
)
{
    vec2 coord = mx_transform_uv(tex_coord, tiling, vec2(0.0));

    HdclaudeHextile tile = hdclaude_hextile_coord(coord, rotation, rotation_range, scale, scale_range, offset, offset_range);

    vec4 fallback = vec4(default_value, 1.0);
    vec3 nm1 = hdclaude_sample_image(tex_sampler, tile.coords[0], fallback).xyz;
    vec3 nm2 = hdclaude_sample_image(tex_sampler, tile.coords[1], fallback).xyz;
    vec3 nm3 = hdclaude_sample_image(tex_sampler, tile.coords[2], fallback).xyz;

    nm1.y = flip_g ? 1.0 - nm1.y : nm1.y;
    nm2.y = flip_g ? 1.0 - nm2.y : nm2.y;
    nm3.y = flip_g ? 1.0 - nm3.y : nm3.y;

    // normalmap to shading normal
    nm1 = 2.0 * nm1 - 1.0;
    nm2 = 2.0 * nm2 - 1.0;
    nm3 = 2.0 * nm3 - 1.0;
    mat3 tangent_rot_mat1 = mx_axis_rotation_matrix(N, -tile.rotations.x);
    mat3 tangent_rot_mat2 = mx_axis_rotation_matrix(N, -tile.rotations.y);
    mat3 tangent_rot_mat3 = mx_axis_rotation_matrix(N, -tile.rotations.z);
    vec3 T1 = (tangent_rot_mat1 * T) * strength;
    vec3 T2 = (tangent_rot_mat2 * T) * strength;
    vec3 T3 = (tangent_rot_mat3 * T) * strength;
    vec3 B1 = (tangent_rot_mat1 * B) * strength;
    vec3 B2 = (tangent_rot_mat2 * B) * strength;
    vec3 B3 = (tangent_rot_mat3 * B) * strength;
    vec3 N1 = normalize(T1 * nm1.x + B1 * nm1.y + N * nm1.z);
    vec3 N2 = normalize(T2 * nm2.x + B2 * nm2.y + N * nm2.z);
    vec3 N3 = normalize(T3 * nm3.x + B3 * nm3.y + N * nm3.z);

    // blend weights
    vec3 w = hdclaude_hextile_blend_weights(vec3(1.0), tile.weights, falloff);

    // blend
    result = mx_gradient_blend_3_normals(N, N1, w.x, N2, w.y, N3, w.z);
}
