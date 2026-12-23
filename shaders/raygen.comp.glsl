#version 460
#include "path_state.glsl"

// Camera rays, one per pixel, and the initial path state.
//
// Every slot starts active: compaction happens after the first bounce, so this
// kernel writes the queue densely rather than through an atomic.

layout(local_size_x = 8, local_size_y = 8) in;

void main()
{
    uvec2 pixel = gl_GlobalInvocationID.xy;
    if (pixel.x >= frame.resolution.x || pixel.y >= frame.resolution.y)
    {
        return;
    }
    uint index = pixel.y * frame.resolution.x + pixel.x;

    uint rng = hdclaude_seed(index, frame.sampleIndex, 0u);

    // Subpixel jitter. Uniform within the pixel: a reconstruction filter is
    // a film concern and is not folded into the sampling here.
    //
    // An interactive frame carries one offset for the whole frame, because
    // the backend that will reconstruct it has to be told where the sample
    // landed. A reference render draws one per sample, which is the correct
    // estimator for an average of hundreds and has no single offset to
    // report.
    vec2 jitter = frame.useFixedJitter != 0u
                      ? vec2(0.5) + frame.jitter
                      : vec2(hdclaude_random(rng), hdclaude_random(rng));
    vec2 uv = (vec2(pixel) + jitter) / vec2(frame.resolution);

    // Right-handed camera looking down -Z, matching USD's convention, so a
    // camera transform arriving from Hydra needs no handedness fix-up.
    //
    // Row 0 of the film is the *bottom* of the image, which is Hydra's render
    // buffer convention -- hdEmbree builds its NDC the same way. Negating y
    // here instead would put row 0 at the top and hand every Hydra host an
    // upside-down image, which is what it did until this line was corrected.
    vec2 ndc = uv * 2.0 - 1.0;

    // Through the host's own projection, unprojected. A field of view and an
    // aspect describe only a symmetric frustum, and a host need not hand one:
    // a window offset, a film offset, or a viewport framing a camera it does
    // not match all put the frustum off-centre, and a ray built from the two
    // numbers then lands beside the pixel the host drew there -- and beside
    // the depth this frame reports for it, which is computed through the full
    // matrix. Any point on the pixel's line will do, since the ray starts at
    // the eye; NDC z = 0 is well inside the frustum and well conditioned.
    //
    // An orthographic projection has no eye. Its rays are parallel, and each
    // starts where the pixel meets the near plane: nearer than that the host
    // draws nothing, and the depth AOV, 0 at the near plane, has no value for
    // it. The direction is near to far through the same matrix, so an oblique
    // projection is followed too.
    vec3 originCamera = vec3(0.0);
    vec3 directionCamera;
    if (frame.cameraRays == 1u)
    {
        vec4 onLine = frame.clipToView * vec4(ndc, 0.0, 1.0);
        directionCamera = normalize(onLine.xyz / onLine.w);
    }
    else if (frame.cameraRays == 2u)
    {
        vec4 nearPoint = frame.clipToView * vec4(ndc, -1.0, 1.0);
        vec4 farPoint = frame.clipToView * vec4(ndc, 1.0, 1.0);
        originCamera = nearPoint.xyz / nearPoint.w;
        directionCamera = normalize(farPoint.xyz / farPoint.w - originCamera);
    }
    else
    {
        directionCamera = normalize(vec3(ndc.x * frame.tanHalfFov * frame.aspect,
                                         ndc.y * frame.tanHalfFov,
                                         -1.0));
    }

    vec3 origin = (frame.cameraToWorld * vec4(originCamera, 1.0)).xyz;
    // The near plane as the front of the camera: nothing nearer is seen, and
    // the ray is in whatever medium its own point of that plane is in.
    bool fromNearPlane = frame.cameraNearClip != 0u;
    if (fromNearPlane)
    {
        origin = hdclaude_near_point(ndc);
    }
    vec3 direction = normalize((frame.cameraToWorld * vec4(directionCamera, 0.0)).xyz);

    pathOrigin.values[index] = origin;
    pathDirection.values[index] = direction;
    // The hero packet, drawn once and held for the life of the path. Its own
    // random number, taken before the pixel's, so the wavelength sequence is
    // decorrelated from the lens and light sequences rather than sharing their
    // stratification.
    pathWavelengths.values[index] = hdclaude_sample_hero(hdclaude_random(rng));
    // The camera reads radiance in the medium it is in, and a path carries
    // L / n^2 (pathIndex in path_state.glsl). A facing-ratio frame shows
    // colours, not light, so it has nothing to scale.
    //
    // From the near plane, the plane is the glass of a housing with air behind
    // it, and the camera reads radiance in that air, whichever side of the
    // water a pixel is on. Read in the medium instead, the part of a frame
    // under the water would be n^2 brighter than the part above it.
    float cameraIndex = frame.facingRatio != 0u || fromNearPlane
                            ? 1.0
                            : cameraMedium.slots[0].index;
    pathThroughput.values[index] = vec4(cameraIndex * cameraIndex);
    pathIndex.values[index] = cameraIndex;
    pathRadiance.values[index] = vec4(0.0);
    pathPixel.values[index] = index;
    pathRng.values[index] = rng;
    // No scattering produced this ray, so a miss takes the environment in
    // full rather than a weighted share of it.
    pathScatterPdf.values[index] = 0.0;
    // The full packet, until a dispersive surface forces a choice of one.
    pathHeroOnly.values[index] = 0u;
    // No surface yet, so no light link to answer to.
    pathLastInstance.values[index] = -1;
    // A camera ray starts in the medium the camera is in: vacuum, unless the
    // call's camera-medium probe found a material enclosing the eye and that
    // material an interior (docs/camera-medium.md). Written as a transmission
    // into it would write it, so everything downstream -- the walk, the
    // relative index a dielectric reads, the shadow ray's attenuation -- is
    // the path that refracted in.
    //
    // From the near plane it starts in vacuum here, and `extend` in its
    // near-plane mode, which runs next, puts it in the medium its own starting
    // point is in: this kernel traces nothing.
    pathMedium.values[2u * index + 0u] =
        fromNearPlane ? vec4(0.0) : cameraMedium.slots[0].interior[0];
    pathMedium.values[2u * index + 1u] =
        fromNearPlane ? vec4(0.0) : cameraMedium.slots[0].interior[1];
    activeQueue.values[index] = index;

    if (index == 0u)
    {
        counters.activeCount = frame.resolution.x * frame.resolution.y;
        counters.nextActiveCount = 0u;
        counters.shadowCount = 0u;
    }
}
