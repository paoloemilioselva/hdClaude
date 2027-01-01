#include "basis_curves.h"

#include "hdclaude/core/curve_sweep.h"
#include "material_compiler.h"
#include "primvars.h"
#include "ray_visibility.h"
#include "render_param.h"
#include "scene_store.h"
#include "trace.h"

#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/vt/array.h"
#include "pxr/imaging/hd/changeTracker.h"
#include "pxr/imaging/hd/instancer.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/sceneDelegate.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/hdMtlx/hdMtlx.h"

#include "instancer.h"
#include "motion.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

hdclaude::Transform3x4 ToTransform(const GfMatrix4d& matrix)
{
    hdclaude::Transform3x4 out;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            out.m[row * 4 + column] = static_cast<float>(matrix[column][row]);
        }
        out.m[row * 4 + 3] = static_cast<float>(matrix[3][row]);
    }
    return out;
}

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

/// Widths, whatever precision they arrive in. An absent or unreadable array is
/// not an error: the sweep falls back to a width the caller supplies.
void ExtractWidths(const VtValue& value, std::vector<float>& out)
{
    out.clear();
    if (value.IsHolding<VtFloatArray>()) {
        const VtFloatArray& widths = value.UncheckedGet<VtFloatArray>();
        out.assign(widths.begin(), widths.end());
    } else if (value.IsHolding<VtDoubleArray>()) {
        const VtDoubleArray& widths = value.UncheckedGet<VtDoubleArray>();
        out.reserve(widths.size());
        for (const double width : widths) {
            out.push_back(static_cast<float>(width));
        }
    }
}

/// Normals, whatever precision they arrive in, as interleaved xyz.
bool ExtractNormals(const VtValue& value, std::vector<float>& out)
{
    // Points and normals are both arrays of 3-vectors, and read the same way.
    return ExtractPoints(value, out);
}

GfVec3f DisplayColor(HdSceneDelegate* delegate, const SdfPath& id)
{
    const VtValue value = delegate->Get(id, HdTokens->displayColor);
    if (value.IsHolding<VtVec3fArray>()) {
        const VtVec3fArray& colors = value.UncheckedGet<VtVec3fArray>();
        if (!colors.empty()) {
            return colors[0];
        }
    }
    return GfVec3f(0.5f, 0.5f, 0.5f);
}

/// A curve set's evaluated polylines as the primitives they became: segments,
/// or the rings of a swept tube or the rows of a ribbon, `perPoint` vertices to
/// each point and `perSpan` triangles between two.
struct CurveLayout {
    const std::vector<int>& vertexCounts;
    bool periodic = false;
    bool segments = false;
    std::size_t perPoint = 0;
    std::size_t perSpan = 1;

    std::size_t Spans(std::size_t curve) const
    {
        const auto count = static_cast<std::size_t>(vertexCounts[curve]);
        return periodic ? count : count - 1;
    }
};

CurveLayout MakeLayout(const std::vector<int>& vertexCounts, bool periodic,
                       const hdclaude::MeshPrototype& prototype)
{
    CurveLayout layout{vertexCounts, periodic, prototype.IsCurve(), 0, 1};
    if (layout.segments) {
        return layout;
    }
    // A closed curve's first ring is repeated, so that the coordinate along it
    // can reach one.
    std::size_t rings = 0;
    std::size_t spans = 0;
    for (std::size_t curve = 0; curve < vertexCounts.size(); ++curve) {
        spans += layout.Spans(curve);
        rings += layout.Spans(curve) + 1;
    }
    layout.perPoint = rings == 0 ? 0 : prototype.VertexCount() / rings;
    layout.perSpan = spans == 0 ? 0 : prototype.TriangleCount() / spans;
    return layout;
}

/// One element per point of the polylines, laid out over their primitives: two
/// per segment, or one per vertex.
std::vector<std::uint32_t> OverPoints(const CurveLayout& layout,
                                      const std::vector<std::uint32_t>& points,
                                      std::size_t width)
{
    std::vector<std::uint32_t> out;
    std::size_t base = 0;
    const auto append = [&](std::size_t point) {
        const auto from = points.begin() + static_cast<std::ptrdiff_t>(point * width);
        out.insert(out.end(), from, from + static_cast<std::ptrdiff_t>(width));
    };
    for (std::size_t curve = 0; curve < layout.vertexCounts.size(); ++curve) {
        const auto count = static_cast<std::size_t>(layout.vertexCounts[curve]);
        if ((base + count) * width > points.size()) {
            return {};
        }
        for (std::size_t span = 0; span < layout.Spans(curve); ++span) {
            if (layout.segments) {
                append(base + span);
                append(base + (span + 1) % count);
            }
        }
        for (std::size_t ring = 0;
             !layout.segments && ring <= layout.Spans(curve); ++ring) {
            for (std::size_t i = 0; i < layout.perPoint; ++i) {
                append(base + ring % count);
            }
        }
        base += count;
    }
    return out;
}

/// One element per curve, repeated for each of its primitives.
std::vector<std::uint32_t> OverCurves(const CurveLayout& layout,
                                      const std::vector<std::uint32_t>& curves,
                                      std::size_t width)
{
    std::vector<std::uint32_t> out;
    for (std::size_t curve = 0; curve < layout.vertexCounts.size(); ++curve) {
        const auto from = curves.begin() + static_cast<std::ptrdiff_t>(curve * width);
        for (std::size_t i = 0; i < layout.Spans(curve) * layout.perSpan; ++i) {
            out.insert(out.end(), from, from + static_cast<std::ptrdiff_t>(width));
        }
    }
    return out;
}

}  // namespace

HdClaudeBasisCurves::HdClaudeBasisCurves(const SdfPath& id) : HdBasisCurves(id) {}

HdClaudeBasisCurves::~HdClaudeBasisCurves() = default;

HdDirtyBits HdClaudeBasisCurves::GetInitialDirtyBitsMask() const
{
    return HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyPoints |
           HdChangeTracker::DirtyWidths | HdChangeTracker::DirtyNormals |
           HdChangeTracker::DirtyPrimvar |
           HdChangeTracker::DirtyTransform | HdChangeTracker::DirtyVisibility |
           HdChangeTracker::DirtyMaterialId | HdChangeTracker::DirtyInstancer |
           HdChangeTracker::DirtyCategories;
}

void HdClaudeBasisCurves::_InitRepr(const TfToken& reprToken,
                                    HdDirtyBits* dirtyBits)
{
    TF_UNUSED(reprToken);
    TF_UNUSED(dirtyBits);
}

HdDirtyBits HdClaudeBasisCurves::_PropagateDirtyBits(HdDirtyBits bits) const
{
    return bits;
}

void HdClaudeBasisCurves::Finalize(HdRenderParam* renderParam)
{
    if (auto* param = dynamic_cast<HdClaudeRenderParam*>(renderParam)) {
        if (param->SceneStore() != nullptr) {
            param->SceneStore()->RemoveMesh(GetId());
        }
    }
}

void HdClaudeBasisCurves::Sync(HdSceneDelegate* sceneDelegate,
                               HdRenderParam* renderParam,
                               HdDirtyBits* dirtyBits, const TfToken& reprToken)
{
    TF_UNUSED(reprToken);
    auto* param = dynamic_cast<HdClaudeRenderParam*>(renderParam);
    if (param == nullptr || param->SceneStore() == nullptr) {
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }
    const SdfPath& id = GetId();

    // The instancer this curve set belongs to, before any transform is read.
    // Exactly as for a mesh: an rprim learns its instancer only by asking, and
    // skipping this draws a point-instanced prototype once at its own
    // transform.
    _UpdateInstancer(sceneDelegate, dirtyBits);
    HdInstancer::_SyncInstancerAndParents(sceneDelegate->GetRenderIndex(),
                                          GetInstancerId());

    if (HdChangeTracker::IsDirty(*dirtyBits)) {
        SetMaterialId(sceneDelegate->GetMaterialId(id));
    }

    const HdBasisCurvesTopology topology = GetBasisCurvesTopology(sceneDelegate);

    std::vector<float> points;
    if (!ExtractPoints(sceneDelegate->Get(id, HdTokens->points), points)) {
        TF_WARN("hdClaude: curves <%s> have no readable points", id.GetText());
        param->SceneStore()->RemoveMesh(id);
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }

    std::vector<float> widths;
    ExtractWidths(sceneDelegate->Get(id, HdTokens->widths), widths);

    // The fallback is the same figure UsdGeomCurves documents as its default
    // width, so a curve set that authors none is drawn at the size the
    // schema says it has rather than at one chosen here.
    constexpr float kDefaultWidth = 1.0f;

    // Which interpolation the vertices are authored for.
    //
    // UsdImaging's NURBS adapter reports linear/linear/nonperiodic and draws the
    // control cage rather than the evaluated curve, so a NurbsCurves prim
    // reaches every Hydra renderer as a polyline and needs no evaluation. A
    // cubic set does: its control points are not on the curve, and a B-spline's
    // are not even close to it -- a strand of hair starts a sixth of the way
    // into its own control polygon.
    hdclaude::CurveBasis basis = hdclaude::CurveBasis::Linear;
    if (topology.GetCurveType() != HdTokens->linear) {
        const TfToken& authored = topology.GetCurveBasis();
        if (authored == HdTokens->bSpline) {
            basis = hdclaude::CurveBasis::BSpline;
        } else if (authored == HdTokens->catmullRom) {
            basis = hdclaude::CurveBasis::CatmullRom;
        } else if (authored == HdTokens->bezier) {
            basis = hdclaude::CurveBasis::Bezier;
        } else {
            // Named rather than guessed at. A basis this renderer does not know
            // is not one of the three UsdGeomBasisCurves defines, and sweeping
            // it as though it were would put a curve in the picture that the
            // asset did not author.
            TF_WARN("hdClaude: curves <%s> use basis '%s', which hdClaude does "
                    "not evaluate; they are not drawn",
                    id.GetText(), authored.GetText());
            param->SceneStore()->RemoveMesh(id);
            *dirtyBits = HdChangeTracker::Clean;
            return;
        }
    }

    const VtIntArray counts = topology.GetCurveVertexCounts();
    const std::vector<int> vertexCounts(counts.begin(), counts.end());
    const TfToken& wrap = topology.GetCurveWrap();
    const bool periodic = wrap == HdTokens->periodic;

    // `pinned` is a third wrap mode, and it is not periodic with a different
    // name: it repeats phantom control points at each end so the curve reaches
    // its first and last vertex, which changes the segment count and the
    // indices every segment reads. Refused by name until it is implemented,
    // rather than drawn as a nonperiodic curve that would be short at both ends.
    if (basis != hdclaude::CurveBasis::Linear && wrap == HdTokens->pinned) {
        TF_WARN("hdClaude: curves <%s> are pinned, which hdClaude does not "
                "evaluate yet; they are not drawn",
                id.GetText());
        param->SceneStore()->RemoveMesh(id);
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }

    std::string reason;

    // Normals make the set ribbons rather than tubes: "Curves with both widths
    // and normals are imaged as ribbons oriented in the direction of the
    // interpolated normal vectors" (UsdGeomBasisCurves, Tubes and Ribbons).
    // Read with their interpolation, which on a cubic curve decides how they
    // are interpolated -- vertex through the basis, varying linearly across
    // each segment -- and how many there must be. A set with normals and no
    // widths is still a ribbon, at the default width, as Storm draws it.
    std::vector<float> normals;
    hdclaude::CurveInterpolation normalsInterpolation =
        hdclaude::CurveInterpolation::Vertex;
    {
        const std::pair<HdInterpolation, hdclaude::CurveInterpolation> kinds[] = {
            {HdInterpolationVertex, hdclaude::CurveInterpolation::Vertex},
            {HdInterpolationVarying, hdclaude::CurveInterpolation::Varying},
            {HdInterpolationUniform, hdclaude::CurveInterpolation::Uniform},
            {HdInterpolationConstant, hdclaude::CurveInterpolation::Constant},
            {HdInterpolationFaceVarying, hdclaude::CurveInterpolation::Vertex},
        };
        for (const auto& [interpolation, kind] : kinds) {
            for (const HdPrimvarDescriptor& descriptor :
                 GetPrimvarDescriptors(sceneDelegate, interpolation)) {
                if (descriptor.name != HdTokens->normals) {
                    continue;
                }
                if (interpolation == HdInterpolationFaceVarying) {
                    // Curves have no faces, so UsdGeomBasisCurves defines no
                    // face-varying data for them.
                    TF_WARN("hdClaude: curves <%s> author face-varying "
                            "normals, which curves do not have; they are not "
                            "drawn",
                            id.GetText());
                    param->SceneStore()->RemoveMesh(id);
                    *dirtyBits = HdChangeTracker::Clean;
                    return;
                }
                if (ExtractNormals(sceneDelegate->Get(id, descriptor.name),
                                   normals) &&
                    !normals.empty()) {
                    normalsInterpolation = kind;
                }
            }
            if (!normals.empty()) {
                break;
            }
        }
    }
    const bool ribbons = !normals.empty();

    // The cubic bases evaluated to polylines, which is what the sweep takes.
    // A linear set passes through untouched, so this is unconditional.
    const hdclaude::CurvePolylines evaluated = hdclaude::EvaluateCurves(
        vertexCounts, points, widths, normals, normalsInterpolation, basis,
        periodic, param->CurveSegmentSamples(), &reason);
    if (!evaluated.Valid()) {
        TF_WARN("hdClaude: curves <%s> were not evaluated: %s", id.GetText(),
                reason.c_str());
        param->SceneStore()->RemoveMesh(id);
        *dirtyBits = HdChangeTracker::Clean;
        return;
    }

    HdClaudeMeshEntry entry;
    entry.primId = GetPrimId();
    entry.prototype.debugName = id.GetString();

    if (ribbons) {
        // A ribbon is flat, so a span of one is a quad across the curve: two
        // triangles, the strip Storm draws, whichever way tubes are drawn.
        // Built as a mesh, it is intersected, shaded and two-sided as every
        // mesh is, with the authored normal as its shading normal.
        std::size_t unoriented = 0;
        const hdclaude::CurveMesh ribbon = hdclaude::RibbonCurves(
            evaluated.vertexCounts, evaluated.points, evaluated.widths,
            evaluated.normals, kDefaultWidth, periodic, &unoriented, &reason);
        if (!ribbon.Valid()) {
            TF_WARN("hdClaude: curves <%s> were not built as ribbons: %s",
                    id.GetText(), reason.c_str());
            param->SceneStore()->RemoveMesh(id);
            *dirtyBits = HdChangeTracker::Clean;
            return;
        }
        if (unoriented != 0) {
            // Drawn, but with no width where the asset gives no orientation,
            // and said so: the normals are the asset's to fix.
            TF_WARN("hdClaude: curves <%s> have %zu of %zu evaluated points "
                    "whose normal is zero or along the curve, so the ribbon "
                    "has no orientation there and is drawn with no width",
                    id.GetText(), unoriented, evaluated.points.size() / 3);
        }
        entry.prototype.positions = ribbon.positions;
        entry.prototype.indices = ribbon.indices;
        entry.prototype.normals = ribbon.normals;
        entry.prototype.normalsPerCorner = false;
        entry.prototype.uvs = ribbon.uvs;
        entry.prototype.uvsPerCorner = false;
    } else if (param->ImplicitCurves()) {
        // The segments themselves, intersected in the traversal kernel: no
        // triangles, no `sides`, and no facets. A strand is a cone with a
        // sphere at each end and the renderer hits that shape rather than an
        // approximation of it.
        entry.prototype.segments = hdclaude::CurveSegments(
            evaluated.vertexCounts, evaluated.points, evaluated.widths,
            kDefaultWidth, periodic, &reason);
        if (entry.prototype.segments.empty()) {
            TF_WARN("hdClaude: curves <%s> produced no segments: %s",
                    id.GetText(), reason.c_str());
            param->SceneStore()->RemoveMesh(id);
            *dirtyBits = HdChangeTracker::Clean;
            return;
        }
    } else {
        const hdclaude::CurveMesh swept = hdclaude::SweepCurves(
            evaluated.vertexCounts, evaluated.points, evaluated.widths,
            kDefaultWidth, param->CurveSides(), periodic, &reason);
        if (!swept.Valid()) {
            // Reported by name and dropped, rather than drawn as something
            // else. A curve hdClaude cannot sweep is a curve the scene should
            // hear about.
            TF_WARN("hdClaude: curves <%s> were not swept: %s", id.GetText(),
                    reason.c_str());
            param->SceneStore()->RemoveMesh(id);
            *dirtyBits = HdChangeTracker::Clean;
            return;
        }
        entry.prototype.positions = swept.positions;
        entry.prototype.indices = swept.indices;
        entry.prototype.normals = swept.normals;
        entry.prototype.normalsPerCorner = false;
        entry.prototype.uvs = swept.uvs;
        entry.prototype.uvsPerCorner = false;
    }
    entry.prototype.opacity = hdclaude::OpacityClass::Opaque;
    entry.visible = sceneDelegate->GetVisible(id);
    entry.rayVisibility = HdClaudeRayVisibility(sceneDelegate, id);
    entry.material = GetMaterialId();

    // Unbound curves share the one displayColor material, as unbound meshes
    // do, and every placement carries the prim's colour for it to read.
    const GfVec3f color = DisplayColor(sceneDelegate, id);
    std::copy(color.data(), color.data() + 3, entry.displayColor);
    if (entry.material.IsEmpty()) {
        entry.material = HdClaudeDisplayColorMaterialPath();
    }

    const GfMatrix4d curveTransform = sceneDelegate->GetTransform(id);
    if (GetInstancerId().IsEmpty()) {
        entry.transforms.push_back(ToTransform(curveTransform));
    } else {
        const VtMatrix4dArray transforms = HdClaudeInstancePlacements(
            sceneDelegate, id, GetInstancerId(), param->StageStats(),
            &entry.instancingDepth);
        entry.transforms.reserve(transforms.size());
        for (const GfMatrix4d& matrix : transforms) {
            entry.transforms.push_back(ToTransform(curveTransform * matrix));
        }
        if (entry.transforms.empty()) {
            param->SceneStore()->RemoveMesh(id);
            *dirtyBits = HdChangeTracker::Clean;
            return;
        }
    }

    // Where they are carried while the shutter is open. What their points do in
    // it is not read yet (docs/motion-blur.md).
    entry.motion = HdClaudeMotionOfPlacements(sceneDelegate, id, GetInstancerId(),
                                              param->Shutter(),
                                              entry.transforms.size());

    // --- Primvars -------------------------------------------------------------
    //
    // The curves' own `st` -- on hair, usually where the strand grows on the
    // skin -- and whatever else the material reads by name. Evaluated with the
    // points: vertex data through the basis, varying data linearly along each
    // segment.
    {
        static const TfToken st("st");
        static const TfToken uv("uv");
        std::vector<hdclaude::PrimvarRead> reads =
            param->SceneStore()->PrimvarsRead({entry.material});
        entry.primvarReads = reads;
        const auto have = [&](const TfToken& name) {
            for (const HdInterpolation interpolation :
                 {HdInterpolationConstant, HdInterpolationUniform,
                  HdInterpolationVarying, HdInterpolationVertex}) {
                for (const HdPrimvarDescriptor& descriptor :
                     GetPrimvarDescriptors(sceneDelegate, interpolation)) {
                    if (descriptor.name == name) {
                        return true;
                    }
                }
            }
            return false;
        };
        const hdclaude::PrimvarRead coordinates{
            (have(st) || !have(uv) ? st : uv).GetString(), {2, false}};
        reads.erase(std::remove(reads.begin(), reads.end(), coordinates),
                    reads.end());
        reads.push_back(coordinates);

        const CurveLayout layout =
            MakeLayout(evaluated.vertexCounts, periodic, entry.prototype);
        const std::size_t primitives = entry.prototype.PrimitiveCount();
        for (HdClaudePrimvar& primvar : HdClaudeFindPrimvars(
                 sceneDelegate, id, GetInstancerId(), reads)) {
            const std::size_t width = primvar.values.kind.components;
            const bool isCoordinates = primvar.name == coordinates.name &&
                                       primvar.values.kind == coordinates.kind;
            hdclaude::PrimvarInterpolation over =
                hdclaude::PrimvarInterpolation::Constant;
            std::vector<std::uint32_t> values;
            std::string why;
            switch (primvar.interpolation) {
                case HdInterpolationConstant:
                    if (primvar.values.Count() == 1) {
                        values = std::move(primvar.values.bits);
                    }
                    break;
                case HdInterpolationInstance:
                    over = hdclaude::PrimvarInterpolation::Instance;
                    if (primvar.values.Count() == entry.transforms.size()) {
                        values = std::move(primvar.values.bits);
                    }
                    break;
                case HdInterpolationUniform:
                    over = hdclaude::PrimvarInterpolation::Primitive;
                    if (primvar.values.Count() == vertexCounts.size()) {
                        values = OverCurves(layout, primvar.values.bits, width);
                    }
                    break;
                case HdInterpolationFaceVarying:
                    why = "it is face-varying, and curves have no faces";
                    break;
                default: {
                    over = layout.segments ? hdclaude::PrimvarInterpolation::Corner
                                           : hdclaude::PrimvarInterpolation::Vertex;
                    if (primvar.values.kind.integer) {
                        // An integer has nothing between two values, so it can
                        // vary only where the curve's own points are the ends
                        // of its segments.
                        if (basis != hdclaude::CurveBasis::Linear) {
                            why = "it is an integer that varies along a cubic "
                                  "curve, whose segments end between its points";
                        } else if (primvar.values.Count() == points.size() / 3) {
                            values = OverPoints(layout, primvar.values.bits, width);
                        }
                        break;
                    }
                    primvar.values.SetFloats(hdclaude::EvaluateCurvePrimvar(
                        vertexCounts, primvar.values.Floats(),
                        static_cast<int>(width),
                        primvar.interpolation == HdInterpolationVarying
                            ? hdclaude::CurveInterpolation::Varying
                            : hdclaude::CurveInterpolation::Vertex,
                        basis, periodic, param->CurveSegmentSamples(), "values",
                        &why));
                    values = OverPoints(layout, primvar.values.bits, width);
                    break;
                }
            }
            if (values.empty()) {
                HdClaudeReportPrimvar(
                    id, primvar.name,
                    !why.empty() ? why
                                 : "it has " +
                                       std::to_string(primvar.values.Count()) +
                                       " values, which is not what the curves "
                                       "need for its interpolation");
                continue;
            }
            if (!isCoordinates) {
                entry.prototype.primvars.push_back(
                    HdClaudeMakePrimvar(primvar, over, std::move(values)));
                continue;
            }

            // Coordinates have two layouts: one pair a primitive or a vertex,
            // or one for each corner.
            const bool segments = layout.segments;
            bool perCorner = over == hdclaude::PrimvarInterpolation::Corner;
            if (over == hdclaude::PrimvarInterpolation::Constant ||
                over == hdclaude::PrimvarInterpolation::Instance ||
                (!segments && over == hdclaude::PrimvarInterpolation::Primitive)) {
                if (over == hdclaude::PrimvarInterpolation::Instance) {
                    HdClaudeReportPrimvar(id, primvar.name,
                                          "texture coordinates with one value an "
                                          "instance are not supported");
                    continue;
                }
                perCorner = !segments;
                const std::size_t repeat = segments ? 1 : 3;
                std::vector<std::uint32_t> spread;
                spread.reserve(primitives * repeat * 2);
                for (std::size_t i = 0; i < primitives * repeat; ++i) {
                    const std::size_t from =
                        over == hdclaude::PrimvarInterpolation::Constant ? 0
                                                                         : i / repeat;
                    spread.push_back(values[from * 2]);
                    spread.push_back(values[from * 2 + 1]);
                }
                values = std::move(spread);
            }
            std::vector<float>& uvs = entry.prototype.uvs.Mutable();
            uvs.resize(values.size());
            std::memcpy(uvs.data(), values.data(), values.size() * sizeof(float));
            entry.prototype.uvsPerCorner = perCorner;
        }
    }

    // Which light links and shadow links include each placement.
    entry.instanceCategories = HdClaudeRprimCategories(
        sceneDelegate, id, GetInstancerId(), entry.transforms.size());

    HdClaudeTrace("curves <%s>: %zu strands -> %zu vertices, %zu triangles, "
                  "%zu instances",
                  id.GetText(), vertexCounts.size(),
                  entry.prototype.VertexCount(),
                  entry.prototype.TriangleCount(), entry.transforms.size());
    param->SceneStore()->PublishMesh(id, std::move(entry));
    *dirtyBits = HdChangeTracker::Clean;
}

PXR_NAMESPACE_CLOSE_SCOPE
