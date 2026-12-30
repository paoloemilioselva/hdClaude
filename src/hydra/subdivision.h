#pragma once

// Uniform subdivision of a mesh, through OpenSubdiv.
//
// hdClaude subdivides on the CPU and traces the refined cage. That is a
// deliberate choice rather than a limitation of the integrator: a ray tracer
// needs an explicit surface to build an acceleration structure over, and the
// alternatives -- evaluating limit patches at intersection time, or feature-
// adaptive tessellation with displacement -- are a different project that only
// pays off once displacement exists. The choice and its cost are recorded in
// docs/roadmap.md.

#include "pxr/imaging/hd/meshTopology.h"
#include "pxr/pxr.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

/// A primvar on the control cage, to be refined with it.
///
/// USD's three interpolations that vary across a face, which refine by three
/// different rules: vertex data as the positions do, varying data linearly
/// between the cage's vertices, and face-varying data within each face,
/// against a topology of its own.
struct HdClaudeCagePrimvar {
    enum class Kind { Vertex, Varying, FaceVarying };
    Kind kind = Kind::Vertex;
    /// Floats per element.
    int width = 1;
    /// One element per control vertex, or per face vertex.
    std::vector<float> values;
};

/// A refined mesh: triangles, and where each came from.
struct HdClaudeRefinedMesh {
    /// Interleaved xyz, three floats per refined vertex.
    std::vector<float> positions;
    /// Interleaved uv; empty when the control cage had none.
    ///
    /// Two floats per refined vertex, or -- when the control cage's
    /// coordinates were face-varying -- two per refined triangle *corner*,
    /// which `uvsPerCorner` says.
    std::vector<float> uvs;
    bool uvsPerCorner = false;
    /// Triangle indices into `positions`.
    std::vector<std::uint32_t> indices;
    /// The *coarse* face each triangle descends from, so a GeomSubset authored
    /// on the control cage still selects the right refined triangles.
    std::vector<int> coarseFaces;
    /// The cage's primvars, in the order given: per refined vertex, or per
    /// refined triangle corner for a face-varying one. Empty for one whose
    /// count did not describe the cage.
    std::vector<std::vector<float>> primvars;

    bool Valid() const { return !indices.empty(); }
};

/// How many faces the control cage has.
///
/// The count a refinement budget is reckoned against: every scheme hdClaude
/// refines multiplies it by four a level, so this and the level are the whole
/// of what a refined mesh will cost in faces.
std::size_t HdClaudeCoarseFaceCount(const HdMeshTopology& topology);

/// The mean length of a control-cage edge, in the mesh's own space.
///
/// The mean rather than the longest: a refinement level is a property of the
/// mesh as a whole, and one long edge across an otherwise fine cage would pull
/// every face of it up a level that only that edge needed. Zero for a topology
/// with no edges, which the caller should read as "this mesh cannot say how
/// big it is" rather than as "this mesh is small".
float HdClaudeMeanEdgeLength(const HdMeshTopology& topology,
                             const std::vector<float>& points);

/// True if this topology asks to be subdivided at all.
///
/// A scheme of "none" is a polygon mesh that happens to carry subdivision
/// tags, and refining it would round off corners the asset intends to keep.
bool HdClaudeWantsSubdivision(const HdMeshTopology& topology);

/// Refine `topology` uniformly to `level` and triangulate the result.
///
/// `points` is the control cage, interleaved xyz. `uvs`, when not empty, is one
/// vertex-interpolated texture coordinate per control vertex and is refined
/// alongside the positions -- a refined mesh that dropped them would have no
/// texture coordinates at all, and the shading kernel would fall back to
/// barycentrics, which samples a texture at random across every tiny triangle
/// and averages to a flat colour.
///
/// Returns an invalid result if the topology cannot be refined, which the
/// caller should treat as "render the control cage" rather than as an error: a
/// mesh that fails to subdivide should still appear.
/// `faceVaryingUvs`, when not empty, is one coordinate per *face vertex* of the
/// control cage, refined through an OpenSubdiv face-varying channel. That is
/// the only way a UV seam survives refinement: interpolating those coordinates
/// as vertex data would weld the seam shut and smear the texture across it.
/// A mesh may supply one or the other, not both.
HdClaudeRefinedMesh HdClaudeSubdivide(const HdMeshTopology& topology,
                                      const std::vector<float>& points,
                                      int level,
                                      const std::vector<float>& uvs = {},
                                      const std::vector<float>& faceVaryingUvs = {},
                                      const std::vector<HdClaudeCagePrimvar>& primvars = {});

/// One quad of the limit surface's parameterisation, and where it came from.
///
/// A quad's ptex face is the face itself and its corners are coarse vertices.
/// Any other face is split into one ptex face per corner, whose corners are
/// then a coarse vertex, two coarse edge midpoints, and the face's centre.
struct HdClaudePtexFace {
    /// The coarse face this is part of, for carrying GeomSubsets through.
    int coarseFace = 0;
    /// Its four corners, in the order the domain's corners are: (0,0), (1,0),
    /// (1,1), (0,1). Each is a number of the cage's (HdClaudePtexCage), which
    /// says *which* vertex, edge or face it comes from and not where it is:
    /// that is what makes the two faces either side of a shared side arrive at
    /// the same answer for it, exactly rather than nearly.
    int corners[4] = {0, 0, 0, 0};
    /// The cage edge each side is on, or for a side inside a face, which only
    /// its two parts have, a number for it as -1 - number.
    int sides[4] = {0, 0, 0, 0};
};

/// The ptex faces of a cage, and its edges.
///
/// Made once for a mesh, and in parallel. A cage can have ten million edges, and
/// finding an edge by its two vertices in a hash map, for each use of it, took
/// five times as long as the refinement itself.
///
/// The faces are in the order OpenSubdiv numbers them: a quad contributes one
/// and anything else contributes one per corner, which is what
/// `Far::PtexIndices` counts and what `Far::PatchMap::FindPatch` indexes by.
///
/// The positions are the *cage's* rather than the limit's, and deliberately:
/// they decide a tessellation rate, which is a choice rather than a measurement,
/// and it has to come out identical for the two faces that share a side. A
/// limit position would be equal mathematically and not bit for bit, and a
/// rate that disagreed in its last place at a threshold would open the seam it
/// exists to close.
class HdClaudePtexCage {
  public:
    /// Has no faces where the topology names a vertex that is not there.
    HdClaudePtexCage(const HdMeshTopology& topology,
                     const std::vector<float>& points);

    const std::vector<HdClaudePtexFace>& Faces() const { return _faces; }

    /// The corners are numbered: vertices, then edge midpoints, then centres.
    std::size_t CornerCount() const { return _positions.size() / 3; }
    std::size_t EdgeCount() const { return _ends.size(); }
    int Midpoint(int edge) const { return static_cast<int>(_firstMidpoint) + edge; }
    /// Three floats.
    const float* Position(int corner) const
    {
        return &_positions[static_cast<std::size_t>(corner) * 3];
    }

    /// The cage edge that a side is on, for one that is on an edge.
    ///
    /// A quad's side is a whole edge and another face's is half of one. Where
    /// a quad meets such a face the two name the same edge differently, and
    /// what they have to agree on is the edge.
    struct Edge {
        int index = -1;             ///< Negative for a side inside a face.
        int ends[2] = {0, 0};       ///< Its two vertices, the lower first.
        bool half = false;          ///< The side is half of it.
        bool split = false;         ///< Some face on it takes it in halves.
    };
    Edge EdgeOf(const HdClaudePtexFace& face, int side) const
    {
        Edge edge;
        edge.index = face.sides[side];
        if (edge.index >= 0) {
            const auto index = static_cast<std::size_t>(edge.index);
            edge.ends[0] = _ends[index][0];
            edge.ends[1] = _ends[index][1];
            edge.half = static_cast<std::size_t>(face.corners[side]) >= _firstMidpoint ||
                        static_cast<std::size_t>(face.corners[(side + 1) % 4]) >=
                            _firstMidpoint;
            edge.split = _split[index] != 0;
        }
        return edge;
    }

  private:
    std::vector<HdClaudePtexFace> _faces;
    std::vector<std::array<int, 2>> _ends;
    std::vector<char> _split;
    std::size_t _firstMidpoint = 0;
    std::vector<float> _positions;
};

/// Per-face refinement: the limit surface, sampled at a rate per side.
///
/// `edgeRates` is four rates per ptex face, in the order of `cage`'s faces
/// and the order a domain's sides run. The rate of a quad's side
/// is twice that of each half of the same edge on a face that is not a quad,
/// or the two have no points in common. Positions come from
/// evaluating the limit surface rather than from a refined cage, which is what
/// lets neighbouring faces be tessellated differently without a crack: they
/// sample the same curve at the same parameters along the side they share.
///
/// `isolationLevel` is how far OpenSubdiv isolates irregular features before
/// it caps them; it bounds the patch table's size and has nothing to do with
/// how finely the result is tessellated.
///
/// Returns an invalid mesh when the topology cannot be refined or the rates do
/// not describe it, which the caller should treat as "refine this uniformly
/// instead" rather than as an error.
///
/// The two faces on a side are given the same vertices along it, so the mesh is
/// closed, and stays closed when a displacement moves it along its normals.
///
/// `worstSeamGap`, when given, receives the largest distance between two faces'
/// answers for a point they share, measured rather than assumed. Zero means
/// they were bit-identical; anything above the scale of float rounding is a
/// step in a surface that should be smooth.
///
/// `ptexCage` is of the same topology and points.
///
/// Once `stop` is set, where it is given, the rest is not made and the result is
/// invalid.
HdClaudeRefinedMesh HdClaudeSubdivideAdaptive(
    const HdMeshTopology& topology, const std::vector<float>& points,
    const HdClaudePtexCage& ptexCage,
    const std::vector<int>& edgeRates, int isolationLevel,
    const std::vector<float>& uvs = {},
    const std::vector<float>& faceVaryingUvs = {},
    float* worstSeamGap = nullptr,
    const std::vector<HdClaudeCagePrimvar>& primvars = {},
    const std::atomic<bool>* stop = nullptr);

PXR_NAMESPACE_CLOSE_SCOPE
