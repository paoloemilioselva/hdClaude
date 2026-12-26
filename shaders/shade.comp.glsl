// The shade kernel body.
//
// This text is appended to a *generated MaterialX material*, so it sees that
// material's ABI: `hdclaude_material_shade`, `hdclaude_set_surface_hit`, and the
// result globals. One compiled pipeline per material, dispatched over the paths
// that hit it -- which is what makes an arbitrarily large MaterialX program cost
// occupancy only on the surfaces that use it (docs/architecture.md 2).
//
// The material module already emits `#version` and its extension directives, so
// this file must not: GLSL requires them before any code, and there is code
// above.

#include "path_state.glsl"
#include "surface_point.glsl"
#include "caustics.glsl"

layout(local_size_x = 64) in;

layout(push_constant) uniform ShadeParams {
    /// Which material this pipeline was compiled for. One pipeline exists per
    /// distinct material, and each is dispatched over its own group of the
    /// sorted queue -- so an invocation here always has a path to shade, and
    /// the dispatch is sized to that group rather than to the frame
    /// (docs/wavefront-integrator.md 3).
    uint materialId;

    /// This material's Abbe number, or zero where it authors no dispersion.
    ///
    /// The one material property that does not reach the GPU inside the
    /// generated program. MaterialX 1.39.3 declares
    /// `transmission_dispersion_abbe_number` on `open_pbr_surface`, threads it
    /// into the generated function's signature, and never reads it, and
    /// `ND_dielectric_bsdf` has no input to receive it -- so the graph drops it
    /// before any closure can see it. hdClaude's material compiler reads it
    /// from the authored network instead and it arrives here, beside the
    /// program rather than inside it (docs/implementation-notes.md,
    /// 2026-09-07).
    float dispersionAbbe;

    /// Which bounce this dispatch is, counted from zero.
    ///
    /// A push constant rather than a field of the frame uniform, and that is what
    /// lets a whole sample be recorded into one command buffer. The uniform is
    /// written by the *host*, so a value that varied per bounce forced a submit
    /// and a full wait between every pair of bounces -- 288 of them per gallery
    /// frame -- and every dispatch in a batched buffer would otherwise have read
    /// whichever value happened to be written last.
    uint bounce;

    /// One when this material is a thin-walled sheet, read from the document
    /// because the MaterialX graph does not carry it to the transmission lobe.
    /// Such a surface has no interior, so a transmission through it enters no
    /// medium, and its dielectric transmits without refracting.
    uint thinWalled;

    /// 0 shades the material's group of the sorted queue. 1 answers, in one
    /// invocation, which interior the camera is in, for the hit the camera
    /// medium probe found on this material (shade_camera_medium). 2 shades a
    /// caustic photon: it is stored here, or scattered on by a delta surface,
    /// and never lit (caustics.glsl).
    uint mode;
} shadeParams;

// --- A measured reflectance --------------------------------------------------
//
// A material whose colour input authors a tabulated spectrum reads that input
// through a value this kernel sets (kSpectralGeomProp, docs/spectral-rendering.md
// 6). Transport evaluates it at white, which `hdclaude_set_surface_hit` resets
// it to at every hit, and sampling does too, so a lobe is chosen and its density
// computed against one and the same material.
//
// The material compiler admits such an input only where it reaches the BSDFs
// through operations linear in it, channel by channel, so the response is
// affine in it: r(c) = r(0) + (r(1) - r(0)) c. That is what makes it exact to
// replace `c` by the measured spectrum after the fact -- the part of the response
// the input does not touch is upsampled as any response is, and the part it
// scales is upsampled and multiplied by the spectrum at each lane's own
// wavelength, rather than by the colour the spectrum projects to under one
// illuminant. Two evaluations instead of one, and only for such a material:
// for every other the constant flag folds both helpers to what they replace.

/// The response with the spectral input at zero, evaluated before the real
/// evaluation so the globals that one leaves are the ones the caller reads. The
/// same `hdclaude_sample_u`, so a stochastic choice inside a combinator is the
/// same choice twice. Zero for a material with no spectral input.
vec3 hdclaude_spectral_offset(ClosureData data)
{
    if (!hdclaude_spectral_material)
    {
        return vec3(0.0);
    }
    hdclaude_set_spectral_value(vec3(0.0));
    hdclaude_material_shade(data);
    vec3 offset = hdclaude_bsdf.response;
    hdclaude_set_spectral_value(vec3(1.0));
    return offset;
}

/// The response the last evaluation left, as a spectrum on the four lanes.
vec4 hdclaude_response_spectrum(vec3 offset, vec4 lambda)
{
    if (!hdclaude_spectral_material)
    {
        return hdclaude_upsample(hdclaude_bsdf.response, lambda);
    }
    vec4 measured = vec4(hdclaude_spectral_reflectance(lambda.x),
                         hdclaude_spectral_reflectance(lambda.y),
                         hdclaude_spectral_reflectance(lambda.z),
                         hdclaude_spectral_reflectance(lambda.w));
    return hdclaude_upsample(offset, lambda) +
           hdclaude_upsample(hdclaude_bsdf.response - offset, lambda) * measured;
}

// --- The camera's medium (docs/camera-medium.md) -----------------------------
//
// `extend` has found that this material's surfaces enclose the camera, and one
// point on them. What it cannot know is what they enclose: that is the
// interior the material publishes when a ray transmits *into* it, and only the
// material can say. So the surface is asked here as a ray arriving from outside
// at normal incidence would ask it, and the first sample that the material
// carries inwards names the interior -- in exactly the terms the scatter
// below records one, which is what lets raygen start a camera ray as if it had
// refracted in.
//
// A material that carries nothing inwards in all the tries -- the walls of a
// closed room, an opaque shell around the set -- encloses no medium, and the
// camera stays in vacuum. So does a thin-walled one, which by definition has
// no inside. Where a material has two interiors, the lobe sampled first wins
// for the whole call, as it would for one path.
void shade_camera_medium()
{
    if (gl_GlobalInvocationID.x != 0u || shadeParams.thinWalled != 0u)
    {
        return;
    }
    // A material holds one slot at most.
    uint slot = 0u;
    while (slot < HDCLAUDE_CAMERA_MEDIA &&
           cameraMedium.slots[slot].material != shadeParams.materialId)
    {
        ++slot;
    }
    if (slot == HDCLAUDE_CAMERA_MEDIA)
    {
        return;
    }

    ivec4 record = cameraMedium.slots[slot].record;
    SurfacePoint point =
        hdclaude_reconstruct(record, cameraMedium.slots[slot].direction.xyz,
                             cameraMedium.slots[slot].position.xyz);
    // From outside: the view along the outward geometric normal, the ray it
    // stands for arriving against it.
    vec3 V = point.geometricNormal;
    vec3 rayDirection = -V;

#ifdef HDCLAUDE_READS_SPACES
    hdclaude_set_spaces(hdclaude_instance(int(record.x)));
#endif
    hdclaude_set_surface_hit(point.position, point.shadingNormal, point.tangent,
                             point.bitangent, point.objectPosition,
                             point.objectNormal, point.objectTangent,
                             point.objectBitangent, point.uv,
                             hdclaude_instance(int(record.x)).displayColor,
                             rayDirection);
    hdclaude_wavelengths = vec4(560.0);
#ifdef HDCLAUDE_READS_TIME
    hdclaude_frame = frame.currentFrame;
    hdclaude_time = frame.currentTime;
#endif
    hdclaude_dispersion_abbe = 0.0;
    hdclaude_thin_walled = 0.0;
    hdclaude_geometric_normal = point.geometricNormal;
    hdclaude_inside_medium = 0.0;

    uint rng = 0x2545f491u;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        hdclaude_sample_u = vec3(hdclaude_random(rng), hdclaude_random(rng),
                                 hdclaude_random(rng));
        ClosureData sampleData = ClosureData(CLOSURE_TYPE_PT_SAMPLE, vec3(0.0), V,
                                             point.shadingNormal, point.position,
                                             1.0);
        hdclaude_material_shade(sampleData);
        vec3 L = hdclaude_bsdf.sampledL;
        if (dot(L, L) > 0.5 && dot(L, point.geometricNormal) < 0.0)
        {
            cameraMedium.slots[slot].interior[0] = vec4(hdclaude_bsdf.mediumExtinction,
                                            hdclaude_bsdf.mediumAnisotropy);
            cameraMedium.slots[slot].interior[1] = vec4(hdclaude_bsdf.mediumAlbedo,
                                            HDCLAUDE_INSIDE +
                                                hdclaude_bsdf.mediumKind);
            cameraMedium.slots[slot].index = hdclaude_bsdf.mediumIndex;
            return;
        }
    }
}

/// What the material's lobes that are not smooth return towards `L`, for the
/// caustics below.
vec4 shade_rough_response(vec3 L, vec3 V, SurfacePoint point, vec4 lambda)
{
    hdclaude_rough_only = true;
    hdclaude_sample_u = vec3(0.5);
    ClosureData data = ClosureData(dot(L, point.frontGeometricNormal) > 0.0
                                       ? CLOSURE_TYPE_REFLECTION
                                       : CLOSURE_TYPE_TRANSMISSION,
                                   L, V, point.shadingNormal, point.position, 1.0);
    vec3 offset = hdclaude_spectral_offset(data);
    hdclaude_material_shade(data);
    hdclaude_rough_only = false;
    return hdclaude_response_spectrum(offset, lambda);
}

/// One path, or in mode 1 the camera's medium.
///
/// Kept out of main(), and the caustics below ask the material about a second
/// side without a loop. With either put back, NVIDIA's 616.92 driver makes of
/// some materials a program that never ends, and the device is lost. No loop of
/// ours is what runs away (docs/implementation-notes.md, 2026-12-25, "The
/// Playground hung the GPU").
void shade()
{
    if (shadeParams.mode == 1u)
    {
        shade_camera_medium();
        return;
    }

    const bool photon = shadeParams.mode == 2u;

    // This material's group of the sorted queue. The sort has already
    // established that every path in it hit geometry and that this material
    // shades it, so neither test is repeated here. The bound is still needed:
    // a group is a whole number of workgroups, so the last one runs wide.
    uint slot = gl_GlobalInvocationID.x;
    if (slot >= hdclaude_material_count(shadeParams.materialId))
    {
        return;
    }
    uint path = materialQueue.values[
        hdclaude_material_offset(shadeParams.materialId) + slot];

    ivec4 record = hits.values[path];

    vec4 throughput = pathThroughput.values[path];
    if (dot(throughput, throughput) <= 0.0)
    {
        return;
    }
    vec4 lambda = pathWavelengths.values[path];

    vec3 rayDirection = pathDirection.values[path];
    vec3 hitPosition = pathOrigin.values[path];
    SurfacePoint point = hdclaude_reconstruct(record, rayDirection, hitPosition);

    vec3 V = -rayDirection;
    uint rng = pathRng.values[path];

#ifdef HDCLAUDE_READS_SPACES
    hdclaude_set_spaces(hdclaude_instance(int(record.x)));
#endif
    // Hand the geometry to the generated material. The setter assigns only the
    // members this material actually reads.
    hdclaude_set_surface_hit(point.position, point.shadingNormal, point.tangent,
                             point.bitangent, point.objectPosition,
                             point.objectNormal, point.objectTangent,
                             point.objectBitangent, point.uv,
                             hdclaude_instance(int(record.x)).displayColor,
                             rayDirection);
    // The path's own hero wavelengths, not a fixed quartet. Nothing reads this
    // yet, which is exactly why it was able to sit here wrong: a closure that
    // needs to know which wavelengths it is being asked about -- a dispersive
    // dielectric is the first that will -- would have been handed the same four
    // numbers for every path, and the error would have looked like a dispersion
    // model that does not work rather than like an input that was never
    // connected.
    hdclaude_wavelengths = lambda;
#ifdef HDCLAUDE_READS_TIME
    // The host's time, for a `frame` or `time` node: never compiled into the
    // program, so a flipbook advances without a recompile.
    hdclaude_frame = frame.currentFrame;
    hdclaude_time = frame.currentTime;
#endif
    hdclaude_dispersion_abbe = shadeParams.dispersionAbbe;
    hdclaude_thin_walled = float(shadeParams.thinWalled);
    // The true geometric normal, so a closure can tell which side of the
    // interface it is on. The shading normal cannot answer that: near a
    // silhouette it tilts past the horizon on a perfectly opaque object.
    hdclaude_geometric_normal = point.geometricNormal;
    // Whether this path is inside a dense medium, which decides which way round
    // a dielectric's relative index goes. A closure cannot know it; only the
    // transmission events that carried the path here do.
    hdclaude_inside_medium = pathMedium.values[2u * path + 1u].w;

    // --- Dispersion: collapse the packet onto its hero wavelength ------------
    //
    // A dispersive interface sends every wavelength somewhere else, and a path
    // is one direction. So the packet stops being four correlated estimates the
    // moment it meets one: the hero lane is refracted by its own index and the
    // other three are terminated, because there is no direction they could
    // honestly be carried along.
    //
    // Terminating alone would be four times too dark. The film averages the
    // four lanes -- it divides by `4 * p(lambda_hero)`, and every lane shares
    // the hero's density -- so three empty lanes make an average of a quarter of
    // one estimate. Scaling the survivor by the lane count restores the single
    // wavelength estimator `CMF(lambda_0) * L_0 / p`, which is unbiased and
    // simply four times noisier. That is the true cost of dispersion, and it is
    // paid only by paths that touch a dispersive material.
    //
    // Radiance already gathered in the other lanes is untouched: it was
    // estimated before the collapse and is still theirs.
    //
    // Done before the emission and next-event blocks rather than at the scatter,
    // because the closure below is about to be evaluated at the hero index and
    // everything it returns is that wavelength's alone.
    //
    // Not in a facing-ratio frame, whose paths end at this surface: there is no
    // direction to carry, and collapsing would only make its colour noisy.
    if (frame.facingRatio == 0u && shadeParams.dispersionAbbe > 0.0 &&
        (pathFlags.values[path] & HDCLAUDE_PATH_HERO) == 0u)
    {
        throughput.x *= float(HDCLAUDE_SPECTRAL_LANES);
        throughput.y = 0.0;
        throughput.z = 0.0;
        throughput.w = 0.0;
        pathFlags.values[path] |= HDCLAUDE_PATH_HERO;
    }

    // --- Reconstruction guides ----------------------------------------------
    //
    // The primary surface's, so only on the first bounce, and asked for in a
    // pass of their own: the closures publish their guides whichever pass runs,
    // but the scattering pass below does not run at all on the last bounce, and
    // a render of one bounce would then have none. The sample value is fixed
    // rather than drawn, so this consumes no random numbers, and running it
    // changes nothing downstream: with this block compiled in but never taken,
    // the subdivision scene's ray hash equals the hash with it taken. Both
    // differ from the kernel before the block existed, which is the driver
    // compiling a different program -- the floating-point bits of unrelated
    // expressions move when the code around them does -- and not this pass.
    if (shadeParams.bounce == 0u && !photon)
    {
        hdclaude_sample_u = vec3(0.5);
        ClosureData guideData = ClosureData(CLOSURE_TYPE_PT_SAMPLE, vec3(0.0), V,
                                            point.shadingNormal, point.position,
                                            1.0);
        // The guides are RGB, so a spectral input is given the colour its
        // spectrum projects to under D65 -- the albedo a reconstructor
        // demodulates by -- and put back to the white transport reads it at.
        hdclaude_set_spectral_value(hdclaude_spectral_reference);
        hdclaude_material_shade(guideData);
        hdclaude_set_spectral_value(vec3(1.0));

        // The closures' shading normal, which is where a normal map lands. A
        // material with no scattering lobe -- an emitter alone -- reports none,
        // and its surface's normal is then the interpolated one, turned to face
        // the viewer as every closure turns its own.
        vec3 normal = hdclaude_bsdf.guideNormal;
        normal = dot(normal, normal) > 1.0e-12
                     ? normalize(normal)
                     : faceforward(point.shadingNormal, rayDirection,
                                   point.shadingNormal);
        float roughness = sqrt(clamp(hdclaude_bsdf.guideRoughness, 0.0, 1.0));

        uint pixel = pathPixel.values[path];
        guideSurface.values[3u * pixel] = vec4(normal, roughness);
        // In the working space, as the film's colour is: a denoiser or a
        // reconstruction divides one by the other.
        guideSurface.values[3u * pixel + 1u] =
            vec4(max(hdclaude_to_working(hdclaude_bsdf.guideDiffuse), vec3(0.0)), 0.0);
        guideSurface.values[3u * pixel + 2u] =
            vec4(max(hdclaude_to_working(hdclaude_bsdf.guideSpecular), vec3(0.0)), 0.0);

        // The probe the specular hit distance is measured along: the view
        // reflected about the normal the closures answer to, which is the
        // direction the specular lobe is centred on. Started on the side of the
        // true surface it leaves by, so a normal map that tilts it below the
        // triangle does not start it inside the object.
        vec3 reflected = normalize(reflect(rayDirection, normal));
        vec3 side = dot(reflected, point.frontGeometricNormal) >= 0.0
                        ? point.frontGeometricNormal
                        : -point.frontGeometricNormal;
        guideSpecularRay.values[2u * pixel] =
            vec4(hdclaude_offset_ray(point.position, side), 1.0);
        guideSpecularRay.values[2u * pixel + 1u] = vec4(reflected, 65504.0);
    }

    // --- Facing ratio: a scene with no lights --------------------------------
    //
    // Nothing lights the surface, so it shows what it is instead: its albedo,
    // darkened by how obliquely it is seen, plus whatever it emits. The albedo
    // is the reconstruction guides' -- the diffuse and specular reflectance for
    // this view, which every closure publishes -- so a metal reads by its
    // colour and a clear dielectric by its transmission tint, where a diffuse
    // colour alone would leave both black. The normal is the closures' own, so
    // a normal map still shows. Carried as RGB, not as a spectrum, so every
    // sample is the exact colour (hdclaude_film_emission). The path ends here:
    // no shadow ray, no scattered ray.
    if (frame.facingRatio != 0u && !photon)
    {
        hdclaude_sample_u = vec3(0.5);
        ClosureData albedoData = ClosureData(CLOSURE_TYPE_PT_SAMPLE, vec3(0.0), V,
                                             point.shadingNormal, point.position,
                                             1.0);
        hdclaude_set_spectral_value(hdclaude_spectral_reference);
        hdclaude_material_shade(albedoData);
        hdclaude_set_spectral_value(vec3(1.0));
        vec3 albedo =
            max(hdclaude_bsdf.guideDiffuse + hdclaude_bsdf.guideSpecular, vec3(0.0));
        vec3 normal = hdclaude_bsdf.guideNormal;
        normal = dot(normal, normal) > 1.0e-12 ? normalize(normal)
                                               : point.shadingNormal;
        float facing = abs(dot(normal, V));

        ClosureData glowData = ClosureData(CLOSURE_TYPE_EMISSION, vec3(0.0), V,
                                           point.shadingNormal, point.position,
                                           1.0);
        hdclaude_material_shade(glowData);

        pathRadiance.values[path] +=
            throughput *
            hdclaude_film_emission(albedo * facing + hdclaude_emission, lambda);
        pathThroughput.values[path] = vec4(0.0);
        pathRng.values[path] = rng;
        return;
    }

    // --- Emission -----------------------------------------------------------
    if (!photon)
    {
    ClosureData emissionData = ClosureData(CLOSURE_TYPE_EMISSION, vec3(0.0), V,
                                           point.shadingNormal, point.position, 1.0);
    hdclaude_material_shade(emissionData);
    // Emitted into the medium the path arrived through.
    pathRadiance.values[path] +=
        throughput * hdclaude_emitted_in(pathIndex.values[path]) *
        hdclaude_upsample_emission(hdclaude_emission, lambda);
    }

    // --- Next-event estimation ----------------------------------------------
    //
    // One light per bounce, chosen uniformly. Evaluating the closure at the
    // light direction yields both the response and the density in a single
    // graph traversal, which is what the closure protocol was shaped to allow
    // (docs/materialx-codegen.md 2).
    //
    // Choosing uniformly rather than by power is deliberate for now: a power
    // heuristic needs a distribution rebuilt whenever a light changes, and
    // getting that stale is a much subtler bug than the extra variance.
    //
    // The analytic lights are hittable, so this estimate is weighed against
    // the scattered ray that may reach the same light. The stand-in sun is the
    // exception: it is a delta emitter with no solid angle to hit, added as a
    // disc on the camera ray alone, and weighing it would discard the half of
    // its contribution that has no second strategy to recover it.
    if (!photon)
    {
        // One emitter per bounce, chosen uniformly among the analytic lights
        // and the environment. The environment is an emitter here rather than
        // something a scattered ray stumbles into: in an enclosed set almost
        // no ray reaches it, and a sky that only arrives through a chain of
        // surviving bounces lights the room dimly and noisily.
        uint emitters = hdclaude_emitter_count();
        uint emitter = min(uint(hdclaude_random(rng) * float(emitters)),
                           emitters - 1u);
        float selectionPdf = 1.0 / float(emitters);

        vec2 lightU = vec2(hdclaude_random(rng), hdclaude_random(rng));

        LightSample lightSample;
        bool environmentSample = emitter == frame.lightCount;
        bool sunSample = emitter > frame.lightCount;
        if (sunSample)
        {
            // The stand-in sun, one option among the emitters rather than an
            // extra sample of its own. A path emits exactly one shadow ray per
            // bounce -- the shadow kernel adds contributions without atomics on
            // that basis, and the shadow queue is sized on it -- so an emitter
            // that is sampled *in addition* races and overflows rather than
            // adding light.
            lightSample.direction = normalize(frame.sunDirection.xyz);
            lightSample.distance = 1.0e30;
            lightSample.radiance = frame.sunRadiance.rgb;
            // A delta emitter: there is no solid angle to divide by, so the
            // estimator's density is one and the selection probability is the
            // whole of it.
            lightSample.pdf = 1.0;
            lightSample.castsShadows = true;
            lightSample.colorTemperature = 0.0;
            lightSample.temperatureScale = 1.0;
        }
        else if (environmentSample)
        {
            // Sampled from the map's own luminance, so the shadow rays go
            // where the light is. A dome's radiance is concentrated almost
            // entirely in a window or a sun covering a fraction of a percent
            // of the sphere; found uniformly, that arrives as fireflies rather
            // than as light. The density stays a function of direction alone,
            // which is what lets the environment kernel weigh a scattered ray
            // against this same strategy.
            EnvironmentSample environmentDirection =
                hdclaude_sample_environment(lightU);
            lightSample.direction = environmentDirection.direction;
            lightSample.distance = 1.0e30;
            lightSample.radiance = hdclaude_environment(lightSample.direction);
            lightSample.pdf = environmentDirection.pdf;
            lightSample.castsShadows = true;
            lightSample.colorTemperature = frame.environmentTemperature;
            lightSample.temperatureScale = frame.environmentTemperatureScale;
        }
        else
        {
            lightSample = hdclaude_sample_light(emitter, point.position, lightU);
        }

        // --- Light linking ---------------------------------------------------
        //
        // A light illuminates only the surfaces its `lightLink` includes, so a
        // surface outside it receives nothing from that light by either
        // strategy: not here, and not in the environment kernel when a
        // scattered ray reaches the light (which asks the same question of the
        // surface the ray left). The sample is taken first and discarded, so
        // the path's random sequence does not depend on the link.
        int lightLink = -1;
        int shadowLink = -1;
        if (environmentSample)
        {
            lightLink = frame.domeLightLink;
            shadowLink = frame.domeShadowLink;
        }
        else if (!sunSample)
        {
            lightLink = lights.values[emitter].lightLink;
            shadowLink = lights.values[emitter].shadowLink;
        }
        if (!hdclaude_linked(record.x, lightLink))
        {
            lightSample.pdf = 0.0;
        }

        // Which side of the surface the light lies on decides which closure
        // can carry it, exactly as it does for a scattered direction. A light
        // in front is a reflection; a light behind is a *transmission*, and
        // asking the reflection closure about it -- or refusing to ask at all,
        // which is what this used to do -- leaves a refracting surface with no
        // estimate of the light it is looking straight through. Glass then has
        // one strategy where every opaque surface has two, and is
        // correspondingly loud.
        bool lightInFront =
            dot(lightSample.direction, point.frontGeometricNormal) > 0.0;
        vec3 shadowNormal = lightInFront ? point.frontGeometricNormal
                                         : -point.frontGeometricNormal;

        if (lightSample.pdf > 0.0)
        {
            hdclaude_sample_u = vec3(hdclaude_random(rng), hdclaude_random(rng),
                                     hdclaude_random(rng));
            ClosureData lightData = ClosureData(
                lightInFront ? CLOSURE_TYPE_REFLECTION
                             : CLOSURE_TYPE_TRANSMISSION,
                lightSample.direction, V, point.shadingNormal, point.position,
                1.0);
            vec3 lightOffset = hdclaude_spectral_offset(lightData);
            // Beyond a rough vertex, what a smooth lobe takes from a light that
            // sends photons is a caustic, and theirs (caustics.glsl).
            hdclaude_rough_only =
                (pathFlags.values[path] &
                 (HDCLAUDE_PATH_ROUGH | HDCLAUDE_PATH_CAUSTIC)) != 0u &&
                !environmentSample && !sunSample &&
                hdclaude_sends_photons(emitter);
            hdclaude_material_shade(lightData);
            hdclaude_rough_only = false;

            // A delta closure has no finite response at any single direction,
            // so next-event estimation contributes nothing to it and the
            // scattered ray is what finds the light.
            if (hdclaude_bsdf.isDelta < 0.5)
            {
                // The estimator, written out: the closure's response already
                // carries the cosine -- every MaterialX reflection response
                // does -- so what remains is the emitted radiance divided by
                // the density of having chosen this direction, which is the
                // light's solid-angle density times the chance of having
                // picked this light.
                // Every emitter a scattered ray can also find takes the
                // balance heuristic's share against the closure's own density
                // at this direction. That is the environment and, since the
                // lights became opaque emitters intersected in closed form,
                // the analytic lights as well.
                //
                // A light whose geometry is not rendered is in the same
                // position as the stand-in sun: no scattered ray can find it,
                // so there is no second strategy to share with and next-event
                // estimation takes the whole contribution. Weighting it anyway
                // would throw away the share of a strategy that cannot happen,
                // and every hidden light would be too dark by exactly that
                // share.
                //
                // A light with a shadow link is in that position too, for a
                // different reason. Its shadow link says which geometry blocks
                // *this* light, and only a shadow ray can ask that: a scattered
                // ray that reaches the light has been stopped by whatever it
                // met first, linked or not, so the two strategies would be
                // estimating different transport and no weighting of them is
                // right. Next-event estimation is the one the link is defined
                // for, and it takes the light in full; the environment kernel
                // gives such a light nothing from a ray that could have been
                // weighed against this estimate.
                bool hittable = !sunSample && shadowLink < 0;
                if (hittable && emitter < frame.lightCount)
                {
                    hittable =
                        hdclaude_light_geometry_visible(lights.values[emitter]);
                }

                float weight = 1.0;
                if (hittable)
                {
                    weight = hdclaude_mis_weight(lightSample.pdf * selectionPdf,
                                                 hdclaude_bsdf.pdf);
                }

                // The closure's response is a reflectance and the light's
                // radiance is an emission, and the two are upsampled
                // differently: a reflectance is the bare spectrum, an emission
                // is that spectrum times the illuminant its RGB was authored
                // against. Multiplying two reflectances would render every lit
                // surface under an equal-energy sky nobody authored.
                vec4 lightResponse =
                    hdclaude_response_spectrum(lightOffset, lambda);

                // The interior the shadow ray crosses, if it crosses one.
                //
                // A shadow ray that reaches a light without meeting a surface
                // has not left whatever volume it started in, so when that is
                // an interior the light arrives attenuated by it -- the same
                // `exp(-sigma_t * d)` a scattered path's walk returns in
                // expectation for a flight with no collision on it. Only two
                // ways for a shadow ray to start inside one exist. The path is
                // already in an interior and the light is on the side it came
                // from; or the light is behind a transmissive surface the ray
                // *enters*, and it enters the interior of the lobe that carries
                // it, which the evaluation has just chosen as the sampling pass
                // would have (hdclaude_select_medium). A ray leaving an
                // interior, or one that never enters, is in no medium at all.
                //
                // Entering is decided exactly as the scattered path decides it
                // below -- by the geometric normal facing the view -- and not
                // from the path's record of where it is, which does not nest: a
                // path that has passed through an ice cube in a glass of juice
                // is recorded as in vacuum while it is still in juice.
                //
                // Only for a light that casts shadows. A light authored with
                // `shadow:enable` false is one no object blocks, so its
                // contribution lands with no shadow ray and nothing establishes
                // where along the line the interior ends; attenuating it over
                // the whole distance to the light treated the medium as reaching
                // all the way there. An interior's absorption is part of how an
                // object shadows, and such a light is not shadowed.
                //
                // The OpenPBR Playground's moon, sun and LED lights were read
                // as authored that way, and were not: they declare
                // `inputs:shadow:enable` with no value at all, and UsdImaging
                // hands a valueless bool to every render delegate as `false`
                // (docs/implementation-notes.md, 2026-09-16). The reasoning
                // above stands for a light genuinely authored unshadowed; that
                // scene is not one, and its gallery entry now says so.
                //
                // This used to be missing, and it only matters when the shadow
                // ray is unoccluded -- a light *inside* the medium, since any
                // light outside it is behind the far wall. There it mattered in
                // full: next-event estimation delivered the light unattenuated
                // while the scattered path attenuated it, and a light inside an
                // absorbing slab seen through a rough interface rendered with
                // the estimate's share of it as though the slab were clear.
                {
                    vec4 pathInterior = pathMedium.values[2u * path + 1u];
                    vec3 crossed = vec3(0.0);
                    if (lightInFront && pathInterior.w > 1.5)
                    {
                        crossed = pathMedium.values[2u * path + 0u].xyz;
                    }
                    else if (!lightInFront &&
                             dot(point.geometricNormal, V) > 0.0 &&
                             shadeParams.thinWalled == 0u &&
                             hdclaude_bsdf.mediumKind != HDCLAUDE_MEDIUM_NONE)
                    {
                        crossed = hdclaude_bsdf.mediumExtinction;
                    }
                    if (lightSample.castsShadows &&
                        max(max(crossed.x, crossed.y), crossed.z) > 0.0)
                    {
                        // Capped so an environment sample's unbounded distance
                        // stays finite, and zero extinction stays zero rather
                        // than becoming a product with infinity.
                        vec4 sigmaT = hdclaude_lane_extinction(crossed, lambda);
                        lightResponse *=
                            exp(-sigmaT * min(lightSample.distance, 1.0e30));
                    }
                }

                // A light with a place in the scene shines in the medium the
                // shadow ray crosses, found as the interior above is, and a
                // path takes its radiance up over n^2 -- as the environment
                // kernel does when a scattered ray meets the same light. A
                // dome, a distant light and the sun are outside every medium.
                float emitted = 1.0;
                if (emitter < frame.lightCount &&
                    lights.values[emitter].type != HDCLAUDE_LIGHT_DISTANT)
                {
                    float index = pathIndex.values[path];
                    if (!lightInFront && shadeParams.thinWalled == 0u)
                    {
                        index = dot(point.geometricNormal, V) > 0.0
                                    ? hdclaude_bsdf.mediumIndex
                                    : 1.0;
                    }
                    emitted = hdclaude_emitted_in(index);
                }

                vec4 contribution =
                    throughput * emitted *
                    lightResponse *
                    hdclaude_upsample_emission(lightSample.radiance, lambda,
                                               lightSample.colorTemperature,
                                               lightSample.temperatureScale) *
                    weight / (lightSample.pdf * selectionPdf);

                if (dot(contribution, contribution) > 0.0)
                {
                    if (!lightSample.castsShadows)
                    {
                        // Unoccluded by definition: no shadow ray, and the
                        // contribution lands directly.
                        pathRadiance.values[path] += contribution;
                    }
                    else
                    {
                        uint index = atomicAdd(counters.shadowCount, 1u);
                        if (index < frame.pathCount)
                        {
                            ShadowRay ray;
                            // Offset along the side the ray leaves on, or a
                            // transmitted shadow ray starts on the wrong side
                            // of the surface it just passed through and is
                            // occluded by it immediately.
                            ray.origin =
                                hdclaude_offset_ray(point.position, shadowNormal);
                            ray.direction = lightSample.direction;
                            ray.contribution = contribution;
                            // Stop just short of the light so the light's own
                            // backing geometry, if the scene has any, does not
                            // occlude it.
                            ray.maxDistance = lightSample.distance * 0.9999;
                            ray.path = path;
                            ray.shadowLink = shadowLink;
                            ray.pad1 = 0u;
                            shadowRays.values[index] = ray;
                        }
                    }
                }
            }
        }
    }
    // --- Caustics ------------------------------------------------------------
    //
    // A photon that has come through a smooth surface is stored if this one has
    // a lobe that is not smooth; a camera path collects the photons stored
    // around it, by those lobes. Both ask the material the same question, so it
    // is asked in one place: every call of it is a copy of the material's whole
    // graph.
    if (photon ? (pathFlags.values[path] & HDCLAUDE_PATH_CAUSTIC) != 0u
               : frame.causticPhotons > 0u)
    {
        vec3 incoming = vec3(0.0);   // towards the light
        vec4 flux = vec4(0.0);
        float radius = 1.0;
        uint chosenCell = HDCLAUDE_CAUSTIC_NONE;
        bool asks = false;
        if (!photon)
        {
            // One photon of those found stands for all of them, chosen by what
            // it carries: next to a caustic they arrive from almost the same
            // direction, and the material is then evaluated once.
            asks = hdclaude_caustic_votes(path, rng);
            radius = hdclaude_caustic_radius(point.position, false);
            vec4 spectra[HDCLAUDE_CAUSTIC_LIGHTS];
            hdclaude_caustic_spectra(lambda, spectra);
            uint gatherRng = rng ^ 0x7f4a7c15u;
            float total = 0.0;
            float chosenWeight = 0.0;
            // As far as a photon at the edge of the disc, and as high above it
            // as is allowed below.
            HDCLAUDE_CAUSTIC_FOR_EACH(point.position, radius,
                                      1.0625 * radius * radius, false, lambda,
            {
                float height = dot(offset_, point.geometricNormal);
                float inside = 1.0 - (dot(offset_, offset_) - height * height) /
                                         (radius * radius);
                // On this surface, not on another that passes within reach.
                if (inside > 0.0 && abs(height) < 0.25 * radius &&
                    hdclaude_linked(record.x,
                                    lights.values[hdclaude_caustic_light(photon)]
                                        .lightLink))
                {
                    vec4 carried =
                        hdclaude_caustic_flux(photon, spot_.w, lambda, spectra) *
                        inside;
                    float weight = dot(abs(carried), vec4(1.0));
                    total += weight;
                    if (hdclaude_random(gatherRng) * total < weight)
                    {
                        chosenWeight = weight;
                        chosenCell = photon.tag & (HDCLAUDE_CAUSTIC_CELLS - 1u);
                        incoming = -photon.direction;
                        flux = carried;
                    }
                }
            })
            if (chosenWeight > 0.0)
            {
                flux *= total / chosenWeight;
            }
        }
        bool lit = dot(flux, flux) > 0.0;
        if (photon || asks || lit)
        {
            // Towards the photon's light, or with none to ask about, whether
            // the surface scatters light from either of its sides at all.
            //
            // Written out and not as a loop over the sides, for the reason
            // given at shade().
            vec4 response = shade_rough_response(
                lit ? incoming : point.frontGeometricNormal, V, point, lambda);
            if (!lit && !(dot(response, response) > 0.0))
            {
                response = shade_rough_response(-point.frontGeometricNormal, V,
                                                point, lambda);
            }

            if (dot(response, response) > 0.0)
            {
                if (photon)
                {
                    hdclaude_caustic_store(point.position, rayDirection,
                                           throughput, path, false);
                }
                else if (lit)
                {
                    // The photons' power over the area is the light with its
                    // cosine already in it, and so is the response. A path
                    // carries L / n^2, the photons plain power.
                    //
                    // The two cosines are of two normals, and where light only
                    // grazes the true surface their ratio has no bound. It is
                    // given one, which nothing flat ever reaches.
                    float cosine =
                        max(max(abs(dot(incoming, point.geometricNormal)),
                                0.25 * abs(dot(incoming, point.shadingNormal))),
                            1.0e-3);
                    float index = pathIndex.values[path];
                    // Epanechnikov's kernel in the plane.
                    pathRadiance.values[path] +=
                        throughput * flux * response *
                        (2.0 / (3.14159265359 * radius * radius * cosine * index *
                                index));
                    hdclaude_caustic_want_photon(chosenCell, path, rng);
                }
                if (asks)
                {
                    hdclaude_caustic_want(point.position, path, rng);
                }
            }
        }
    }

    // --- Scatter -------------------------------------------------------------
    if (!photon && shadeParams.bounce + 1u >= frame.maxBounces)
    {
        pathThroughput.values[path] = vec4(0.0);
        pathRng.values[path] = rng;
        return;
    }

    // Pass 1: a direction. Pass 2: the response and density at it. Two passes
    // because a combinator can only mix densities of a common direction.
    hdclaude_sample_u = vec3(hdclaude_random(rng), hdclaude_random(rng),
                             hdclaude_random(rng));
    ClosureData sampleData = ClosureData(CLOSURE_TYPE_PT_SAMPLE, vec3(0.0), V,
                                         point.shadingNormal, point.position, 1.0);
    hdclaude_material_shade(sampleData);
    vec3 L = hdclaude_bsdf.sampledL;
    // Of the lobe that was sampled, where the evaluation below answers for the
    // closure as a whole.
    bool sampledSmooth = hdclaude_bsdf.isDelta > 0.5;

    // The interior the selected lobe encloses, read here and not later.
    //
    // It has to be read from the *sampling* pass, because that is the pass in
    // which a combinator chose a lobe, and the medium belongs to the lobe that
    // carries the path through the interface rather than to the material. Both
    // `standard_surface` and `open_pbr_surface` instantiate `subsurface_bsdf`
    // and `anisotropic_vdf` unconditionally and gate them downstream with a
    // `mix`, so every one of these materials describes two interiors and enters
    // at most one. The evaluation pass below does not select, and would leave
    // this saying whatever ran last.
    vec3 mediumExtinction = hdclaude_bsdf.mediumExtinction;
    vec3 mediumAlbedo = hdclaude_bsdf.mediumAlbedo;
    float mediumAnisotropy = hdclaude_bsdf.mediumAnisotropy;
    float mediumKind = hdclaude_bsdf.mediumKind;
    float mediumIndex = hdclaude_bsdf.mediumIndex;

    if (!(dot(L, L) > 0.5))
    {
        pathThroughput.values[path] = vec4(0.0);
        pathRng.values[path] = rng;
        return;
    }
    L = normalize(L);

    // Which side the sampled direction left on decides which closure evaluates
    // it. A refraction crosses the surface, and asking the reflection branch
    // for a direction below its horizon gets zero response and zero density --
    // the path is then terminated as impossible, and a transmissive material
    // renders black no matter how many bounces it is given. That is what the
    // glass shader ball did.
    int scatterClosure =
        dot(L, point.shadingNormal) * dot(V, point.shadingNormal) > 0.0
            ? CLOSURE_TYPE_REFLECTION
            : CLOSURE_TYPE_TRANSMISSION;

    ClosureData evalData = ClosureData(scatterClosure, L, V,
                                       point.shadingNormal, point.position, 1.0);
    vec3 scatterOffset = hdclaude_spectral_offset(evalData);
    hdclaude_material_shade(evalData);

    float pdf = hdclaude_bsdf.pdf;
    if (!(pdf > 0.0) || isnan(pdf) || isinf(pdf))
    {
        // A direction the sampler produced that the density says is
        // impossible: below the horizon, most often. Terminating is correct and
        // keeps the estimator unbiased.
        pathThroughput.values[path] = vec4(0.0);
        pathRng.values[path] = rng;
        return;
    }

    throughput *= hdclaude_response_spectrum(scatterOffset, lambda) / pdf;

    // --- Crossing into or out of an interior medium --------------------------
    //
    // Only a transmission changes which volume the path is in, and which way it
    // crossed decides whether the medium is entered or left. `V` points back
    // along the incoming ray, so a geometric normal facing it means the ray
    // arrived from outside and this transmission goes *in*.
    //
    // The closure has just been evaluated, so a material with a volume has
    // published its coefficient in `hdclaude_medium_absorption`; a material
    // without one leaves it zero, which is vacuum and costs nothing. Leaving is
    // unconditional: the far side of a closed object is whatever contains it,
    // and nesting media is a scope this does not claim.
    // A thin-walled sheet has no interior (OpenPBR, "Thin-walled mode"), so a
    // path that passes through one is in whatever it was in before. Whatever
    // volume the graph attached to its transmission lobe describes a bulk the
    // specification says is not there.
    if (scatterClosure == CLOSURE_TYPE_TRANSMISSION &&
        shadeParams.thinWalled == 0u)
    {
        bool goingIn = dot(point.geometricNormal, V) > 0.0;
        // Subsurface arrives here under the same name as a volume, because a
        // random walk beneath a surface and one inside a volume are the same
        // walk. `subsurface_bsdf` publishes an interior in the same terms
        // `anisotropic_vdf` does, so there is one mechanism and no priority to
        // decide between them: the lobe that was selected brought its own.
        //
        // Carried in the terms the closure published it in, including which
        // terms those are. The two closures describe an interior differently --
        // `anisotropic_vdf` by a pair of coefficients, `subsurface_bsdf` by the
        // colour that comes back out -- and only one of them needs a nonlinear
        // relation applied per wavelength, so the traversal kernel has to be
        // told which it is holding. See shaders/extend.comp.glsl.
        // `w` says two things at once, and they are genuinely different
        // questions: whether the path is *inside* -- which a clear dielectric
        // answers yes to, and which decides the relative index a closure reads
        // -- and whether there is an interior to transport through, which it
        // answers no to. Conflating them would either stop glass seeing the
        // index it is looking through, or make every refraction enter a medium
        // that is not there and be killed the moment it reached open geometry.
        pathMedium.values[2u * path + 0u] =
            goingIn ? vec4(mediumExtinction, mediumAnisotropy) : vec4(0.0);
        pathMedium.values[2u * path + 1u] =
            goingIn ? vec4(mediumAlbedo, HDCLAUDE_INSIDE + mediumKind)
                    : vec4(0.0);
        pathIndex.values[path] = goingIn ? mediumIndex : 1.0;
    }

    // What the environment kernel weighs against, if this ray misses. A delta
    // closure reports no finite density and next-event estimation skipped it,
    // so it stores zero and takes the environment in full.
    pathScatterPdf.values[path] =
        hdclaude_bsdf.isDelta < 0.5 ? pdf : 0.0;
    if (photon && !sampledSmooth)
    {
        // Stored above, if it was to be.
        pathThroughput.values[path] = vec4(0.0);
        return;
    }
    if (frame.causticPhotons > 0u)
    {
        uint flags = pathFlags.values[path];
        pathFlags.values[path] =
            !sampledSmooth ? (flags & HDCLAUDE_PATH_HERO) | HDCLAUDE_PATH_ROUGH
            : photon || (flags & HDCLAUDE_PATH_ROUGH) != 0u
                ? flags | HDCLAUDE_PATH_CAUSTIC
                : flags;
    }
    // And the surface the ray leaves, whose light links decide what an emitter
    // it reaches contributes.
    pathLastInstance.values[path] = record.x;

    // Russian roulette after a few bounces, so a long dim path is terminated
    // with a compensating weight rather than traced to the depth limit.
    if (shadeParams.bounce >= 2u && !photon)
    {
        // The path's *magnitude*, not its largest signed lane.
        //
        // A spectral packet's lanes can go negative -- a fit that leaves the
        // gamut puts them there, and the film carries negatives out to the
        // image -- and the largest signed lane of an all-negative packet is
        // negative. Clamped to the 0.05 floor, that gives a path carrying
        // plenty the minimum chance of surviving and multiplies it by twenty
        // when it does, every bounce it stays negative.
        //
        // Measured on the OpenPBR Playground at thirty-two bounces, this
        // changed nothing: it was not what made that scene burn (that was an
        // albedo above one, see `mx_translucent_bsdf.glsl`). It is corrected
        // because survival is a probability about how much a path *carries*,
        // and the sign of a spectral lane is not that.
        float survival = clamp(max(max(abs(throughput.x), abs(throughput.y)),
                                   max(abs(throughput.z), abs(throughput.w))),
                               0.05, 1.0);
        if (hdclaude_random(rng) > survival)
        {
            pathThroughput.values[path] = vec4(0.0);
            pathRng.values[path] = rng;
            return;
        }
        throughput /= survival;
    }

    if (!(dot(throughput, throughput) > 0.0))
    {
        pathThroughput.values[path] = vec4(0.0);
        pathRng.values[path] = rng;
        return;
    }

    // Offset to whichever side the scattered ray actually leaves on, so a
    // transmitted ray starts inside the surface rather than immediately
    // re-hitting the face it just passed through.
    pathOrigin.values[path] = hdclaude_offset_ray(
        point.position, dot(L, point.geometricNormal) > 0.0
                            ? point.geometricNormal
                            : -point.geometricNormal);
    pathDirection.values[path] = L;
    pathThroughput.values[path] = throughput;
    pathRng.values[path] = rng;

    // Compaction: only surviving paths enter the next bounce, so the following
    // dispatch is sized to them rather than to the original pixel count.
    uint next = atomicAdd(counters.nextActiveCount, 1u);
    nextActiveQueue.values[next] = path;
}

void main()
{
    shade();
}
