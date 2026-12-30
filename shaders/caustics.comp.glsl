#version 460
#include "path_state.glsl"
#include "caustics.glsl"

// Photons for the caustics (caustics.glsl, docs/caustics.md).

layout(local_size_x = 64) in;

layout(push_constant) uniform CausticParams {
    /// 0 turns the requests so far into the emission density; 1 emits a
    /// batch of photons into the path state, as raygen does camera rays. Once
    /// they are all traced, 2 gives each bucket its place among the sorted
    /// photons and 3 puts each photon in it.
    uint mode;
    /// This batch: its first photon, and how many.
    uint first;
    uint count;
} causticParams;

// A request is served from its own cell and those around it: mostly the next
// ones, because water bends light by a fraction of its depth, and some from
// further, which is how light that arrives by reflection is found the first
// time. After that its own photons ask for it. The rest go anywhere: a cell
// hardly anybody has asked for would otherwise send a photon so seldom, and with
// so much in it, that it is a bright dot in the picture.
const float kNear = 0.6;
const float kFar = 0.25;
const int kNearReach = 1;
const int kFarReach = 6;

float requests(ivec2 cell, uint slot, int reach)
{
    uint sum = 0u;
    const int size = int(HDCLAUDE_CAUSTIC_GRID);
    for (int y = max(cell.y - reach, 0); y <= min(cell.y + reach, size - 1); ++y)
    {
        for (int x = max(cell.x - reach, 0); x <= min(cell.x + reach, size - 1); ++x)
        {
            sum += causticGuide.counts[(slot * HDCLAUDE_CAUSTIC_GRID + uint(y)) *
                                           HDCLAUDE_CAUSTIC_GRID + uint(x)];
        }
    }
    int side = 2 * reach + 1;
    return float(sum) / float(side * side);
}

void build_density(uint cell)
{
    if (cell >= HDCLAUDE_CAUSTIC_CELLS)
    {
        return;
    }
    uint slot = cell / (HDCLAUDE_CAUSTIC_GRID * HDCLAUDE_CAUSTIC_GRID);
    uint total = min(causticGuide.ringCount, HDCLAUDE_CAUSTIC_RING);
    float density = 0.0;
    if (slot < frame.causticLightCount && total > 0u)
    {
        ivec2 at = ivec2(cell % HDCLAUDE_CAUSTIC_GRID,
                         (cell / HDCLAUDE_CAUSTIC_GRID) % HDCLAUDE_CAUSTIC_GRID);
        density = (kNear * requests(at, slot, kNearReach) +
                   kFar * requests(at, slot, kFarReach)) / float(total) +
                  (1.0 - kNear - kFar) /
                      float(frame.causticLightCount * HDCLAUDE_CAUSTIC_GRID *
                            HDCLAUDE_CAUSTIC_GRID);
    }
    causticGuide.density[cell] = density;
}

void main()
{
    if (causticParams.mode == 0u)
    {
        build_density(gl_GlobalInvocationID.x);
        // Long before the count wraps, which would empty a full ring.
        if (gl_GlobalInvocationID.x == 0u &&
            causticGuide.ringCount >= (1u << 31))
        {
            causticGuide.ringCount = HDCLAUDE_CAUSTIC_RING;
        }
        return;
    }

    // In whatever order the buckets come: only a bucket's own photons have to be
    // together, so there is no prefix sum to take.
    if (causticParams.mode == 2u)
    {
        uint bucket = gl_GlobalInvocationID.x;
        uint held = causticBuckets.values[bucket].y;
        if (held > 0u)
        {
            causticBuckets.values[bucket] =
                uvec2(atomicAdd(causticGuide.sorted, held));
            atomicOr(causticGuide.occupied[bucket >> 5u], 1u << (bucket & 31u));
        }
        return;
    }
    if (causticParams.mode == 3u)
    {
        uint from = gl_GlobalInvocationID.x;
        if (from < min(causticGuide.photonCount,
                       uint(causticPhotons.values.length())))
        {
            CausticStored stored = causticPhotons.values[from];
            uint to = atomicAdd(causticBuckets.values[stored.bucket].y, 1u);
            causticSpots.values[to] = stored.spot;
            causticSorted.values[to] = stored.photon;
        }
        return;
    }

    uint index = gl_GlobalInvocationID.x;
    if (index >= causticParams.count)
    {
        return;
    }
    uint rng = hdclaude_seed(causticParams.first + index, frame.sampleIndex,
                             0x5ca571c5u);

    vec4 flux = vec4(0.0);
    vec3 origin = vec3(0.0);
    vec3 direction = vec3(0.0, 0.0, 1.0);
    uint cell = 0u;
    // Spread evenly, where a path's are drawn by how much the eye makes of them:
    // hdclaude_caustic_flux counts on it.
    const float range = kHdclaudeLambdaMax - kHdclaudeLambdaMin;
    vec4 lambda = fract(hdclaude_random(rng) + vec4(0.0, 0.25, 0.5, 0.75)) * range +
                  kHdclaudeLambdaMin;

    uint total = min(causticGuide.ringCount, HDCLAUDE_CAUSTIC_RING);
    if (total > 0u)
    {
        uint request = causticGuide.ring[
            min(uint(hdclaude_random(rng) * float(total)), total - 1u)];
        uint slot = request / (HDCLAUDE_CAUSTIC_GRID * HDCLAUDE_CAUSTIC_GRID);
        ivec2 at = ivec2(request % HDCLAUDE_CAUSTIC_GRID,
                         (request / HDCLAUDE_CAUSTIC_GRID) % HDCLAUDE_CAUSTIC_GRID);
        float kind = hdclaude_random(rng);
        int reach = kind < kNear ? kNearReach : kFarReach;
        int side = 2 * reach + 1;
        at += ivec2(min(int(hdclaude_random(rng) * float(side)), side - 1),
                    min(int(hdclaude_random(rng) * float(side)), side - 1)) - reach;
        if (kind >= kNear + kFar)
        {
            slot = min(uint(hdclaude_random(rng) * float(frame.causticLightCount)),
                       frame.causticLightCount - 1u);
            at = ivec2(vec2(hdclaude_random(rng), hdclaude_random(rng)) *
                       float(HDCLAUDE_CAUSTIC_GRID));
        }
        vec2 within = vec2(hdclaude_random(rng), hdclaude_random(rng));
        vec2 coneU = vec2(hdclaude_random(rng), hdclaude_random(rng));

        // Off the grid is off the scene.
        if (all(greaterThanEqual(at, ivec2(0))) &&
            all(lessThan(at, ivec2(HDCLAUDE_CAUSTIC_GRID))))
        {
            cell = (slot * HDCLAUDE_CAUSTIC_GRID + uint(at.y)) *
                       HDCLAUDE_CAUSTIC_GRID + uint(at.x);
            uint light = frame.causticLights[slot];
            Light source = lights.values[light];
            vec2 square = (vec2(at) + within) / float(HDCLAUDE_CAUSTIC_GRID) * 2.0 -
                          1.0;
            vec3 t, b;
            if (source.type != HDCLAUDE_LIGHT_DISTANT)
            {
                // A point on the sphere around the lamp, and one on the lamp as
                // that point sees it.
                vec2 cap = hdclaude_caustic_cap(source);
                float sine = length(square) * cap.y;
                if (length(square) < 1.0)
                {
                    vec3 forward = normalize(source.direction);
                    hdclaude_light_basis(forward, t, b);
                    vec2 around = square / max(length(square), 1.0e-20);
                    vec3 outward = normalize(
                        (t * around.x + b * around.y) *
                            (2.0 * sine * sqrt(max(1.0 - sine * sine, 0.0))) +
                        forward * (1.0 - 2.0 * sine * sine));
                    vec3 target = source.position + outward * cap.x;
                    LightSample toLamp = hdclaude_sample_light(light, target, coneU);

                    float side = 4.0 * cap.x * cap.y / float(HDCLAUDE_CAUSTIC_GRID);
                    float perArea = causticGuide.density[cell] / (side * side);
                    float whole = max(max(source.radiance.x, source.radiance.y),
                                      source.radiance.z);
                    if (perArea > 0.0 && toLamp.pdf > 0.0 && whole > 0.0)
                    {
                        // Its cone's share of it, as a number: the light's
                        // colour is put in when the photon is collected.
                        float shaped = max(max(toLamp.radiance.x, toLamp.radiance.y),
                                           toLamp.radiance.z) / whole;
                        flux = vec4(shaped * abs(dot(toLamp.direction, outward)) /
                                    (toLamp.pdf * perArea *
                                     float(frame.causticPhotons)));
                        // Where a shadow ray towards it would have stopped.
                        origin = target +
                                 toLamp.direction * (toLamp.distance * 0.9999);
                        direction = -toLamp.direction;
                    }
                }
            }
            else
            {
                LightSample toLight =
                    hdclaude_sample_light(light, frame.causticScene.xyz, coneU);
                vec3 axis = normalize(-source.direction);
                hdclaude_light_basis(axis, t, b);

                // A point on the plane through the scene's centre facing the light,
                // backed off along the ray's own direction to outside the scene.
                float extent = frame.causticScene.w;
                float larger;
                vec2 plane = hdclaude_caustic_spread(
                                 square, hdclaude_caustic_focus(t, b), larger) *
                             extent;
                origin = frame.causticScene.xyz + t * plane.x + b * plane.y +
                         toLight.direction * (2.0 * extent);
                direction = -toLight.direction;

                float cellSide = 2.0 * extent / float(HDCLAUDE_CAUSTIC_GRID);
                float perArea =
                    causticGuide.density[cell] / (cellSide * cellSide * larger);
                if (perArea > 0.0 && toLight.pdf > 0.0)
                {
                    flux = vec4(dot(toLight.direction, axis) /
                                (toLight.pdf * perArea * float(frame.causticPhotons)));
                }
            }
        }
    }

    pathOrigin.values[index] = origin;
    pathDirection.values[index] = direction;
    pathWavelengths.values[index] = lambda;
    pathThroughput.values[index] = flux;
    pathIndex.values[index] = 1.0;
    pathRadiance.values[index] = vec4(0.0);
    // The cell it left by, which is what a camera path that uses it asks for.
    pathPixel.values[index] = cell;
    pathRng.values[index] = rng;
    pathScatterPdf.values[index] = 0.0;
    // Not a caustic until it has crossed something smooth (shade.comp.glsl).
    pathFlags.values[index] = 0u;
    pathLastInstance.values[index] = -1;
    pathMedium.values[2u * index + 0u] = vec4(0.0);
    pathMedium.values[2u * index + 1u] = vec4(0.0);

    if (dot(flux, flux) > 0.0)
    {
        activeQueue.values[atomicAdd(counters.activeCount, 1u)] = index;
    }
}
