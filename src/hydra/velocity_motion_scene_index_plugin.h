#pragma once

// Velocities, turned into motion the way OpenUSD turns them for every renderer.
//
// UsdGeom lets points and instances author a velocity instead of a second set of
// positions, which is the only way to give a mesh whose topology changes from
// frame to frame -- water, above all -- any motion at all. OpenUSD ships
// `HdsiVelocityMotionResolvingSceneIndex`, which answers what the positions are
// at any time in the shutter, and inserts it for no renderer. This plugin
// inserts it for hdClaude (docs/motion-blur.md).

#include "pxr/imaging/hd/sceneIndexPlugin.h"
#include "pxr/pxr.h"

PXR_NAMESPACE_OPEN_SCOPE

class HdClaude_VelocityMotionSceneIndexPlugin final : public HdSceneIndexPlugin {
  public:
    HdClaude_VelocityMotionSceneIndexPlugin();

  protected:
    HdSceneIndexBaseRefPtr _AppendSceneIndex(
        const HdSceneIndexBaseRefPtr& inputScene,
        const HdContainerDataSourceHandle& inputArgs) override;
};

PXR_NAMESPACE_CLOSE_SCOPE
