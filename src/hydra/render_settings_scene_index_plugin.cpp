#include "render_settings_scene_index_plugin.h"

#include "pxr/imaging/hd/sceneIndexPluginRegistry.h"
#include "pxr/imaging/hdsi/renderSettingsFilteringSceneIndex.h"

PXR_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PRIVATE_TOKENS(
    _tokens,
    ((sceneIndexPluginName, "HdClaude_RenderSettingsSceneIndexPlugin")));

/// Spelled exactly as the display name in resources/plugInfo.json, which is
/// what the registry matches on.
static const char* const kRendererDisplayName = "Claude GPU Path Tracer";

TF_REGISTRY_FUNCTION(TfType)
{
    HdSceneIndexPluginRegistry::Define<HdClaude_RenderSettingsSceneIndexPlugin>();
}

TF_REGISTRY_FUNCTION(HdSceneIndexPlugin)
{
    // At the start of phase 1, where hdPrman places it.
    const HdSceneIndexPluginRegistry::InsertionPhase insertionPhase = 1;
    HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
        kRendererDisplayName, _tokens->sceneIndexPluginName,
        /* inputArgs = */ nullptr, insertionPhase,
        HdSceneIndexPluginRegistry::InsertionOrderAtStart);
}

HdClaude_RenderSettingsSceneIndexPlugin::HdClaude_RenderSettingsSceneIndexPlugin() =
    default;

HdSceneIndexBaseRefPtr HdClaude_RenderSettingsSceneIndexPlugin::_AppendSceneIndex(
    const HdSceneIndexBaseRefPtr& inputScene,
    const HdContainerDataSourceHandle& inputArgs)
{
    TF_UNUSED(inputArgs);
    // No arguments: every namespaced setting is kept, and no fallback prim is
    // added -- a stage with no settings prim says nothing, and the renderer's
    // own settings stand.
    return HdsiRenderSettingsFilteringSceneIndex::New(inputScene, nullptr);
}

PXR_NAMESPACE_CLOSE_SCOPE
