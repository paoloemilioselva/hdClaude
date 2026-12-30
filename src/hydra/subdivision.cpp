#include "subdivision.h"

#include "trace.h"

#include "pxr/base/work/loops.h"
#include "pxr/imaging/pxOsd/refinerFactory.h"
#include "pxr/imaging/pxOsd/tokens.h"

#include <opensubdiv/far/patchMap.h>
#include <opensubdiv/far/patchTable.h>
#include <opensubdiv/far/patchTableFactory.h>
#include <opensubdiv/far/primvarRefiner.h>
#include <opensubdiv/far/topologyLevel.h>
#include <opensubdiv/far/topologyDescriptor.h>

#include "hdclaude/core/quad_tessellation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <unordered_map>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

/// A vertex OpenSubdiv can interpolate. Its Clear/AddWithWeight pair is the
/// whole interface Far::PrimvarRefiner asks for.
struct RefinableVertex {
    float x = 0.0f, y = 0.0f, z = 0.0f;

    void Clear() { x = y = z = 0.0f; }

    void AddWithWeight(const RefinableVertex& source, float weight)
    {
        x += weight * source.x;
        y += weight * source.y;
        z += weight * source.z;
    }
};

/// The same interface for a texture coordinate.
///
/// Refined as *vertex* data because that is how the control cage carries it:
/// hdClaude reads only vertex-interpolated `st`, so there is no seam here that
/// face-varying refinement would preserve and this cannot introduce one.
struct RefinableUv {
    float u = 0.0f, v = 0.0f;

    void Clear() { u = v = 0.0f; }

    void AddWithWeight(const RefinableUv& source, float weight)
    {
        u += weight * source.u;
        v += weight * source.v;
    }
};

/// One component of a primvar of any width. Refining a component at a time
/// keeps one refinable type for every width, at the cost of walking the
/// stencils once per component.
struct RefinableScalar {
    float value = 0.0f;

    void Clear() { value = 0.0f; }

    void AddWithWeight(const RefinableScalar& source, float weight)
    {
        value += weight * source.value;
    }
};

/// Carry one component of `primvar` through every level of `refiner`, into a
/// buffer holding all of them, one after another, with `extra` elements spare
/// at the end. A face-varying one is refined in `channel`.
std::vector<RefinableScalar> RefineComponent(
    const OpenSubdiv::Far::TopologyRefiner& refiner,
    const HdClaudeCagePrimvar& primvar, int component, int channel,
    std::size_t extra)
{
    const bool faceVarying =
        primvar.kind == HdClaudeCagePrimvar::Kind::FaceVarying;
    const auto elements = [&](int level) {
        return faceVarying ? refiner.GetLevel(level).GetNumFVarValues(channel)
                           : refiner.GetLevel(level).GetNumVertices();
    };
    std::vector<RefinableScalar> values(
        static_cast<std::size_t>(faceVarying
                                     ? refiner.GetNumFVarValuesTotal(channel)
                                     : refiner.GetNumVerticesTotal()) +
        extra);
    const auto width = static_cast<std::size_t>(primvar.width);
    for (std::size_t i = 0; i < primvar.values.size() / width; ++i) {
        values[i].value =
            primvar.values[i * width + static_cast<std::size_t>(component)];
    }
    const OpenSubdiv::Far::PrimvarRefiner primvarRefiner(refiner);
    RefinableScalar* source = values.data();
    for (int level = 1; level <= refiner.GetMaxLevel(); ++level) {
        RefinableScalar* destination = source + elements(level - 1);
        switch (primvar.kind) {
            case HdClaudeCagePrimvar::Kind::Vertex:
                primvarRefiner.Interpolate(level, source, destination);
                break;
            case HdClaudeCagePrimvar::Kind::Varying:
                primvarRefiner.InterpolateVarying(level, source, destination);
                break;
            case HdClaudeCagePrimvar::Kind::FaceVarying:
                primvarRefiner.InterpolateFaceVarying(level, source, destination,
                                                      channel);
                break;
        }
        source = destination;
    }
    return values;
}

/// Whether a primvar has one element for everything of the cage its kind has
/// one for.
bool DescribesCage(const HdClaudeCagePrimvar& primvar, std::size_t vertices,
                   std::size_t faceVertices)
{
    const std::size_t elements =
        primvar.kind == HdClaudeCagePrimvar::Kind::FaceVarying ? faceVertices
                                                               : vertices;
    return primvar.width > 0 && elements > 0 &&
           primvar.values.size() ==
               elements * static_cast<std::size_t>(primvar.width);
}

/// Some faces of a cage and the ring round them, as a cage of its own.
///
/// A patch depends on its face, the faces at that one's corners, and nothing
/// else, so its patches for those faces are the whole cage's.
struct CagePiece {
    std::unique_ptr<OpenSubdiv::Far::TopologyRefiner> refiner;
    /// The whole cage's vertex that each of its vertices is, and the
    /// face-varying value that each of its is, for each channel.
    std::vector<int> vertexOf;
    std::vector<std::vector<int>> valueOf;
    /// Its own faces, as opposed to the ring.
    std::vector<int> selected;
    /// How many ptex faces it has before the first of those.
    std::size_t ptexBefore = 0;
};

/// `local` is as large as the cage once it has been used, and all -1 between
/// calls: clearing it for every piece would take longer than the cutting.
CagePiece CutPiece(const OpenSubdiv::Far::TopologyRefiner& cage, int firstFace,
                   int lastFace, std::vector<int>& local)
{
    using namespace OpenSubdiv;
    const Far::TopologyLevel& level = cage.GetLevel(0);
    CagePiece piece;

    std::vector<int> faces;
    for (int face = firstFace; face <= lastFace; ++face) {
        for (const int vertex : level.GetFaceVertices(face)) {
            for (const int beside : level.GetVertexFaces(vertex)) {
                if (beside < firstFace || beside > lastFace) {
                    faces.push_back(beside);
                }
            }
        }
    }
    std::sort(faces.begin(), faces.end());
    faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
    // In the order they have in the cage, so that two pieces sum what is round a
    // vertex they share in one order, and get the same.
    const auto at = std::lower_bound(faces.begin(), faces.end(), firstFace);
    const auto before = static_cast<int>(at - faces.begin());
    std::vector<int> own(static_cast<std::size_t>(lastFace - firstFace + 1));
    std::iota(own.begin(), own.end(), firstFace);
    faces.insert(at, own.begin(), own.end());
    piece.selected.resize(own.size());
    std::iota(piece.selected.begin(), piece.selected.end(), before);

    const auto cut = [](std::vector<int>& to, std::vector<int>& of, int whole) {
        int& local = to[static_cast<std::size_t>(whole)];
        if (local < 0) {
            local = static_cast<int>(of.size());
            of.push_back(whole);
        }
        return local;
    };
    const auto room = [&local](int count) {
        if (local.size() < static_cast<std::size_t>(count)) {
            local.resize(static_cast<std::size_t>(count), -1);
        }
    };
    const auto clear = [&local](const std::vector<int>& used) {
        for (const int whole : used) {
            local[static_cast<std::size_t>(whole)] = -1;
        }
    };
    room(level.GetNumVertices());
    std::vector<int> counts;
    std::vector<int> indices;
    std::vector<int> holes;
    std::vector<int> creases;
    std::vector<float> creaseWeights;
    counts.reserve(faces.size());
    indices.reserve(faces.size() * 4);
    for (std::size_t i = 0; i < faces.size(); ++i) {
        const Far::ConstIndexArray vertices = level.GetFaceVertices(faces[i]);
        counts.push_back(vertices.size());
        for (const int vertex : vertices) {
            indices.push_back(cut(local, piece.vertexOf, vertex));
        }
        if (static_cast<int>(i) < before) {
            piece.ptexBefore += vertices.size() == 4 ? 1 : vertices.size();
        }
        if (level.IsFaceHole(faces[i])) {
            holes.push_back(static_cast<int>(i));
        }
        for (const int edge : level.GetFaceEdges(faces[i])) {
            const float sharpness = level.GetEdgeSharpness(edge);
            if (sharpness > 0.0f && !level.IsEdgeBoundary(edge)) {
                const Far::ConstIndexArray ends = level.GetEdgeVertices(edge);
                creases.push_back(local[static_cast<std::size_t>(ends[0])]);
                creases.push_back(local[static_cast<std::size_t>(ends[1])]);
                creaseWeights.push_back(sharpness);
            }
        }
    }
    std::vector<int> cornerVertices;
    std::vector<float> cornerWeights;
    for (std::size_t i = 0; i < piece.vertexOf.size(); ++i) {
        const float sharpness = level.GetVertexSharpness(piece.vertexOf[i]);
        if (sharpness > 0.0f) {
            cornerVertices.push_back(static_cast<int>(i));
            cornerWeights.push_back(sharpness);
        }
    }

    clear(piece.vertexOf);
    const int channelCount = cage.GetNumFVarChannels();
    std::vector<std::vector<int>> values(static_cast<std::size_t>(channelCount));
    std::vector<Far::TopologyDescriptor::FVarChannel> channels(values.size());
    piece.valueOf.resize(values.size());
    for (int channel = 0; channel < channelCount; ++channel) {
        const auto c = static_cast<std::size_t>(channel);
        room(level.GetNumFVarValues(channel));
        for (const int face : faces) {
            for (const int value : level.GetFaceFVarValues(face, channel)) {
                values[c].push_back(cut(local, piece.valueOf[c], value));
            }
        }
        clear(piece.valueOf[c]);
        channels[c].numValues = static_cast<int>(piece.valueOf[c].size());
        channels[c].valueIndices = values[c].data();
    }

    Far::TopologyDescriptor descriptor;
    descriptor.numVertices = static_cast<int>(piece.vertexOf.size());
    descriptor.numFaces = static_cast<int>(counts.size());
    descriptor.numVertsPerFace = counts.data();
    descriptor.vertIndicesPerFace = indices.data();
    descriptor.numCreases = static_cast<int>(creaseWeights.size());
    descriptor.creaseVertexIndexPairs = creases.data();
    descriptor.creaseWeights = creaseWeights.data();
    descriptor.numCorners = static_cast<int>(cornerWeights.size());
    descriptor.cornerVertexIndices = cornerVertices.data();
    descriptor.cornerWeights = cornerWeights.data();
    descriptor.numHoles = static_cast<int>(holes.size());
    descriptor.holeIndices = holes.data();
    descriptor.numFVarChannels = channelCount;
    descriptor.fvarChannels = channels.data();
    using Factory = Far::TopologyRefinerFactory<Far::TopologyDescriptor>;
    piece.refiner.reset(Factory::Create(
        descriptor, Factory::Options(cage.GetSchemeType(), cage.GetSchemeOptions())));
    return piece;
}

/// What a primvar has for the elements of a piece.
HdClaudeCagePrimvar PrimvarOf(const HdClaudeCagePrimvar& whole,
                              const std::vector<int>& elements)
{
    HdClaudeCagePrimvar part;
    part.kind = whole.kind;
    part.width = whole.width;
    const auto width = static_cast<std::size_t>(whole.width);
    part.values.resize(elements.size() * width);
    for (std::size_t i = 0; i < elements.size(); ++i) {
        std::copy_n(&whole.values[static_cast<std::size_t>(elements[i]) * width],
                    width, &part.values[i * width]);
    }
    return part;
}

}  // namespace

std::size_t HdClaudeCoarseFaceCount(const HdMeshTopology& topology)
{
    return static_cast<std::size_t>(topology.GetFaceVertexCounts().size());
}

float HdClaudeMeanEdgeLength(const HdMeshTopology& topology,
                             const std::vector<float>& points)
{
    const VtIntArray& counts = topology.GetFaceVertexCounts();
    const VtIntArray& indices = topology.GetFaceVertexIndices();
    const std::size_t vertexCount = points.size() / 3;
    if (vertexCount == 0) {
        return 0.0f;
    }

    double total = 0.0;
    std::size_t edges = 0;
    std::size_t cursor = 0;
    for (const int count : counts) {
        if (count < 2 || cursor + static_cast<std::size_t>(count) >
                             static_cast<std::size_t>(indices.size())) {
            cursor += static_cast<std::size_t>(std::max(count, 0));
            continue;
        }
        for (int corner = 0; corner < count; ++corner) {
            // Every edge of every face, closing the loop, so a quad
            // contributes four. An edge shared by two faces is counted twice,
            // which weights it as the two faces that use it -- and since this
            // is a mean, weighting by use is what a mesh with a few long
            // boundary edges wants.
            const int a = indices[cursor + corner];
            const int b = indices[cursor + (corner + 1) % count];
            if (a < 0 || b < 0 ||
                static_cast<std::size_t>(a) >= vertexCount ||
                static_cast<std::size_t>(b) >= vertexCount) {
                continue;
            }
            const double dx = points[a * 3 + 0] - points[b * 3 + 0];
            const double dy = points[a * 3 + 1] - points[b * 3 + 1];
            const double dz = points[a * 3 + 2] - points[b * 3 + 2];
            total += std::sqrt(dx * dx + dy * dy + dz * dz);
            ++edges;
        }
        cursor += static_cast<std::size_t>(count);
    }
    if (edges == 0) {
        return 0.0f;
    }
    return static_cast<float>(total / static_cast<double>(edges));
}

bool HdClaudeWantsSubdivision(const HdMeshTopology& topology)
{
    const TfToken& scheme = topology.GetScheme();
    return scheme == PxOsdOpenSubdivTokens->catmullClark ||
           scheme == PxOsdOpenSubdivTokens->loop ||
           scheme == PxOsdOpenSubdivTokens->bilinear;
}

HdClaudeRefinedMesh HdClaudeSubdivide(const HdMeshTopology& topology,
                                      const std::vector<float>& points,
                                      int level,
                                      const std::vector<float>& uvs,
                                      const std::vector<float>& faceVaryingUvs,
                                      const std::vector<HdClaudeCagePrimvar>& primvars)
{
    HdClaudeRefinedMesh result;

    const std::size_t coarseVertexCount = points.size() / 3;
    if (coarseVertexCount == 0 || level <= 0) {
        return result;
    }

    // A face-varying channel is declared to the refiner or it does not exist:
    // OpenSubdiv refines face-varying data against its *own* topology, which is
    // what preserves a seam. Hydra hands over the coordinates already
    // flattened -- one per face vertex, indices resolved -- so the channel's
    // topology is the identity.
    //
    // One channel serves the coordinates and every other face-varying primvar:
    // flattened, they all have the same topology.
    const auto faceVertexCount =
        static_cast<std::size_t>(topology.GetFaceVertexIndices().size());
    std::size_t faceVaryingCount = faceVaryingUvs.size() / 2;
    for (const HdClaudeCagePrimvar& primvar : primvars) {
        if (primvar.kind == HdClaudeCagePrimvar::Kind::FaceVarying &&
            faceVaryingCount == 0) {
            faceVaryingCount = faceVertexCount;
        }
    }
    std::vector<VtIntArray> faceVaryingTopologies;
    if (faceVaryingCount > 0) {
        VtIntArray identity(faceVaryingCount);
        for (std::size_t i = 0; i < faceVaryingCount; ++i) {
            identity[i] = static_cast<int>(i);
        }
        faceVaryingTopologies.push_back(std::move(identity));
    }

    PxOsdTopologyRefinerSharedPtr refiner;
    try {
        refiner = faceVaryingTopologies.empty()
                      ? PxOsdRefinerFactory::Create(topology.GetPxOsdMeshTopology())
                      : PxOsdRefinerFactory::Create(topology.GetPxOsdMeshTopology(),
                                                    faceVaryingTopologies);
    } catch (const std::exception& error) {
        HdClaudeTrace("subdivision: refiner construction failed (%s)",
                      error.what());
        return result;
    }
    if (!refiner) {
        return result;
    }

    // A refiner built from a topology whose vertex count disagrees with the
    // points array would read past the end of it. This happens for real: a
    // mesh whose points come from an ExtComputation can be synced while its
    // topology is still the previous frame's.
    if (static_cast<std::size_t>(refiner->GetLevel(0).GetNumVertices()) !=
        coarseVertexCount) {
        HdClaudeTrace(
            "subdivision: topology has %d vertices but %zu points were "
            "supplied; rendering the control cage",
            refiner->GetLevel(0).GetNumVertices(), coarseVertexCount);
        return result;
    }

    OpenSubdiv::Far::TopologyRefiner::UniformOptions options(level);
    // Refine every face to the same depth. Ordering the result by level rather
    // than interleaving it is what lets the last level be read as one
    // contiguous block below.
    options.fullTopologyInLastLevel = true;
    refiner->RefineUniform(options);

    // --- Points ---------------------------------------------------------------
    // One buffer holding every level, because PrimvarRefiner interpolates level
    // n from level n-1 and needs both alive at once.
    std::vector<RefinableVertex> vertices(
        static_cast<std::size_t>(refiner->GetNumVerticesTotal()));
    for (std::size_t i = 0; i < coarseVertexCount; ++i) {
        vertices[i].x = points[i * 3 + 0];
        vertices[i].y = points[i * 3 + 1];
        vertices[i].z = points[i * 3 + 2];
    }

    OpenSubdiv::Far::PrimvarRefiner primvarRefiner(*refiner);
    RefinableVertex* source = vertices.data();
    for (int current = 1; current <= level; ++current) {
        RefinableVertex* destination =
            source + refiner->GetLevel(current - 1).GetNumVertices();
        primvarRefiner.Interpolate(current, source, destination);
        source = destination;
    }

    // --- Texture coordinates --------------------------------------------------
    // Refined through the same weights as the positions, so the refined cage
    // carries the coordinates the control cage was authored with. Skipped when
    // the array does not describe this cage, which is the same guard the
    // positions get above.
    std::vector<RefinableUv> refinedUvs;
    RefinableUv* uvSource = nullptr;
    if (uvs.size() == coarseVertexCount * 2) {
        refinedUvs.resize(static_cast<std::size_t>(refiner->GetNumVerticesTotal()));
        for (std::size_t i = 0; i < coarseVertexCount; ++i) {
            refinedUvs[i].u = uvs[i * 2 + 0];
            refinedUvs[i].v = uvs[i * 2 + 1];
        }
        uvSource = refinedUvs.data();
        for (int current = 1; current <= level; ++current) {
            RefinableUv* destination =
                uvSource + refiner->GetLevel(current - 1).GetNumVertices();
            primvarRefiner.Interpolate(current, uvSource, destination);
            uvSource = destination;
        }
    }

    // --- Face-varying texture coordinates ------------------------------------
    std::vector<RefinableUv> refinedFaceVarying;
    RefinableUv* faceVaryingSource = nullptr;
    if (!faceVaryingUvs.empty() && refiner->GetNumFVarChannels() > 0 &&
        static_cast<std::size_t>(refiner->GetLevel(0).GetNumFVarValues(0)) ==
            faceVaryingCount) {
        refinedFaceVarying.resize(
            static_cast<std::size_t>(refiner->GetNumFVarValuesTotal(0)));
        for (std::size_t i = 0; i < faceVaryingCount; ++i) {
            refinedFaceVarying[i].u = faceVaryingUvs[i * 2 + 0];
            refinedFaceVarying[i].v = faceVaryingUvs[i * 2 + 1];
        }
        faceVaryingSource = refinedFaceVarying.data();
        for (int current = 1; current <= level; ++current) {
            RefinableUv* destination =
                faceVaryingSource + refiner->GetLevel(current - 1).GetNumFVarValues(0);
            primvarRefiner.InterpolateFaceVarying(current, faceVaryingSource,
                                                  destination, 0);
            faceVaryingSource = destination;
        }
    }

    const OpenSubdiv::Far::TopologyLevel& refined = refiner->GetLevel(level);
    const int refinedVertexCount = refined.GetNumVertices();

    result.positions.resize(static_cast<std::size_t>(refinedVertexCount) * 3);
    for (int i = 0; i < refinedVertexCount; ++i) {
        result.positions[i * 3 + 0] = source[i].x;
        result.positions[i * 3 + 1] = source[i].y;
        result.positions[i * 3 + 2] = source[i].z;
    }

    if (faceVaryingSource != nullptr) {
        // Filled per corner in the fan below, alongside the indices.
        result.uvsPerCorner = true;
        result.uvs.reserve(static_cast<std::size_t>(refined.GetNumFaces()) * 8);
    } else if (uvSource != nullptr) {
        result.uvs.resize(static_cast<std::size_t>(refinedVertexCount) * 2);
        for (int i = 0; i < refinedVertexCount; ++i) {
            result.uvs[i * 2 + 0] = uvSource[i].u;
            result.uvs[i * 2 + 1] = uvSource[i].v;
        }
    }

    // --- Other primvars -------------------------------------------------------
    // Vertex and varying ones are done here, one value per refined vertex. A
    // face-varying one is only refined here, and written per corner below.
    result.primvars.resize(primvars.size());
    std::vector<std::vector<float>> cornerPrimvars(primvars.size());
    for (std::size_t p = 0; p < primvars.size(); ++p) {
        const HdClaudeCagePrimvar& primvar = primvars[p];
        const bool faceVarying =
            primvar.kind == HdClaudeCagePrimvar::Kind::FaceVarying;
        if (!DescribesCage(primvar, coarseVertexCount, faceVertexCount) ||
            (faceVarying &&
             (refiner->GetNumFVarChannels() == 0 ||
              static_cast<std::size_t>(refiner->GetLevel(0).GetNumFVarValues(0)) !=
                  faceVertexCount))) {
            continue;
        }
        const auto width = static_cast<std::size_t>(primvar.width);
        const auto count = static_cast<std::size_t>(
            faceVarying ? refined.GetNumFVarValues(0) : refinedVertexCount);
        std::vector<float>& out =
            faceVarying ? cornerPrimvars[p] : result.primvars[p];
        out.resize(count * width);
        for (std::size_t c = 0; c < width; ++c) {
            const std::vector<RefinableScalar> values =
                RefineComponent(*refiner, primvar, static_cast<int>(c), 0, 0);
            const std::size_t first = values.size() - count;
            for (std::size_t i = 0; i < count; ++i) {
                out[i * width + c] = values[first + i].value;
            }
        }
    }

    // --- Faces ----------------------------------------------------------------
    // Catmull-Clark gives quads, Loop gives triangles, and bilinear preserves
    // the coarse valence, so the fan below has to handle any n rather than
    // assuming four.
    const int refinedFaceCount = refined.GetNumFaces();
    result.indices.reserve(static_cast<std::size_t>(refinedFaceCount) * 6);
    result.coarseFaces.reserve(static_cast<std::size_t>(refinedFaceCount) * 2);

    for (int face = 0; face < refinedFaceCount; ++face) {
        const OpenSubdiv::Far::ConstIndexArray corners =
            refined.GetFaceVertices(face);
        if (corners.size() < 3) {
            continue;
        }

        // Walk the parent chain back to the control cage, so a GeomSubset
        // authored on the coarse mesh still names the right refined triangles.
        int coarse = face;
        for (int current = level; current > 0; --current) {
            coarse = refiner->GetLevel(current).GetFaceParentFace(coarse);
            if (coarse < 0) {
                break;
            }
        }

        OpenSubdiv::Far::ConstIndexArray faceVaryingCorners;
        if (refiner->GetNumFVarChannels() > 0) {
            faceVaryingCorners = refined.GetFaceFVarValues(face, 0);
        }

        for (int corner = 1; corner + 1 < corners.size(); ++corner) {
            result.indices.push_back(static_cast<std::uint32_t>(corners[0]));
            result.indices.push_back(static_cast<std::uint32_t>(corners[corner]));
            result.indices.push_back(
                static_cast<std::uint32_t>(corners[corner + 1]));
            result.coarseFaces.push_back(coarse);

            // The same fan, in face-varying values: a refined face's corners
            // index the channel, not the vertices, which is exactly the
            // distinction that keeps a seam a seam.
            if (faceVaryingSource != nullptr &&
                faceVaryingCorners.size() == corners.size()) {
                const int fan[3] = {faceVaryingCorners[0],
                                    faceVaryingCorners[corner],
                                    faceVaryingCorners[corner + 1]};
                for (const int value : fan) {
                    result.uvs.push_back(faceVaryingSource[value].u);
                    result.uvs.push_back(faceVaryingSource[value].v);
                }
            }
            for (std::size_t p = 0; p < primvars.size(); ++p) {
                if (cornerPrimvars[p].empty() ||
                    faceVaryingCorners.size() != corners.size()) {
                    continue;
                }
                const auto width = static_cast<std::ptrdiff_t>(primvars[p].width);
                for (const int value :
                     {faceVaryingCorners[0], faceVaryingCorners[corner],
                      faceVaryingCorners[corner + 1]}) {
                    const auto from = cornerPrimvars[p].begin() + value * width;
                    result.primvars[p].insert(result.primvars[p].end(), from,
                                              from + width);
                }
            }
        }
    }

    return result;
}


// ---------------------------------------------------------------------------
// Per-face refinement
// ---------------------------------------------------------------------------

namespace {

/// A point OpenSubdiv can interpolate and this can read back.
struct RefinablePoint3 {
    float x = 0.0f, y = 0.0f, z = 0.0f;
    void Clear() { x = y = z = 0.0f; }
    void AddWithWeight(const RefinablePoint3& source, float weight)
    {
        x += weight * source.x;
        y += weight * source.y;
        z += weight * source.z;
    }
};

struct RefinablePoint2 {
    float u = 0.0f, v = 0.0f;
    void Clear() { u = v = 0.0f; }
    void AddWithWeight(const RefinablePoint2& source, float weight)
    {
        u += weight * source.u;
        v += weight * source.v;
    }
};

}  // namespace

HdClaudePtexCage::HdClaudePtexCage(const HdMeshTopology& topology,
                                   const std::vector<float>& points)
{
    const VtIntArray& countArray = topology.GetFaceVertexCounts();
    const VtIntArray& indexArray = topology.GetFaceVertexIndices();
    const int* const counts = countArray.cdata();
    const int* const indices = indexArray.cdata();
    const std::size_t faceCount = countArray.size();
    const std::size_t indexCount = indexArray.size();
    const std::size_t vertexCount = points.size() / 3;
    for (std::size_t i = 0; i < indexCount; ++i) {
        if (indices[i] < 0 || static_cast<std::size_t>(indices[i]) >= vertexCount) {
            return;
        }
    }

    // --- Where each face starts -----------------------------------------------
    std::vector<std::size_t> start(faceCount);
    std::vector<std::size_t> firstPtex(faceCount + 1, 0);
    std::size_t cursor = 0;
    for (std::size_t face = 0; face < faceCount; ++face) {
        const auto count = static_cast<std::size_t>(std::max(counts[face], 0));
        start[face] = cursor;
        cursor += count;
        const bool whole = count >= 3 && cursor <= indexCount;
        firstPtex[face + 1] = firstPtex[face] + (!whole ? 0 : count == 4 ? 1 : count);
    }
    const auto usable = [&](std::size_t face) {
        return firstPtex[face + 1] != firstPtex[face];
    };

    // --- The edges ------------------------------------------------------------
    //
    // Each use of an edge goes to its lower vertex, and those of a vertex, which
    // are few, are sorted by the other one: equal ones beside each other are one
    // edge.
    struct Use {
        int high;
        std::uint32_t at;   ///< Of the face vertices, the one it goes from.
    };
    std::vector<std::uint32_t> usesOf(vertexCount + 1, 0);
    const auto eachUse = [&](const auto& does) {
        for (std::size_t face = 0; face < faceCount; ++face) {
            if (!usable(face)) {
                continue;
            }
            const auto count = static_cast<std::size_t>(counts[face]);
            for (std::size_t i = 0; i < count; ++i) {
                const int a = indices[start[face] + i];
                const int b = indices[start[face] + (i + 1) % count];
                does(std::min(a, b), std::max(a, b), start[face] + i);
            }
        }
    };
    eachUse([&](int low, int, std::size_t) {
        ++usesOf[static_cast<std::size_t>(low) + 1];
    });
    std::partial_sum(usesOf.begin(), usesOf.end(), usesOf.begin());
    std::vector<Use> uses(usesOf.back());
    {
        std::vector<std::uint32_t> next(usesOf.begin(), usesOf.end() - 1);
        eachUse([&](int low, int high, std::size_t at) {
            uses[next[static_cast<std::size_t>(low)]++] = {
                high, static_cast<std::uint32_t>(at)};
        });
    }
    std::vector<std::uint32_t> firstEdge(vertexCount + 1, 0);
    WorkParallelForN(vertexCount, [&](std::size_t begin, std::size_t end) {
        for (std::size_t vertex = begin; vertex < end; ++vertex) {
            Use* const from = uses.data() + usesOf[vertex];
            Use* const to = uses.data() + usesOf[vertex + 1];
            std::sort(from, to, [](const Use& a, const Use& b) {
                return a.high != b.high ? a.high < b.high : a.at < b.at;
            });
            for (Use* use = from; use != to; ++use) {
                firstEdge[vertex + 1] += use == from || use->high != use[-1].high;
            }
        }
    });
    std::partial_sum(firstEdge.begin(), firstEdge.end(), firstEdge.begin());
    _ends.resize(firstEdge.back());
    _split.assign(_ends.size(), 0);
    // Which edge goes from each of the face vertices to the next.
    std::vector<int> edgeAt(indexCount, -1);
    WorkParallelForN(vertexCount, [&](std::size_t begin, std::size_t end) {
        for (std::size_t vertex = begin; vertex < end; ++vertex) {
            std::uint32_t edge = firstEdge[vertex];
            for (std::uint32_t i = usesOf[vertex]; i < usesOf[vertex + 1]; ++i) {
                if (i != usesOf[vertex] && uses[i].high != uses[i - 1].high) {
                    ++edge;
                }
                _ends[edge] = {static_cast<int>(vertex), uses[i].high};
                edgeAt[uses[i].at] = static_cast<int>(edge);
            }
        }
    });
    for (std::size_t face = 0; face < faceCount; ++face) {
        if (usable(face) && counts[face] != 4) {
            for (std::size_t i = 0; i < static_cast<std::size_t>(counts[face]); ++i) {
                _split[static_cast<std::size_t>(edgeAt[start[face] + i])] = 1;
            }
        }
    }

    // --- The corners ----------------------------------------------------------
    _firstMidpoint = vertexCount;
    const std::size_t firstCentre = vertexCount + _ends.size();
    _positions.resize((firstCentre + faceCount) * 3, 0.0f);
    std::copy_n(points.data(), vertexCount * 3, _positions.data());
    const auto add = [&](std::size_t to, int vertex, float weight) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            _positions[to * 3 + axis] +=
                weight * points[static_cast<std::size_t>(vertex) * 3 + axis];
        }
    };
    WorkParallelForN(_ends.size(), [&](std::size_t begin, std::size_t end) {
        for (std::size_t edge = begin; edge < end; ++edge) {
            add(_firstMidpoint + edge, _ends[edge][0], 0.5f);
            add(_firstMidpoint + edge, _ends[edge][1], 0.5f);
        }
    });

    // --- The faces ------------------------------------------------------------
    _faces.resize(firstPtex.back());
    WorkParallelForN(faceCount, [&](std::size_t begin, std::size_t end) {
        for (std::size_t face = begin; face < end; ++face) {
            if (!usable(face)) {
                continue;
            }
            const int* const vertex = indices + start[face];
            const int* const edge = edgeAt.data() + start[face];
            const int count = counts[face];
            for (int i = 0; i < count; ++i) {
                add(firstCentre + face, vertex[i], 1.0f / static_cast<float>(count));
            }
            HdClaudePtexFace* const to = &_faces[firstPtex[face]];
            if (count == 4) {
                // A quad is its own ptex face: the whole face is one domain, and
                // its sides are its four coarse edges.
                to->coarseFace = static_cast<int>(face);
                std::copy_n(vertex, 4, to->corners);
                std::copy_n(edge, 4, to->sides);
                continue;
            }
            // Anything else is split at its centre, one domain per corner. Each is
            // bounded by half of the edge after it, half of the edge before it,
            // and two interior sides meeting at the centre.
            const auto inside = static_cast<int>(firstPtex[face]);
            for (int i = 0; i < count; ++i) {
                const int before = (i + count - 1) % count;
                to[i].coarseFace = static_cast<int>(face);
                to[i].corners[0] = vertex[i];
                to[i].corners[1] = Midpoint(edge[i]);
                to[i].corners[2] = static_cast<int>(firstCentre + face);
                to[i].corners[3] = Midpoint(edge[before]);
                to[i].sides[0] = edge[i];
                to[i].sides[1] = -1 - (inside + i);
                to[i].sides[2] = -1 - (inside + before);
                to[i].sides[3] = edge[before];
            }
        }
    });
}

HdClaudeRefinedMesh HdClaudeSubdivideAdaptive(
    const HdMeshTopology& topology, const std::vector<float>& points,
    const HdClaudePtexCage& ptexCage,
    const std::vector<int>& edgeRates, int isolationLevel,
    const std::vector<float>& uvs, const std::vector<float>& faceVaryingUvs,
    float* worstSeamGap, const std::vector<HdClaudeCagePrimvar>& primvars,
    const std::atomic<bool>* stop)
{
    HdClaudeRefinedMesh result;
    if (worstSeamGap != nullptr) {
        *worstSeamGap = 0.0f;
    }

    const std::size_t coarseVertexCount = points.size() / 3;
    const std::vector<HdClaudePtexFace>& ptexFaces = ptexCage.Faces();
    if (coarseVertexCount == 0 || ptexFaces.empty() ||
        edgeRates.size() != ptexFaces.size() * 4) {
        return result;
    }

    // --- The texture-coordinate channel --------------------------------------
    //
    // One face-varying channel either way. A face-varying set is already one
    // value per face vertex; a vertex-interpolated set becomes a channel whose
    // topology *is* the vertex topology, which refines identically -- so the
    // two arrive at the same place and only one path has to be right.
    const VtIntArray& faceVertexIndices = topology.GetFaceVertexIndices();
    std::vector<float> channelValues;
    VtIntArray channelIndices;
    if (faceVaryingUvs.size() >= 2 &&
        faceVaryingUvs.size() / 2 ==
            static_cast<std::size_t>(faceVertexIndices.size())) {
        channelValues = faceVaryingUvs;
        channelIndices.resize(faceVertexIndices.size());
        for (std::size_t i = 0; i < channelIndices.size(); ++i) {
            channelIndices[i] = static_cast<int>(i);
        }
    } else if (uvs.size() == coarseVertexCount * 2) {
        channelValues = uvs;
        channelIndices = faceVertexIndices;
    }

    std::vector<VtIntArray> channelTopologies;
    if (!channelValues.empty()) {
        channelTopologies.push_back(channelIndices);
    }

    // Any other face-varying primvar needs a channel of one value per face
    // vertex: the coordinates' own where they are face-varying too, and one
    // more otherwise.
    const auto faceVertexCount = static_cast<std::size_t>(faceVertexIndices.size());
    int primvarChannel = -1;
    for (const HdClaudeCagePrimvar& primvar : primvars) {
        if (primvar.kind != HdClaudeCagePrimvar::Kind::FaceVarying ||
            !DescribesCage(primvar, coarseVertexCount, faceVertexCount)) {
            continue;
        }
        if (!channelValues.empty() && !faceVaryingUvs.empty()) {
            primvarChannel = 0;
        } else {
            VtIntArray identity(faceVertexCount);
            for (std::size_t i = 0; i < identity.size(); ++i) {
                identity[i] = static_cast<int>(i);
            }
            primvarChannel = static_cast<int>(channelTopologies.size());
            channelTopologies.push_back(std::move(identity));
        }
        break;
    }

    PxOsdTopologyRefinerSharedPtr cage;
    try {
        cage = channelTopologies.empty()
                      ? PxOsdRefinerFactory::Create(topology.GetPxOsdMeshTopology())
                      : PxOsdRefinerFactory::Create(topology.GetPxOsdMeshTopology(),
                                                    channelTopologies);
    } catch (const std::exception& error) {
        HdClaudeTrace("adaptive subdivision: refiner failed (%s)", error.what());
        return result;
    }
    if (!cage ||
        static_cast<std::size_t>(cage->GetLevel(0).GetNumVertices()) !=
            coarseVertexCount) {
        return result;
    }

    using namespace OpenSubdiv;

    const int isolation = std::clamp(isolationLevel, 1, 6);
    Far::TopologyRefiner::AdaptiveOptions wholeAdaptiveOptions(isolation);
    wholeAdaptiveOptions.considerFVarChannels = !channelTopologies.empty();
    wholeAdaptiveOptions.useInfSharpPatch = true;

    Far::PatchTableFactory::Options wholePatchOptions(isolation);
    // Gregory end caps, and this is the one option here that is not a
    // preference. Everything per-face refinement does rests on two faces
    // evaluating the side they share to the same points, and around an
    // extraordinary vertex -- which every pole of a sphere and every corner of
    // a cube has -- the patches are caps rather than the real limit surface.
    // A B-spline cap is cheaper and is only *approximately* continuous with
    // the regular patches beside it, which is a gap: exactly the crack this
    // was built to avoid, in exactly the places a subdivision surface is
    // interesting. Gregory caps are the basis OpenSubdiv provides for being
    // watertight across that boundary, and they are what this needs.
    wholePatchOptions.SetEndCapType(
        Far::PatchTableFactory::Options::ENDCAP_GREGORY_BASIS);
    wholePatchOptions.useInfSharpPatch = true;
    wholePatchOptions.generateFVarTables = !channelTopologies.empty();
    const int channel = 0;
    const int channels[2] = {0, 1};
    if (wholePatchOptions.generateFVarTables) {
        wholePatchOptions.numFVarChannels =
            static_cast<int>(channelTopologies.size());
        wholePatchOptions.fvarChannelIndices = channels;
        wholePatchOptions.SetFVarPatchPrecision<float>();
    }

    const bool haveChannel =
        !channelValues.empty() && cage->GetNumFVarChannels() > 0;
    result.uvsPerCorner = haveChannel;
    result.primvars.resize(primvars.size());

    // --- Which vertex is whose ------------------------------------------------
    // Where each ptex face's coarse face starts in the face vertices, and which
    // of its corners this ptex face is, for the varying primvars.
    std::vector<std::size_t> faceStart;
    {
        std::size_t cursor = 0;
        for (const int count : topology.GetFaceVertexCounts()) {
            faceStart.push_back(cursor);
            cursor += static_cast<std::size_t>(std::max(count, 0));
        }
    }
    std::vector<int> ptexCorner(ptexFaces.size(), 0);
    for (std::size_t face = 1; face < ptexFaces.size(); ++face) {
        if (ptexFaces[face].coarseFace == ptexFaces[face - 1].coarseFace) {
            ptexCorner[face] = ptexCorner[face - 1] + 1;
        }
    }

    // Which refined vertex each sample of each face is.
    //
    // A side's samples belong to the side, not to the two faces on it, so both
    // are given the same vertices for them. Two copies at one place would do
    // for a surface that stays where it is and not for one that is displaced:
    // each copy would take its normal from its own face's triangles, the two
    // would move apart along them, and that is a crack.
    constexpr std::uint32_t kNone = std::numeric_limits<std::uint32_t>::max();

    // There are a handful of rates, so a handful of ways to cut a face.
    std::map<std::array<int, 4>, hdclaude::QuadTessellation> domains;
    std::vector<const hdclaude::QuadTessellation*> domainOf(ptexFaces.size(),
                                                            nullptr);
    struct Side {
        std::uint32_t first = 0;   ///< Its first vertex between its ends.
        int rate = 0;
    };
    struct FaceSamples {
        std::size_t boundary = 0;       ///< Where in `boundary` its own begin.
        std::uint32_t firstVertex = 0;  ///< No face before it has one from here on.
        std::uint32_t interior = 0;
        std::size_t firstTriangle = 0;
    };
    // The vertex of every sample on a face's sides, doubled, and one more where
    // that face is the one to write it.
    std::vector<std::uint32_t> boundary;
    boundary.reserve(ptexFaces.size() * 8);
    std::vector<FaceSamples> samplesOf(ptexFaces.size());
    std::vector<std::uint32_t> cornerVertex(ptexCage.CornerCount(), kNone);
    // Two for each edge, for its halves or, in the first, all of it; and one for
    // each side inside a face.
    std::vector<Side> sides(ptexCage.EdgeCount() * 2 + ptexFaces.size());
    // What has no place there: a side that two faces want at different rates.
    std::unordered_multimap<std::uint64_t, Side> otherSides;
    std::uint32_t vertexCount = 0;
    std::size_t triangleCount = 0;
    const auto corner = [&](int at) {
        const auto id = static_cast<std::size_t>(at);
        const bool fresh = cornerVertex[id] == kNone;
        if (fresh) {
            cornerVertex[id] = vertexCount++;
        }
        boundary.push_back(cornerVertex[id] * 2 + (fresh ? 1 : 0));
    };
    // What is between two corners, which has its place in `sides`, or none.
    const auto between = [&](int from, int to, int rate, Side* place) {
        if (rate < 2) {
            return;
        }
        bool fresh = true;
        std::uint32_t first = vertexCount;
        if (place != nullptr && place->rate == 0) {
            *place = {first, rate};
        } else if (place != nullptr && place->rate == rate) {
            fresh = false;
            first = place->first;
        } else {
            // Asked for by rate as well: two faces that wanted different ones
            // have no points in common to share.
            const std::uint64_t ends =
                (static_cast<std::uint64_t>(std::min(from, to)) << 32) |
                static_cast<std::uint32_t>(std::max(from, to));
            const auto range = otherSides.equal_range(ends);
            for (auto known = range.first; known != range.second; ++known) {
                if (known->second.rate == rate) {
                    fresh = false;
                    first = known->second.first;
                    break;
                }
            }
            if (fresh) {
                otherSides.emplace(ends, Side{first, rate});
            }
        }
        if (fresh) {
            vertexCount += static_cast<std::uint32_t>(rate - 1);
        }
        for (int step = 1; step < rate; ++step) {
            const int along = from > to ? rate - step - 1 : step - 1;
            boundary.push_back((first + static_cast<std::uint32_t>(along)) * 2 +
                               (fresh ? 1 : 0));
        }
    };
    for (std::size_t face = 0; face < ptexFaces.size(); ++face) {
        std::array<int, 4> rates;
        for (std::size_t side = 0; side < 4; ++side) {
            rates[side] = std::max(edgeRates[face * 4 + side], 1);
        }
        auto domain = domains.find(rates);
        if (domain == domains.end()) {
            domain = domains.emplace(rates, hdclaude::TessellateQuad(rates.data()))
                         .first;
        }
        FaceSamples& at = samplesOf[face];
        at.firstVertex = vertexCount;
        if (!domain->second.Valid()) {
            continue;
        }
        domainOf[face] = &domain->second;
        at.boundary = boundary.size();
        for (std::size_t i = 0; i < 4; ++i) {
            const int from = ptexFaces[face].corners[i];
            const int to = ptexFaces[face].corners[(i + 1) % 4];
            const HdClaudePtexCage::Edge edge = ptexCage.EdgeOf(ptexFaces[face],
                                                                static_cast<int>(i));
            Side* const place =
                edge.index >= 0
                    ? &sides[static_cast<std::size_t>(edge.index) * 2]
                    : &sides[ptexCage.EdgeCount() * 2 +
                             static_cast<std::size_t>(-1 - ptexFaces[face].sides[i])];
            corner(from);
            if (edge.split && !edge.half && rates[i] % 2 == 0) {
                const int middle = ptexCage.Midpoint(edge.index);
                between(from, middle, rates[i] / 2, place + (from != edge.ends[0]));
                corner(middle);
                between(middle, to, rates[i] / 2, place + (to != edge.ends[0]));
            } else if (edge.half) {
                between(from, to, rates[i], place + (std::min(from, to) != edge.ends[0]));
            } else {
                between(from, to, rates[i], edge.split ? nullptr : place);
            }
        }
        at.interior = vertexCount;
        vertexCount += static_cast<std::uint32_t>(
            domain->second.SampleCount() - domain->second.BoundarySampleCount());
        at.firstTriangle = triangleCount;
        triangleCount += domain->second.TriangleCount();
    }

    result.positions.assign(static_cast<std::size_t>(vertexCount) * 3, 0.0f);
    result.indices.resize(triangleCount * 3);
    result.coarseFaces.resize(triangleCount);
    if (haveChannel) {
        result.uvs.resize(triangleCount * 6);
    }
    for (std::size_t p = 0; p < primvars.size(); ++p) {
        if (DescribesCage(primvars[p], coarseVertexCount, faceVertexCount)) {
            result.primvars[p].assign(
                (primvars[p].kind == HdClaudeCagePrimvar::Kind::FaceVarying
                     ? triangleCount * 3
                     : static_cast<std::size_t>(vertexCount)) *
                    static_cast<std::size_t>(primvars[p].width),
                0.0f);
        }
    }

    // The vertex a sample is, and whether this face is the one to write it.
    const auto vertexOf = [&](std::size_t face, std::size_t sample) {
        const FaceSamples& at = samplesOf[face];
        const std::size_t around = domainOf[face]->BoundarySampleCount();
        if (sample < around) {
            const std::uint32_t entry = boundary[at.boundary + sample];
            return std::make_pair(entry / 2, (entry & 1u) != 0);
        }
        return std::make_pair(
            at.interior + static_cast<std::uint32_t>(sample - around), true);
    };
    // --- Patches, and the points on them ---------------------------------------
    //
    // In batches of faces. Around each irregular corner of the cage the patches
    // need stencils, of some kilobytes a face, and those of a cage of millions of
    // faces, all at once, are more than a machine has. A batch gives the patches
    // that the whole mesh would have there.
    //
    // Several at once, because what OpenSubdiv does for a batch it does on one
    // thread. Each has only its part of the cage (CagePiece), so what one takes
    // does not grow with the mesh.
    constexpr std::size_t kBatchFaces = std::size_t{1} << 14;
    constexpr std::size_t kBatchesAtOnce = 12;
    std::vector<std::size_t> batchStart{0};
    {
        std::size_t inBatch = 0;
        for (std::size_t face = 1; face < ptexFaces.size(); ++face) {
            if (ptexFaces[face].coarseFace != ptexFaces[face - 1].coarseFace &&
                ++inBatch == kBatchFaces) {
                batchStart.push_back(face);
                inBatch = 0;
            }
        }
        batchStart.push_back(ptexFaces.size());
    }
    std::atomic<bool> failed{false};
    std::mutex seamMutex;
    // What a batch found of a side that another writes, to hold against that
    // when all of them are done.
    std::vector<std::pair<std::uint32_t, RefinablePoint3>> seams;

    const auto stepAt = [&](std::uint32_t vertex, const RefinablePoint3& position) {
        const float* const other =
            &result.positions[static_cast<std::size_t>(vertex) * 3];
        const float dx = position.x - other[0];
        const float dy = position.y - other[1];
        const float dz = position.z - other[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };

    // Which of the cage's faces need the patches in full.
    //
    // A quad cut in two at the most, and any other face whose parts are not cut at
    // all, is evaluated only where the first level has vertices. Those out of frame
    // are such. A cap goes through the limit of its
    // corners, so one level gives those points, and the deeper ones would only
    // bring the cap closer in between. They are most of the faces of a large mesh
    // seen from near it, and the deeper levels most of the work. Not those at a
    // crease, which more levels wear down.
    const PxOsdSubdivTags tags = topology.GetSubdivTags();
    std::vector<char> isFine(topology.GetFaceVertexCounts().size(), 0);
    {
        std::vector<char> sharp(coarseVertexCount, 0);
        for (const VtIntArray& indices :
             {tags.GetCreaseIndices(), tags.GetCornerIndices()}) {
            for (const int vertex : indices) {
                if (vertex >= 0 && static_cast<std::size_t>(vertex) < sharp.size()) {
                    sharp[static_cast<std::size_t>(vertex)] = 1;
                }
            }
        }
        for (const HdClaudePtexFace& face : ptexFaces) {
            // Each of a face's vertices is the first corner of one of its parts,
            // but for a quad, which is one part and has them all.
            for (const int corner : face.corners) {
                if (static_cast<std::size_t>(corner) < sharp.size() &&
                    sharp[static_cast<std::size_t>(corner)] != 0) {
                    isFine[static_cast<std::size_t>(face.coarseFace)] = 1;
                }
            }
        }
    }
    for (std::size_t side = 0; side < edgeRates.size(); ++side) {
        const auto face = static_cast<std::size_t>(ptexFaces[side / 4].coarseFace);
        if (edgeRates[side] > (topology.GetFaceVertexCounts()[face] == 4 ? 2 : 1)) {
            isFine[face] = 1;
        }
    }

    // The faces of a batch that are `fine`, or those that are not. `written` has
    // one for each vertex of the batch, for what the two have between them.
    const auto runPart = [&](std::size_t firstFace, std::size_t lastFace,
                             Far::TopologyRefiner* const refiner,
                             const CagePiece* const piece, const bool fine,
                             const std::uint32_t firstVertex,
                             std::vector<char>& written) {
        std::vector<int> chosen;
        for (std::size_t face = firstFace; piece != nullptr && face < lastFace; ++face) {
            const int coarse = ptexFaces[face].coarseFace;
            if ((face == firstFace || ptexFaces[face - 1].coarseFace != coarse) &&
                (isFine[static_cast<std::size_t>(coarse)] != 0) == fine) {
                chosen.push_back(piece->selected[static_cast<std::size_t>(
                    coarse - ptexFaces[firstFace].coarseFace)]);
            }
        }
        if (piece != nullptr && chosen.empty()) {
            return;
        }
        const auto here = [&](std::size_t face) {
            return domainOf[face] != nullptr &&
                   (piece == nullptr ||
                    (isFine[static_cast<std::size_t>(ptexFaces[face].coarseFace)] !=
                     0) == fine);
        };
        const Far::ConstIndexArray selected(chosen.data(),
                                            static_cast<int>(chosen.size()));
        refiner->Unrefine();
        const auto ptexOf = [&](std::size_t face) {
            return static_cast<int>(
                piece == nullptr ? face : face - firstFace + piece->ptexBefore);
        };
        Far::TopologyRefiner::AdaptiveOptions adaptiveOptions = wholeAdaptiveOptions;
        Far::PatchTableFactory::Options patchOptions = wholePatchOptions;
        if (!fine) {
            adaptiveOptions.isolationLevel = 1;
            patchOptions.maxIsolationLevel = 1;
        }
        refiner->RefineAdaptive(adaptiveOptions, selected);

        const std::unique_ptr<Far::PatchTable> patchTable(
            Far::PatchTableFactory::Create(*refiner, patchOptions, selected));
        if (!patchTable) {
            failed = true;
            return;
        }
        const Far::PatchMap patchMap(*patchTable);

        // --- Control points ------------------------------------------------------
        //
        // Every level the adaptive refinement produced, then the local points the
        // end caps need. A patch's control vertices index into this whole buffer,
        // so it is one array rather than a per-level one.
        std::vector<RefinablePoint3> vertices(
            static_cast<std::size_t>(refiner->GetNumVerticesTotal()) +
            static_cast<std::size_t>(patchTable->GetNumLocalPoints()));
        const std::size_t cageVertices =
            piece == nullptr ? coarseVertexCount : piece->vertexOf.size();
        for (std::size_t i = 0; i < cageVertices; ++i) {
            const std::size_t from =
                piece == nullptr ? i : static_cast<std::size_t>(piece->vertexOf[i]);
            vertices[i].x = points[from * 3 + 0];
            vertices[i].y = points[from * 3 + 1];
            vertices[i].z = points[from * 3 + 2];
        }

        Far::PrimvarRefiner primvarRefiner(*refiner);
        {
            RefinablePoint3* source = vertices.data();
            for (int level = 1; level <= refiner->GetMaxLevel(); ++level) {
                RefinablePoint3* destination =
                    source + refiner->GetLevel(level - 1).GetNumVertices();
                primvarRefiner.Interpolate(level, source, destination);
                source = destination;
            }
        }
        if (patchTable->GetNumLocalPoints() > 0) {
            patchTable->ComputeLocalPointValues(
                vertices.data(),
                vertices.data() + refiner->GetNumVerticesTotal());
        }

        std::vector<RefinablePoint2> channelPoints;
        if (haveChannel) {
            channelPoints.resize(
                static_cast<std::size_t>(refiner->GetNumFVarValuesTotal(channel)) +
                static_cast<std::size_t>(
                    patchTable->GetNumLocalPointsFaceVarying(channel)));
            const std::vector<int>* const valueOf =
                piece == nullptr ? nullptr : &piece->valueOf[channel];
            const std::size_t sourceCount =
                valueOf == nullptr ? channelValues.size() / 2 : valueOf->size();
            for (std::size_t i = 0;
                 i < sourceCount && i < channelPoints.size(); ++i) {
                const std::size_t from =
                    valueOf == nullptr ? i : static_cast<std::size_t>((*valueOf)[i]);
                channelPoints[i].u = channelValues[from * 2 + 0];
                channelPoints[i].v = channelValues[from * 2 + 1];
            }
            RefinablePoint2* source = channelPoints.data();
            for (int level = 1; level <= refiner->GetMaxLevel(); ++level) {
                RefinablePoint2* destination =
                    source + refiner->GetLevel(level - 1).GetNumFVarValues(channel);
                primvarRefiner.InterpolateFaceVarying(level, source, destination,
                                                      channel);
                source = destination;
            }
            if (patchTable->GetNumLocalPointsFaceVarying(channel) > 0) {
                patchTable->ComputeLocalPointValuesFaceVarying(
                    channelPoints.data(),
                    channelPoints.data() +
                        refiner->GetNumFVarValuesTotal(channel),
                    channel);
            }
        }

        // The other primvars' control points, a component at a time. A varying one
        // has none: it is linear between the corners of the ptex face, which are
        // cage vertices and their averages (HdClaudePtexFace).
        std::vector<std::vector<std::vector<RefinableScalar>>> primvarPoints(
            primvars.size());
        for (std::size_t p = 0; p < primvars.size(); ++p) {
            if (primvars[p].kind == HdClaudeCagePrimvar::Kind::Varying ||
                !DescribesCage(primvars[p], coarseVertexCount, faceVertexCount)) {
                continue;
            }
            const bool faceVarying =
                primvars[p].kind == HdClaudeCagePrimvar::Kind::FaceVarying;
            HdClaudeCagePrimvar part;
            if (piece != nullptr) {
                part = PrimvarOf(
                    primvars[p],
                    faceVarying
                        ? piece->valueOf[static_cast<std::size_t>(primvarChannel)]
                        : piece->vertexOf);
            }
            const HdClaudeCagePrimvar& primvar =
                piece == nullptr ? primvars[p] : part;
            for (int c = 0; c < primvar.width; ++c) {
                const int locals =
                    faceVarying ? patchTable->GetNumLocalPointsFaceVarying(primvarChannel)
                                : patchTable->GetNumLocalPoints();
                std::vector<RefinableScalar> values =
                    RefineComponent(*refiner, primvar, c, primvarChannel,
                                    static_cast<std::size_t>(locals));
                if (locals > 0) {
                    RefinableScalar* local = values.data() + values.size() - locals;
                    if (faceVarying) {
                        patchTable->ComputeLocalPointValuesFaceVarying(
                            values.data(), local, primvarChannel);
                    } else {
                        patchTable->ComputeLocalPointValues(values.data(), local);
                    }
                }
                primvarPoints[p].push_back(std::move(values));
            }
        }

        const auto evaluate = [&](const Far::PatchTable::PatchHandle& handle, float u,
                                  float v, float weights[20]) {
            // Twenty, which is a Gregory patch's control point count and the
            // largest any patch here has: a regular B-spline patch has sixteen.
            float du[20];
            float dv[20];
            patchTable->EvaluateBasis(handle, u, v, weights, du, dv);
            const Far::ConstIndexArray controls = patchTable->GetPatchVertices(handle);
            RefinablePoint3 position;
            for (int i = 0; i < controls.size(); ++i) {
                position.AddWithWeight(vertices[controls[i]], weights[i]);
            }
            return position;
        };

        WorkParallelForN(lastFace - firstFace, [&](std::size_t begin, std::size_t end) {
            std::vector<std::uint32_t> vertexAt;
            std::vector<float> sampleUvs;
            std::vector<std::vector<float>> samplePrimvars(primvars.size());
            for (std::size_t face = firstFace + begin; face < firstFace + end; ++face) {
                if (!here(face)) {
                    continue;
                }
                const hdclaude::QuadTessellation& domain = *domainOf[face];
                const int cornerOfFace = ptexCorner[face];
                vertexAt.assign(domain.SampleCount(), 0);
                if (haveChannel) {
                    sampleUvs.assign(domain.SampleCount() * 2, 0.0f);
                }
                for (std::size_t p = 0; p < primvars.size(); ++p) {
                    if (primvars[p].kind == HdClaudeCagePrimvar::Kind::FaceVarying &&
                        !result.primvars[p].empty()) {
                        samplePrimvars[p].assign(
                            domain.SampleCount() *
                                static_cast<std::size_t>(primvars[p].width),
                            0.0f);
                    }
                }

                for (std::size_t sample = 0; sample < domain.SampleCount(); ++sample) {
                    const float u = domain.uv[sample * 2 + 0];
                    const float v = domain.uv[sample * 2 + 1];
                    const auto [vertex, mine] = vertexOf(face, sample);
                    vertexAt[sample] = vertex;

                    const Far::PatchTable::PatchHandle* handle =
                        patchMap.FindPatch(ptexOf(face), u, v);
                    if (handle == nullptr) {
                        continue;
                    }
                    float weights[20];
                    const RefinablePoint3 position = evaluate(*handle, u, v, weights);
                    const Far::ConstIndexArray controls =
                        patchTable->GetPatchVertices(*handle);
                    if (mine) {
                        float* const to =
                            &result.positions[static_cast<std::size_t>(vertex) * 3];
                        to[0] = position.x;
                        to[1] = position.y;
                        to[2] = position.z;
                        written[vertex - firstVertex] = 1;
                    }

                    if (haveChannel) {
                        float channelWeights[20];
                        float channelDu[20];
                        float channelDv[20];
                        patchTable->EvaluateBasisFaceVarying(
                            *handle, u, v, channelWeights, channelDu, channelDv,
                            nullptr, nullptr, nullptr, channel);
                        const Far::ConstIndexArray channelControls =
                            patchTable->GetPatchFVarValues(*handle, channel);
                        RefinablePoint2 coordinate;
                        for (int i = 0; i < channelControls.size(); ++i) {
                            coordinate.AddWithWeight(channelPoints[channelControls[i]],
                                                     channelWeights[i]);
                        }
                        sampleUvs[sample * 2 + 0] = coordinate.u;
                        sampleUvs[sample * 2 + 1] = coordinate.v;
                    }

                    for (std::size_t p = 0; p < primvars.size(); ++p) {
                        const HdClaudeCagePrimvar& primvar = primvars[p];
                        const auto width = static_cast<std::size_t>(primvar.width);
                        const bool faceVarying =
                            primvar.kind == HdClaudeCagePrimvar::Kind::FaceVarying;
                        if (result.primvars[p].empty() || (!faceVarying && !mine)) {
                            continue;
                        }
                        float* const to =
                            faceVarying
                                ? &samplePrimvars[p][sample * width]
                                : &result.primvars[p]
                                                  [static_cast<std::size_t>(vertex) *
                                                   width];
                        if (primvar.kind == HdClaudeCagePrimvar::Kind::Varying) {
                            const auto coarse =
                                static_cast<std::size_t>(ptexFaces[face].coarseFace);
                            const int count = topology.GetFaceVertexCounts()[coarse];
                            const auto at = [&](int corner, std::size_t c) {
                                const int index =
                                    faceVertexIndices[faceStart[coarse] +
                                                      static_cast<std::size_t>(
                                                          (corner + count) % count)];
                                return primvar.values[static_cast<std::size_t>(index) *
                                                          width +
                                                      c];
                            };
                            for (std::size_t c = 0; c < width; ++c) {
                                float ends[4];
                                if (count == 4) {
                                    for (int i = 0; i < 4; ++i) {
                                        ends[i] = at(i, c);
                                    }
                                } else {
                                    // The corner, half way to the next, the centre,
                                    // and half way to the one before.
                                    const float here = at(cornerOfFace, c);
                                    float centre = 0.0f;
                                    for (int i = 0; i < count; ++i) {
                                        centre += at(i, c) / static_cast<float>(count);
                                    }
                                    ends[0] = here;
                                    ends[1] = 0.5f * (here + at(cornerOfFace + 1, c));
                                    ends[2] = centre;
                                    ends[3] = 0.5f * (here + at(cornerOfFace - 1, c));
                                }
                                to[c] = (1.0f - v) * ((1.0f - u) * ends[0] + u * ends[1]) +
                                        v * ((1.0f - u) * ends[3] + u * ends[2]);
                            }
                            continue;
                        }
                        float primvarWeights[20];
                        Far::ConstIndexArray primvarControls = controls;
                        if (faceVarying) {
                            float unusedDu[20];
                            float unusedDv[20];
                            patchTable->EvaluateBasisFaceVarying(
                                *handle, u, v, primvarWeights, unusedDu, unusedDv,
                                nullptr, nullptr, nullptr, primvarChannel);
                            primvarControls =
                                patchTable->GetPatchFVarValues(*handle, primvarChannel);
                        }
                        const float* const basis =
                            faceVarying ? primvarWeights : weights;
                        for (std::size_t c = 0; c < primvarPoints[p].size(); ++c) {
                            RefinableScalar value;
                            for (int i = 0; i < primvarControls.size(); ++i) {
                                value.AddWithWeight(
                                    primvarPoints[p][c][primvarControls[i]], basis[i]);
                            }
                            to[c] = value.value;
                        }
                    }
                }

                const std::size_t firstTriangle = samplesOf[face].firstTriangle;
                for (std::size_t t = 0; t < domain.TriangleCount(); ++t) {
                    for (std::size_t corner = 0; corner < 3; ++corner) {
                        const std::size_t local = domain.indices[t * 3 + corner];
                        const std::size_t to = (firstTriangle + t) * 3 + corner;
                        result.indices[to] = vertexAt[local];
                        if (haveChannel) {
                            result.uvs[to * 2 + 0] = sampleUvs[local * 2 + 0];
                            result.uvs[to * 2 + 1] = sampleUvs[local * 2 + 1];
                        }
                        for (std::size_t p = 0; p < primvars.size(); ++p) {
                            if (samplePrimvars[p].empty()) {
                                continue;
                            }
                            const auto width =
                                static_cast<std::size_t>(primvars[p].width);
                            std::copy_n(&samplePrimvars[p][local * width], width,
                                        &result.primvars[p][to * width]);
                        }
                    }
                    result.coarseFaces[firstTriangle + t] = ptexFaces[face].coarseFace;
                }
            }
        });

        // --- What the seam cost ----------------------------------------------
        //
        // How far a face's own surface is from the points of a side that another
        // wrote. The mesh is closed whatever this is, and by this much the surface
        // steps there. Those of another batch, or of its other part, may not be
        // there yet.
        if (worstSeamGap != nullptr) {
            WorkParallelForN(lastFace - firstFace, [&](std::size_t begin,
                                                       std::size_t end) {
                float worst = 0.0f;
                std::vector<std::pair<std::uint32_t, RefinablePoint3>> later;
                for (std::size_t face = firstFace + begin; face < firstFace + end;
                     ++face) {
                    if (!here(face)) {
                        continue;
                    }
                    const hdclaude::QuadTessellation& domain = *domainOf[face];
                    for (std::size_t sample = 0; sample < domain.BoundarySampleCount();
                         ++sample) {
                        const auto [vertex, mine] = vertexOf(face, sample);
                        if (mine) {
                            continue;
                        }
                        const float u = domain.uv[sample * 2 + 0];
                        const float v = domain.uv[sample * 2 + 1];
                        const Far::PatchTable::PatchHandle* handle =
                            patchMap.FindPatch(ptexOf(face), u, v);
                        if (handle == nullptr) {
                            continue;
                        }
                        float weights[20];
                        const RefinablePoint3 position =
                            evaluate(*handle, u, v, weights);
                        if (vertex < firstVertex || !written[vertex - firstVertex]) {
                            later.emplace_back(vertex, position);
                        } else {
                            worst = std::max(worst, stepAt(vertex, position));
                        }
                    }
                }
                const std::lock_guard<std::mutex> lock(seamMutex);
                *worstSeamGap = std::max(*worstSeamGap, worst);
                seams.insert(seams.end(), later.begin(), later.end());
            });
        }
    };

    const auto runBatch = [&](std::size_t firstFace, std::size_t lastFace,
                              Far::TopologyRefiner* const refiner,
                              const CagePiece* const piece) {
        const auto from = [&](std::size_t face) {
            return face < ptexFaces.size() ? samplesOf[face].firstVertex : vertexCount;
        };
        const std::uint32_t firstVertex = from(firstFace);
        std::vector<char> written(from(lastFace) - firstVertex, 0);
        runPart(firstFace, lastFace, refiner, piece, true, firstVertex, written);
        if (piece != nullptr) {
            runPart(firstFace, lastFace, refiner, piece, false, firstVertex, written);
        }
    };

    const auto patchStart = std::chrono::steady_clock::now();
    const std::size_t batches = batchStart.size() - 1;
    if (batches == 1) {
        runBatch(0, ptexFaces.size(), cage.get(), nullptr);
    }
    std::vector<std::vector<int>> locals(kBatchesAtOnce);
    for (std::size_t first = 0; batches > 1 && first < batches;
         first += kBatchesAtOnce) {
        if (stop != nullptr && *stop) {
            return {};
        }
        WorkParallelForN(
            std::min(kBatchesAtOnce, batches - first),
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = first + begin; i < first + end; ++i) {
                    const std::size_t from = batchStart[i];
                    const std::size_t to = batchStart[i + 1];
                    const CagePiece piece =
                        CutPiece(*cage, ptexFaces[from].coarseFace,
                                 ptexFaces[to - 1].coarseFace, locals[i - first]);
                    if (piece.refiner) {
                        runBatch(from, to, piece.refiner.get(), &piece);
                    } else {
                        failed = true;
                    }
                }
            },
            1);
    }
    if (failed) {
        return {};
    }
    HdClaudeTrace("  patches: %zu of %zu faces in full, %.0f ms",
                  static_cast<std::size_t>(
                      std::count(isFine.begin(), isFine.end(), 1)),
                  isFine.size(),
                  std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - patchStart)
                      .count());
    for (const auto& [vertex, position] : seams) {
        *worstSeamGap = std::max(*worstSeamGap, stepAt(vertex, position));
    }

    return result;
}

PXR_NAMESPACE_CLOSE_SCOPE
