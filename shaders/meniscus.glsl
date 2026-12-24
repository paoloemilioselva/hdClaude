// The meniscus where a water surface meets the camera's near plane.
//
// With RenderSettings::cameraNearClip the near plane is the glass at the front
// of a housing, and water climbs a clean glass by a few millimetres. That rim
// is a lens: it is what draws the thin band along the water line of a picture
// taken half in the water. The scene's mesh has no rim -- its surface runs
// straight into the plane -- so it is added here, in closed form, for the rays
// that start near the line (docs/camera-medium.md, "The meniscus").
//
// The shape is the static one: surface tension against gravity, in front of a
// flat wall. In the plane across the wall, z above the undisturbed surface and x
// away from the glass, the surface leans by an angle psi with
//
//     z^2 / (2 a^2) = 1 - cos(psi)
//
// where a is the capillary length (2.7 mm for water), which integrates to
//
//     x / a = arccosh(2 a / z) - sqrt(4 - z^2 / a^2) + constant.
//
// It meets the glass at the contact angle. Every wall meets the same curve,
// a leaning one only further up or down it, so the camera's tilt and the slope
// of a wave are followed by choosing where the curve starts.
//
// The air's side of the curve is convex, so a straight line crosses it at most
// twice and `x(t) - curve(z(t))` has one maximum along a ray: every crossing
// below is bracketed before it is bisected, and none is missed.

/// How much of the height at the glass is left where the rim is taken to end.
const float kMeniscusTail = 0.01;
const uint kMeniscusEvents = 8u;

/// The rim in front of one ray's part of the glass, in a frame whose origin is
/// on the water line, x horizontal and away from the glass, z out of the water.
struct Meniscus {
    float scale;    // the capillary length a, in scene units
    float shift;    // the constant of integration, times a
    float top;      // z where the surface meets the glass
    float tail;     // z where the rim is taken to end
    float reach;    // x there
};

/// x of the surface at height z, for z in [tail, top].
float hdclaude_meniscus_x(Meniscus rim, float z)
{
    float s = z / rim.scale;
    float u = 2.0 / s;
    return rim.scale * (log(u + sqrt(max(u * u - 1.0, 0.0))) -
                        sqrt(max(4.0 - s * s, 0.0))) + rim.shift;
}

/// Its derivative by z.
float hdclaude_meniscus_dx(Meniscus rim, float z)
{
    float s = z / rim.scale;
    return (s * s - 2.0) / (s * sqrt(max(4.0 - s * s, 1.0e-8)));
}

/// The rim against a glass whose outward normal is `forward`, for water whose
/// surface normal is `up`. False when there is none: the glass leans back so far
/// that the water meets it at the contact angle without climbing, or lies along
/// the surface.
bool hdclaude_meniscus(vec3 forward, vec3 up, out Meniscus rim, out vec3 away)
{
    rim.scale = frame.meniscusScale;
    float lean = dot(forward, up);
    away = forward - lean * up;
    float across = length(away);
    if (!(across > 0.17))   // the glass within ten degrees of level
    {
        return false;
    }
    away /= across;

    // The angle between the glass and the water in front of it, a right angle
    // for a level camera, and from it the lean of the surface at the glass.
    float glass = atan(across, -lean);
    float psi = 3.14159265359 - glass - frame.meniscusContactAngle;
    if (!(psi > 1.0e-3))
    {
        return false;
    }
    rim.top = 2.0 * sin(0.5 * min(psi, 3.0)) * rim.scale;
    rim.tail = kMeniscusTail * rim.top;
    rim.shift = 0.0;
    // On the glass, x = -z lean / across.
    rim.shift = -rim.top * lean / across - hdclaude_meniscus_x(rim, rim.top);
    rim.reach = hdclaude_meniscus_x(rim, rim.tail);
    return true;
}

/// How far the ray from (x, z) along (dx, dz) goes before it crosses the rim's
/// surface, within [0, tEnd]; negative for never. `inWater` says which side it
/// starts on.
float hdclaude_meniscus_cross(Meniscus rim, vec2 from, vec2 along, float tEnd,
                              bool inWater)
{
    // The part of the ray that is between the tail's height and the glass's.
    float low = 0.0;
    float high = tEnd;
    if (abs(along.y) < 1.0e-9)
    {
        if (from.y < rim.tail || from.y > rim.top)
        {
            return -1.0;
        }
    }
    else
    {
        float a = (rim.tail - from.y) / along.y;
        float b = (rim.top - from.y) / along.y;
        low = max(low, min(a, b));
        high = min(high, max(a, b));
    }
    if (!(high > low))
    {
        return -1.0;
    }

    // Positive in the air. Concave along the ray.
#define HDCLAUDE_RIM_SIDE(t)                                                   \
    ((from.x + along.x * (t)) -                                                \
     hdclaude_meniscus_x(rim, clamp(from.y + along.y * (t), rim.tail, rim.top)))
#define HDCLAUDE_RIM_SLOPE(t)                                                  \
    (along.x - along.y * hdclaude_meniscus_dx(                                 \
                   rim, clamp(from.y + along.y * (t), rim.tail, rim.top)))
    float inner = low;
    float outer = high;
    if (inWater)
    {
        // Out through the first crossing: between here and the maximum.
        if (HDCLAUDE_RIM_SIDE(low) >= 0.0 || HDCLAUDE_RIM_SLOPE(low) <= 0.0)
        {
            return -1.0;
        }
        if (HDCLAUDE_RIM_SLOPE(high) < 0.0)
        {
            float a = low;
            float b = high;
            for (uint i = 0u; i < 24u; ++i)
            {
                float m = 0.5 * (a + b);
                if (HDCLAUDE_RIM_SLOPE(m) > 0.0) { a = m; } else { b = m; }
            }
            outer = 0.5 * (a + b);
        }
        if (HDCLAUDE_RIM_SIDE(outer) <= 0.0)
        {
            return -1.0;
        }
    }
    else if (HDCLAUDE_RIM_SIDE(low) <= 0.0 || HDCLAUDE_RIM_SIDE(high) >= 0.0)
    {
        return -1.0;
    }
    for (uint i = 0u; i < 24u; ++i)
    {
        float m = 0.5 * (inner + outer);
        if ((HDCLAUDE_RIM_SIDE(m) > 0.0) == inWater) { outer = m; } else { inner = m; }
    }
#undef HDCLAUDE_RIM_SIDE
#undef HDCLAUDE_RIM_SLOPE
    return 0.5 * (inner + outer);
}

/// Unpolarised Fresnel reflectance from index `n1` into `n2`, and the refracted
/// direction. `normal` faces the ray. One under total internal reflection.
float hdclaude_meniscus_fresnel(vec3 direction, vec3 normal, float n1, float n2,
                                out vec3 refracted)
{
    float cosI = clamp(-dot(direction, normal), 0.0, 1.0);
    float eta = n1 / n2;
    float sin2T = eta * eta * (1.0 - cosI * cosI);
    refracted = direction;
    if (sin2T >= 1.0)
    {
        return 1.0;
    }
    float cosT = sqrt(1.0 - sin2T);
    refracted = normalize(eta * direction + (eta * cosI - cosT) * normal);
    float s = (n1 * cosI - n2 * cosT) / (n1 * cosI + n2 * cosT);
    float p = (n1 * cosT - n2 * cosI) / (n1 * cosT + n2 * cosI);
    return 0.5 * (s * s + p * p);
}
