#version 460
#include "path_state.glsl"

// Fold each path's accumulated radiance into the film.
//
// Everything the path gathered is already in its radiance: emission, the
// environment, and every unoccluded shadow contribution. This kernel is where
// four wavelengths become a colour, and it is the only place in the renderer
// that RGB appears on the way out.
//
// The estimator, written out: XYZ is the integral of L(lambda) times the colour
// matching functions, and the packet estimates it by averaging its lanes, each
// divided by the density it was drawn with. That density is the *hero's* for
// every lane -- a rotated lane is the hero shifted and wrapped, which is a
// bijection with unit Jacobian, so its density at the value it took is the
// hero's own. Dividing by each lane's own density instead is biased by about
// forty per cent, silently, and converges just as smoothly.
//
// The normalisation is the illuminant's luminous integral, matching the
// upsampling on the way in, so a white surface under a white light resolves to
// white rather than to whatever the illuminant's absolute power happens to be.
//
// A sample that is not finite is counted and left out. One of them added would
// be the pixel's value for the rest of the render, however many good samples
// follow. The count is what says that an estimator is broken: the render pass
// warns of it, and the gallery and the tests fail on it.

layout(local_size_x = 64) in;

/// By the bits, because a compiler may assume that there is no NaN and answer
/// `isnan` without looking.
bool film_not_finite(vec3 value)
{
    return any(equal(floatBitsToUint(value) & uvec3(0x7F800000u),
                     uvec3(0x7F800000u)));
}

void main()
{
    uint path = gl_GlobalInvocationID.x;
    if (path >= frame.pathCount)
    {
        return;
    }
    uint pixel = pathPixel.values[path];
    vec4 radiance = pathRadiance.values[path];
    vec4 lambda = pathWavelengths.values[path];

    float density = hdclaude_wavelength_pdf(lambda.x);
    vec3 xyz = vec3(0.0);
    if (density > 0.0)
    {
        for (int lane = 0; lane < 4; ++lane)
        {
            xyz += hdclaude_spectral_row(lambda[lane]).xyz * radiance[lane];
        }
        xyz *= frame.spectralNormalisation / (4.0 * density);
    }

    // XYZ (D65-adapted) to the working colour space: `XyzToLinearSrgb` in
    // the default, lin_rec709 (hdclaude/core/color_space.h).
    vec3 rgb = hdclaude_xyz_to_working(xyz);

    // A facing-ratio frame carries colour rather than a spectrum, so there is
    // nothing to integrate (hdclaude_film_emission).
    if (frame.facingRatio != 0u)
    {
        rgb = radiance.rgb;
    }

    // No atomic: one path per pixel, so this invocation owns the entry. See the
    // note on the film buffer in path_state.glsl.
    if (film_not_finite(rgb))
    {
        // The pixel's own count goes without it too, so what is left is the
        // mean of the samples that were kept.
        atomicAdd(counters.nonFiniteSamples, 1u);
        return;
    }
    accumulation.values[pixel] += vec4(rgb, 1.0);

    // The denoiser's guides, from the surface guides this sample's first bounce
    // wrote for this pixel (guides.comp.glsl, shade.comp.glsl). The albedo is
    // the closures' diffuse and specular albedo together, which is OIDN's
    // definition: the reflectivity a surface would have under uniform white
    // light. A clear dielectric reports its transmission tint, about one, as
    // OIDN asks of a delta surface. Where nothing was hit the guides hold
    // their clear values, an albedo of one half and no normal.
    if (frame.denoiseGuides != 0u)
    {
        vec4 surface = guideSurface.values[3u * pixel];
        vec3 albedo = min(guideSurface.values[3u * pixel + 1u].rgb +
                              guideSurface.values[3u * pixel + 2u].rgb,
                          vec3(1.0));
        denoiseGuides.values[2u * pixel] += vec4(albedo, 1.0);
        denoiseGuides.values[2u * pixel + 1u] += vec4(surface.xyz, 0.0);
    }
}
