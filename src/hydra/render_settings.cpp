#include "render_settings.h"

#include "trace.h"

#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/tokens.h"

PXR_NAMESPACE_OPEN_SCOPE

TfToken HdClaudeActiveRenderingColorSpace(HdRenderIndex* renderIndex)
{
    if (renderIndex == nullptr) {
        return TfToken();
    }
    for (const SdfPath& path : renderIndex->GetBprimSubtree(
             HdPrimTypeTokens->renderSettings, SdfPath::AbsoluteRootPath())) {
        const auto* settings = dynamic_cast<const HdRenderSettings*>(
            renderIndex->GetBprim(HdPrimTypeTokens->renderSettings, path));
        HdClaudeTrace("render settings %s: %s, renderingColorSpace '%s'",
                      path.GetText(),
                      settings == nullptr ? "not ours"
                                          : (settings->IsActive() ? "active" : "inactive"),
                      settings == nullptr ? "" : settings->GetRenderingColorSpace().GetText());
        if (settings != nullptr && settings->IsActive()) {
            return settings->GetRenderingColorSpace();
        }
    }
    return TfToken();
}

PXR_NAMESPACE_CLOSE_SCOPE
