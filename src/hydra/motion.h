#pragma once

// What moves while the shutter is open, as Hydra's data sources give it
// (docs/motion-blur.md).

#include "hdclaude/gpu/scene.h"

#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/vt/value.h"
#include "pxr/imaging/hd/dataSource.h"
#include "pxr/imaging/hd/sceneDelegate.h"
#include "pxr/pxr.h"
#include "pxr/usd/sdf/path.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

/// When the shutter opens and closes, in frames from the one being rendered, as
/// `UsdGeomCamera` authors it. Closed at once, the default, blurs nothing.
struct HdClaudeShutter {
    double open = 0.0;
    double close = 0.0;

    bool Blurs() const { return close > open; }
    /// The frame offset at `u`, 0 as it opens and 1 as it closes.
    float At(double u) const
    {
        return static_cast<float>(open + (close - open) * u);
    }
    bool operator==(const HdClaudeShutter& other) const
    {
        return open == other.open && close == other.close;
    }
    bool operator!=(const HdClaudeShutter& other) const { return !(*this == other); }
};

/// Where a prim's placements are at `keys` evenly spaced times of the shutter,
/// every placement at the first, then every one at the second. Null for one
/// that stays where it is.
struct HdClaudePlacementMotion {
    std::uint32_t keys = 0;
    std::vector<hdclaude::Transform3x4> transforms;
};
using HdClaudePlacementMotionPtr = std::shared_ptr<const HdClaudePlacementMotion>;

/// Prim `id` as the last scene index has it, or null under a host without one.
HdContainerDataSourceHandle HdClaudePrimDataSource(HdSceneDelegate* delegate,
                                                   const SdfPath& id);

/// Whether `source` changes while the shutter is open.
bool HdClaudeMoves(const HdSampledDataSourceHandle& source,
                   const HdClaudeShutter& shutter);

/// The prim's world transform `offset` frames from now. False when it has none.
bool HdClaudeTransformAt(const HdContainerDataSourceHandle& prim, float offset,
                         GfMatrix4d* out);

/// The value of primvar `name`, or null.
HdSampledDataSourceHandle HdClaudePrimvarSource(
    const HdContainerDataSourceHandle& prim, const TfToken& name);

/// The motion of a prim's placements over the shutter: null when neither it nor
/// what instances it moves.
///
/// As many keys as it takes for a straight line between two of them to follow
/// the motion: two for what goes straight, more for what turns, up to 33.
HdClaudePlacementMotionPtr HdClaudeMotionOfPlacements(
    HdSceneDelegate* delegate, const SdfPath& id, const SdfPath& instancerId,
    const HdClaudeShutter& shutter, std::size_t placements);

/// How far each of `count` points is from where the frame has it, xyz each, at
/// evenly spaced times of the shutter, one entry for each time; or empty when
/// they do not move. Two times for what goes straight, more for what does not.
/// Points whose number changes within the shutter have no motion, and that is
/// said.
std::vector<std::vector<float>> HdClaudeMotionOfPoints(HdSceneDelegate* delegate,
                                          const SdfPath& id,
                                          const HdClaudeShutter& shutter,
                                          std::size_t count);

PXR_NAMESPACE_CLOSE_SCOPE
