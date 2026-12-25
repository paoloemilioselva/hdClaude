#version 460
#include "path_state.glsl"
#include "caustics.glsl"

// Paths that missed geometry: add the environment and retire them.
//
// A dome light's environment map when the scene has one, otherwise a constant
// sky. The stand-in solar disc is added only when the scene has no UsdLux
// lights at all, which is the same condition under which the shade kernel
// samples that sun -- adding it in both places would count it twice.

layout(local_size_x = 64) in;

/// Whether a light with these links contributes along a scattered ray that
/// left `lastInstance` with density `scatterPdf`.
///
/// Its light link must include the surface the ray left: a light illuminates
/// only what it links, by either strategy (shade.comp.glsl asks the same of
/// next-event estimation).
///
/// And a light with a shadow link contributes only where next-event estimation
/// could not have reached it -- a camera ray, a delta closure, a walk that
/// scattered, all of which carry a density of zero. Where it could, that
/// estimate took the light in full, because a shadow link names the geometry
/// that blocks a *shadow ray* and a scattered ray has already been stopped by
/// whatever it met first; weighing the two against each other would mix two
/// different transports.
bool delivers(int lightLink, int shadowLink, int lastInstance, float scatterPdf)
{
    if (!hdclaude_linked(lastInstance, lightLink))
    {
        return false;
    }
    return shadowLink < 0 || !(scatterPdf > 0.0);
}

layout(push_constant) uniform EnvironmentParams {
    /// Which bounce this dispatch is, counted from zero.
    ///
    /// A push constant rather than a field of the frame uniform, and that is what
    /// lets a whole sample be recorded into one command buffer. The uniform is
    /// written by the *host*, so a value that varied per bounce forced a submit
    /// and a full wait between every pair of bounces -- 288 of them per gallery
    /// frame -- and every dispatch in a batched buffer would otherwise have read
    /// whichever value happened to be written last.
    uint bounce;
} params;

void main()
{
    uint slot = gl_GlobalInvocationID.x;
    if (slot >= counters.activeCount)
    {
        return;
    }
    uint path = activeQueue.values[slot];
    int record = hits.values[path].x;
    if (record >= 0)
    {
        return;   // hit geometry; the shade kernel owns this path
    }

    // Scattered in fog: `extend` has already sampled a light from the vertex
    // and put the path on the next bounce's queue. Tested before the light
    // band, which every negative record below -1 would otherwise fall into.
    if (record == HDCLAUDE_HIT_MEDIUM)
    {
        return;
    }

    vec3 direction = pathDirection.values[path];
    vec4 lambda = pathWavelengths.values[path];

    // --- A ray a Gaussian splat stopped --------------------------------------
    //
    // Retired here rather than shaded, because a splat has no material: its
    // radiance is spherical harmonics carried as geometry, and the schema has no
    // reflectance in it for a surface shader to consume. Coverage has already
    // been decided in traversal, so a particle that accepted the ray is opaque
    // by construction and there is nothing behind it to gather.
    //
    // No multiple importance sampling. Nothing samples a splat cloud by
    // next-event estimation, so there is no second strategy to share with and
    // the radiance arrives in full -- the same trade the medium walk records,
    // and the reason a glossy surface lit only by splats is noisier than one lit
    // by an analytic light.
    if (record == HDCLAUDE_HIT_SPLAT)
    {
        ivec4 hit = hits.values[path];
        InstanceGeometry geometry = hdclaude_instance(int(hit.y));

        // Toward the viewer, which is the direction hdClaude evaluates the
        // harmonics in and the one thing about them the schema does not state
        // (docs/gaussian-splats.md 2.3). In the cloud's own space, because that
        // is the space the coefficients were fitted in; a rotated instance whose
        // radiance did not rotate with it would light its own reflection wrongly.
        vec3 outgoing =
            normalize(hdclaude_linear(geometry.worldToObject) * -direction);

        vec3 radiance = hdclaude_splat_radiance(
            geometry.harmonics, geometry.harmonicsDegree, hit.z, outgoing);

        // Clamped at zero because a radiance is not negative. Spherical
        // harmonics ring, so a truncated series legitimately dips below zero in
        // some directions, and that is a property of the fit rather than of the
        // asset -- unlike a negative *DC* term, which is reported by name on the
        // way in because it is the mean over the sphere and cannot be negative
        // at all.
        radiance = max(radiance, vec3(0.0));

        pathRadiance.values[path] +=
            pathThroughput.values[path] *
            hdclaude_emitted_in(pathIndex.values[path]) *
            hdclaude_film_emission(radiance, lambda);
        pathThroughput.values[path] = vec4(0.0);
        return;
    }

    // The surface this ray left, and the density of the scattering there. Both
    // decide what a light the ray reaches may contribute (see `delivers`).
    int lastInstance = pathLastInstance.values[path];
    float scatterPdf = pathScatterPdf.values[path];

    // --- A ray that struck an analytic light ---------------------------------
    //
    // The other half of next-event estimation. A light is now an opaque emitter
    // a scattered ray can reach, so the same light arrives by two strategies and
    // the balance heuristic decides the share of each. Without a weight here a
    // rough surface would count every light twice.
    //
    // A camera ray, and a ray leaving a delta closure, carry a scatter density
    // of zero: next-event estimation could not have produced them -- it is
    // skipped entirely on a delta -- so there is no second strategy and the
    // light arrives in full. That is what puts a light's reflection in a mirror
    // and its image in a glass ball, which is the whole point of making it
    // hittable.
    if (record <= -2)
    {
        uint index = uint(-2 - record);
        Light light = lights.values[index];

        vec3 normal;
        float distance = hdclaude_intersect_light(
            light, pathOrigin.values[path], direction, normal);
        // Not a caustic of a lamp that sends photons, which have delivered it.
        if (distance > 0.0 &&
            !((pathFlags.values[path] & HDCLAUDE_PATH_CAUSTIC) != 0u &&
              hdclaude_sends_photons(index)) &&
            delivers(light.lightLink, light.shadowLink, lastInstance, scatterPdf))
        {
            // The light is a surface the path met, in the medium it is in.
            vec4 emission = pathThroughput.values[path] *
                            hdclaude_emitted_in(pathIndex.values[path]) *
                            hdclaude_upsample_emission(
                                light.radiance *
                                    hdclaude_light_shaping(light, -direction, normal),
                                lambda, light.colorTemperature,
                                light.temperatureScale);

            if (scatterPdf > 0.0)
            {
                float lightPdf =
                    hdclaude_light_hit_pdf(light, distance, normal, direction) /
                    float(hdclaude_emitter_count());
                emission *= hdclaude_mis_weight(scatterPdf, lightPdf);
            }
            pathRadiance.values[path] += emission;
        }
        pathThroughput.values[path] = vec4(0.0);
        return;
    }

    // A facing-ratio frame's background, as colour (hdclaude_film_emission).
    // Such a frame has no light, no dome and no sun, so nothing below adds to
    // it, and only a camera ray gets here: every other path ended at a surface.
    if (frame.facingRatio != 0u)
    {
        pathRadiance.values[path] +=
            pathThroughput.values[path] *
            hdclaude_film_emission(frame.environmentColor.rgb, lambda);
        pathThroughput.values[path] = vec4(0.0);
        return;
    }

    // The dome hidden from the camera (Hydra's domeLightCameraVisibility): a
    // camera ray takes nothing from it. Only the first ray of a path -- one
    // that left a surface or scattered in a medium still finds the dome, so
    // its light, its reflection and its image through glass are unchanged.
    // Cut-out opacity is decided in traversal, so a camera ray through a
    // cut-out leaf is still bounce zero here. Only a dome light: the stand-in
    // sky of a stage with no lights, and a distant light's disc below, are not
    // one.
    const bool domeHidden = frame.hasDomeLight != 0u && params.bounce == 0u &&
                            frame.domeLightCameraVisibility == 0u;

    vec4 radiance =
        !domeHidden &&
        delivers(frame.domeLightLink, frame.domeShadowLink, lastInstance,
                 scatterPdf)
            ? hdclaude_upsample_emission(hdclaude_environment(direction), lambda,
                                         frame.environmentTemperature,
                                         frame.environmentTemperatureScale)
            : vec4(0.0);

    // Multiple importance sampling against next-event estimation, which
    // samples this same environment at every shading point. Both strategies
    // reach the environment, so each takes the share the balance heuristic
    // gives it; without that the sky would be counted twice and an enclosed
    // set would render at double brightness.
    //
    // A scatter density of zero means there was no competing strategy -- a
    // camera ray, or a delta closure that next-event estimation cannot sample
    // -- and the environment arrives in full.
    if (scatterPdf > 0.0)
    {
        radiance *= hdclaude_mis_weight(scatterPdf,
                                       hdclaude_environment_pdf(direction));
    }

    // A distant light's disc. It sits at infinity, so the only ray that reaches
    // one is a ray that reached nothing else, which is why it is added here
    // rather than alongside the area lights above.
    //
    // It has to be added *somewhere*, now that next-event estimation weighs the
    // analytic lights: a strategy that is weighted down and never made up by a
    // second one loses that energy outright. So a distant light is hittable for
    // the same reason a rect light is, and by the same cone its sampler uses.
    for (uint i = 0u; i < frame.lightCount; ++i)
    {
        Light distant = lights.values[i];
        // A distant light whose geometry is not in the frame -- which is every
        // light while the `lightGeometry` setting is off, its default -- is one
        // no ray can reach, exactly like a hidden area light, and next-event
        // estimation takes its whole contribution for that reason. Adding the
        // disc here as well counted the light twice wherever a scattered ray
        // found the cone: a 40 degree sun lit a floor 19 per cent too bright,
        // and a sun of half a degree too little to see.
        if (distant.type != HDCLAUDE_LIGHT_DISTANT ||
            !hdclaude_light_geometry_visible(distant))
        {
            continue;
        }
        // A caustic of a light that sends photons, which have delivered it.
        if ((pathFlags.values[path] & HDCLAUDE_PATH_CAUSTIC) != 0u &&
            hdclaude_sends_photons(i))
        {
            continue;
        }
        vec3 axis = normalize(-distant.direction);
        float cosMax = cos(max(distant.angularRadius, 1.0e-4));
        if (dot(direction, axis) <= cosMax ||
            !delivers(distant.lightLink, distant.shadowLink, lastInstance,
                      scatterPdf))
        {
            continue;
        }

        vec4 emission = hdclaude_upsample_emission(
            distant.radiance, lambda, distant.colorTemperature,
            distant.temperatureScale);
        if (scatterPdf > 0.0)
        {
            // The cone density its sampler returns, times the chance of having
            // chosen this emitter.
            float lightPdf =
                (1.0 / (6.28318530718 * max(1.0e-6, 1.0 - cosMax))) /
                float(hdclaude_emitter_count());
            emission *= hdclaude_mis_weight(scatterPdf, lightPdf);
        }
        radiance += emission;
    }

    // The stand-in sun as a disc of finite angular radius, so a mirror can
    // reflect it. Only on the camera ray: for every later bounce the shade
    // kernel has already estimated this sun by next-event estimation, and
    // adding the disc as well would double count it.
    //
    // A path that left a delta closure gets neither, because next-event
    // estimation skips a delta and this test does not know it happened. That
    // is the gap multiple importance sampling closes, and it is why the sun is
    // documented as a fallback rather than a light.
    if (hdclaude_has_stand_in_sun() && params.bounce == 0u)
    {
        float cosAngle = dot(direction, normalize(frame.sunDirection.xyz));
        if (cosAngle > cos(max(frame.sunDirection.w, 1.0e-4)))
        {
            radiance += hdclaude_upsample_emission(frame.sunRadiance.rgb, lambda);
        }
    }

    pathRadiance.values[path] += pathThroughput.values[path] * radiance;
    pathThroughput.values[path] = vec4(0.0);
}
