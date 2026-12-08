// Marks which render settings prim is active, for hdClaude's renders.
//
// An HdRenderSettings Bprim learns whether it is the active one -- the prim a
// stage's `renderSettingsPrimPath` metadata names, or a host chooses through
// UsdImagingGLEngine::SetActiveRenderSettingsPrimPath -- from the `active` field
// of its scene index data. Nothing fills that field unless
// HdsiRenderSettingsFilteringSceneIndex is in the renderer's scene index
// chain, and OpenUSD inserts it for no renderer by default: hdPrman registers
// it itself. Without it every settings prim reaches hdClaude inactive, and a
// stage's `renderingColorSpace` is never read (render_settings.h).

#pragma once

#include "pxr/imaging/hd/sceneIndexPlugin.h"
#include "pxr/pxr.h"

PXR_NAMESPACE_OPEN_SCOPE

class HdClaude_RenderSettingsSceneIndexPlugin final : public HdSceneIndexPlugin {
  public:
    HdClaude_RenderSettingsSceneIndexPlugin();

  protected:
    HdSceneIndexBaseRefPtr _AppendSceneIndex(
        const HdSceneIndexBaseRefPtr& inputScene,
        const HdContainerDataSourceHandle& inputArgs) override;
};

PXR_NAMESPACE_CLOSE_SCOPE
