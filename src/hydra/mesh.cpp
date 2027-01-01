#include "mesh.h"

#include "instancer.h"
#include "motion.h"

#include "material_compiler.h"
#include "ray_visibility.h"
#include "primvars.h"
#include "refinement_queue.h"
#include "render_param.h"

#include <chrono>
#include "scene_store.h"
#include "subdivision.h"

#include "hdclaude/core/hash.h"
#include "hdclaude/core/quad_tessellation.h"
#include "trace.h"

#include "pxr/base/gf/range3d.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/vec2f.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/work/loops.h"
#include "pxr/imaging/hd/extComputationUtils.h"
#include "pxr/imaging/hd/geomSubset.h"
#include "pxr/imaging/hd/meshUtil.h"
#include "pxr/imaging/hd/smoothNormals.h"
#include "pxr/imaging/hd/vertexAdjacency.h"
#include "pxr/imaging/hd/vtBufferSource.h"
#include "pxr/imaging/hdMtlx/hdMtlx.h"

#include <algorithm>
#include <cmath>
#include <array>
#include <limits>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

/// Row-major 3x4, the layout Vulkan's instance structure expects.
hdclaude::Transform3x4 ToTransform(const GfMatrix4d& matrix)
{
    hdclaude::Transform3x4 out;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            // GfMatrix4d is row-major with translation in row 3, so the basis
            // is transposed on the way out.
            out.m[row * 4 + column] = static_cast<float>(matrix[column][row]);
        }
        out.m[row * 4 + 3] = static_cast<float>(matrix[3][row]);
    }
    return out;
}

/// Flatten a VtValue of points into interleaved floats.
bool ExtractPoints(const VtValue& value, std::vector<float>& out)
{
    if (value.IsHolding<VtVec3fArray>()) {
        const VtVec3fArray& points = value.UncheckedGet<VtVec3fArray>();
        out.resize(points.size() * 3);
        for (std::size_t i = 0; i < points.size(); ++i) {
            out[i * 3 + 0] = points[i][0];
            out[i * 3 + 1] = points[i][1];
            out[i * 3 + 2] = points[i][2];
        }
        return true;
    }
    if (value.IsHolding<VtVec3dArray>()) {
        const VtVec3dArray& points = value.UncheckedGet<VtVec3dArray>();
        out.resize(points.size() * 3);
        for (std::size_t i = 0; i < points.size(); ++i) {
            out[i * 3 + 0] = static_cast<float>(points[i][0]);
            out[i * 3 + 1] = static_cast<float>(points[i][1]);
            out[i * 3 + 2] = static_cast<float>(points[i][2]);
        }
        return true;
    }
    return false;
}

/// Flatten a VtValue of vectors into a GfVec3f array, whatever its precision.
///
/// Normals reach Hydra as `normal3f`, `vector3f`, or either one's double
/// spelling, and a reader that accepts only the first quietly drops the rest.
bool ExtractVectors(const VtValue& value, VtVec3fArray& out)
{
    if (value.IsHolding<VtVec3fArray>()) {
        out = value.UncheckedGet<VtVec3fArray>();
        return true;
    }
    if (value.IsHolding<VtVec3dArray>()) {
        const VtVec3dArray& source = value.UncheckedGet<VtVec3dArray>();
        out.resize(source.size());
        for (std::size_t i = 0; i < source.size(); ++i) {
            out[i] = GfVec3f(source[i]);
        }
        return true;
    }
    return false;
}

GfVec3f DisplayColor(HdSceneDelegate* delegate, const SdfPath& id)
{
    // Unbound geometry keeps the colour Hydra supplies rather than becoming a
    // uniform grey, so an unshaded asset still reads as itself.
    const VtValue value =
        delegate->Get(id, HdTokens->displayColor);
    if (value.IsHolding<VtVec3fArray>()) {
        const VtVec3fArray& colors = value.UncheckedGet<VtVec3fArray>();
        if (!colors.empty()) {
            return colors[0];
        }
    }
    return GfVec3f(0.5f, 0.5f, 0.5f);
}



/// What the rates came out as, across one mesh.
///
/// Reported because a rate is chosen per side and read as a picture, and the
/// two are far apart: the only way to see that the near end of something is
/// coarser than its far end -- which is the shape of a frustum test gone wrong
/// -- is to have the renderer say so.
struct HdClaudeRateProbe {
    float nearestDistance = std::numeric_limits<float>::max();
    float farthestDistance = 0.0f;
    int nearestRate = 0;
    int farthestRate = 0;
    /// How many sides had nothing at all in frame and were held at the floor.
    std::size_t offScreenSides = 0;
};

/// A rate for every side of every ptex face, from how many pixels it covers.
///
/// The two faces that share a side arrive at the same rate for it because they
/// arrive at it the same way: the side is named by its two endpoints -- a
/// coarse vertex, an edge midpoint or a face centre -- and its length and its
/// depth come from those two positions and nothing else. Neither face's own
/// shape, orientation or index enters the arithmetic, so there is nothing for
/// them to disagree about.
///
/// The depth is the *side's* rather than the mesh's, which is the whole point:
/// a ground plane running away from the camera gets short segments at the near
/// end and long ones at the far end, and that is exactly what per-mesh
/// refinement cannot express.
///
/// Returns empty when there is nothing to go on, which the caller should read
/// as "refine this uniformly instead".
std::vector<int> HdClaudePtexEdgeRates(
    const HdClaudeTessellationSettings& settings,
    const hdclaude::TessellationView& view, const HdClaudePtexCage& cage,
    const std::vector<hdclaude::Transform3x4>& transforms,
    std::size_t* budgetLimitedFrom, HdClaudeRateProbe* probe)
{
    *budgetLimitedFrom = 0;
    std::vector<int> rates;
    if (!view.valid || transforms.empty()) {
        return rates;
    }

    const std::vector<HdClaudePtexFace>& faces = cage.Faces();
    if (faces.empty()) {
        return rates;
    }

    // One placement decides the rates for the prototype, because a prototype
    // is refined once and instanced many times. The nearest is the one chosen:
    // an instance that wanted more detail than it was given is a visible
    // defect, and one that was given more than it needed is only a cost.
    const hdclaude::Transform3x4* chosen = &transforms.front();
    float nearest = std::numeric_limits<float>::max();
    for (const hdclaude::Transform3x4& transform : transforms) {
        const float distance = std::sqrt(transform.m[3] * transform.m[3] +
                                         transform.m[7] * transform.m[7] +
                                         transform.m[11] * transform.m[11]);
        if (distance < nearest) {
            nearest = distance;
            chosen = &transform;
        }
    }

    const auto toWorld = [chosen](const float local[3], float world[3]) {
        for (int axis = 0; axis < 3; ++axis) {
            const float* row = chosen->m + axis * 4;
            world[axis] = row[0] * local[0] + row[1] * local[1] +
                          row[2] * local[2] + row[3];
        }
    };

    const auto positionOf = [&](int corner) {
        std::array<float, 3> world{};
        toWorld(cage.Position(corner), world.data());
        return world;
    };

    // The floor as a *rate*, which is what this works in. A level and a rate
    // are the same statement in different units -- one more level is one more
    // halving, so level L is rate 2^L -- and using the level directly gave an
    // off-screen mesh one segment a side where it was asked for two.
    const int floorRate = hdclaude::EdgeRateForLevel(settings.offScreenLevel);

    rates.assign(faces.size() * 4, 1);
    // What the budget may take each down to. A quad's side that another face
    // has in halves is at least one step for each.
    std::vector<int> least(rates.size(), 1);
    std::mutex probeMutex;
    WorkParallelForN(faces.size(), [&](std::size_t begin, std::size_t end) {
        HdClaudeRateProbe part;
        for (std::size_t face = begin; face < end; ++face) {
            for (int side = 0; side < 4; ++side) {
                // Half an edge is measured as the edge it is half of, because a
                // quad on the other side of it has the whole.
                int ends[2] = {faces[face].corners[side],
                               faces[face].corners[(side + 1) % 4]};
                const HdClaudePtexCage::Edge edge = cage.EdgeOf(faces[face], side);
                if (edge.index >= 0) {
                    ends[0] = edge.ends[0];
                    ends[1] = edge.ends[1];
                }
                const std::array<float, 3> from = positionOf(ends[0]);
                const std::array<float, 3> to = positionOf(ends[1]);

                const float dx = to[0] - from[0];
                const float dy = to[1] - from[1];
                const float dz = to[2] - from[2];
                const float length = std::sqrt(dx * dx + dy * dy + dz * dz);

                // The side's own midpoint, so its depth is its own. Formed as a
                // sum of the two ends in the order the corners are given, which is
                // the same order for both faces: a side is the same side whichever
                // face is asking.
                const float midpoint[3] = {0.5f * (from[0] + to[0]),
                                           0.5f * (from[1] + to[1]),
                                           0.5f * (from[2] + to[2])};
                const float bounds[3] = {midpoint[0], midpoint[1], midpoint[2]};
                const float distance =
                    hdclaude::DistanceToBounds(view, bounds, bounds);
                const float pixels =
                    hdclaude::PixelsPerWorldUnit(view, distance);

                int rate = 1;
                if (pixels > 0.0f) {
                    rate = hdclaude::EdgeTessellationRate(length * pixels,
                                                          settings.targetEdgePixels);
                } else {
                    // The eye is on the side. Nothing is closer, so nothing needs
                    // more.
                    rate = hdclaude::kMaxEdgeRate;
                }

                // The off-screen floor, for a side that is *entirely* outside the
                // frame -- the whole side, not the point in the middle of it.
                //
                // The midpoint was wrong in a way that only showed up close. Get
                // near enough to something and its nearest parts are the ones that
                // overflow the frame: they fall outside the frustum's side planes
                // while the far side of the same object is still comfortably
                // inside it. Every side whose middle had crossed the boundary was
                // held at the floor, including the ones still half in frame, so a
                // close object came out coarser at the front than at the back --
                // an inversion of the whole point, showing as a ring of facets
                // around the rim, exactly where the surface is largest.
                //
                // Testing the side's own extent fixes that at its cause: a side
                // that straddles the frame edge is partly visible and keeps the
                // rate its distance earns, and only one with nothing in frame at
                // all is held down. The two faces sharing the side test the same
                // two endpoints, so they still cannot disagree.
                float sideLow[3];
                float sideHigh[3];
                for (int axis = 0; axis < 3; ++axis) {
                    sideLow[axis] = std::min(from[axis], to[axis]);
                    sideHigh[axis] = std::max(from[axis], to[axis]);
                }
                if (hdclaude::BoundsAreOffScreen(view, sideLow, sideHigh)) {
                    rate = std::min(rate, floorRate);
                    ++part.offScreenSides;
                }
                const std::size_t at = face * 4 + static_cast<std::size_t>(side);
                if (edge.split) {
                    rate = std::max(rate, 2);
                    least[at] = edge.half ? 1 : 2;
                }
                if (edge.half) {
                    rate /= 2;
                }
                rates[at] = rate;

                if (distance < part.nearestDistance) {
                    part.nearestDistance = distance;
                    part.nearestRate = rate;
                }
                if (distance > part.farthestDistance) {
                    part.farthestDistance = distance;
                    part.farthestRate = rate;
                }
            }
        }
        const std::lock_guard<std::mutex> lock(probeMutex);
        probe->offScreenSides += part.offScreenSides;
        if (part.nearestDistance < probe->nearestDistance) {
            probe->nearestDistance = part.nearestDistance;
            probe->nearestRate = part.nearestRate;
        }
        if (part.farthestDistance > probe->farthestDistance) {
            probe->farthestDistance = part.farthestDistance;
            probe->farthestRate = part.farthestRate;
        }
    });

    // --- The budget -----------------------------------------------------------
    //
    // Halving every rate at once, which is the only way to spend less without
    // making two faces disagree: a reduction applied to some sides and not
    // others is a crack. It is also exactly one level coarser everywhere,
    // which is the same currency the per-mesh path is limited in.
    const auto triangleCount = [&rates, &faces]() {
        std::size_t total = 0;
        for (std::size_t face = 0; face < faces.size(); ++face) {
            total += hdclaude::QuadTriangleCount(&rates[face * 4]);
        }
        return total;
    };

    std::size_t wanted = triangleCount();
    const std::size_t before = wanted;
    while (wanted > settings.maxRefinedFaces) {
        bool reduced = false;
        for (std::size_t i = 0; i < rates.size(); ++i) {
            if (rates[i] > least[i]) {
                rates[i] /= 2;
                reduced = true;
            }
        }
        if (!reduced) {
            break;
        }
        wanted = triangleCount();
    }
    if (wanted != before) {
        *budgetLimitedFrom = before;
    }

    return rates;
}

/// Everything a tessellation choice needs to know about one mesh, and the
/// choice itself.
///
/// Built here rather than in the chooser because only the adapter has the
/// control cage and the placements. A prototype is refined once and instanced
/// many times, so the bounds are the union over every placement and the level
/// is the one its *largest* appearance earns -- refining per placement would
/// mean a prototype per placement, which is the sharing that makes an
/// instanced asset fit in memory at all.
hdclaude::TessellationChoice HdClaudeChooseMeshTessellation(
    const HdClaudeTessellationSettings& settings,
    const hdclaude::TessellationView& sampled, const HdMeshTopology& topology,
    const std::vector<float>& points,
    const std::vector<hdclaude::Transform3x4>& transforms)
{
    hdclaude::TessellationLimits limits;
    limits.maxLevel = settings.level;
    limits.minLevel = 0;
    limits.offScreenLevel = settings.offScreenLevel;
    limits.targetEdgePixels = settings.targetEdgePixels;
    limits.maxRefinedFaces = settings.maxRefinedFaces;

    hdclaude::TessellationView view;  // invalid: the uniform answer
    if (settings.adaptive) {
        view = sampled;
        if (!view.valid) {
            // No camera has been sampled yet, which is every mesh's first
            // Sync: the render pass only learns the camera once it executes.
            // Refining the whole stage at the ceiling and then refining it
            // again a frame later is exactly the cost adaptive refinement
            // exists to avoid, so until something is known to be visible
            // everything is treated as though it were not.
            limits.maxLevel = std::min(limits.maxLevel, settings.offScreenLevel);
        }
    }

    hdclaude::TessellationRequest request;
    request.coarseFaceCount = HdClaudeCoarseFaceCount(topology);
    request.facesPerLevel = 4;

    const float objectEdge = HdClaudeMeanEdgeLength(topology, points);
    const std::size_t vertexCount = points.size() / 3;
    if (objectEdge > 0.0f && vertexCount > 0 && !transforms.empty()) {
        // Object-space bounds first, then every placement of them. An
        // axis-aligned box taken through a transform is bounded by its eight
        // transformed corners, which is loose for a rotation and exact for
        // anything axis-aligned -- and loose in the safe direction, since a
        // larger box is nearer and refines more.
        float low[3] = {points[0], points[1], points[2]};
        float high[3] = {points[0], points[1], points[2]};
        for (std::size_t i = 1; i < vertexCount; ++i) {
            for (int axis = 0; axis < 3; ++axis) {
                low[axis] = std::min(low[axis], points[i * 3 + axis]);
                high[axis] = std::max(high[axis], points[i * 3 + axis]);
            }
        }

        bool first = true;
        float scale = 0.0f;
        for (const hdclaude::Transform3x4& transform : transforms) {
            for (int corner = 0; corner < 8; ++corner) {
                const float local[3] = {(corner & 1) ? high[0] : low[0],
                                        (corner & 2) ? high[1] : low[1],
                                        (corner & 4) ? high[2] : low[2]};
                for (int axis = 0; axis < 3; ++axis) {
                    const float* row = transform.m + axis * 4;
                    const float world = row[0] * local[0] + row[1] * local[1] +
                                        row[2] * local[2] + row[3];
                    if (first) {
                        request.boundsMin[axis] = world;
                        request.boundsMax[axis] = world;
                    } else {
                        request.boundsMin[axis] =
                            std::min(request.boundsMin[axis], world);
                        request.boundsMax[axis] =
                            std::max(request.boundsMax[axis], world);
                    }
                }
                first = false;
            }

            // The largest edge scale any placement applies, so an edge is
            // measured where it is longest. A column's length is how far that
            // basis vector stretches, and the largest of the three bounds how
            // far any direction can.
            for (int column = 0; column < 3; ++column) {
                const float x = transform.m[0 * 4 + column];
                const float y = transform.m[1 * 4 + column];
                const float z = transform.m[2 * 4 + column];
                scale = std::max(scale, std::sqrt(x * x + y * y + z * z));
            }
        }
        request.coarseEdgeLength = objectEdge * scale;
    }

    return hdclaude::ChooseTessellation(view, request, limits);
}

/// Where a mesh's placements put it in the world: one for a mesh with no
/// instancer, one per instance for one with. False when an instancer places
/// it nowhere, which draws nothing.
///
/// The placements come from hdClaude's own instancer, which composes them
/// from the instancer's primvars. `HdRprim::GetInstancerTransforms` looks
/// like the call for this and is not: it returns one matrix per instancer in
/// the parent chain -- the instancer's own transform -- so reading it as the
/// per-instance list draws a point-instanced prototype exactly once, which
/// is how the OpenChessSet lost most of its pieces.
///
/// An instanced rprim's own transform is *not* its world transform: it
/// places the mesh within the prototype, and the instancer places the
/// prototype. Both are needed. Dropping the first collapses every mesh of a
/// model onto that model's origin, which is a failure that reads as missing
/// geometry rather than as misplaced geometry -- an asset whose parts are
/// authored a couple of hundred units from its root ends up scattered
/// around the room or inside a wall. Pixar's Kitchen Set is 1462 meshes of
/// which 1460 are placed this way, so it lost its refrigerator, its stove,
/// its table and its chairs while still reporting every instance present.
///
/// Local first, then the placement: USD composes a row vector's transforms
/// left to right, so `mesh * instance` is the mesh taken into the
/// prototype and the prototype into the world.
bool Placements(HdSceneDelegate* sceneDelegate, const SdfPath& id,
                const SdfPath& instancerId, HdClaudeStageStats* stats,
                std::vector<hdclaude::Transform3x4>* out,
                std::uint32_t* depth)
{
    out->clear();
    *depth = 0;
    const GfMatrix4d meshTransform = sceneDelegate->GetTransform(id);
    if (instancerId.IsEmpty()) {
        out->push_back(ToTransform(meshTransform));
        return true;
    }
    const VtMatrix4dArray transforms = HdClaudeInstancePlacements(
        sceneDelegate, id, instancerId, stats, depth);
    out->reserve(transforms.size());
    for (const GfMatrix4d& matrix : transforms) {
        out->push_back(ToTransform(meshTransform * matrix));
    }
    return !out->empty();
}

/// The primvars every material `own` and `subsets` name reads.
std::vector<hdclaude::PrimvarRead> PrimvarsReadBy(
    const HdClaudeSceneStore& store, const SdfPath& own,
    const std::vector<SdfPath>& subsets)
{
    std::vector<SdfPath> materials = subsets;
    materials.push_back(own);
    return store.PrimvarsRead(materials);
}

/// One value per triangle corner of a face-varying array, in the order
/// HdMeshUtil wrote the indices in: it owns the corner ordering, including the
/// winding flip a left-handed mesh needs, so walking the faces here would be a
/// second chance to disagree with them. Empty when it cannot be done.
std::vector<std::uint32_t> Triangulated(const HdMeshTopology& topology,
                                        const SdfPath& id,
                                        const HdClaudePrimvarValues& values)
{
    HdType type = HdTypeInvalid;
    if (values.kind.integer) {
        type = values.kind.components == 1 ? HdTypeInt32 : HdTypeInvalid;
    } else {
        constexpr HdType kFloats[] = {HdTypeInvalid, HdTypeFloat, HdTypeFloatVec2,
                                      HdTypeFloatVec3, HdTypeFloatVec4};
        type = kFloats[values.kind.components];
    }
    if (type == HdTypeInvalid) {
        return {};
    }
    HdMeshUtil meshUtil(&topology, id);
    VtValue triangulated;
    const HdMeshComputationResult computed =
        meshUtil.ComputeTriangulatedFaceVaryingPrimvar(
            values.bits.data(), static_cast<int>(values.Count()), type,
            &triangulated);
    // `Unchanged` means the mesh was already triangles and the *input* is the
    // answer; reading it as a failure would drop the primvars of every
    // triangulated asset.
    if (computed == HdMeshComputationResult::Unchanged) {
        return values.bits;
    }
    HdClaudePrimvarValues out;
    if (computed != HdMeshComputationResult::Success ||
        !HdClaudeReadPrimvarValues(triangulated, &out)) {
        return {};
    }
    return std::move(out.bits);
}

/// A mesh on its way from what the scene says to what is published. The scene is
/// read first, in Sync, so that the rest can be done on another thread.
struct MeshWork {
    SdfPath id;
    HdMeshTopology topology;
    std::vector<float> points;
    std::vector<HdClaudePrimvar> primvars;

    bool haveUvs = false;
    VtVec2fArray authoredUvs;
    HdInterpolation uvInterpolation = HdInterpolationVertex;
    /// The cage's coordinates, a value a point or a value a face vertex.
    std::vector<float> coarseUvs;
    std::vector<float> coarseFaceVaryingUvs;
    bool varyingUvs = false;

    /// Of a mesh that is not refined.
    bool haveAuthoredNormals = false;
    VtVec3fArray authoredNormals;
    HdInterpolation normalInterpolation = HdInterpolationVertex;

    HdClaudeTessellationSettings tessellation;
    hdclaude::TessellationView view;
    bool perFace = false;
    int subdivisionLevel = 0;
    HdClaudeStageStats* stats = nullptr;

    /// Refine the cage. False when it could not be, or was told to stop.
    bool Refine(const std::atomic<bool>* stop = nullptr);
    /// Lay everything out over the triangles, in `entry`. False when there are
    /// none.
    bool Finish();
    /// All that is in it, but how finely it is refined.
    std::uint64_t Inputs() const;

    /// What is published. Sync fills in what does not depend on the triangles.
    HdClaudeMeshEntry entry;

  private:
    void _Triangulate();

    bool subdivided = false;
    std::vector<std::uint32_t> indices;
    std::vector<int> coarseFaces;
    std::vector<int> cageIndex;
    std::vector<std::vector<float>> refinedPrimvars;
};

namespace {
/// What the motion is called among the primvars while it is refined with them: a
/// property no prim can have.
constexpr const char* kMotionPrimvar = "__hdClaude.motion";
}  // namespace

bool MeshWork::Refine(const std::atomic<bool>* stop)
{
    // Timed here rather than inside the refiner, because what a caller
    // wants to know is what refinement cost *this prim*, and the refiner is
    // a free function with no notion of which prim it is serving.
    const auto refineStart = std::chrono::steady_clock::now();
    // The primvars that vary across a face, as the refiner takes them, and which
    // of `primvars` each is. An integer is not among them: it is a name, and
    // there is no name half way between two.
    std::vector<HdClaudeCagePrimvar> cagePrimvars;
    cageIndex.assign(primvars.size(), -1);
    for (std::size_t p = 0; p < primvars.size(); ++p) {
        HdClaudeCagePrimvar cage;
        switch (primvars[p].interpolation) {
            case HdInterpolationVertex:
                cage.kind = HdClaudeCagePrimvar::Kind::Vertex;
                break;
            case HdInterpolationVarying:
                cage.kind = HdClaudeCagePrimvar::Kind::Varying;
                break;
            case HdInterpolationFaceVarying:
                cage.kind = HdClaudeCagePrimvar::Kind::FaceVarying;
                break;
            default:
                continue;
        }
        if (primvars[p].values.kind.integer) {
            continue;
        }
        cage.width = primvars[p].values.kind.components;
        cage.values = primvars[p].values.Floats();
        cageIndex[p] = static_cast<int>(cagePrimvars.size());
        cagePrimvars.push_back(std::move(cage));
    }
    // Varying coordinates are linear across a refined face where vertex ones
    // follow the surface, so they go with the primvars, last.
    if (varyingUvs) {
        cagePrimvars.push_back(
            {HdClaudeCagePrimvar::Kind::Varying, 2, coarseUvs});
    }

    const std::vector<float> noUvs;
    const std::vector<float>& vertexUvs = varyingUvs ? noUvs : coarseUvs;

    // Per face where that is asked for and possible, and uniformly
    // otherwise. The fallback is not a failure: a mesh whose rates cannot
    // be derived, or whose patch table cannot be built, is still a mesh
    // and is still refined -- just everywhere alike.
    HdClaudeRefinedMesh refined;
    if (perFace) {
        std::size_t budgetLimitedFrom = 0;
        float seamGap = 0.0f;
        HdClaudeRateProbe probe;
        const HdClaudePtexCage ptexCage(topology, points);
        const std::vector<int> rates = HdClaudePtexEdgeRates(
            tessellation, view, ptexCage,
            entry.transforms, &budgetLimitedFrom, &probe);
        HdClaudeTrace("  faces, edges and their rates: %.0f ms",
                      std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - refineStart)
                          .count());
        if (!rates.empty()) {
            // The setting's level is the *isolation* here -- how far
            // OpenSubdiv separates irregular features before capping them
            // -- and not how finely anything is tessellated. That is the
            // rates' job.
            refined = HdClaudeSubdivideAdaptive(
                topology, points, ptexCage, rates, tessellation.level, vertexUvs,
                coarseFaceVaryingUvs, &seamGap, cagePrimvars, stop);
        }
        if (refined.Valid()) {
            int finest = 1;
            for (const int rate : rates) {
                finest = std::max(finest, rate);
            }
            HdClaudeTrace(
                "mesh <%s>: per-face, %zu sides, finest rate %d, %zu "
                "triangles, worst seam gap %.3e; nearest side %.3g away at "
                "rate %d, farthest %.3g away at rate %d, %zu sides wholly "
                "out of frame%s",
                id.GetText(), rates.size(), finest,
                refined.indices.size() / 3,
                static_cast<double>(seamGap),
                static_cast<double>(probe.nearestDistance),
                probe.nearestRate,
                static_cast<double>(probe.farthestDistance),
                probe.farthestRate, probe.offScreenSides,
                budgetLimitedFrom != 0 ? " (held back by the face budget)"
                                       : "");
            // The two faces share the points of a side, so this is not a
            // hole: it is a step in the surface, which is supposed to be
            // smooth there.
            if (seamGap > 1.0e-4f) {
                TF_WARN(
                    "hdClaude: mesh <%s> has a seam between faces refined "
                    "differently: two faces disagree by %g about a point "
                    "they share",
                    id.GetText(), static_cast<double>(seamGap));
            }
        } else if (stop == nullptr || !*stop) {
            HdClaudeTrace(
                "mesh <%s>: per-face refinement produced nothing; refined "
                "uniformly at level %d instead",
                id.GetText(), subdivisionLevel);
        }
    }
    if (!refined.Valid() && (stop == nullptr || !*stop) &&
        subdivisionLevel > 0) {
        refined = HdClaudeSubdivide(topology, points, subdivisionLevel,
                                    vertexUvs, coarseFaceVaryingUvs,
                                    cagePrimvars);
    }
    const double refineMs =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - refineStart)
            .count();
    if (stats != nullptr) {
        HdClaudeAddMilliseconds(stats->subdivideMilliseconds, refineMs);
        stats->meshesRefined.fetch_add(1, std::memory_order_relaxed);
        stats->subdivideInputPoints.fetch_add(points.size(),
                                              std::memory_order_relaxed);
        stats->subdivideOutputPoints.fetch_add(refined.positions.size(),
                                               std::memory_order_relaxed);
    }
    // The limit surface of a Catmull-Clark cage lies inside the convex
    // hull of that cage, so a refined mesh can never be larger than the
    // mesh it came from. That is a theorem rather than a tolerance, which
    // makes it worth asserting: a refined point outside the input's bounds
    // is a defect in refinement, and a single stray vertex is enough to
    // inflate an acceleration structure's upper nodes and cost far more in
    // traversal than the geometry it belongs to.
    if (refined.Valid() && !points.empty() &&
        !refined.positions.empty()) {
        // Both are flat triples of floats, so they are walked as such.
        const auto bounds = [](const std::vector<float>& xyz) {
            GfRange3d range;
            for (std::size_t i = 0; i + 2 < xyz.size(); i += 3) {
                range.UnionWith(
                    GfVec3d(xyz[i], xyz[i + 1], xyz[i + 2]));
            }
            return range;
        };
        const GfRange3d cage = bounds(points);
        const GfRange3d limit = bounds(refined.positions);
        const bool comparable = !cage.IsEmpty() && !limit.IsEmpty();
        // A hair of slack for the arithmetic, proportional to the cage
        // rather than absolute, so the check means the same thing on a
        // building and on a bolt.
        const double slack =
            1e-4 * std::max(1e-6, cage.GetSize().GetLength());
        GfRange3d grown = cage;
        grown.UnionWith(cage.GetMin() - GfVec3d(slack, slack, slack));
        grown.UnionWith(cage.GetMax() + GfVec3d(slack, slack, slack));
        if (comparable && !grown.Contains(limit)) {
            TF_WARN(
                "hdClaude: %s refined outside its control cage: cage "
                "(%g %g %g)-(%g %g %g), limit (%g %g %g)-(%g %g %g). "
                "A Catmull-Clark limit surface cannot leave the hull of "
                "its cage, so this is a refinement defect.",
                id.GetText(), cage.GetMin()[0], cage.GetMin()[1],
                cage.GetMin()[2], cage.GetMax()[0], cage.GetMax()[1],
                cage.GetMax()[2], limit.GetMin()[0], limit.GetMin()[1],
                limit.GetMin()[2], limit.GetMax()[0], limit.GetMax()[1],
                limit.GetMax()[2]);
        }
    }
    if (refined.Valid()) {
        points = refined.positions;
        indices = refined.indices;
        coarseFaces = refined.coarseFaces;
        entry.prototype.uvs = refined.uvs;
        entry.prototype.uvsPerCorner = refined.uvsPerCorner;
        refinedPrimvars = std::move(refined.primvars);
        if (varyingUvs && !refinedPrimvars.empty()) {
            entry.prototype.uvs = std::move(refinedPrimvars.back());
            entry.prototype.uvsPerCorner = false;
        }
        subdivided = true;
    }
    // An invalid result means "render the control cage": a mesh that
    // cannot be refined should still appear, and the reason is traced.
    return subdivided;
}

void MeshWork::_Triangulate()
{
    // HdMeshUtil owns the face-varying and index bookkeeping, including the
    // coarse-face index each triangle came from.
    HdMeshUtil meshUtil(&topology, id);
    VtVec3iArray triangleIndices;
    VtIntArray primitiveParams;
    meshUtil.ComputeTriangleIndices(&triangleIndices, &primitiveParams);

    indices.reserve(triangleIndices.size() * 3);
    for (const GfVec3i& triangle : triangleIndices) {
        indices.push_back(static_cast<std::uint32_t>(triangle[0]));
        indices.push_back(static_cast<std::uint32_t>(triangle[1]));
        indices.push_back(static_cast<std::uint32_t>(triangle[2]));
    }
    coarseFaces.reserve(primitiveParams.size());
    for (const int faceParam : primitiveParams) {
        coarseFaces.push_back(
            HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(faceParam));
    }
}

bool MeshWork::Finish()
{
    if (!subdivided) {
        _Triangulate();
    }
    if (indices.empty()) {
        return false;
    }

    // --- GeomSubsets ----------------------------------------------------------
    // A per-face material binding becomes a per-triangle one, using the coarse
    // face index HdMeshUtil already recorded for each triangle. Doing it here
    // rather than splitting the mesh into one prototype per subset keeps a
    // single acceleration structure per mesh, which is what makes a
    // twenty-subset asset cost one build rather than twenty.
    const HdGeomSubsets& subsets = topology.GetGeomSubsets();
    if (!subsets.empty()) {
        entry.subsetMaterials.reserve(subsets.size());

        // Coarse face -> subset. A face named by no subset keeps the mesh's own
        // binding, and a face named by two takes the last, which is what USD's
        // own ordering implies.
        std::map<int, int> faceSubset;
        for (std::size_t i = 0; i < subsets.size(); ++i) {
            const HdGeomSubset& subset = subsets[i];
            entry.subsetMaterials.push_back(subset.materialId);
            if (subset.type != HdGeomSubset::TypeFaceSet) {
                continue;
            }
            for (const int face : subset.indices) {
                faceSubset[face] = static_cast<int>(i);
            }
        }

        entry.triangleSubsets.assign(coarseFaces.size(), -1);
        for (std::size_t t = 0; t < coarseFaces.size(); ++t) {
            const auto found = faceSubset.find(coarseFaces[t]);
            if (found != faceSubset.end()) {
                entry.triangleSubsets[t] = found->second;
            }
        }
    }

    entry.prototype.positions = std::move(points);
    entry.prototype.indices = std::move(indices);

    const std::size_t vertexCount = entry.prototype.VertexCount();

    // A per-vertex array, copied straight across.
    auto assignPerVertex = [&](const VtVec3fArray& source) {
        if (source.size() != vertexCount) {
            return false;
        }
        std::vector<float>& normals = entry.prototype.normals.Mutable();
        normals.resize(vertexCount * 3);
        for (std::size_t i = 0; i < vertexCount; ++i) {
            normals[i * 3 + 0] = source[i][0];
            normals[i * 3 + 1] = source[i][1];
            normals[i * 3 + 2] = source[i][2];
        }
        return true;
    };

    // One normal per triangle corner, in the triangle order the indices were
    // written in, so the kernel indexes them by primitive.
    auto assignPerCorner = [&](const VtVec3fArray& corners) {
        if (corners.size() != entry.prototype.indices.size()) {
            return false;
        }
        std::vector<float>& normals = entry.prototype.normals.Mutable();
        normals.resize(corners.size() * 3);
        for (std::size_t i = 0; i < corners.size(); ++i) {
            normals[i * 3 + 0] = corners[i][0];
            normals[i * 3 + 1] = corners[i][1];
            normals[i * 3 + 2] = corners[i][2];
        }
        entry.prototype.normalsPerCorner = true;
        return true;
    };

    bool normalsAssigned = false;
    if (haveAuthoredNormals) {
        if (normalInterpolation == HdInterpolationVertex ||
            normalInterpolation == HdInterpolationVarying) {
            normalsAssigned = assignPerVertex(authoredNormals);
        } else if (normalInterpolation == HdInterpolationFaceVarying) {
            // The same triangulation the face-varying UVs get, and for the same
            // reason: HdMeshUtil owns the corner ordering, including the
            // winding flip a left-handed mesh needs, so walking the faces here
            // would be a second chance to disagree with the indices.
            HdMeshUtil meshUtil(&topology, id);
            VtValue triangulated;
            const HdMeshComputationResult computed =
                meshUtil.ComputeTriangulatedFaceVaryingPrimvar(
                    authoredNormals.cdata(),
                    static_cast<int>(authoredNormals.size()), HdTypeFloatVec3,
                    &triangulated);

            // `Unchanged` means the mesh was already triangles and the *input*
            // is the answer; reading it as a failure would drop the normals of
            // every triangulated asset.
            if (computed == HdMeshComputationResult::Success &&
                triangulated.IsHolding<VtVec3fArray>()) {
                normalsAssigned =
                    assignPerCorner(triangulated.UncheckedGet<VtVec3fArray>());
            } else if (computed == HdMeshComputationResult::Unchanged) {
                normalsAssigned = assignPerCorner(authoredNormals);
            }
        } else if (normalInterpolation == HdInterpolationUniform) {
            // One per coarse face, expanded to that face's triangles. Held per
            // corner rather than per vertex because a vertex is shared between
            // faces that disagree, which is the whole point of a uniform
            // normal.
            if (authoredNormals.size() ==
                    static_cast<std::size_t>(topology.GetNumFaces()) &&
                coarseFaces.size() == entry.prototype.TriangleCount()) {
                VtVec3fArray corners(entry.prototype.indices.size());
                for (std::size_t t = 0; t < coarseFaces.size(); ++t) {
                    const int face = coarseFaces[t];
                    if (face < 0 || static_cast<std::size_t>(face) >=
                                        authoredNormals.size()) {
                        continue;
                    }
                    corners[t * 3 + 0] = authoredNormals[face];
                    corners[t * 3 + 1] = authoredNormals[face];
                    corners[t * 3 + 2] = authoredNormals[face];
                }
                normalsAssigned = assignPerCorner(corners);
            }
        } else if (normalInterpolation == HdInterpolationConstant) {
            std::vector<float>& normals = entry.prototype.normals.Mutable();
            normals.resize(vertexCount * 3);
            for (std::size_t i = 0; i < vertexCount; ++i) {
                normals[i * 3 + 0] = authoredNormals[0][0];
                normals[i * 3 + 1] = authoredNormals[0][1];
                normals[i * 3 + 2] = authoredNormals[0][2];
            }
            normalsAssigned = true;
        }

        if (!normalsAssigned) {
            // A set that does not describe this mesh: the wrong length for the
            // interpolation it was declared with. Generating instead is better
            // than shading from the triangle planes, but the mismatch is worth
            // saying out loud rather than absorbing silently.
            HdClaudeTrace(
                "mesh <%s>: %zu authored normals do not match the mesh "
                "(%zu vertices, %zu triangles); generating instead",
                id.GetText(), authoredNormals.size(), vertexCount,
                entry.prototype.TriangleCount());
        }
    }

    if (!normalsAssigned && subdivided) {
        // The coarse adjacency does not describe the refined cage, so normals
        // come from the refined triangles: accumulate each triangle's normal
        // at its corners, then normalise.
        std::vector<float>& normals = entry.prototype.normals.Mutable();
        normals.assign(vertexCount * 3, 0.0f);
        const std::vector<float>& p = entry.prototype.positions;
        for (std::size_t t = 0; t + 2 < entry.prototype.indices.size(); t += 3) {
            const std::uint32_t a = entry.prototype.indices[t];
            const std::uint32_t b = entry.prototype.indices[t + 1];
            const std::uint32_t c = entry.prototype.indices[t + 2];
            const GfVec3f pa(p[a * 3], p[a * 3 + 1], p[a * 3 + 2]);
            const GfVec3f pb(p[b * 3], p[b * 3 + 1], p[b * 3 + 2]);
            const GfVec3f pc(p[c * 3], p[c * 3 + 1], p[c * 3 + 2]);
            // Left unnormalised: the cross product's length is twice the
            // triangle's area, which weights each face by its size and keeps a
            // sliver from dominating a vertex it barely touches.
            const GfVec3f faceNormal = GfCross(pb - pa, pc - pa);
            for (const std::uint32_t corner : {a, b, c}) {
                normals[corner * 3 + 0] += faceNormal[0];
                normals[corner * 3 + 1] += faceNormal[1];
                normals[corner * 3 + 2] += faceNormal[2];
            }
        }
        for (std::size_t i = 0; i < vertexCount; ++i) {
            GfVec3f n(normals[i * 3], normals[i * 3 + 1], normals[i * 3 + 2]);
            const float length = n.GetLength();
            if (length > 1e-12f) {
                n /= length;
            }
            normals[i * 3 + 0] = n[0];
            normals[i * 3 + 1] = n[1];
            normals[i * 3 + 2] = n[2];
        }
    } else if (!normalsAssigned) {
        Hd_VertexAdjacency adjacency;
        adjacency.BuildAdjacencyTable(&topology);

        VtVec3fArray points3f(vertexCount);
        for (std::size_t i = 0; i < vertexCount; ++i) {
            points3f[i] = GfVec3f(entry.prototype.positions[i * 3 + 0],
                                  entry.prototype.positions[i * 3 + 1],
                                  entry.prototype.positions[i * 3 + 2]);
        }
        const VtVec3fArray smooth =
            Hd_SmoothNormals::ComputeSmoothNormals(
                &adjacency, static_cast<int>(points3f.size()), points3f.cdata());
        if (smooth.size() == vertexCount) {
            std::vector<float>& normals = entry.prototype.normals.Mutable();
            normals.resize(vertexCount * 3);
            for (std::size_t i = 0; i < vertexCount; ++i) {
                normals[i * 3 + 0] = smooth[i][0];
                normals[i * 3 + 1] = smooth[i][1];
                normals[i * 3 + 2] = smooth[i][2];
            }
        }
    }

    // --- Texture coordinates --------------------------------------------------
    // Vertex-interpolated `st` only for now. Face-varying UVs need
    // ComputeTriangulatedFaceVaryingPrimvar and a vertex split, which is
    // recorded as remaining work rather than approximated here.
    //
    // A refined mesh already has its coordinates: they were read from the
    // control cage above and refined with the positions. Re-reading them here
    // would compare a coarse array against a refined vertex count, fail, and
    // leave the mesh with none -- which is what it used to do.
    if (!subdivided) {
        if (haveUvs && uvInterpolation == HdInterpolationFaceVarying) {
            // Triangulated into one coordinate per triangle corner, in the
            // same triangle order HdMeshUtil produced the indices in, so the
            // kernel can index them by primitive without a second mapping.
            HdMeshUtil meshUtil(&topology, id);
            VtValue triangulated;
            const HdMeshComputationResult computed =
                meshUtil.ComputeTriangulatedFaceVaryingPrimvar(
                    authoredUvs.cdata(), static_cast<int>(authoredUvs.size()),
                    HdTypeFloatVec2, &triangulated);

            // `Unchanged` means the triangulation was a no-op because the mesh
            // is already triangles, and the *input* is the answer. Reading it
            // as a failure leaves an all-triangle mesh with no coordinates at
            // all, which is what the StandardShaderBall's ground and walls are:
            // two triangles each, authored face-varying, and shaded from
            // barycentrics until this branch existed.
            const VtVec2fArray* corners = nullptr;
            if (computed == HdMeshComputationResult::Success &&
                triangulated.IsHolding<VtVec2fArray>()) {
                corners = &triangulated.UncheckedGet<VtVec2fArray>();
            } else if (computed == HdMeshComputationResult::Unchanged) {
                corners = &authoredUvs;
            }

            if (corners != nullptr &&
                corners->size() == entry.prototype.indices.size()) {
                std::vector<float>& uvs = entry.prototype.uvs.Mutable();
                uvs.resize(corners->size() * 2);
                for (std::size_t i = 0; i < corners->size(); ++i) {
                    uvs[i * 2 + 0] = (*corners)[i][0];
                    uvs[i * 2 + 1] = (*corners)[i][1];
                }
                entry.prototype.uvsPerCorner = true;
            }
        } else {
            entry.prototype.uvs = std::move(coarseUvs);
            if (entry.prototype.uvs.size() != vertexCount * 2) {
                entry.prototype.uvs.clear();
            }
        }
    }

    // Coordinates that do not vary across a face -- a flat colour picked from an
    // atlas -- are the same after refinement as before it.
    if (haveUvs && (uvInterpolation == HdInterpolationUniform ||
                    uvInterpolation == HdInterpolationConstant)) {
        const bool constant = uvInterpolation == HdInterpolationConstant;
        std::vector<float>& uvs = entry.prototype.uvs.Mutable();
        uvs.clear();
        uvs.reserve(coarseFaces.size() * 6);
        for (const int face : coarseFaces) {
            const std::size_t at = constant ? 0 : static_cast<std::size_t>(face);
            const GfVec2f uv = face >= 0 && at < authoredUvs.size()
                                   ? authoredUvs.cdata()[at]
                                   : GfVec2f(0.0f);
            for (int corner = 0; corner < 3; ++corner) {
                uvs.push_back(uv[0]);
                uvs.push_back(uv[1]);
            }
        }
        entry.prototype.uvsPerCorner = true;
    }

    // --- Primvars -------------------------------------------------------------
    // Each laid out over the triangles as they are now (PrimvarInterpolation).
    std::vector<float> motion;
    for (std::size_t p = 0; p < primvars.size(); ++p) {
        HdClaudePrimvar& primvar = primvars[p];
        hdclaude::PrimvarInterpolation layout =
            hdclaude::PrimvarInterpolation::Constant;
        std::vector<std::uint32_t> values;
        switch (primvar.interpolation) {
            case HdInterpolationConstant:
                values = std::move(primvar.values.bits);
                break;
            case HdInterpolationInstance:
                layout = hdclaude::PrimvarInterpolation::Instance;
                values = std::move(primvar.values.bits);
                break;
            case HdInterpolationUniform:
                layout = hdclaude::PrimvarInterpolation::Primitive;
                primvar.values.Select(coarseFaces, &values);
                break;
            default: {
                const bool faceVarying =
                    primvar.interpolation == HdInterpolationFaceVarying;
                layout = faceVarying ? hdclaude::PrimvarInterpolation::Corner
                                     : hdclaude::PrimvarInterpolation::Vertex;
                if (subdivided) {
                    if (cageIndex[p] < 0) {
                        HdClaudeReportPrimvar(
                            id, primvar.name,
                            "it is an integer that varies across the faces of a "
                            "subdivision surface, where refinement would need a "
                            "value between two of them");
                        continue;
                    }
                    HdClaudePrimvarValues refined;
                    refined.SetFloats(
                        refinedPrimvars[static_cast<std::size_t>(cageIndex[p])]);
                    values = std::move(refined.bits);
                } else if (faceVarying) {
                    values = Triangulated(topology, id, primvar.values);
                } else {
                    values = std::move(primvar.values.bits);
                }
                break;
            }
        }
        if (primvar.name == kMotionPrimvar) {
            HdClaudePrimvarValues laidOut;
            laidOut.kind = primvar.values.kind;
            laidOut.bits = std::move(values);
            if (laidOut.bits.size() == vertexCount * 3) {
                const std::vector<float> key = laidOut.Floats();
                motion.insert(motion.end(), key.begin(), key.end());
                ++entry.prototype.motionKeys;
            }
            continue;
        }
        const std::size_t width = primvar.values.kind.components;
        const std::size_t expected =
            layout == hdclaude::PrimvarInterpolation::Vertex ? vertexCount
            : layout == hdclaude::PrimvarInterpolation::Corner
                ? entry.prototype.indices.size()
            : layout == hdclaude::PrimvarInterpolation::Primitive
                ? coarseFaces.size()
            : layout == hdclaude::PrimvarInterpolation::Instance
                ? entry.transforms.size()
                : 1;
        if (values.size() != expected * width) {
            HdClaudeReportPrimvar(id, primvar.name,
                                  "it could not be laid out over the mesh's "
                                  "triangles");
            continue;
        }
        entry.prototype.primvars.push_back(
            HdClaudeMakePrimvar(primvar, layout, std::move(values)));
    }

    entry.prototype.motion = std::move(motion);

    entry.prototype.opacity = hdclaude::OpacityClass::Opaque;

    HdClaudeTrace("mesh <%s>%s: %zu vertices, %zu triangles, %zu instances, "
                  "normals %s, uvs %s, %zu subsets, %zu primvars",
                  id.GetText(), subdivided ? " [subdivided]" : "",
                  entry.prototype.VertexCount(),
                  entry.prototype.TriangleCount(), entry.transforms.size(),
                  entry.prototype.normals.empty() ? "no"
                  : !normalsAssigned                ? "generated"
                  : entry.prototype.normalsPerCorner
                      ? "authored (per corner)"
                      : "authored",
                  entry.prototype.uvs.empty()
                      ? (haveUvs ? (uvInterpolation == HdInterpolationFaceVarying
                                        ? "no (face-varying, dropped)"
                                        : "no (size mismatch)")
                                 : "no (none authored)")
                      : (entry.prototype.uvsPerCorner ? "yes (per corner)" : "yes"),
                  entry.subsetMaterials.size(), entry.prototype.primvars.size());
    return true;
}

std::uint64_t MeshWork::Inputs() const
{
    std::uint64_t hash = topology.ComputeHash();
    const auto add = [&](std::uint64_t value) {
        hash = hdclaude::HashCombine(hash, value);
    };
    const auto addArray = [&](const auto& values) {
        add(values.size());
        if (!values.empty()) {
            add(hdclaude::HashArray(values.data(),
                                    values.size() * sizeof(*values.data())));
        }
    };
    add(topology.GetSubdivTags().ComputeHash());
    for (const HdGeomSubset& subset : topology.GetGeomSubsets()) {
        add(static_cast<std::uint64_t>(subset.type));
        add(subset.materialId.GetHash());
        add(hdclaude::HashArray(subset.indices.cdata(),
                                subset.indices.size() * sizeof(int)));
    }
    addArray(points);
    add(static_cast<std::uint64_t>(uvInterpolation) + (haveUvs ? 100 : 0));
    add(hdclaude::HashArray(authoredUvs.cdata(),
                            authoredUvs.size() * sizeof(GfVec2f)));
    for (const HdClaudePrimvar& primvar : primvars) {
        add(TfToken(primvar.name).Hash());
        add(static_cast<std::uint64_t>(primvar.interpolation) * 16 +
            primvar.values.kind.components * 2 +
            (primvar.values.kind.integer ? 1 : 0));
        addArray(primvar.values.bits);
    }
    addArray(entry.transforms);
    add(entry.material.GetHash());
    add(static_cast<std::uint64_t>(entry.primId) * 2 + (entry.visible ? 1 : 0));
    add(entry.rayVisibility);
    for (const float channel : entry.displayColor) {
        add(hdclaude::Fnv1a64(&channel, sizeof(channel)));
    }
    for (const std::vector<TfToken>& categories : entry.instanceCategories) {
        add(categories.size());
        for (const TfToken& category : categories) {
            add(category.Hash());
        }
    }
    // Zero stands for nothing published.
    return hash == 0 ? 1 : hash;
}

/// What a placement-only sync may find dirty. Anything else -- points,
/// topology, primvars, normals, subdivision tags, display style -- changes the
/// prototype, and takes the full sync.
constexpr HdDirtyBits kPlacementBits =
    HdChangeTracker::DirtyTransform | HdChangeTracker::DirtyVisibility |
    HdChangeTracker::DirtyInstancer | HdChangeTracker::DirtyInstanceIndex |
    HdChangeTracker::DirtyCategories | HdChangeTracker::DirtyMaterialId |
    HdChangeTracker::DirtyPrimID | HdChangeTracker::DirtyExtent |
    HdChangeTracker::Varying;

}  // namespace

HdClaudeMesh::HdClaudeMesh(const SdfPath& id) : HdMesh(id) {}
HdClaudeMesh::~HdClaudeMesh() = default;

HdDirtyBits HdClaudeMesh::GetInitialDirtyBitsMask() const
{
    return HdChangeTracker::Clean | HdChangeTracker::DirtyPoints |
           HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyTransform |
           HdChangeTracker::DirtyVisibility | HdChangeTracker::DirtyPrimvar |
           HdChangeTracker::DirtyNormals | HdChangeTracker::DirtyInstancer |
           HdChangeTracker::DirtyMaterialId | HdChangeTracker::DirtyDisplayStyle |
           HdChangeTracker::DirtySubdivTags | HdChangeTracker::DirtyCategories;
}

HdDirtyBits HdClaudeMesh::_PropagateDirtyBits(HdDirtyBits bits) const
{
    return bits;
}

void HdClaudeMesh::_InitRepr(const TfToken& reprToken, HdDirtyBits*)
{
    // One representation: a path tracer has no notion of a wireframe or a
    // shaded-smooth variant, so every repr resolves to the same geometry.
    if (std::find_if(_reprs.begin(), _reprs.end(),
                     _ReprComparator(reprToken)) == _reprs.end()) {
        _reprs.emplace_back(reprToken, HdReprSharedPtr());
    }
}

void HdClaudeMesh::Finalize(HdRenderParam* renderParam)
{
    if (auto* param = static_cast<HdClaudeRenderParam*>(renderParam)) {
        if (HdClaudeRefinementQueue* const queue = param->RefinementQueue()) {
            queue->Drop(GetId());
        }
        param->SceneStore()->RemoveMesh(GetId());
    }
}

bool HdClaudeMesh::_SyncPlacementOnly(HdSceneDelegate* sceneDelegate,
                                      HdRenderParam* renderParam,
                                      HdDirtyBits dirtyBits)
{
    // A transform dragged in a viewport dirties this every frame, and the full
    // sync below reads the topology and points again, refines and triangulates
    // them, and generates normals -- all to publish the prototype it published
    // last time. A prototype the GPU recognises by its fingerprint costs no
    // rebuild there, but nothing spared the CPU the work of producing it.
    if ((dirtyBits & ~kPlacementBits) != 0 || _refinementFollowsPlacement) {
        return false;
    }
    auto* param = static_cast<HdClaudeRenderParam*>(renderParam);
    const SdfPath& id = GetId();

    std::vector<hdclaude::Transform3x4> transforms;
    std::uint32_t depth = 0;
    if (!Placements(sceneDelegate, id, GetInstancerId(), param->StageStats(),
                    &transforms, &depth)) {
        param->SceneStore()->RemoveMesh(id);
        _published = 0;
        return true;
    }
    SdfPath material = GetMaterialId();
    if (material.IsEmpty()) {
        material = HdClaudeDisplayColorMaterialPath();
    }
    // The prototype carries the primvars its materials read, so it is kept only
    // while those are the same and none has a value per placement that this
    // change could have touched.
    constexpr HdDirtyBits kInstancerBits =
        HdChangeTracker::DirtyInstancer | HdChangeTracker::DirtyInstanceIndex |
        HdChangeTracker::DirtyVisibility;
    if ((_hasInstancePrimvars && (dirtyBits & kInstancerBits) != 0) ||
        PrimvarsReadBy(*param->SceneStore(), material, _subsetMaterials) !=
            _primvarReads) {
        return false;
    }
    std::vector<std::vector<TfToken>> categories = HdClaudeRprimCategories(
        sceneDelegate, id, GetInstancerId(), transforms.size());
    const std::size_t instances = transforms.size();
    HdClaudePlacementMotionPtr motion = HdClaudeMotionOfPlacements(
        sceneDelegate, id, GetInstancerId(), param->Shutter(), instances);
    // Nothing held -- the mesh was dropped as empty, or its instancer had
    // placed it nowhere -- means there is no prototype to keep, and the full
    // sync is what makes one.
    if (!param->SceneStore()->UpdateMeshPlacement(
            id, std::move(transforms), std::move(motion),
            sceneDelegate->GetVisible(id),
            std::move(material), std::move(categories), GetPrimId(), depth)) {
        return false;
    }
    HdClaudeTrace("mesh <%s>: placement only, %zu instances", id.GetText(),
                  instances);
    return true;
}

void HdClaudeMesh::Sync(HdSceneDelegate* sceneDelegate,
                        HdRenderParam* renderParam, HdDirtyBits* dirtyBits,
                        const TfToken& /*reprToken*/)
{
    auto* param = static_cast<HdClaudeRenderParam*>(renderParam);
    if (param == nullptr || sceneDelegate == nullptr) {
        return;
    }
    const SdfPath& id = GetId();

    // The instancer this mesh belongs to, and its parents, before anything
    // reads a transform.
    //
    // `HdRprim::GetInstancerId()` is not filled in by Hydra on its own -- an
    // rprim learns which instancer it belongs to only when it calls
    // `_UpdateInstancer`, and the instancer is created and synced only when
    // something asks for it. Skipping this leaves every instancer id empty,
    // `CreateInstancer` is never called, and a point-instanced prototype is
    // published once at its own transform: the OpenChessSet rendered one pawn
    // in the middle of the board instead of sixteen on it.
    _UpdateInstancer(sceneDelegate, dirtyBits);
    HdInstancer::_SyncInstancerAndParents(sceneDelegate->GetRenderIndex(),
                                          GetInstancerId());

    // Material binding first: the scene store resolves it to an index, and a
    // mesh published before its material simply uses the fallback until the
    // material's own Sync lands and bumps the revision.
    if (HdChangeTracker::IsDirty(*dirtyBits)) {
        SetMaterialId(sceneDelegate->GetMaterialId(id));
    }

    // Whatever is being made of it was asked for before this.
    HdClaudeRefinementQueue* const queue = param->RefinementQueue();
    const bool wasRefining = queue != nullptr && queue->Drop(id);

    // Not for one that was being refined: what is published is what it was
    // before, and nobody would refine it now.
    if (!wasRefining &&
        _SyncPlacementOnly(sceneDelegate, renderParam, *dirtyBits)) {
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }

    auto work = std::make_shared<MeshWork>();
    work->id = id;
    HdMeshTopology& topology = work->topology;
    topology = GetMeshTopology(sceneDelegate);

    // Subdivision tags are a *separate* scene-delegate call, and everything
    // that makes a subdivision surface look like the model the artist built is
    // in them.
    //
    // `GetMeshTopology` returns the cage -- counts, indices, scheme, holes --
    // and nothing about how to refine it. Without
    // `GetSubdivTags` the refiner falls back to OpenSubdiv's own defaults, and
    // those disagree with USD's on every point that matters:
    //
    //   * `interpolateBoundary` defaults to `edgeAndCorner` in USD and to
    //     "none" in OpenSubdiv, so an open boundary is left to float inward
    //     instead of being pinned. Every border edge then shrinks away from
    //     wherever it used to meet its neighbour, which is what had been
    //     splitting the Collective Project robot's shell open along seams that
    //     are closed in the asset.
    //   * `creaseIndices`, `creaseSharpness` and their corner equivalents are
    //     simply absent, so a creased edge refines as a smooth one and the
    //     model rounds off where it was built sharp.
    //   * `faceVaryingLinearInterpolation` defaults to `cornersPlus1` in USD
    //     and to "all" -- fully linear -- in OpenSubdiv, which moves texture
    //     coordinates at every UV seam and so moves the texture.
    //
    // One missing call, and it reads as three unrelated bugs in geometry, in
    // UVs, and in texturing.
    topology.SetSubdivTags(sceneDelegate->GetSubdivTags(id));

    HdClaudeMeshEntry& entry = work->entry;
    entry.primId = GetPrimId();
    entry.material = GetMaterialId();
    entry.visible = sceneDelegate->GetVisible(id);
    entry.rayVisibility = HdClaudeRayVisibility(sceneDelegate, id);
    entry.prototype.debugName = id.GetString();

    // --- Points -------------------------------------------------------------
    //
    // A skinned mesh does not author its deformed points: UsdSkel arrives as an
    // ExtComputation whose output *is* the points, and `Get(id, points)` on
    // such a prim returns the rest pose or nothing at all. Reading the computed
    // primvars first is what makes a deforming character deform instead of
    // standing in its bind pose -- or, as happened here, vanishing entirely
    // because the prim published no points and was dropped.
    std::vector<float>& points = work->points;
    bool havePoints = false;

    const HdExtComputationPrimvarDescriptorVector computedPrimvars =
        sceneDelegate->GetExtComputationPrimvarDescriptors(
            id, HdInterpolationVertex);
    if (!computedPrimvars.empty()) {
        const HdExtComputationUtils::ValueStore computed =
            HdExtComputationUtils::GetComputedPrimvarValues(computedPrimvars,
                                                            sceneDelegate);
        for (const HdExtComputationPrimvarDescriptor& descriptor :
             computedPrimvars) {
            if (descriptor.name != HdTokens->points) {
                continue;
            }
            const auto found = computed.find(descriptor.name);
            if (found != computed.end() &&
                ExtractPoints(found->second, points) && !points.empty()) {
                havePoints = true;
            }
            break;
        }
    }

    if (!havePoints) {
        havePoints =
            ExtractPoints(sceneDelegate->Get(id, HdTokens->points), points) &&
            !points.empty();
    }

    if (!havePoints) {
        param->SceneStore()->RemoveMesh(id);
        _published = 0;
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }

    // Placed before refinement, because how finely this mesh is refined
    // depends on how big it is on screen, and how big it is on screen
    // depends on where its placements put it.
    // --- Instancing ------------------------------------------------------------
    // One prototype, many placements: the acceleration structure is built once
    // and instanced, which is the whole reason geometry stays object-space.
    if (!Placements(sceneDelegate, id, GetInstancerId(), param->StageStats(),
                    &entry.transforms, &entry.instancingDepth)) {
        // An instancer with no instances draws nothing. Publishing the prim
        // at the origin instead would put a copy on screen that the stage
        // does not contain.
        param->SceneStore()->RemoveMesh(id);
        _published = 0;
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }

    entry.motion = HdClaudeMotionOfPlacements(
        sceneDelegate, id, GetInstancerId(), param->Shutter(),
        entry.transforms.size());

    // The texture coordinates, and how they are interpolated.
    //
    // Asking the prim rather than guessing from the array's length: a quad with
    // four vertices and six face-varying coordinates is a real and common
    // shape -- the StandardShaderBall's ground and every wall of its box are
    // exactly that -- and a length test rejects it, which is how those
    // surfaces ended up shaded from barycentrics.
    //
    // `st`, or `uv`, which is what some exporters call it. A mesh with neither
    // takes the first texture-coordinate primvar its materials read by name:
    // the tangent frame of a normal map laid out in `map1` has to follow
    // `map1`, and it is the only parameterisation the mesh has said anything
    // about.
    const HdGeomSubsets& subsets = topology.GetGeomSubsets();
    _subsetMaterials.clear();
    for (const HdGeomSubset& subset : subsets) {
        _subsetMaterials.push_back(subset.materialId);
    }
    _primvarReads = PrimvarsReadBy(
        *param->SceneStore(),
        entry.material.IsEmpty() ? HdClaudeDisplayColorMaterialPath()
                                 : entry.material,
        _subsetMaterials);

    entry.primvarReads = _primvarReads;

    VtVec2fArray& authoredUvs = work->authoredUvs;
    HdInterpolation& uvInterpolation = work->uvInterpolation;
    TfToken uvName;
    bool& haveUvs = work->haveUvs;
    const auto isUv = [](const HdPrimvarDescriptor& descriptor) {
        static const TfToken st("st");
        static const TfToken uv("uv");
        return descriptor.name == st || descriptor.name == uv;
    };
    const auto isReadUv = [this](const HdPrimvarDescriptor& descriptor) {
        return descriptor.role == HdPrimvarRoleTokens->textureCoordinate &&
               std::find(_primvarReads.begin(), _primvarReads.end(),
                         hdclaude::PrimvarRead{descriptor.name.GetString(),
                                               {2, false}}) != _primvarReads.end();
    };
    const auto findUvs = [&](const auto& accepts) {
        for (const HdInterpolation interpolation :
             {HdInterpolationVertex, HdInterpolationVarying,
              HdInterpolationFaceVarying, HdInterpolationUniform,
              HdInterpolationConstant}) {
            for (const HdPrimvarDescriptor& descriptor :
                 GetPrimvarDescriptors(sceneDelegate, interpolation)) {
                HdClaudePrimvarValues values;
                if (!accepts(descriptor) ||
                    !HdClaudeReadPrimvarValues(
                        sceneDelegate->Get(id, descriptor.name), &values) ||
                    values.kind != hdclaude::PrimvarKind{2, false} ||
                    values.bits.empty()) {
                    continue;
                }
                authoredUvs.resize(values.Count());
                std::memcpy(authoredUvs.data(), values.bits.data(),
                            values.bits.size() * sizeof(float));
                uvInterpolation = interpolation;
                uvName = descriptor.name;
                return true;
            }
        }
        return false;
    };
    haveUvs = findUvs(isUv) || findUvs(isReadUv);

    // --- The other primvars its materials read --------------------------------
    //
    // Found by name, checked against the cage they are authored on, and refined
    // with it below. The mesh's own coordinates are not among them.
    std::vector<HdClaudePrimvar>& primvars = work->primvars;
    {
        std::vector<hdclaude::PrimvarRead> reads = _primvarReads;
        if (haveUvs && uvName == TfToken("uv")) {
            // The hit's coordinates are this primvar already.
            reads.erase(std::remove(reads.begin(), reads.end(),
                                    hdclaude::PrimvarRead{"uv", {2, false}}),
                        reads.end());
        }
        primvars = HdClaudeFindPrimvars(sceneDelegate, id, GetInstancerId(), reads);
    }
    // What the points do while the shutter is open goes with them, as a primvar
    // does: refined on the same surface, so that it fits whatever they become.
    // One for each time it is given at, in their order.
    for (const std::vector<float>& motion : HdClaudeMotionOfPoints(
             sceneDelegate, id, param->Shutter(), points.size() / 3)) {
        HdClaudePrimvar primvar;
        primvar.name = kMotionPrimvar;
        primvar.interpolation = HdInterpolationVertex;
        primvar.values.kind = {3, false};
        primvar.values.SetFloats(motion);
        primvars.push_back(std::move(primvar));
    }
    _hasInstancePrimvars = false;
    for (std::size_t p = 0; p < primvars.size();) {
        std::size_t expected = 1;
        const char* per = "value";
        switch (primvars[p].interpolation) {
            case HdInterpolationUniform:
                expected = static_cast<std::size_t>(topology.GetNumFaces());
                per = "faces";
                break;
            case HdInterpolationVertex:
            case HdInterpolationVarying:
                expected = points.size() / 3;
                per = "points";
                break;
            case HdInterpolationFaceVarying:
                expected = topology.GetFaceVertexIndices().size();
                per = "face vertices";
                break;
            case HdInterpolationInstance:
                expected = entry.transforms.size();
                per = "instances";
                _hasInstancePrimvars = true;
                break;
            default:
                break;
        }
        if (primvars[p].values.Count() != expected) {
            HdClaudeReportPrimvar(
                id, primvars[p].name,
                "it has " + std::to_string(primvars[p].values.Count()) +
                    " values for " + std::to_string(expected) + " " + per);
            primvars.erase(primvars.begin() + static_cast<std::ptrdiff_t>(p));
            continue;
        }
        ++p;
    }

    // The control cage's coordinates, read before refinement because
    // refinement is what has to carry them: they are authored per control
    // vertex, and the refined cage has different vertices. Only the
    // vertex-interpolated ones refine; a face-varying set needs an OpenSubdiv
    // channel of its own, which is recorded as remaining work rather than
    // approximated by refining it as vertex data across its own seams.
    std::vector<float>& coarseUvs = work->coarseUvs;
    std::vector<float>& coarseFaceVaryingUvs = work->coarseFaceVaryingUvs;
    if (haveUvs && uvInterpolation == HdInterpolationFaceVarying) {
        coarseFaceVaryingUvs.resize(authoredUvs.size() * 2);
        for (std::size_t i = 0; i < authoredUvs.size(); ++i) {
            coarseFaceVaryingUvs[i * 2 + 0] = authoredUvs[i][0];
            coarseFaceVaryingUvs[i * 2 + 1] = authoredUvs[i][1];
        }
    } else if (haveUvs &&
               (uvInterpolation == HdInterpolationVertex ||
                uvInterpolation == HdInterpolationVarying) &&
               authoredUvs.size() == points.size() / 3) {
        coarseUvs.resize(authoredUvs.size() * 2);
        for (std::size_t i = 0; i < authoredUvs.size(); ++i) {
            coarseUvs[i * 2 + 0] = authoredUvs[i][0];
            coarseUvs[i * 2 + 1] = authoredUvs[i][1];
        }
    }

    work->varyingUvs = haveUvs && uvInterpolation == HdInterpolationVarying &&
                       !coarseUvs.empty();

    // Which light links and shadow links include each placement.
    entry.instanceCategories = HdClaudeRprimCategories(
        sceneDelegate, id, GetInstancerId(), entry.transforms.size());

    // --- displayColor and unbound geometry ------------------------------------
    // Every placement carries the prim's displayColor. A mesh with no material
    // binding is shaded by the one shared material that reads it, so it keeps
    // looking like itself rather than uniformly grey -- without a material of
    // its own: one per colour cost a MaterialX generation, a SPIR-V compile and
    // a pipeline for every unbound mesh, serialised on the compiler's lock.
    const GfVec3f color = DisplayColor(sceneDelegate, id);
    std::copy(color.data(), color.data() + 3, entry.displayColor);
    if (entry.material.IsEmpty()) {
        entry.material = HdClaudeDisplayColorMaterialPath();
    }

    // --- How finely to refine ---------------------------------------------
    //
    // Uniformly, at the setting's level, unless adaptive refinement is on --
    // and then at the level this mesh's own projected size earns, with the
    // setting's level as a ceiling. Either way the face budget has the last
    // word, because that one is about the machine rather than about a
    // preference.
    const HdClaudeTessellationSettings& tessellation = param->Tessellation();
    const hdclaude::TessellationChoice choice = HdClaudeChooseMeshTessellation(
        tessellation, param->TessellationCamera(), topology, points,
        entry.transforms);
    const int subdivisionLevel = choice.level;

    if (choice.budgetClamped && !tessellation.perFace &&
        HdClaudeWantsSubdivision(topology)) {
        // The one clamp worth a warning: it is the machine refusing, it names
        // a mesh, and it is actionable -- raise the budget, or accept that
        // this mesh is as fine as it is going to get. Not for a mesh whose
        // scheme is `none`: it is never refined, so nothing held it back. Nor
        // where each face has a rate of its own, which has a budget of its own.
        TF_WARN(
            "hdClaude: mesh <%s> asked to be refined to level %d and was held "
            "at %d by the face budget of %zu; its control cage has %zu faces",
            id.GetText(), choice.requested, choice.level,
            tessellation.maxRefinedFaces, HdClaudeCoarseFaceCount(topology));
    } else if (tessellation.adaptive) {
        HdClaudeTrace("mesh <%s>: refined to level %d (%s, wanted %d)",
                      id.GetText(), choice.level,
                      choice.offScreen ? "off-screen" : "in frustum",
                      choice.requested);
    }

    // Per-face refinement replaces the per-mesh level rather than refining on
    // top of it, so it is gated on the *setting* rather than on the level this
    // mesh was given: a mesh whose projected size earned level 0 still has
    // faces, and some of them may be near the camera even when the mesh as a
    // whole is not. That is the case per-face exists for.
    const bool wantsSubdivision = HdClaudeWantsSubdivision(topology);
    const bool perFace = tessellation.perFace && wantsSubdivision &&
                         tessellation.level > 0;
    // Before the first view there is nothing to take rates from, and the first
    // one brings every mesh back here. So nothing is made of a cage meanwhile
    // that would only be thrown away, which for millions of faces is minutes.
    const bool awaitsView = perFace && !param->TessellationCamera().valid;
    _refinementFollowsPlacement =
        wantsSubdivision && (tessellation.adaptive || perFace);

    // --- Subdivision or triangulation ------------------------------------------
    //
    // A mesh whose scheme asks for subdivision is refined and the refined cage
    // is traced. Both routes end in the same two things -- triangle indices and
    // the coarse face behind each triangle -- so everything downstream, subsets
    // included, is written once.
    const bool refine =
        !awaitsView && (perFace || (subdivisionLevel > 0 && wantsSubdivision));
    const std::uint64_t inputs = wantsSubdivision ? work->Inputs() : 0;
    if (refine) {
        work->tessellation = tessellation;
        work->view = param->TessellationCamera();
        work->perFace = perFace;
        work->subdivisionLevel = subdivisionLevel;
        work->stats = param->StageStats();
        // One that is drawn already, of the very same data, is only to be cut
        // otherwise. It stays as it is while that is done (refinement_queue.h).
        if (queue != nullptr && param->BackgroundRefinement() &&
            _published == inputs) {
            queue->Add(id, [work](const std::atomic<bool>& stop,
                                  HdClaudeMeshEntry* made) {
                if (!work->Refine(&stop) || stop || !work->Finish()) {
                    return false;
                }
                *made = std::move(work->entry);
                return true;
            });
            *dirtyBits = HdChangeTracker::Clean;
            return;
        }
    }
    const bool subdivided = refine && work->Refine();
    // An invalid result means "render the control cage": a mesh that cannot be
    // refined should still appear, and the reason is traced.

    // --- Normals -------------------------------------------------------------
    // Authored normals win, in whatever interpolation they were authored in;
    // otherwise they are generated, because a mesh shaded from its triangle
    // planes reads as a modelling error rather than as a missing primvar.
    //
    // USD spells authored normals two ways -- the `normals` attribute
    // UsdGeomMesh declares, and a `primvars:normals` primvar -- and Hydra
    // presents both as a primvar named `normals`. Asking the *descriptors* for
    // it is therefore what finds either one, and it is also what says how the
    // array is indexed. Asking `Get` for a vertex-length array instead, as this
    // used to, silently dropped every face-varying and uniform set: those are
    // how a hard edge is authored, since the two sides of a crease need
    // different normals at the same vertex.
    //
    // Authored normals belong to the control cage. After refinement they
    // describe a mesh that no longer exists -- and UsdGeomMesh gives a
    // subdivision surface its normals from the limit surface regardless -- so
    // they are not consulted then.
    VtVec3fArray& authoredNormals = work->authoredNormals;
    HdInterpolation& normalInterpolation = work->normalInterpolation;
    bool& haveAuthoredNormals = work->haveAuthoredNormals;
    if (!subdivided) {
        for (const HdInterpolation interpolation :
             {HdInterpolationVertex, HdInterpolationVarying,
              HdInterpolationFaceVarying, HdInterpolationUniform,
              HdInterpolationConstant}) {
            for (const HdPrimvarDescriptor& descriptor :
                 GetPrimvarDescriptors(sceneDelegate, interpolation)) {
                if (descriptor.name != HdTokens->normals) {
                    continue;
                }
                if (!ExtractVectors(sceneDelegate->Get(id, descriptor.name),
                                    authoredNormals) ||
                    authoredNormals.empty()) {
                    continue;
                }
                normalInterpolation = interpolation;
                haveAuthoredNormals = true;
                break;
            }
            if (haveAuthoredNormals) {
                break;
            }
        }
    }

    if (!work->Finish()) {
        param->SceneStore()->RemoveMesh(id);
        _published = 0;
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }
    param->SceneStore()->PublishMesh(id, std::move(entry));
    _published = inputs;
    *dirtyBits = HdChangeTracker::Clean;
}

PXR_NAMESPACE_CLOSE_SCOPE
