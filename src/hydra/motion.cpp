#include "motion.h"

#include "instancer.h"
#include "trace.h"

#include "pxr/base/gf/vec3d.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/gf/vec3h.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/vt/typeHeaders.h"
#include "pxr/imaging/hd/primvarSchema.h"
#include "pxr/imaging/hd/primvarsSchema.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/sceneIndex.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/hd/xformSchema.h"

#include <algorithm>
#include <cmath>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

/// The most keys a motion is given. Between two of them a full turn bends by
/// half a per cent of its radius.
constexpr std::uint32_t kMostKeys = 33;

hdclaude::Transform3x4 ToTransform(const GfMatrix4d& matrix)
{
    hdclaude::Transform3x4 out;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 4; ++column) {
            out.m[row * 4 + column] = static_cast<float>(matrix[column][row]);
        }
    }
    return out;
}

/// Every placement at `offset`, or empty when it cannot be told.
std::vector<hdclaude::Transform3x4> PlacementsAt(HdSceneDelegate* delegate,
                                                 const SdfPath& id,
                                                 HdClaudeInstancer* instancer,
                                                 const HdContainerDataSourceHandle& prim,
                                                 float offset)
{
    std::vector<hdclaude::Transform3x4> out;
    GfMatrix4d own;
    if (!HdClaudeTransformAt(prim, offset, &own)) {
        own = delegate->GetTransform(id);
    }
    if (instancer == nullptr) {
        out.push_back(ToTransform(own));
        return out;
    }
    const VtMatrix4dArray placed = instancer->ComputeInstanceTransforms(id, &offset);
    out.reserve(placed.size());
    for (const GfMatrix4d& matrix : placed) {
        out.push_back(ToTransform(own * matrix));
    }
    return out;
}

/// Whether the middle one of three is where a straight line has it: to a
/// thousandth of the way gone, or of the turn and size.
bool Straight(const std::vector<hdclaude::Transform3x4>& a,
              const std::vector<hdclaude::Transform3x4>& middle,
              const std::vector<hdclaude::Transform3x4>& b)
{
    constexpr float kTolerance = 1.0e-3f;
    for (std::size_t i = 0; i < a.size(); ++i) {
        float size = 0.0f;
        float bent = 0.0f;
        float gone = 0.0f;
        float off = 0.0f;
        for (int k = 0; k < 12; ++k) {
            const float error =
                std::fabs(0.5f * (a[i].m[k] + b[i].m[k]) - middle[i].m[k]);
            if (k % 4 == 3) {
                gone = std::max(gone, std::fabs(b[i].m[k] - a[i].m[k]));
                off = std::max(off, error);
            } else {
                size = std::max(size, std::fabs(a[i].m[k]));
                bent = std::max(bent, error);
            }
        }
        // The last is what single precision leaves of a position.
        const float precision = 4.0e-7f * std::fabs(middle[i].m[3]) +
                                4.0e-7f * std::fabs(middle[i].m[7]) +
                                4.0e-7f * std::fabs(middle[i].m[11]);
        if (bent > kTolerance * size ||
            off > kTolerance * std::max(gone, size) + precision) {
            return false;
        }
    }
    return true;
}

bool PointsAt(const HdSampledDataSourceHandle& source, float offset,
              std::vector<float>* out)
{
    const VtValue value = source->GetValue(offset);
    const auto copy = [&](const auto& points) {
        out->resize(points.size() * 3);
        for (std::size_t i = 0; i < points.size(); ++i) {
            for (int k = 0; k < 3; ++k) {
                (*out)[i * 3 + k] = static_cast<float>(points.cdata()[i][k]);
            }
        }
        return true;
    };
    return value.IsHolding<VtVec3fArray>()   ? copy(value.UncheckedGet<VtVec3fArray>())
           : value.IsHolding<VtVec3dArray>() ? copy(value.UncheckedGet<VtVec3dArray>())
           : value.IsHolding<VtVec3hArray>() ? copy(value.UncheckedGet<VtVec3hArray>())
                                             : false;
}

}  // namespace

HdContainerDataSourceHandle HdClaudePrimDataSource(HdSceneDelegate* delegate,
                                                   const SdfPath& id)
{
    const HdSceneIndexBaseRefPtr terminal =
        delegate->GetRenderIndex().GetTerminalSceneIndex();
    return terminal ? terminal->GetPrim(id).dataSource : nullptr;
}

bool HdClaudeMoves(const HdSampledDataSourceHandle& source,
                   const HdClaudeShutter& shutter)
{
    std::vector<HdSampledDataSource::Time> times;
    return source != nullptr && shutter.Blurs() &&
           source->GetContributingSampleTimesForInterval(
               static_cast<float>(shutter.open), static_cast<float>(shutter.close),
               &times);
}

bool HdClaudeTransformAt(const HdContainerDataSourceHandle& prim, float offset,
                         GfMatrix4d* out)
{
    const HdXformSchema xform = HdXformSchema::GetFromParent(prim);
    const HdMatrixDataSourceHandle matrix = xform ? xform.GetMatrix() : nullptr;
    if (!matrix) {
        return false;
    }
    *out = matrix->GetTypedValue(offset);
    return true;
}

HdSampledDataSourceHandle HdClaudePrimvarSource(
    const HdContainerDataSourceHandle& prim, const TfToken& name)
{
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim);
    if (!primvars) {
        return nullptr;
    }
    const HdPrimvarSchema primvar = primvars.GetPrimvar(name);
    return primvar ? primvar.GetPrimvarValue() : nullptr;
}

HdClaudePlacementMotionPtr HdClaudeMotionOfPlacements(
    HdSceneDelegate* delegate, const SdfPath& id, const SdfPath& instancerId,
    const HdClaudeShutter& shutter, std::size_t placements)
{
    if (!shutter.Blurs() || placements == 0) {
        return nullptr;
    }
    const HdContainerDataSourceHandle prim = HdClaudePrimDataSource(delegate, id);
    if (!prim) {
        return nullptr;
    }
    auto* instancer =
        instancerId.IsEmpty()
            ? nullptr
            : dynamic_cast<HdClaudeInstancer*>(
                  delegate->GetRenderIndex().GetInstancer(instancerId));
    const HdXformSchema xform = HdXformSchema::GetFromParent(prim);
    if (!(xform && HdClaudeMoves(xform.GetMatrix(), shutter)) &&
        !(instancer != nullptr && instancer->Moves(shutter))) {
        return nullptr;
    }

    std::vector<std::vector<hdclaude::Transform3x4>> keys;
    const auto at = [&](double u) {
        return PlacementsAt(delegate, id, instancer, prim, shutter.At(u));
    };
    keys.push_back(at(0.0));
    keys.push_back(at(1.0));
    const auto complete = [&](const std::vector<hdclaude::Transform3x4>& key) {
        return key.size() == placements;
    };
    if (!complete(keys[0]) || !complete(keys[1])) {
        TF_WARN("hdClaude: <%s> has another number of placements when the shutter "
                "opens or closes than it has at the frame, so it is not blurred.",
                id.GetText());
        return nullptr;
    }
    // Halved until every half is straight.
    while (keys.size() < kMostKeys) {
        const std::size_t spans = keys.size() - 1;
        std::vector<std::vector<hdclaude::Transform3x4>> finer;
        finer.reserve(spans * 2 + 1);
        bool straight = true;
        for (std::size_t s = 0; s < spans; ++s) {
            std::vector<hdclaude::Transform3x4> middle =
                at((static_cast<double>(s) + 0.5) / static_cast<double>(spans));
            if (!complete(middle)) {
                return nullptr;
            }
            straight = straight && Straight(keys[s], middle, keys[s + 1]);
            finer.push_back(std::move(keys[s]));
            finer.push_back(std::move(middle));
        }
        finer.push_back(std::move(keys[spans]));
        if (straight) {
            // The keys there were, which are every other one of these.
            keys.clear();
            for (std::size_t k = 0; k < finer.size(); k += 2) {
                keys.push_back(std::move(finer[k]));
            }
            break;
        }
        keys = std::move(finer);
    }

    auto motion = std::make_shared<HdClaudePlacementMotion>();
    motion->keys = static_cast<std::uint32_t>(keys.size());
    motion->transforms.reserve(keys.size() * placements);
    for (const std::vector<hdclaude::Transform3x4>& key : keys) {
        motion->transforms.insert(motion->transforms.end(), key.begin(), key.end());
    }
    HdClaudeTrace("motion <%s>: %zu placements at %u times of the shutter",
                  id.GetText(), placements, motion->keys);
    return motion;
}

std::vector<float> HdClaudeMotionOfPoints(HdSceneDelegate* delegate,
                                          const SdfPath& id,
                                          const HdClaudeShutter& shutter,
                                          std::size_t count)
{
    if (!shutter.Blurs()) {
        return {};
    }
    const HdSampledDataSourceHandle source = HdClaudePrimvarSource(
        HdClaudePrimDataSource(delegate, id), HdTokens->points);
    if (!HdClaudeMoves(source, shutter)) {
        return {};
    }
    std::vector<float> opened;
    std::vector<float> closed;
    if (!PointsAt(source, shutter.At(0.0), &opened) ||
        !PointsAt(source, shutter.At(1.0), &closed)) {
        return {};
    }
    if (opened.size() != count * 3 || closed.size() != count * 3) {
        TF_WARN("hdClaude: <%s> has another number of points when the shutter opens "
                "or closes than it has at the frame, so it is not blurred. A mesh "
                "whose points change in number needs `velocities`.",
                id.GetText());
        return {};
    }
    bool moved = false;
    for (std::size_t i = 0; i < closed.size(); ++i) {
        closed[i] -= opened[i];
        moved = moved || closed[i] != 0.0f;
    }
    if (!moved) {
        return {};
    }
    HdClaudeTrace("motion <%s>: %zu points", id.GetText(), count);
    return closed;
}

PXR_NAMESPACE_CLOSE_SCOPE
