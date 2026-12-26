#version 460
#extension GL_EXT_ray_query : require
// hdclaude:opacity-library
#include "path_state.glsl"
#include "cutout.glsl"
#include "fog.glsl"
#include "meniscus.glsl"
#include "caustics.glsl"

// Closest-hit traversal for the active queue, and the volumetric walk that
// happens on the way.
//
// Writes a hit record and nothing about *shading*. Keeping shading out of this
// kernel is what lets the next one be dispatched per material, which is the
// whole reason the integrator is wavefront (docs/architecture.md 2).
//
// The medium walk lives here rather than in a kernel of its own because a
// scattering event is not a shading event: it has no material, so the
// per-material sort has no bin for it, and a path that scatters needs another
// traversal rather than another shade. Doing the whole walk inside one
// invocation keeps the wavefront's shape -- a path still leaves this kernel
// with exactly one surface hit -- at the cost of a loop bounded by its own
// roulette rather than by the bounce count.
//
// What that costs: no next-event estimation at a scattering vertex of an
// *interior*. Light reaches the medium by entering it and is found when the
// walk leaves, so the estimate is unbiased and noisier than one that also
// sampled lights from inside. That is the same trade the integrator already
// makes for a delta closure, and it is recorded rather than hidden.
//
// Fog volumes are walked here too, after the nearest surface is known, and a
// collision in fog *does* sample a light: a fog's boundary deviates nothing,
// so the line from the collision to the lamp is a real path (fog.glsl,
// docs/fog-volumes.md).

layout(local_size_x = 64) in;

// Long enough that roulette, not the cap, ends a walk in any medium worth
// rendering; short enough that a mis-authored one cannot hang the kernel.
const int kMaxWalkSteps = 256;

layout(push_constant) uniform ExtendParams {
    /// Which bounce this dispatch is, counted from zero. A cull volume asks --
    /// its flags are about whether a ray is still the camera's -- and so does
    /// a scattering vertex in fog, which ends the path on the last one.
    uint bounce;
    /// 0 traces the active queue. 1 builds the fog majorants instead, one
    /// invocation per sample point (fog.glsl); a pass of this kernel rather
    /// than a kernel of its own because it needs exactly the traversal
    /// library this kernel is compiled with. 2 finds the material enclosing
    /// the camera, in one invocation, for the same reason
    /// (extend_camera_medium). 3 puts each ray that starts on the near plane in
    /// the medium its starting point is in (extend_near_plane).
    uint mode;
} extendParams;

// One closest-hit query over [tMin, tMax], meeting only the placements whose
// TLAS mask shares a bit with `cullMask`, and keeping the nearest hit in the
// outputs. They are left as they were when nothing is met, so a caller can
// trace a ray in several stretches and stop at the first that hits.
//
// With `exceptions`, every candidate -- triangles included -- is handed to the
// shader, and a hit is kept only if the cull volumes among `volumes` that link
// the hit placement do not cull it (docs/cull-volumes.md 2.1). Without it the
// query leaves opacity to the instances: an opaque one is committed by the
// implementation, and a triangle of one with a cut-out material is handed to
// the loop to ask that material whether the ray meets it (cutout.glsl).
//
// `key` names this traversal for the cut-out coin.
void extend_trace_chunk(uint chunk, vec3 origin, vec3 direction, float tMin,
                        float tMax, uint cullMask, bool exceptions,
                        uint volumes, uint path, uint key,
                        inout bool hitGeometry, inout float tGeometry,
                        inout vec2 barycentrics, inout int instance,
                        inout int primitive)
{
    rayQueryEXT query;
    rayQueryInitializeEXT(query, hdclaude_chunk(chunk),
                          exceptions ? gl_RayFlagsNoOpaqueEXT
                                     : gl_RayFlagsNoneEXT,
                          cullMask, origin, tMin, direction, tMax);
    while (rayQueryProceedEXT(query))
    {
        // Reached by the exception query, which hands every triangle to the
        // shader so that its own cull links can be asked about the hit, and by
        // a triangle of a cut-out placement.
        if (rayQueryGetIntersectionTypeEXT(query, false) ==
            gl_RayQueryCandidateIntersectionTriangleEXT)
        {
            int candidateInstance =
                (hdclaude_chunk_base(chunk) + rayQueryGetIntersectionInstanceIdEXT(query, false));
            float candidateT = rayQueryGetIntersectionTEXT(query, false);
            if (!(exceptions &&
                  hdclaude_cull_point(
                      candidateT,
                      instanceCullLinks.values[hdclaude_attribute(int(candidateInstance))] & volumes)) &&
                hdclaude_candidate_present(
                    key, candidateInstance,
                    rayQueryGetIntersectionPrimitiveIndexEXT(query, false),
                    rayQueryGetIntersectionBarycentricsEXT(query, false),
                    origin, direction, candidateT))
            {
                rayQueryConfirmIntersectionEXT(query);
            }
            continue;
        }

        // A box is only ever a *candidate*. Triangle geometry is committed
        // by the implementation; a curve's box says "the segment inside me
        // might be hit", and this is where that question is answered.
        if (rayQueryGetIntersectionTypeEXT(query, false) ==
            gl_RayQueryCandidateIntersectionAABBEXT)
        {
            int candidateInstance =
                (hdclaude_chunk_base(chunk) + rayQueryGetIntersectionInstanceIdEXT(query, false));
            InstanceGeometry candidateGeometry =
                hdclaude_instance(int(candidateInstance));
            if (candidateGeometry.splats != 0ul &&
                frame.splatTransport == HDCLAUDE_SPLAT_COVERAGE)
            {
                // A Gaussian splat. The box says a particle's support is
                // somewhere ahead; what decides whether the ray stops is the
                // kernel's response at its peak along the ray, times the
                // particle's opacity, taken as the probability that this
                // particle covers the ray. The nearest particle that accepts
                // is committed, and Vulkan's own closest-hit rule is what
                // makes that the front-to-back answer -- nothing here sorts
                // anything (docs/gaussian-splats.md 3).
                int candidateSplat =
                    rayQueryGetIntersectionPrimitiveIndexEXT(query, false);
                Splat splat = hdclaude_splat(candidateGeometry.splats,
                                             candidateSplat);

                vec3 candidateOrigin =
                    rayQueryGetIntersectionObjectRayOriginEXT(query, false);
                vec3 candidateDirection =
                    rayQueryGetIntersectionObjectRayDirectionEXT(query, false);

                float committedT =
                    rayQueryGetIntersectionTypeEXT(query, true) !=
                            gl_RayQueryCommittedIntersectionNoneEXT
                        ? rayQueryGetIntersectionTEXT(query, true)
                        : 1.0e30;

                // The peak is searched over the *ray*, not over the part of
                // it that is still unoccluded, and the committed distance is
                // applied afterwards. Those are not the same thing, and
                // conflating them is a real defect that measured itself: a
                // particle behind the committed hit had its peak clamped
                // onto that hit, evaluated its falloff there instead of at
                // its own centre, and generated an intersection at exactly
                // the committed distance -- where the driver was free to
                // prefer either. Two particles whose composite should have
                // been 0.6 and 0.32 came out 0.48 and 0.51, which is the
                // signature of the nearer one winning only half the time.
                float hit;
                float response;
                if (hdclaude_splat_peak(splat, candidateGeometry.splatKernel,
                                        candidateOrigin, candidateDirection,
                                        rayQueryGetRayTMinEXT(query), 1.0e30,
                                        hit, response) &&
                    hit < min(committedT, tMax) &&
                    !(exceptions &&
                      hdclaude_cull_point(
                          hit, instanceCullLinks.values[hdclaude_attribute(int(candidateInstance))] &
                                   volumes)))
                {
                    // Clamped because this is a probability. The opacity is
                    // carried as authored -- an asset outside [0, 1] is
                    // reported rather than corrected -- so the clamp belongs
                    // here, where the number is used as one, and not on the
                    // data.
                    float alpha = clamp(splat.opacity * response, 0.0, 1.0);
                    float coin = hdclaude_splat_coin(path, frame.sampleIndex,
                                                     candidateInstance,
                                                     candidateSplat);
                    if (coin < alpha)
                    {
                        rayQueryGenerateIntersectionEXT(query, hit);
                    }
                }
            }
            else if (candidateGeometry.segments != 0ul)
            {
                int candidateSegment =
                    rayQueryGetIntersectionPrimitiveIndexEXT(query, false);
                SegmentBuffer curveSegments =
                    SegmentBuffer(candidateGeometry.segments);
                uint base = uint(candidateSegment) * 10u;
                vec3 pa = vec3(curveSegments.values[base + 0u],
                               curveSegments.values[base + 1u],
                               curveSegments.values[base + 2u]);
                float ra = curveSegments.values[base + 3u];
                vec3 pb = vec3(curveSegments.values[base + 5u],
                               curveSegments.values[base + 6u],
                               curveSegments.values[base + 7u]);
                float rb = curveSegments.values[base + 8u];

                // The object-space ray, which is the space the segments are
                // in. Asking the query for it rather than transforming the
                // world ray keeps the two from disagreeing about a
                // non-uniform scale.
                vec3 candidateOrigin =
                    rayQueryGetIntersectionObjectRayOriginEXT(query, false);
                vec3 candidateDirection =
                    rayQueryGetIntersectionObjectRayDirectionEXT(query, false);

                float hit = hdclaude_intersect_segment(
                    candidateOrigin, candidateDirection, pa, ra, pb, rb);
                // Inside the ray's own interval, and nearer than the hit
                // already committed. A triangle hit is tested against both
                // by the implementation; a *generated* one is whatever the
                // shader says it is, so the shader owes the check. Below
                // tMin an offset ray is stopped by the surface it just
                // left, which at a curve joint is a second segment
                // coincident with the first.
                //
                // The committed hit is the half that was the crescent at
                // every curve joint (roadmap open question 5). Where two
                // segments meet, a ray that has found the surface also
                // meets the neighbouring segment's end sphere *behind* it,
                // inside the solid. Vulkan's closest hit determination
                // drops a confirmed hit with t > t_max; the driver this was
                // measured on committed it whenever that box was visited
                // later, so the surface reported depended on traversal
                // order. A chain of four segments and the one segment
                // describing the same capsule differed at 656 of 36,864
                // depths without this comparison and at none with it.
                float committedT =
                    rayQueryGetIntersectionTypeEXT(query, true) !=
                            gl_RayQueryCommittedIntersectionNoneEXT
                        ? rayQueryGetIntersectionTEXT(query, true)
                        : 1.0e30;
                if (hit >= rayQueryGetRayTMinEXT(query) &&
                    hit < min(committedT, tMax) &&
                    !(exceptions &&
                      hdclaude_cull_point(
                          hit, instanceCullLinks.values[hdclaude_attribute(int(candidateInstance))] &
                                   volumes)) &&
                    hdclaude_candidate_present(key, candidateInstance,
                                               candidateSegment, vec2(0.0),
                                               origin, direction, hit))
                {
                    rayQueryGenerateIntersectionEXT(query, hit);
                }
            }
        }
    }

    // Either kind of committed intersection is a surface. A curve reports
    // no barycentrics -- there is no triangle to have any -- and the shade
    // kernel rebuilds its geometry from the segment and the hit point.
    uint committed = rayQueryGetIntersectionTypeEXT(query, true);
    if (committed == gl_RayQueryCommittedIntersectionTriangleEXT ||
        committed == gl_RayQueryCommittedIntersectionGeneratedEXT)
    {
        hitGeometry = true;
        tGeometry = rayQueryGetIntersectionTEXT(query, true);
        barycentrics =
            committed == gl_RayQueryCommittedIntersectionTriangleEXT
                ? rayQueryGetIntersectionBarycentricsEXT(query, true)
                : vec2(0.0);
        instance = (hdclaude_chunk_base(chunk) + rayQueryGetIntersectionInstanceIdEXT(query, true));
        primitive = rayQueryGetIntersectionPrimitiveIndexEXT(query, true);
    }
}

// extend_trace_chunk through every chunk of the stage, each one asked only
// for a hit nearer than the nearest found so far. With one chunk -- every stage
// of fewer than 16.7 million placements at the default -- this is the single
// query it always was.
void extend_trace(vec3 origin, vec3 direction, float tMin, float tMax,
                  uint cullMask, bool exceptions, uint volumes, uint path,
                  uint key, inout bool hitGeometry, inout float tGeometry,
                  inout vec2 barycentrics, inout int instance,
                  inout int primitive)
{
    for (uint chunk = 0u; chunk < instances.chunkCount; ++chunk)
    {
        float nearest = hitGeometry ? min(tMax, tGeometry) : tMax;
        if (!(nearest > tMin))
        {
            break;
        }
        extend_trace_chunk(chunk, origin, direction, tMin, nearest, cullMask,
                           exceptions, volumes, path, key, hitGeometry,
                           tGeometry, barycentrics, instance, primitive);
    }
}

// The nearest surface along a ray, with cull volumes applied.
//
// A ray no volume affects is the single opaque query it always was. Otherwise
// the ray is traced in the stretches its volumes keep, nearest first, against
// the placements regular for its kind; then, if there are exceptions, once
// more over the whole ray up to the hit found, against those alone.
//
// Nothing past `reach` is met.
void extend_closest(vec3 origin, vec3 direction, float reach, bool primary,
                    uint path, uint key, out bool hitGeometry, out float tGeometry,
                    out vec2 barycentrics, out int instance,
                    out int primitive)
{
    hitGeometry = false;
    tGeometry = 1.0e30;
    barycentrics = vec2(0.0);
    instance = -1;
    primitive = -1;

    uint volumes = hdclaude_cull_volumes(primary);
    if (volumes == 0u)
    {
        extend_trace(origin, direction, 0.0, reach,
                     primary ? HDCLAUDE_MASK_CAMERA_RAYS
                             : HDCLAUDE_MASK_INDIRECT_RAYS,
                     false, 0u, path,
                     key, hitGeometry, tGeometry, barycentrics, instance,
                     primitive);
        return;
    }

    hdclaude_cull_prepare(origin, direction, volumes);
    uint regular = primary ? HDCLAUDE_MASK_PRIMARY : HDCLAUDE_MASK_SECONDARY;
    float t = 0.0;
    float stretchEnd;
    for (uint guard = 0u; guard <= HDCLAUDE_MAX_CULL_VOLUMES &&
                          hdclaude_cull_next(t, reach, volumes, stretchEnd);
         ++guard)
    {
        extend_trace(origin, direction, t, stretchEnd, regular, false, volumes,
                     path, key, hitGeometry, tGeometry, barycentrics, instance,
                     primitive);
        if (hitGeometry)
        {
            break;
        }
        t = stretchEnd;
    }

    if ((frame.cullExceptions & (primary ? 1u : 2u)) != 0u)
    {
        extend_trace(origin, direction, 0.0, min(tGeometry, reach),
                     primary ? HDCLAUDE_MASK_PRIMARY_EXCEPTION
                             : HDCLAUDE_MASK_SECONDARY_EXCEPTION,
                     true, volumes, path, key, hitGeometry, tGeometry,
                     barycentrics, instance, primitive);
    }
}


// --- The camera's medium (docs/camera-medium.md) -----------------------------
//
// A camera ray starts in vacuum unless something says otherwise, and nothing
// else can: a path learns it is inside a medium by refracting into it, which
// a path that *starts* inside never does. So a camera under water saw clear
// water up to the first surface, and that surface's underside as glass seen
// from the air -- no total internal reflection, no Snell's window.
//
// What decides it here is the rule the shade kernel already applies to every
// transmission: the geometric normal faces out, so a ray that meets a surface
// from behind is leaving what that surface encloses. The camera is inside a
// material when, in every one of the probe directions, the *first* surface of
// that material the ray meets is met from behind.
//
// Per material rather than per placement, because a large body of water is
// rarely one mesh: an ocean is a tiled surface, each tile its own instance,
// closed underneath by a skirt and a floor that are other meshes again. All of
// them bound to the one material is what makes them one boundary.
//
// Every direction, rather than one or most, because a single-sided sheet
// encloses nothing and must not be read as enclosing the camera: a window pane
// seen from behind, or an ocean surface that was never closed, is met from
// behind along some directions and not met at all along the others. Six
// directions, a rotated frame so that none of them runs along the axis-aligned
// seams a tiled surface is made of.
//
// The innermost enclosing material wins, which for nested closed boundaries is
// the one met first along any direction. Whether it is a medium at all -- a
// closed opaque room encloses the camera too -- is the material's to say, and
// the shade kernel's camera-medium mode asks it.

const uint kCameraMediumDirections = 6u;
const uint kCameraMediumCandidates = 8u;
const uint kCameraMediumSeen = 16u;
const uint kCameraMediumCrossings = 64u;
/// Points probed along each side of the near plane, corner to corner.
const uint kCameraMediumNearPoints = 5u;

/// The materials enclosing one point, innermost first, with the hit each was
/// found by.
struct CameraEnclosure {
    uint count;
    uint material[kCameraMediumCandidates];
    ivec4 record[kCameraMediumCandidates];
    vec3 position[kCameraMediumCandidates];
};

vec3 extend_camera_medium_direction(uint index)
{
    // An arbitrary rotation, fixed so that the answer is the same every call.
    const mat3 frameAxes = mat3(
        vec3(0.8231, 0.4546, 0.3404),
        vec3(-0.4087, 0.8890, -0.2063),
        vec3(-0.3964, 0.0545, 0.9165));
    vec3 axis = frameAxes[index >> 1u];
    return normalize((index & 1u) == 0u ? axis : -axis);
}

void extend_camera_enclosure(vec3 eye, out CameraEnclosure enclosure)
{
    enclosure.count = 0u;

    uint candidateMaterial[kCameraMediumCandidates];
    uint candidateBehind[kCameraMediumCandidates];
    ivec4 candidateRecord[kCameraMediumCandidates];
    vec3 candidatePosition[kCameraMediumCandidates];
    uint candidates = 0u;

    for (uint d = 0u; d < kCameraMediumDirections; ++d)
    {
        vec3 direction = extend_camera_medium_direction(d);
        // The materials this direction has already met once. A material's
        // first surface along the ray is the only one that answers.
        uint seen[kCameraMediumSeen];
        uint seenCount = 0u;
        uint resolved = 0u;
        float t = 0.0;
        for (uint crossing = 0u; crossing < kCameraMediumCrossings; ++crossing)
        {
            bool hitGeometry = false;
            float tHit = 1.0e30;
            vec2 barycentrics = vec2(0.0);
            int instance = -1;
            int primitive = -1;
            extend_trace(eye, direction, t, 1.0e30, HDCLAUDE_MASK_INDIRECT_RAYS,
                         false, 0u, 0u, 0x9e3779b9u + d, hitGeometry, tHit,
                         barycentrics, instance, primitive);
            if (!hitGeometry)
            {
                break;
            }
            // Past this hit, by an amount relative to its distance so that a
            // stage in centimetres steps as surely as one in metres. Coincident
            // surfaces -- the shared edge of two tiles -- are met once.
            t = tHit + max(1.0e-5 * tHit, 1.0e-6);

            InstanceGeometry geometry = hdclaude_instance(instance);
            if (geometry.splats != 0ul || geometry.segments != 0ul)
            {
                continue;   // a particle or a curve encloses nothing
            }
            uint material = hdclaude_instance_material(instance, primitive);
            bool already = false;
            for (uint s = 0u; s < seenCount; ++s)
            {
                already = already || seen[s] == material;
            }
            if (already)
            {
                continue;
            }
            if (seenCount < kCameraMediumSeen)
            {
                seen[seenCount++] = material;
            }

            ivec4 record = ivec4(instance, primitive,
                                 floatBitsToInt(barycentrics.x),
                                 floatBitsToInt(barycentrics.y));
            vec3 position = eye + direction * tHit;
            SurfacePoint point = hdclaude_reconstruct(record, direction, position);
            bool fromBehind = dot(point.geometricNormal, direction) > 0.0;

            if (d == 0u)
            {
                // Only a material met from behind in the first direction can
                // enclose the camera, so only those are followed further.
                if (fromBehind && candidates < kCameraMediumCandidates)
                {
                    candidateMaterial[candidates] = material;
                    candidateBehind[candidates] = 1u;
                    candidateRecord[candidates] = record;
                    candidatePosition[candidates] = position;
                    ++candidates;
                }
                continue;
            }

            for (uint c = 0u; c < candidates; ++c)
            {
                if (candidateMaterial[c] == material)
                {
                    if (fromBehind)
                    {
                        candidateBehind[c] |= 1u << d;
                    }
                    resolved |= 1u << c;
                }
            }
            // Every candidate has answered for this direction.
            if (d > 0u && resolved == (1u << candidates) - 1u)
            {
                break;
            }
        }
        if (d == 0u && candidates == 0u)
        {
            return;   // nothing is even met from behind: open air
        }
    }

    // In the order the first direction met them, so the first that every
    // direction agrees on is the innermost.
    const uint everyDirection = (1u << kCameraMediumDirections) - 1u;
    for (uint c = 0u; c < candidates; ++c)
    {
        if (candidateBehind[c] == everyDirection)
        {
            uint slot = enclosure.count++;
            enclosure.material[slot] = candidateMaterial[c];
            enclosure.record[slot] = candidateRecord[c];
            enclosure.position[slot] = candidatePosition[c];
        }
    }
}

bool extend_encloses(CameraEnclosure enclosure, uint material)
{
    for (uint c = 0u; c < enclosure.count; ++c)
    {
        if (enclosure.material[c] == material)
        {
            return true;
        }
    }
    return false;
}

/// Ask `material` what it encloses, unless it is asked already or no slot is
/// left. `used` counts the slots taken.
void extend_ask_camera_medium(inout uint used, CameraEnclosure enclosure,
                              uint which, bool eyeInside, bool crossesNear)
{
    uint material = enclosure.material[which];
    for (uint s = 0u; s < used; ++s)
    {
        if (cameraMedium.slots[s].material == material)
        {
            return;
        }
    }
    if (used == HDCLAUDE_CAMERA_MEDIA)
    {
        return;
    }
    uint slot = used++;
    cameraMedium.slots[slot].material = material;
    cameraMedium.slots[slot].record = enclosure.record[which];
    cameraMedium.slots[slot].position = vec4(enclosure.position[which], 1.0);
    cameraMedium.slots[slot].direction =
        vec4(extend_camera_medium_direction(0u), 0.0);
    cameraMedium.slots[slot].eyeInside = eyeInside ? 1u : 0u;
    cameraMedium.slots[slot].crossesNear = crossesNear ? 1u : 0u;
    if (material < frame.materialCount)
    {
        dispatchArgs.values[HDCLAUDE_DISPATCH_MATERIAL + material] =
            uvec4(1u, 1u, 1u, 0u);
    }
}

void extend_camera_medium()
{
    if (gl_GlobalInvocationID.x != 0u)
    {
        return;
    }

    for (uint s = 0u; s < HDCLAUDE_CAMERA_MEDIA; ++s)
    {
        cameraMedium.slots[s].interior[0] = vec4(0.0);
        cameraMedium.slots[s].interior[1] = vec4(0.0);
        cameraMedium.slots[s].material = ~0u;
        cameraMedium.slots[s].index = 1.0;
        cameraMedium.slots[s].eyeInside = 0u;
        cameraMedium.slots[s].crossesNear = 0u;
    }
    for (uint m = 0u; m < frame.materialCount; ++m)
    {
        dispatchArgs.values[HDCLAUDE_DISPATCH_MATERIAL + m] = uvec4(0u, 1u, 1u, 0u);
    }

    uint used = 0u;
    CameraEnclosure atEye;
    extend_camera_enclosure(frame.cameraToWorld[3].xyz, atEye);

    // A surface that crosses the near plane encloses the eye and not all of the
    // plane, or part of the plane and not the eye. Those are asked first. What
    // encloses both everywhere -- the room a pool is in -- decides nothing
    // between one pixel and another.
    if (frame.cameraNearClip != 0u)
    {
        // A meniscus climbs into the picture from a water line just below it.
        float margin = 0.0;
        if (frame.meniscusScale > 0.0)
        {
            vec3 middle = hdclaude_near_point(vec2(0.0));
            margin = min(1.0, 4.0 * frame.meniscusScale /
                                  min(distance(hdclaude_near_point(vec2(1.0, 0.0)), middle),
                                      distance(hdclaude_near_point(vec2(0.0, 1.0)), middle)));
        }
        for (uint p = 0u; p < kCameraMediumNearPoints * kCameraMediumNearPoints; ++p)
        {
            vec2 across = vec2(p % kCameraMediumNearPoints,
                               p / kCameraMediumNearPoints);
            vec2 ndc = (across / float(kCameraMediumNearPoints - 1u) * 2.0 - 1.0) *
                       (1.0 + margin);
            CameraEnclosure atPoint;
            extend_camera_enclosure(hdclaude_near_point(ndc), atPoint);
            for (uint c = 0u; c < atPoint.count; ++c)
            {
                if (!extend_encloses(atEye, atPoint.material[c]))
                {
                    extend_ask_camera_medium(used, atPoint, c, false, true);
                }
            }
            for (uint c = 0u; c < atEye.count; ++c)
            {
                if (!extend_encloses(atPoint, atEye.material[c]))
                {
                    extend_ask_camera_medium(used, atEye, c, true, true);
                }
            }
        }
    }
    if (atEye.count > 0u)
    {
        extend_ask_camera_medium(used, atEye, 0u, true, false);
    }
}

/// The nearest surface of `material` along a segment, passing through anything
/// else: how far, and the surface's normal, out of what it encloses. Negative
/// when it is not met.
float extend_meet_material(vec3 origin, vec3 direction, float reach,
                           uint material, out vec3 normal)
{
    normal = vec3(0.0, 1.0, 0.0);
    float t = 0.0;
    for (uint crossing = 0u; crossing < 8u; ++crossing)
    {
        bool hitGeometry = false;
        float tHit = reach;
        vec2 barycentrics = vec2(0.0);
        int instance = -1;
        int primitive = -1;
        extend_trace(origin, direction, t, reach, HDCLAUDE_MASK_INDIRECT_RAYS,
                     false, 0u, 0u, 0x9e3779b9u, hitGeometry, tHit,
                     barycentrics, instance, primitive);
        if (!hitGeometry)
        {
            return -1.0;
        }
        InstanceGeometry geometry = hdclaude_instance(instance);
        if (geometry.splats == 0ul && geometry.segments == 0ul &&
            hdclaude_instance_material(instance, primitive) == material)
        {
            ivec4 record = ivec4(instance, primitive,
                                 floatBitsToInt(barycentrics.x),
                                 floatBitsToInt(barycentrics.y));
            SurfacePoint point = hdclaude_reconstruct(
                record, direction, origin + direction * tHit);
            // The interpolated normal, so that the rim along a tessellated
            // wave is not faceted; on the side the winding says is out.
            normal = dot(point.shadingNormal, point.geometricNormal) < 0.0
                         ? -point.shadingNormal
                         : point.shadingNormal;
            return tHit;
        }
        t = tHit + max(1.0e-5 * tHit, 1.0e-6);
    }
    return -1.0;
}

/// Follows a camera ray through the meniscus at the glass, if it starts near
/// enough to the water line to meet it (meniscus.glsl).
///
/// `inside` is the side of the scene's own water surface the ray starts on. The
/// ray is left where the rim lets it go: moved on, turned, and in the water or
/// the air, for the integrator to trace from there as it would any other. Under
/// the rim the scene's surface is no longer a surface, having water on both
/// sides, so a ray that crosses it there is put past it.
void extend_meniscus(uint path, uint slot, inout bool inside)
{
    vec3 origin = pathOrigin.values[path];
    vec3 direction = pathDirection.values[path];
    // The glass: its outward normal and two directions in it.
    vec3 middle = hdclaude_near_point(vec2(0.0));
    vec3 right = normalize(hdclaude_near_point(vec2(1.0, 0.0)) - middle);
    vec3 above = normalize(hdclaude_near_point(vec2(0.0, 1.0)) - middle);
    vec3 forward = normalize(cross(above, right));
    float ahead = dot(forward, direction);
    if (ahead < 0.0)
    {
        forward = -forward;
        ahead = -ahead;
    }
    if (!(ahead > 1.0e-3))
    {
        return;
    }

    // The nearest of the water line. A ray leaves the rim's width, which is
    // four to six capillary lengths, within that times its own slope.
    float slope = sqrt(max(1.0 - ahead * ahead, 0.0)) / ahead;
    float search = frame.meniscusScale * (4.0 + 6.0 * slope);
    uint material = cameraMedium.slots[slot].material;
    float nearest = -1.0;
    vec3 up = vec3(0.0);
    for (uint d = 0u; d < 4u; ++d)
    {
        vec3 along = (d & 2u) == 0u ? above : right;
        along = (d & 1u) == 0u ? along : -along;
        vec3 normal;
        float t = extend_meet_material(origin, along,
                                       nearest >= 0.0 ? nearest : search,
                                       material, normal);
        if (t >= 0.0)
        {
            nearest = t;
            up = normal;
        }
    }
    if (nearest < 0.0)
    {
        return;
    }
    // Again, straight up or down the glass from the surface just found.
    vec3 climb = up - dot(up, forward) * forward;
    if (!(dot(climb, climb) > 1.0e-6))
    {
        return;
    }
    climb = normalize(climb) * (inside ? 1.0 : -1.0);
    vec3 normal;
    float t = extend_meet_material(origin, climb, 1.5 * nearest + 1.0e-6,
                                   material, normal);
    if (t < 0.0)
    {
        return;
    }
    up = normal;

    Meniscus rim;
    vec3 away;
    if (!hdclaude_meniscus(forward, up, rim, away))
    {
        return;
    }

    // From here on, about the point of the water line this ray is closest to,
    // where a float resolves the rim however far it is from the world's origin.
    vec3 line = origin + climb * t;
    vec3 at = -climb * t;
    bool inWater = inside || dot(at, up) < rim.top;
    vec4 interior = cameraMedium.slots[slot].interior[0];
    vec4 interiorColour = cameraMedium.slots[slot].interior[1];
    float index = cameraMedium.slots[slot].index;
    float nudge = max(1.0e-3 * rim.top,
                      4.0e-7 * max(abs(line.x), max(abs(line.y), abs(line.z))));
    uint rng = pathRng.values[path];
    float inWaterFor = 0.0;
    bool touched = inWater != inside;
    bool swallowed = false;

    for (uint event = 0u; event < kMeniscusEvents; ++event)
    {
        vec2 from = vec2(dot(at, away), dot(at, up));
        vec2 along = vec2(dot(direction, away), dot(direction, up));

        // Where the ray leaves the rim's surroundings: past its width, back at
        // the glass, or clear of it above or below.
        float tEnd = 1.0e30;
        bool atEdge = false;
        bool atGlass = false;
        if (along.x > 1.0e-6)
        {
            tEnd = max(0.0, (rim.reach - from.x) / along.x);
            atEdge = true;
        }
        float toGlass = dot(direction, forward);
        if (toGlass < -1.0e-6)
        {
            float tGlass = max(0.0, -dot(at, forward) / toGlass);
            if (tGlass < tEnd)
            {
                tEnd = tGlass;
                atEdge = false;
                atGlass = true;
            }
        }
        if (abs(along.y) > 1.0e-6)
        {
            float tLevel = ((along.y > 0.0 ? rim.top : -0.25 * rim.top) - from.y) /
                           along.y;
            if (tLevel < tEnd)
            {
                tEnd = max(0.0, tLevel);
                atEdge = false;
                atGlass = false;
            }
        }
        if (!(tEnd > 0.0) || tEnd > 1.0e29)
        {
            break;
        }

        float tRim = hdclaude_meniscus_cross(rim, from, along, tEnd, inWater);
        // Still in the water at the rim's edge, in the sliver of it that is left
        // there above the scene's surface.
        bool throughTail = tRim < 0.0 && inWater && atEdge &&
                           from.y + along.y * tEnd > 0.0;
        float tNext = tRim >= 0.0 ? tRim : tEnd;

        // The scene, up to there. Its water surface is passed through; anything
        // else ends the rim's part and is left for the path to find.
        bool hitGeometry = false;
        float tHit = tNext;
        vec2 barycentrics = vec2(0.0);
        int instance = -1;
        int primitive = -1;
        extend_trace(line + at, direction, 0.0, tNext, HDCLAUDE_MASK_INDIRECT_RAYS,
                     false, 0u, 0u, 0x9e3779b9u, hitGeometry, tHit, barycentrics,
                     instance, primitive);
        if (hitGeometry)
        {
            InstanceGeometry geometry = hdclaude_instance(instance);
            if (!inWater || geometry.splats != 0ul || geometry.segments != 0ul ||
                hdclaude_instance_material(instance, primitive) != material)
            {
                break;
            }
            at += direction * tHit + up * (along.y < 0.0 ? -nudge : nudge);
            inWaterFor += tHit;
            touched = true;
            continue;
        }
        if (tRim < 0.0 && !throughTail)
        {
            // Back through the glass, into the housing: here, or a little way
            // above or below the rim, if nothing of the scene is before it.
            if (touched && toGlass < -1.0e-6)
            {
                bool met = false;
                if (!atGlass)
                {
                    vec3 leaving = at + direction * tEnd;
                    extend_trace(line + leaving, direction, 0.0,
                                 max(0.0, -dot(leaving, forward) / toGlass),
                                 HDCLAUDE_MASK_INDIRECT_RAYS, false, 0u, 0u,
                                 0x9e3779b9u, met, tHit, barycentrics, instance,
                                 primitive);
                }
                swallowed = !met;
            }
            break;
        }

        at += direction * tNext;
        inWaterFor += inWater ? tNext : 0.0;
        touched = true;
        if (throughTail && along.y <= 0.0)
        {
            // On its way down, into the water under the scene's surface.
            at -= up * (dot(at, up) + nudge);
            break;
        }

        // The surface of the rim, by its lean at this height; level at its edge.
        vec3 outward = up;
        if (!throughTail)
        {
            float s = clamp(dot(at, up), rim.tail, rim.top) / rim.scale;
            outward = normalize(away * (s * sqrt(max(1.0 - 0.25 * s * s, 0.0))) +
                                up * (1.0 - 0.5 * s * s));
        }
        vec3 facing = dot(outward, direction) > 0.0 ? -outward : outward;
        vec3 refracted;
        float reflectance = hdclaude_meniscus_fresnel(
            direction, facing, inWater ? index : 1.0, inWater ? 1.0 : index,
            refracted);
        if (hdclaude_random(rng) < reflectance)
        {
            direction = reflect(direction, facing);
            at += facing * (1.0e-3 * nudge);
        }
        else
        {
            direction = refracted;
            inWater = !inWater;
            at -= facing * (1.0e-3 * nudge);
        }
        if (throughTail)
        {
            if (inWater)
            {
                at -= up * (dot(at, up) + nudge);
            }
            break;
        }
    }
    if (!touched)
    {
        return;
    }

    vec4 throughput = pathThroughput.values[path];
    if (swallowed)
    {
        throughput = vec4(0.0);
    }
    else if (interiorColour.w > 1.5 && inWaterFor > 0.0)
    {
        // What the rim's water absorbs. It is millimetres deep, and what little
        // it scatters is left out.
        vec4 lambda = pathWavelengths.values[path];
        vec4 absorbed = hdclaude_lane_extinction(interior.xyz, lambda);
        vec3 authored = clamp(interiorColour.xyz, vec3(0.0), vec3(1.0));
        if (max(authored.x, max(authored.y, authored.z)) > 0.0)
        {
            vec4 colour = clamp(hdclaude_upsample(authored, lambda), vec4(0.0),
                                vec4(1.0));
            absorbed *= 1.0 - (interiorColour.w > 2.5
                                   ? hdclaude_subsurface_albedo(colour, interior.w)
                                   : colour);
        }
        throughput *= exp(-absorbed * inWaterFor);
    }
    pathThroughput.values[path] = throughput;
    pathOrigin.values[path] = line + at;
    pathDirection.values[path] = direction;
    pathRng.values[path] = rng;
    inside = inWater;
}

/// Puts a camera ray that starts on the near plane in the medium its starting
/// point is in (RenderSettings::cameraNearClip).
///
/// Whether the eye is in the medium is known. Between it and this pixel's point
/// on the plane, the last of the medium's surfaces crossed says which side the
/// point is on: met from the front it was entered, from behind it was left, and
/// with none crossed the point is where the eye is. Exact per ray, so the line
/// where water meets the plane is as smooth as the water is.
void extend_near_plane(uint path)
{
    uint slot = 0u;
    while (slot < HDCLAUDE_CAMERA_MEDIA &&
           cameraMedium.slots[slot].interior[1].w < 0.5)
    {
        ++slot;
    }
    if (slot == HDCLAUDE_CAMERA_MEDIA)
    {
        return;   // nothing around the camera has an interior
    }

    bool inside = cameraMedium.slots[slot].eyeInside != 0u;
    if (cameraMedium.slots[slot].crossesNear != 0u)
    {
        vec3 eye = frame.cameraToWorld[3].xyz;
        vec3 toPoint = pathOrigin.values[path] - eye;
        float reach = length(toPoint);
        if (!(reach > 0.0))
        {
            return;   // a near plane through the eye has nothing in between
        }
        vec3 direction = toPoint / reach;
        float t = 0.0;
        for (uint crossing = 0u; crossing < kCameraMediumCrossings; ++crossing)
        {
            bool hitGeometry = false;
            float tHit = reach;
            vec2 barycentrics = vec2(0.0);
            int instance = -1;
            int primitive = -1;
            extend_trace(eye, direction, t, reach, HDCLAUDE_MASK_INDIRECT_RAYS,
                         false, 0u, 0u, 0x9e3779b9u, hitGeometry, tHit,
                         barycentrics, instance, primitive);
            if (!hitGeometry)
            {
                break;
            }
            t = tHit + max(1.0e-5 * tHit, 1.0e-6);
            InstanceGeometry geometry = hdclaude_instance(instance);
            if (geometry.splats == 0ul && geometry.segments == 0ul &&
                hdclaude_instance_material(instance, primitive) ==
                    cameraMedium.slots[slot].material)
            {
                ivec4 record = ivec4(instance, primitive,
                                     floatBitsToInt(barycentrics.x),
                                     floatBitsToInt(barycentrics.y));
                SurfacePoint point = hdclaude_reconstruct(
                    record, direction, eye + direction * tHit);
                inside = dot(point.geometricNormal, direction) < 0.0;
            }
            if (t >= reach)
            {
                break;
            }
        }
        // A facing-ratio frame shows surfaces and not what refracts them.
        if (frame.meniscusScale > 0.0 && frame.facingRatio == 0u)
        {
            extend_meniscus(path, slot, inside);
        }
    }

    if (inside)
    {
        pathMedium.values[2u * path + 0u] = cameraMedium.slots[slot].interior[0];
        pathMedium.values[2u * path + 1u] = cameraMedium.slots[slot].interior[1];
        pathIndex.values[path] =
            frame.facingRatio != 0u ? 1.0 : cameraMedium.slots[slot].index;
    }
}

/// How far a camera's ray goes before it leaves through the far plane, 1e30 if
/// it never does. The plane is a distance along the view axis and not along
/// the ray, which starts on the near plane or at the eye.
float extend_camera_reach(vec3 origin, vec3 direction)
{
    if (frame.cameraFar >= 1.0e30)
    {
        return 1.0e30;
    }
    vec3 ahead = -frame.cameraToWorld[2].xyz;
    ahead /= dot(ahead, ahead);
    float rate = dot(direction, ahead);
    return rate > 0.0
               ? max(frame.cameraFar -
                         dot(origin - frame.cameraToWorld[3].xyz, ahead),
                     0.0) / rate
               : 1.0e30;
}

void main()
{
#ifdef HDCLAUDE_READS_TIME
    // The host's time, for a `frame` or `time` node in the material code
    // above (pathtracer_generator.cpp): set here, every frame, because it is
    // the one input the program is never compiled with.
    hdclaude_frame = frame.currentFrame;
    hdclaude_time = frame.currentTime;
#endif
    if (extendParams.mode == 1u)
    {
        hdclaude_fog_build_majorant(gl_GlobalInvocationID.x);
        return;
    }
    if (extendParams.mode == 2u)
    {
        extend_camera_medium();
        return;
    }
    // A caustic photon rather than a camera path (caustics.glsl).
    const bool photon = extendParams.mode == 4u;
    if (extendParams.mode == 3u)
    {
        if (gl_GlobalInvocationID.x < frame.pathCount)
        {
            extend_near_plane(gl_GlobalInvocationID.x);
        }
        return;
    }

    uint slot = gl_GlobalInvocationID.x;
    if (slot >= counters.activeCount)
    {
        return;
    }
    uint path = activeQueue.values[slot];

    vec3 origin = pathOrigin.values[path];
    vec3 direction = pathDirection.values[path];
    vec4 lambda = pathWavelengths.values[path];
    uint rng = pathRng.values[path];

    vec4 mediumExtinction = pathMedium.values[2u * path + 0u];
    vec4 mediumColour = pathMedium.values[2u * path + 1u];
    bool inMedium = mediumColour.w > 0.5;

    vec4 throughput = pathThroughput.values[path];

    // A camera ray the meniscus sent back through the glass (extend_meniscus).
    // It carries nothing, and it faces behind the camera: followed, it would
    // name what is there as what the pixel shows.
    if (extendParams.bounce == 0u && !photon && !(dot(throughput, throughput) > 0.0))
    {
        hits.values[path] = ivec4(-1, -1, 0, 0);
        return;
    }

    // The ray, folded into the call's hash before anything is traced with it.
    // Every bit of both vectors, because the question is whether two processes
    // build the same ray and not whether they build a similar one. Not a
    // photon's: where those are sent depends on the order paths asked for them.
    if (!photon)
    {
        uint raySeed = path * 2654435761u;
        raySeed ^= floatBitsToUint(origin.x) * 2246822519u;
        raySeed ^= floatBitsToUint(origin.y) * 3266489917u;
        raySeed ^= floatBitsToUint(origin.z) * 668265263u;
        raySeed ^= floatBitsToUint(direction.x) * 374761393u;
        raySeed ^= floatBitsToUint(direction.y) * 2654435761u;
        raySeed ^= floatBitsToUint(direction.z) * 2246822519u;
        atomicAdd(counters.rayHash, hdclaude_pcg(raySeed));
    }

    bool hitGeometry = false;
    float tGeometry = 1.0e30;
    int light = -1;
    float tLight = 1.0e30;
    vec3 lightNormal = vec3(0.0, 1.0, 0.0);
    vec2 barycentrics = vec2(0.0);
    int instance = -1;
    int primitive = -1;
    // How far this ray is followed. The far plane ends the camera's own, and no
    // other: a walk in a medium that has turned is not it any more.
    float reach = extendParams.bounce == 0u && !photon
                      ? extend_camera_reach(origin, direction)
                      : 1.0e30;

    // --- The medium, and the walk's spectral bookkeeping ---------------------
    //
    // Both coefficients are per lane. The medium does not change inside one
    // invocation, so they are resolved once rather than per step.
    //
    // Absorption stays analytic. Sampling a collision and weighting by the
    // single-scattering albedo is the textbook form and is unbiased, but in a
    // medium that only absorbs it turns a closed-form attenuation into a coin
    // flip that kills the path -- right in the mean and far noisier for nothing.
    // Honey and coloured glass are exactly that medium. So the distance is
    // proposed from the *scattering* coefficient alone.
    //
    // The medium arrives as an extinction and a single-scattering albedo, not
    // as the two coefficients the closure authored, and the split happens on
    // the way in rather than here. The reason is that the two are resolved to
    // wavelengths by *different* fits and their ratio does not survive being
    // taken twice: a subsurface material whose colour is entirely a per-channel
    // albedo lost a tenth of its red that way, while the two channels either
    // side of it moved the other way. Whatever else it is, that is not the
    // colour the material was authored with.
    //
    // Split as they are here, each half is resolved in the domain its fit was
    // built for. The albedo is a reflectance -- bounded in [0, 1], which is the
    // sigmoid's own range -- and is upsampled as one, so the per-lane albedo is
    // exactly the authored albedo's spectrum. The extinction is a coefficient
    // and is unbounded, so it goes through its transmittance as before. The
    // two limits are untouched by the change: a medium that only absorbs has an
    // albedo of exactly zero and a lossless one exactly one, and the fit
    // reproduces both exactly.
    vec3 authoredColour = clamp(mediumColour.xyz, vec3(0.0), vec3(1.0));
    bool hasInterior = mediumColour.w > 1.5;
    bool reflectance = mediumColour.w > 2.5;
    bool scatters = hasInterior && max(max(authoredColour.x, authoredColour.y),
                                       authoredColour.z) > 0.0;

    vec4 sigmaT = vec4(0.0);
    vec4 sigmaA = vec4(0.0);
    vec4 sigmaS = vec4(0.0);
    if (hasInterior)
    {
        sigmaT = hdclaude_lane_extinction(mediumExtinction.xyz, lambda);
        sigmaA = sigmaT;
    }
    if (scatters)
    {
        // The colour becomes a spectrum first, and the nonlinear relation is
        // applied to that spectrum rather than to the three numbers it came
        // from. Both orders are defensible-looking and only one of them returns
        // the authored colour, because van de Hulst's relation is steep where
        // subsurface materials live: inverting the RGB first left a magenta
        // material a seventh short in red while the channels either side of it
        // moved the other way, which is what a nonlinearity applied before a
        // projection always does.
        //
        // Clamped because the sigmoid's range is open at one and an albedo a
        // hair over it would make a lossless medium gain light at every
        // collision.
        vec4 colour = clamp(hdclaude_upsample(authoredColour, lambda),
                            vec4(0.0), vec4(1.0));
        vec4 albedo = reflectance
                          ? hdclaude_subsurface_albedo(colour,
                                                       mediumExtinction.w)
                          : colour;
        sigmaS = albedo * sigmaT;
        sigmaA = sigmaT - sigmaS;
    }

    // The lane that proposes every free flight in this walk, chosen uniformly
    // and *once*.
    //
    // Once, not per step, and that is the whole design. Weighting each step by
    // the balance heuristic over the four lanes' step densities is unbiased and
    // bounds each step's weight by the lane count -- but a walk multiplies
    // steps, so the path's weight is bounded only by the lane count raised to
    // the step count, and a dense chromatic medium then refuses to converge.
    // That was measured: per-step selection reads 1.02, 1.06, 1.01 on a
    // four-to-one medium and does not tighten at eight times the samples, while
    // the same estimator on a medium thin enough to scatter once is exact
    // (docs/implementation-notes.md, 2026-09-08).
    //
    // With one proposer for the whole walk the balance heuristic applies to the
    // whole walk's density, and the weight is again one density over the mean of
    // four -- bounded by the lane count over the *path*, which is what the
    // per-step form could not deliver.
    //
    // A fixed control wavelength would have the same shape and be wrong: the
    // weights are only unbiased because this is a random choice among the
    // techniques they average over.
    //
    // Drawn only when there is something to scatter off. Every kernel shares
    // one random stream per path, so a draw taken where it is not needed shifts
    // what every later sampler in the frame sees -- and a surface that merely
    // transmits marks the path as being in a medium whether or not that medium
    // scatters. Guarding on the coefficient rather than on the flag keeps a
    // clear glass, a purely absorbing one, and a path in vacuum on exactly the
    // sequence they had.
    //
    // An achromatic medium needs no draw at all, and that is exact rather than
    // an optimisation. All four lanes then carry the same coefficient, so the
    // four techniques are the same technique, the balance heuristic's average
    // equals any one of them, and every weight is one whichever lane is named.
    // Choosing lane zero is therefore not a fixed control wavelength -- the
    // thing this design exists to avoid -- it is a choice among identical
    // options. It is gated on exact equality of the authored coefficient,
    // because that is the condition under which the claim holds.
    //
    // It also keeps every scene whose medium does not scatter chromatically
    // rendering the sequence it already rendered, which is what makes a change
    // to this kernel attributable to the media it actually affects.
    bool achromatic = authoredColour.x == authoredColour.y &&
                      authoredColour.y == authoredColour.z &&
                      mediumExtinction.x == mediumExtinction.y &&
                      mediumExtinction.y == mediumExtinction.z;
    float control = 0.0;
    if (scatters)
    {
        uint proposer = 0u;
        if (!achromatic)
        {
            proposer = min(uint(hdclaude_random(rng) *
                                float(HDCLAUDE_SPECTRAL_LANES)),
                           uint(HDCLAUDE_SPECTRAL_LANES - 1));
        }
        control = sigmaS[proposer];
    }

    // The walk's density needs only these two. For lane j the un-normalised
    // probability of this exact sequence is
    //
    //     q_j = sigma_s[j]^collisions * exp(-sigma_s[j] * distance)
    //
    // because the per-step factors collapse: a product of exponentials is an
    // exponential of a sum, and every collision contributes one factor of the
    // coefficient. No per-step product has to be carried at all.
    int collisions = 0;
    float distance = 0.0;
    // Compensation for surviving roulette, applied with the weight at the end.
    // Roulette can no longer divide the throughput as it goes, because the
    // throughput is not updated until the walk finishes.
    float rouletteWeight = 1.0;

    // A photon in a medium flies to its first collision and stops there. What it
    // leaves is an estimate of the light passing that point, so the distance is
    // proposed from the whole extinction and the scattering is not in the
    // weight: the camera path that gathers it brings its own.
    if (photon && inMedium)
    {
        extend_closest(origin, direction, 1.0e30, false, path, rng, hitGeometry,
                       tGeometry, barycentrics, instance, primitive);
        light = hdclaude_nearest_light(origin, direction, tGeometry, tLight,
                                       lightNormal);
        float tBoundary = (light >= 0) ? tLight : tGeometry;
        float flight = 1.0e30;
        // Not in a subsurface interior (kind 3): only a rough boundary leads
        // into one, and photons end at those.
        if (scatters && !reflectance)
        {
            uint lane = min(uint(hdclaude_random(rng) *
                                 float(HDCLAUDE_SPECTRAL_LANES)),
                            uint(HDCLAUDE_SPECTRAL_LANES - 1));
            flight = -log(max(1.0e-8, 1.0 - hdclaude_random(rng))) /
                     max(sigmaT[lane], 1.0e-30);
        }
        if (flight < tBoundary)
        {
            vec4 left = exp(-sigmaT * flight);
            float density = 0.25 * dot(sigmaT, left);
            if ((pathFlags.values[path] & HDCLAUDE_PATH_CAUSTIC) != 0u &&
                density > 0.0)
            {
                hdclaude_caustic_store(origin + direction * flight, direction,
                                       throughput * left / density, path, true);
            }
            throughput = vec4(0.0);
        }
        else if (tBoundary > 1.0e29)
        {
            throughput = vec4(0.0);
        }
        else
        {
            vec4 left = exp(-sigmaT * tBoundary);
            float density = scatters && !reflectance
                                ? 0.25 * dot(left, vec4(1.0))
                                : 1.0;
            throughput = density > 0.0 ? throughput * left / density : vec4(0.0);
        }
        if (!(dot(throughput, throughput) > 0.0))
        {
            hitGeometry = false;
            light = -1;
        }
    }

    for (int step = 0; step <= kMaxWalkSteps && !(photon && inMedium); ++step)
    {
        // Primary while it is still the camera's ray: the first bounce, and
        // no collision in a medium yet (README semantics rule 3).
        // The path's state as this ray leaves names the traversal for the
        // cut-out coin: it is the same for every stretch of the ray and
        // different for the next ray, including the next step of a walk.
        uint traversal = rng;

        // How far the path flies in the medium before it collides, drawn first
        // so that the ray is traced no farther: in a dense medium that is a
        // small part of the way to the boundary. The last step a walk may take
        // is traced to the boundary, where the walk ends.
        //
        // A lane with no scattering proposes no collision, which is the honest
        // answer rather than a division by zero; the weights below then hand
        // the sample to whichever lanes do scatter.
        float flight = 1.0e30;
        if (inMedium && control > 0.0)
        {
            flight = -log(max(1.0e-8, hdclaude_random(rng))) / control;
        }
        float traced = step == kMaxWalkSteps ? reach : min(reach, flight);
        extend_closest(origin, direction, traced,
                       extendParams.bounce == 0u && collisions == 0, path, traversal,
                       hitGeometry, tGeometry, barycentrics, instance,
                       primitive);

        // An analytic light is intersected in closed form and competes with the
        // geometry hit on distance, which is what makes it an opaque emitter: a
        // light in front of a wall hides the wall, and a light behind it does
        // not shine through.
        light = hdclaude_nearest_light(origin, direction, min(tGeometry, traced),
                                       tLight, lightNormal);
        // Where the far plane comes first it ends the medium too, and the path
        // goes on to what is behind everything.
        float tBoundary = (light >= 0) ? tLight : min(tGeometry, reach);

        if (!inMedium)
        {
            break;
        }

        if (flight >= tBoundary || step == kMaxWalkSteps)
        {
            if (tBoundary > 1.0e29)
            {
                // Inside a medium with no boundary anywhere ahead, which can
                // only mean the medium was never closed -- an open shell, or
                // faces with nothing joining their edges. The physical answer
                // over an unbounded scattering medium is that the path never
                // gets out, and reaching this says the scene is wrong rather
                // than the transport.
                throughput = vec4(0.0);
                hitGeometry = false;
                light = -1;
                break;
            }
            distance += tBoundary;

            // The walk is over, so its density is known and the balance
            // heuristic can be applied to the whole of it. Each lane
            // contributes the probability it would have produced this exact
            // sequence, divided by the average over the four lanes that could
            // have proposed it.
            //
            // In logarithms, because `sigma_s^collisions` overflows and
            // `exp(-sigma_s * distance)` underflows long before their ratio
            // does anything interesting. The largest is factored out and
            // cancels exactly, which leaves at least one lane at one and the
            // mean strictly positive however far apart the coefficients are.
            vec4 logDensity = float(collisions) * log(max(sigmaS, vec4(1.0e-30)))
                              - sigmaS * distance;
            float peak = max(max(logDensity.x, logDensity.y),
                             max(logDensity.z, logDensity.w));
            vec4 density = exp(logDensity - peak);
            float mean = 0.25 * (density.x + density.y + density.z + density.w);

            // Every weight is now one density over the mean of four, so no lane
            // can carry more than the lane count however long the walk was.
            // With achromatic coefficients all four are equal, the mean is that
            // value, and every weight is exactly one -- the achromatic walk is
            // this walk's own special case rather than a second path to keep in
            // agreement with it.
            throughput *= (density / mean) * exp(-sigmaA * distance) *
                          rouletteWeight;
            break;
        }

        // A real scattering event. The phase function cancels, being what the
        // direction is sampled from; the coefficients are accounted for once,
        // at the end, by the density above.
        distance += flight;
        ++collisions;
        reach = 1.0e30;

        origin = origin + direction * flight;

        // Sunlight focused by the medium's own surface, scattered here towards
        // the camera. The walk so far weighs what it does at a boundary: the
        // density of this sequence over the mean of the four lanes'.
        if (frame.causticPhotons > 0u && !reflectance)
        {
            vec4 logDensity = float(collisions) * log(max(sigmaS, vec4(1.0e-30)))
                              - sigmaS * distance;
            float peak = max(max(logDensity.x, logDensity.y),
                             max(logDensity.z, logDensity.w));
            vec4 density = exp(logDensity - peak);
            pathRadiance.values[path] +=
                throughput * density / (0.25 * dot(density, vec4(1.0))) *
                exp(-sigmaA * distance) * rouletteWeight *
                hdclaude_caustic_in_scatter(origin, direction,
                                            mediumExtinction.w, path, rng);
        }

        direction = hdclaude_sample_phase(
            direction, mediumExtinction.w,
            vec2(hdclaude_random(rng), hdclaude_random(rng)));

        // Roulette on the walk itself. A dense, dark medium would otherwise
        // spend the whole cap carrying almost nothing.
        //
        // It weighs the absorption accumulated so far rather than the
        // throughput, which is no longer updated as the walk runs. That is the
        // part of the weight which actually decays: in a medium that absorbs
        // nothing this stays at the incoming throughput and roulette never
        // fires, which is right, because such a walk has lost nothing and ends
        // when it reaches a boundary rather than when it gives up.
        vec4 carried = throughput * exp(-sigmaA * distance) * rouletteWeight;
        float survival = clamp(max(max(carried.x, carried.y),
                                   max(carried.z, carried.w)),
                               0.05, 1.0);
        if (hdclaude_random(rng) > survival)
        {
            throughput = vec4(0.0);
            hitGeometry = false;
            light = -1;
            break;
        }
        rouletteWeight /= survival;
    }

    // --- Splat clouds as a medium -------------------------------------------
    //
    // The other reading of the schema, and a different mechanism from the one
    // above: a path travels *through* the cloud rather than being stopped by one
    // particle of it. Done here, after the nearest surface is known, because the
    // walk needs an interval to end at -- a collision beyond the surface is a
    // collision the surface already occluded.
    //
    // Not inside the candidate loop, because the volume's acceleration structure
    // is the majorant grid rather than the per-particle boxes: traversal would
    // report every particle along the ray and the walk needs the cloud as a
    // whole. Splat placements are contiguous in the instance table, so this is a
    // range rather than a list, and a scene with no clouds skips it on a counter.
    if (frame.splatTransport == HDCLAUDE_SPLAT_VOLUME &&
        frame.splatInstanceCount > 0u)
    {
        // The volumes that affect the ray the walk ended on, with their
        // intervals along it.
        uint cullVolumes_ =
            hdclaude_cull_volumes(extendParams.bounce == 0u && collisions == 0);
        hdclaude_cull_prepare(origin, direction, cullVolumes_);
        float bound = min(min(tGeometry, tLight), reach);
        for (uint i = 0u; i < frame.splatInstanceCount; ++i)
        {
            uint index = frame.splatInstanceBegin + i;
            InstanceGeometry cloud = hdclaude_instance(int(index));
            if (cloud.splats == 0ul || cloud.splatVolume == 0ul)
            {
                continue;
            }
            SplatVolume volume = SplatVolumeBuffer(cloud.splatVolume).value;

            // Only the stretches of the ray this cloud's cull volumes keep
            // (README semantics rule 7). Free flights are memoryless, so a
            // walk over each kept stretch in turn is the walk over the kept
            // part of the ray, and the first collision found is the nearest.
            uint cloudVolumes = cullVolumes_ & instanceCullLinks.values[hdclaude_attribute(int(index))];
            float collision;
            vec3 emitted;
            bool collided = false;
            if (cloudVolumes == 0u)
            {
                collided = hdclaude_splat_volume_collision(
                    cloud, volume, origin, direction, 0.0, bound, rng,
                    collision, emitted);
            }
            else
            {
                float t = 0.0;
                float stretchEnd;
                for (uint guard = 0u;
                     !collided && guard <= HDCLAUDE_MAX_CULL_VOLUMES &&
                     hdclaude_cull_next(t, bound, cloudVolumes, stretchEnd);
                     ++guard)
                {
                    collided = hdclaude_splat_volume_collision(
                        cloud, volume, origin, direction, t, stretchEnd, rng,
                        collision, emitted);
                    t = stretchEnd;
                }
            }
            if (collided)
            {
                // A pure absorber emits and stops. The radiance is added here
                // rather than carried in a hit record because there is nowhere
                // in an ivec4 to put three floats, and because the shadow kernel
                // already writes the film directly for the same reason -- one
                // invocation owns this path, so no atomic is involved.
                pathRadiance.values[path] +=
                    throughput * hdclaude_emitted_in(pathIndex.values[path]) *
                    hdclaude_film_emission(max(emitted, vec3(0.0)), lambda);
                throughput = vec4(0.0);
                hitGeometry = false;
                light = -1;
                // The nearest collision wins over any cloud considered later,
                // and over the surface behind it.
                bound = collision;
            }
        }
    }

    // --- Fog volumes ------------------------------------------------------
    //
    // The fog between the ray's origin and whatever it reached, walked after
    // everything else has decided where the ray ends (fog.glsl). Not inside an
    // interior medium: a path inside glass or skin is in that, and a fog is
    // outside every closed surface it contains.
    //
    // A real collision in the fog is a vertex the path scatters at, handled
    // here because it has no material to be sorted into: a light is sampled
    // from it, a direction drawn from its phase function, and the path goes
    // straight onto the next bounce's queue with a record the sort, the
    // shading kernels and the environment kernel all pass over.
    bool fogScattered = false;
    if (frame.fogVolumeCount > 0u && !inMedium && dot(throughput, throughput) > 0.0)
    {
        float tEnd = min(min(tGeometry, tLight), reach);
        float tScatter;
        vec4 lobeAnisotropy;
        vec4 lobeWeight;
        int fogInstance;
        vec4 emitted = vec4(0.0);
        int event = hdclaude_fog_walk(origin, direction, tEnd, lambda, rng,
                                      throughput, emitted, tScatter,
                                      lobeAnisotropy, lobeWeight, fogInstance);
        pathRadiance.values[path] += emitted;
        if (event == 2)
        {
            hitGeometry = false;
            light = -1;
        }
        else if (event == 1 && photon)
        {
            // Fog gathers no caustics, so one that collides in it is lost.
            throughput = vec4(0.0);
            hitGeometry = false;
            light = -1;
        }
        else if (event == 1)
        {
            fogScattered = true;
            hitGeometry = false;
            light = -1;
            vec3 position = origin + direction * tScatter;
            hdclaude_fog_next_event(path, position, direction, lambda, throughput,
                                    lobeAnisotropy, lobeWeight, fogInstance, rng);

            if (extendParams.bounce + 1u >= frame.maxBounces)
            {
                throughput = vec4(0.0);
            }
            else
            {
                vec3 scattered = hdclaude_fog_sample_phase(
                    lobeAnisotropy, lobeWeight, direction,
                    vec3(hdclaude_random(rng), hdclaude_random(rng),
                         hdclaude_random(rng)));
                // The density the environment kernel weighs an emitter this
                // ray reaches against, which is the phase function's own.
                pathScatterPdf.values[path] = hdclaude_fog_phase(
                    lobeAnisotropy, lobeWeight, direction, scattered);
                pathLastInstance.values[path] = fogInstance;
                // No photons are collected in fog, so what lights it through a
                // smooth surface is still this path's to find.
                pathFlags.values[path] &= HDCLAUDE_PATH_HERO;

                // Roulette as a surface vertex has it, from the same bounce.
                if (extendParams.bounce >= 2u)
                {
                    float survival =
                        clamp(max(max(abs(throughput.x), abs(throughput.y)),
                                  max(abs(throughput.z), abs(throughput.w))),
                              0.05, 1.0);
                    if (hdclaude_random(rng) > survival)
                    {
                        throughput = vec4(0.0);
                    }
                    else
                    {
                        throughput /= survival;
                    }
                }

                origin = position;
                direction = scattered;
                if (dot(throughput, throughput) > 0.0)
                {
                    uint next = atomicAdd(counters.nextActiveCount, 1u);
                    nextActiveQueue.values[next] = path;
                }
            }
        }
    }

    pathThroughput.values[path] = throughput;
    pathRng.values[path] = rng;
    pathOrigin.values[path] = origin;
    pathDirection.values[path] = direction;

    // A walk that scattered has left the vertex whose density the environment
    // kernel would weigh an emitter hit against. That density belongs to the
    // surface the path entered by, and next-event estimation from that surface
    // reaches a light along a straight line with no collision on it -- a
    // different path from one that scattered on the way. Nothing samples a
    // light from a scattering vertex, so a hit after one has no second strategy
    // to share with and takes its whole contribution, exactly as a hit after a
    // delta closure does. Without this, a light inside a scattering medium seen
    // through a rough interface lost the share the interface's density claimed.
    if (collisions > 0)
    {
        pathScatterPdf.values[path] = 0.0;
        // Photons are collected at a collision (caustics.glsl).
        if (frame.causticPhotons > 0u)
        {
            pathFlags.values[path] =
                (pathFlags.values[path] & HDCLAUDE_PATH_HERO) | HDCLAUDE_PATH_ROUGH;
        }
    }

    ivec4 record = ivec4(-1, -1, 0, 0);
    if (fogScattered)
    {
        record.x = HDCLAUDE_HIT_MEDIUM;
    }
    else if (light >= 0)
    {
        // Encoded below -1 so the sort skips it exactly as it skips a miss, and
        // the kernel that retires missed paths adds the emission. The origin is
        // left at the walk's last vertex, because that kernel re-intersects the
        // light to recover the distance and normal the density needs.
        record.x = -2 - light;
    }
    else if (hitGeometry && hdclaude_instance(int(instance)).splats != 0ul)
    {
        // A Gaussian splat that accepted the ray. Recorded in a band of its own
        // so the per-material sort skips it: there is no material to sort it
        // into, and the kernel that retires misses adds its radiance instead.
        record.x = HDCLAUDE_HIT_SPLAT;
        record.y = instance;
        record.z = primitive;
        pathOrigin.values[path] = origin + direction * tGeometry;
    }
    else if (hitGeometry)
    {
        record.x = instance;
        record.y = primitive;
        record.z = floatBitsToInt(barycentrics.x);
        record.w = floatBitsToInt(barycentrics.y);

        // The hit position replaces the origin, so shading needs no ray
        // parameter and no second evaluation of origin + t * direction.
        pathOrigin.values[path] = origin + direction * tGeometry;
    }
    hits.values[path] = record;

    // The hit, folded into the call's hash. Keyed on the path as well as the
    // geometry, so two rays swapping which triangle they found is a change and
    // not a cancellation.
    if (hitGeometry && !photon)
    {
        // Through a local, because `hdclaude_pcg` advances the state it is
        // given and so takes it `inout`.
        uint hitSeed = uint(record.x) * 2654435761u ^
                       uint(record.y) * 2246822519u ^
                       path * 3266489917u;
        atomicAdd(counters.hitHash, hdclaude_pcg(hitSeed));
    }
}
