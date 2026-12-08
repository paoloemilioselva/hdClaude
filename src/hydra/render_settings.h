// HdClaudeRenderSettings -- the Hydra Bprim behind a UsdRenderSettings prim.
//
// hdClaude reads one thing from it today: `renderingColorSpace`, OpenUSD's
// name for the working colour space ("a renderer's working (linear)
// colorSpace where all the renderer/shader math is expected to happen").
// HdRenderSettings itself pulls every authored attribute during Sync and
// keeps it, including which settings prim is active -- the one a stage's
// `renderSettingsPrimPath` metadata names, or a host chooses -- so the class
// adds nothing but a public constructor. The render pass asks the render index
// for the active one (HdClaudeActiveRenderingColorSpace).

#ifndef HDCLAUDE_HYDRA_RENDER_SETTINGS_H
#define HDCLAUDE_HYDRA_RENDER_SETTINGS_H

#include "pxr/pxr.h"
#include "pxr/imaging/hd/renderSettings.h"

PXR_NAMESPACE_OPEN_SCOPE

class HdRenderIndex;

class HdClaudeRenderSettings final : public HdRenderSettings {
  public:
    explicit HdClaudeRenderSettings(SdfPath const& id) : HdRenderSettings(id) {}

  protected:
    /// Nothing beyond what HdRenderSettings::Sync already pulls and keeps.
    /// Defined here because the base class's own is not exported from
    /// OpenUSD's library (it has no HD_API), so a subclass that relies on it
    /// does not link on Windows.
    void _Sync(HdSceneDelegate* /*sceneDelegate*/, HdRenderParam* /*renderParam*/,
               const HdDirtyBits* /*dirtyBits*/) override
    {
    }
};

/// The `renderingColorSpace` of the active render settings prim, or an empty
/// token when no prim is active or the active one authors none -- in which
/// case, as the schema says, the renderer uses its own default.
TfToken HdClaudeActiveRenderingColorSpace(HdRenderIndex* renderIndex);

PXR_NAMESPACE_CLOSE_SCOPE

#endif  // HDCLAUDE_HYDRA_RENDER_SETTINGS_H
