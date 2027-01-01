#include "render_delegate.h"
#include "refinement_queue.h"

#include "instancer.h"
#include "trace.h"

#include "camera.h"
#include "cull_volume.h"
#include "light.h"
#include "material.h"
#include "basis_curves.h"
#include "particle_field.h"
#include "mesh.h"
#include "render_buffer.h"
#include "render_settings.h"
#include "render_pass.h"
#include "texture_loader.h"

#include "hdclaude/core/environment.h"
#include "hdclaude/core/sphere_mesh.h"

#include "pxr/base/plug/plugin.h"
#include "pxr/base/plug/registry.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/tf/getenv.h"
#include "pxr/base/tf/staticTokens.h"
#include "pxr/base/tf/stringUtils.h"
#include "pxr/imaging/hd/camera.h"
#include "pxr/imaging/hd/extComputation.h"
#include "pxr/imaging/hd/instancer.h"
#include "pxr/imaging/hd/resourceRegistry.h"
#include "pxr/imaging/hd/tokens.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

PXR_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PRIVATE_TOKENS(_tokens,
                         ((mtlxRenderContext, "mtlx"))
                         (samplesPerPixel)
                         (maxBounces)
                         (samplesPerFrame)
                         (environmentIntensity)
                         (sunIntensity)
                         (fallbackLighting)
                         (fallbackBackground)
                         (upAxis)
                         (metersPerUnit)
                         (exposure)
                         (depthStyle)
                         (reconstruction)
                         (reconstructionPreset)
                         (reconstructionModel)
                         (reconstructionAutoExposure)
                         (lightGeometry)
                         (cameraNearClip)
                         (cameraFarClip)
                         (meniscusHeight)
                         (meniscusContactAngle)
                         (caustics)
                         (causticLamps)
                         (causticPhotons)
                         (causticRadius)
                         (previewDownsample)
                         (previewSamples)
                         (motionBlur)
                         (motionSamples)
                         (cullVolumes)
                         (hostInstanceData)
                         (tlasChunkSize)
                         ((cullVolumePrimType, "cullVolume"))
                         (curveGeometry)
                         (splatTransport)
                         (device)
                         (shaderDirectory)
                         (statsReport)
                         (vulkanValidation)
                         (trace)
                         (profileKernels)
                         (poisonPathState)
                         (dumpShaders)
                         (frameLog)
                         (repeatRenders)
                         (republishAt)
                         (dlssRuntimeDirectory)
                         (denoiser)
                         (denoiserQuality)
                         (denoiserDevice)
                         (denoiserStart)
                         (curveSides)
                         (curveSegmentSamples)
                         (subdivisionLevel)
                         (adaptiveSubdivision)
                         (perFaceSubdivision)
                         (subdivisionEdgePixels)
                         (subdivisionOffScreenLevel)
                         (subdivisionFaceBudget)
                         (subdivisionFollowsCamera)
                         (backgroundRefinement)
                         (retessellate)
                         (sphereRadial)
                         (sphereAxial)
                         (textureQuality)
                         (textureMemoryLimit)
                         (textureCompression)
                         (reloadTextures)
                         (workingColorSpace)
                         (diffuseAlbedo)
                         (specularAlbedo)
                         (roughness));

namespace {

/// Which render setting stands for which environment variable.
///
/// One list rather than a convention, because the two names differ in spelling
/// and a convention that has to be remembered is a convention that drifts: an
/// audit found twelve variables with no setting beside them, every one of them
/// something worth flipping from a viewport rather than by restarting a process.
/// Adding a variable means adding a row here.
const std::vector<std::pair<TfToken, std::string>>& HdClaudeEnvironmentSettings()
{
    static const std::vector<std::pair<TfToken, std::string>> pairs = {
        {_tokens->samplesPerPixel, "HDCLAUDE_SAMPLES_PER_PIXEL"},
        {_tokens->samplesPerFrame, "HDCLAUDE_SAMPLES_PER_FRAME"},
        {_tokens->maxBounces, "HDCLAUDE_MAX_BOUNCES"},
        {_tokens->previewDownsample, "HDCLAUDE_PREVIEW_DOWNSAMPLE"},
        {_tokens->previewSamples, "HDCLAUDE_PREVIEW_SAMPLES"},
        {_tokens->motionBlur, "HDCLAUDE_MOTION_BLUR"},
        {_tokens->motionSamples, "HDCLAUDE_MOTION_SAMPLES"},
        {_tokens->exposure, "HDCLAUDE_EXPOSURE"},
        {_tokens->environmentIntensity, "HDCLAUDE_ENVIRONMENT_INTENSITY"},
        {_tokens->sunIntensity, "HDCLAUDE_SUN_INTENSITY"},
        {_tokens->fallbackLighting, "HDCLAUDE_FALLBACK_LIGHTING"},
        {_tokens->workingColorSpace, "HDCLAUDE_WORKING_COLOR_SPACE"},
        {_tokens->fallbackBackground, "HDCLAUDE_FALLBACK_BACKGROUND"},
        {_tokens->lightGeometry, "HDCLAUDE_LIGHT_GEOMETRY"},
        {HdRenderSettingsTokens->domeLightCameraVisibility,
         "HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY"},
        {_tokens->cameraNearClip, "HDCLAUDE_CAMERA_NEAR_CLIP"},
        {_tokens->cameraFarClip, "HDCLAUDE_CAMERA_FAR_CLIP"},
        {_tokens->meniscusHeight, "HDCLAUDE_MENISCUS_HEIGHT"},
        {_tokens->meniscusContactAngle, "HDCLAUDE_MENISCUS_CONTACT_ANGLE"},
        {_tokens->caustics, "HDCLAUDE_CAUSTICS"},
        {_tokens->causticLamps, "HDCLAUDE_CAUSTIC_LAMPS"},
        {_tokens->causticPhotons, "HDCLAUDE_CAUSTIC_PHOTONS"},
        {_tokens->causticRadius, "HDCLAUDE_CAUSTIC_RADIUS"},
        {_tokens->cullVolumes, "HDCLAUDE_CULL_VOLUMES"},
        {_tokens->hostInstanceData, "HDCLAUDE_HOST_INSTANCE_DATA"},
        {_tokens->tlasChunkSize, "HDCLAUDE_TLAS_CHUNK_SIZE"},
        {_tokens->textureQuality, "HDCLAUDE_TEXTURE_QUALITY"},
        {_tokens->textureMemoryLimit, "HDCLAUDE_TEXTURE_MEMORY_LIMIT"},
        {_tokens->textureCompression, "HDCLAUDE_TEXTURE_COMPRESSION"},
        {_tokens->reloadTextures, "HDCLAUDE_RELOAD_TEXTURES"},
        {_tokens->curveGeometry, "HDCLAUDE_CURVE_GEOMETRY"},
        {_tokens->curveSides, "HDCLAUDE_CURVE_SIDES"},
        {_tokens->curveSegmentSamples, "HDCLAUDE_CURVE_SEGMENT_SAMPLES"},
        {_tokens->subdivisionLevel, "HDCLAUDE_SUBDIVISION_LEVEL"},
        {_tokens->adaptiveSubdivision, "HDCLAUDE_ADAPTIVE_SUBDIVISION"},
        {_tokens->perFaceSubdivision, "HDCLAUDE_PER_FACE_SUBDIVISION"},
        {_tokens->subdivisionEdgePixels, "HDCLAUDE_SUBDIVISION_EDGE_PIXELS"},
        {_tokens->subdivisionOffScreenLevel,
         "HDCLAUDE_SUBDIVISION_OFFSCREEN_LEVEL"},
        {_tokens->subdivisionFaceBudget, "HDCLAUDE_SUBDIVISION_FACE_BUDGET"},
        {_tokens->subdivisionFollowsCamera,
         "HDCLAUDE_SUBDIVISION_FOLLOWS_CAMERA"},
        {_tokens->backgroundRefinement, "HDCLAUDE_BACKGROUND_REFINEMENT"},
        {_tokens->retessellate, "HDCLAUDE_RETESSELLATE"},
        {_tokens->sphereRadial, "HDCLAUDE_SPHERE_RADIAL"},
        {_tokens->sphereAxial, "HDCLAUDE_SPHERE_AXIAL"},
        {_tokens->splatTransport, "HDCLAUDE_SPLAT_TRANSPORT"},
        {_tokens->reconstruction, "HDCLAUDE_RECONSTRUCTION"},
        {_tokens->reconstructionPreset, "HDCLAUDE_RECONSTRUCTION_PRESET"},
        {_tokens->reconstructionModel, "HDCLAUDE_RECONSTRUCTION_MODEL"},
        {_tokens->reconstructionAutoExposure, "HDCLAUDE_DLSS_AUTO_EXPOSURE"},
        {_tokens->upAxis, "HDCLAUDE_UP_AXIS"},
        {_tokens->metersPerUnit, "HDCLAUDE_METERS_PER_UNIT"},
        {_tokens->depthStyle, "HDCLAUDE_DEPTH_STYLE"},
        // The twelve the audit found.
        {_tokens->device, "HDCLAUDE_DEVICE"},
        {_tokens->shaderDirectory, "HDCLAUDE_SHADER_DIR"},
        {_tokens->statsReport, "HDCLAUDE_STATS_REPORT"},
        {_tokens->vulkanValidation, "HDCLAUDE_ENABLE_VULKAN_VALIDATION"},
        {_tokens->trace, "HDCLAUDE_TRACE"},
        {_tokens->profileKernels, "HDCLAUDE_PROFILE_KERNELS"},
        {_tokens->poisonPathState, "HDCLAUDE_POISON_PATH_STATE"},
        {_tokens->dumpShaders, "HDCLAUDE_DUMP_SHADERS"},
        {_tokens->frameLog, "HDCLAUDE_FRAME_LOG"},
        {_tokens->repeatRenders, "HDCLAUDE_REPEAT_RENDERS"},
        {_tokens->republishAt, "HDCLAUDE_REPUBLISH_AT"},
        {_tokens->dlssRuntimeDirectory, "HDCLAUDE_DLSS_RUNTIME_DIR"},
        {_tokens->denoiser, "HDCLAUDE_DENOISER"},
        {_tokens->denoiserQuality, "HDCLAUDE_DENOISER_QUALITY"},
        {_tokens->denoiserDevice, "HDCLAUDE_DENOISER_DEVICE"},
        {_tokens->denoiserStart, "HDCLAUDE_DENOISER_START"},
    };
    return pairs;
}

/// A setting's value as its environment variable would hold it. Empty, which
/// leaves the process's own variable in force, for the types that only this
/// layer reads.
std::string EnvironmentText(const VtValue& value)
{
    if (value.IsHolding<std::string>()) {
        return value.UncheckedGet<std::string>();
    }
    if (value.IsHolding<TfToken>()) {
        return value.UncheckedGet<TfToken>().GetString();
    }
    if (value.IsHolding<bool>()) {
        return value.UncheckedGet<bool>() ? "1" : "0";
    }
    if (value.IsHolding<int>()) {
        return std::to_string(value.UncheckedGet<int>());
    }
    return {};
}

const TfTokenVector kSupportedRprimTypes = {
    HdPrimTypeTokens->mesh,
    // NurbsCurves arrive here too: UsdImaging's adapter reports them as
    // basisCurves with a linear basis, drawing the control cage rather than the
    // evaluated NURBS, so a stage's curves reach every Hydra renderer as
    // polylines.
    HdPrimTypeTokens->basisCurves,
    // UsdVolParticleField3DGaussianSplat, through UsdImaging's ParticleField
    // adapter, which is registered with `includeDerivedPrimTypes` and inserts
    // an rprim of this type. Nothing in the OpenUSD distribution renders one,
    // so what hdClaude draws comes from the schema (docs/gaussian-splats.md).
    HdPrimTypeTokens->particleField,
};

/// Light types hdClaude samples. A type absent from this list is never created
/// by Hydra, so an unsupported light is simply not in the scene rather than
/// present and ignored.
const TfTokenVector kSupportedLightTypes = {
    HdPrimTypeTokens->rectLight,     HdPrimTypeTokens->diskLight,
    HdPrimTypeTokens->sphereLight,   HdPrimTypeTokens->distantLight,
    HdPrimTypeTokens->cylinderLight, HdPrimTypeTokens->domeLight,
};

TfTokenVector MakeSupportedSprimTypes()
{
    TfTokenVector types = {
        HdPrimTypeTokens->camera,
        HdPrimTypeTokens->material,
        HdPrimTypeTokens->extComputation,
        // Published by extensions/cullVolume's UsdImaging adapter. A stage
        // without that plugin simply has none.
        _tokens->cullVolumePrimType,
    };
    types.insert(types.end(), kSupportedLightTypes.begin(),
                 kSupportedLightTypes.end());
    return types;
}

const TfTokenVector kSupportedSprimTypes = MakeSupportedSprimTypes();

bool IsSupportedLightType(const TfToken& type)
{
    return std::find(kSupportedLightTypes.begin(), kSupportedLightTypes.end(),
                     type) != kSupportedLightTypes.end();
}

const TfTokenVector kSupportedBprimTypes = {
    HdPrimTypeTokens->renderBuffer,
    // For `renderingColorSpace`, the stage's working colour space
    // (render_settings.h).
    HdPrimTypeTokens->renderSettings,
};

/// Where the compute kernels live at run time.
///
/// An explicit environment override first, for development. Then the plugin
/// resource directory, so an installed hdClaude is self-contained. Then the
/// build-tree source directory, which is what a developer running from the
/// build gets without configuring anything.
std::filesystem::path ResolveShaderDirectory()
{
    const std::string overridePath =
        hdclaude::EnvironmentValue("HDCLAUDE_SHADER_DIR");
    if (!overridePath.empty()) {
        return std::filesystem::path(overridePath);
    }

    if (PlugPluginPtr plugin =
            PlugRegistry::GetInstance().GetPluginWithName("hdClaude")) {
        const std::filesystem::path resources =
            std::filesystem::path(plugin->GetResourcePath()) / "shaders";
        std::error_code code;
        if (std::filesystem::exists(resources / "shade.comp.glsl", code)) {
            return resources;
        }
    }

    return std::filesystem::path(HDCLAUDE_SHADER_DIR);
}

/// When this plugin's library was loaded.
///
/// A delegate's own timings account for a few seconds of a twenty-second render
/// of an empty stage, so the rest is spent either before it is constructed or
/// after it is destroyed. This is the earliest moment the plugin can observe,
/// and the difference between it and the constructor is everything Hydra, USD
/// and the loader did in between.
const std::chrono::steady_clock::time_point kLibraryLoaded =
    std::chrono::steady_clock::now();

}  // namespace

HdClaudeRenderDelegate::HdClaudeRenderDelegate() : HdRenderDelegate()
{
    Initialize({});
}

HdClaudeRenderDelegate::HdClaudeRenderDelegate(
    const HdRenderSettingsMap& settingsMap)
    : HdRenderDelegate(settingsMap)
{
    Initialize(settingsMap);
}

HdClaudeRenderDelegate::~HdClaudeRenderDelegate()
{
    // Before anything it works on, and before the report of what it took.
    _refinementQueue.reset();

    // The stats report, before anything is released.
    //
    // Written to a file rather than to stdout because the caller that wants it
    // is a script, and a number it has to find in a renderer's console output
    // is a number that breaks the first time anything else prints. Absent the
    // environment variable this costs nothing and says nothing, which is what
    // an ordinary render should get.
    if (const std::string path =
            hdclaude::EnvironmentValue("HDCLAUDE_STATS_REPORT");
        !path.empty()) {
        const std::uint64_t peak =
            _peakDeviceBytes.load(std::memory_order_relaxed);
        const std::uint64_t available =
            _allocator ? _allocator->DeviceLocalBytesAvailable() : 0;
        const std::uint64_t spilled =
            _allocator ? _allocator->DeviceLocalBytesSpilled() : 0;
        if (std::ofstream out{path}; out) {
            const auto& stages = _stageStats;
            out << "deviceBytesPeak " << peak << '\n'
                << "deviceBytesSpilled " << spilled << '\n'
                << "deviceBytesAvailable " << available << '\n'
                << "ingestMs "
                << stages.ingestMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "publishMs "
                << stages.publishMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "instances "
                << stages.instances.load(std::memory_order_relaxed) << '\n'
                << "triangles "
                << stages.triangles.load(std::memory_order_relaxed) << '\n'
                << "blasBuilt "
                << stages.blasBuilt.load(std::memory_order_relaxed)
                << '\n'
                << "blasRefit "
                << stages.blasRefit.load(std::memory_order_relaxed)
                << '\n'
                << "blasReused "
                << stages.blasReused.load(std::memory_order_relaxed)
                << '\n'
                << "texturesUploaded "
                << stages.texturesUploaded.load(std::memory_order_relaxed)
                << '\n'
                << "textureBytesUploaded "
                << stages.textureBytesUploaded.load(std::memory_order_relaxed)
                << '\n'
                << "texturesReused "
                << stages.texturesReused.load(std::memory_order_relaxed)
                << '\n'
                << "texturesOverBudget "
                << stages.texturesOverBudget.load(std::memory_order_relaxed)
                << '\n'
                << "textureBytesOverBudget "
                << stages.textureBytesOverBudget.load(std::memory_order_relaxed)
                << '\n'
                << "texturesCompressed "
                << stages.texturesCompressed.load(std::memory_order_relaxed)
                << '\n'
                << "texturesNotCompressed "
                << stages.texturesNotCompressed.load(std::memory_order_relaxed)
                << '\n'
                << "texturesAuthoredCompressed "
                << stages.texturesAuthoredCompressed.load(std::memory_order_relaxed)
                << '\n'
                << "previewFrames "
                << stages.previewFrames.load(std::memory_order_relaxed)
                << '\n'
                << "denoisedFrames "
                << stages.denoisedFrames.load(std::memory_order_relaxed)
                << '\n'
                << "denoiseMilliseconds "
                << stages.denoiseMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "cameraRays "
                << stages.cameraRays.load(std::memory_order_relaxed) << '\n'
                << "tracedRays "
                << stages.tracedRays.load(std::memory_order_relaxed) << '\n'
                << "shadowRays "
                << stages.shadowRays.load(std::memory_order_relaxed) << '\n'
                << "hitHash "
                << stages.hitHash.load(std::memory_order_relaxed) << '\n'
                << "rayHash "
                << stages.rayHash.load(std::memory_order_relaxed) << '\n'
                << "nonFiniteSamples "
                << stages.nonFiniteSamples.load(std::memory_order_relaxed) << '\n'
                << "fogCrossingsCut "
                << stages.fogCrossingsCut.load(std::memory_order_relaxed) << '\n'
                << "fogStepsCut "
                << stages.fogStepsCut.load(std::memory_order_relaxed) << '\n'
                << "fogMajorantExceeded "
                << stages.fogMajorantExceeded.load(std::memory_order_relaxed) << '\n'
                << "traceMs "
                << stages.traceMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "kernelPrepareMs "
                << stages.kernelPrepareMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelExtendMs "
                << stages.kernelExtendMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelSortMs "
                << stages.kernelSortMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelEnvironmentMs "
                << stages.kernelEnvironmentMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelShadeMs "
                << stages.kernelShadeMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelShadowMs "
                << stages.kernelShadowMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelFilmMs "
                << stages.kernelFilmMs.load(std::memory_order_relaxed)
                << '\n'
                << "kernelPhotonsMs "
                << stages.kernelPhotonsMs.load(std::memory_order_relaxed)
                << '\n'
                << "subdivideMs "
                << stages.subdivideMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "meshesRefined "
                << stages.meshesRefined.load(std::memory_order_relaxed) << '\n'
                << "subdivideInputPoints "
                << stages.subdivideInputPoints.load(std::memory_order_relaxed)
                << '\n'
                << "subdivideOutputPoints "
                << stages.subdivideOutputPoints.load(std::memory_order_relaxed)
                << '\n'
                << "materialMs "
                << stages.materialMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "materialsCompiled "
                << stages.materialsCompiled.load(std::memory_order_relaxed)
                << '\n'
                << "materialsReused "
                << stages.materialsReused.load(std::memory_order_relaxed)
                << '\n'
                << "materialGenerations "
                << stages.materialGenerations.load(std::memory_order_relaxed)
                << '\n'
                << "materialGenerationMs "
                << stages.materialGenerationMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "materialSpirvCompiles "
                << stages.materialSpirvCompiles.load(std::memory_order_relaxed)
                << '\n'
                << "materialSpirvCacheHits "
                << stages.materialSpirvCacheHits.load(std::memory_order_relaxed)
                << '\n'
                << "traversalBuilds "
                << stages.traversalBuilds.load(std::memory_order_relaxed)
                << '\n'
                << "traversalMs "
                << stages.traversalMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "shadePipelines "
                << stages.shadePipelines.load(std::memory_order_relaxed)
                << '\n'
                << "shadePipelineMs "
                << stages.shadePipelineMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "traversalPipelines "
                << stages.traversalPipelines.load(std::memory_order_relaxed)
                << '\n'
                << "traversalPipelineMs "
                << stages.traversalPipelineMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "textureMs "
                << stages.textureMilliseconds.load(std::memory_order_relaxed)
                << '\n'
                << "texturesLoaded "
                << stages.texturesLoaded.load(std::memory_order_relaxed) << '\n'
                << "textureBytes "
                << stages.textureBytes.load(std::memory_order_relaxed) << '\n'
                << "startupVulkanMs "
                << stages.startupVulkanMs.load(std::memory_order_relaxed) << '\n'
                << "startupKernelsMs "
                << stages.startupKernelsMs.load(std::memory_order_relaxed)
                << '\n'
                << "startupMaterialXMs "
                << stages.startupMaterialXMs.load(std::memory_order_relaxed)
                << '\n'
                << "startupFallbackMs "
                << stages.startupFallbackMs.load(std::memory_order_relaxed)
                << '\n';
            // What the device-local peak was made of: per category, its
            // bytes and allocation count at the peak and its bytes now. Still
            // one `key number` a line, which is the whole of this file's
            // contract with the scripts that read it; a category is part of
            // the key, in brackets, and never contains a space.
            if (_allocator) {
                out << "deviceBytesAllocatedPeak "
                    << _allocator->DeviceLocalAllocatedPeak() << '\n';
                for (const auto& category : _allocator->DeviceLocalBreakdown()) {
                    if (category.bytesAtPeak == 0 && category.bytes == 0) {
                        continue;
                    }
                    out << "deviceMemoryPeak[" << category.name << "] "
                        << category.bytesAtPeak << '\n'
                        << "deviceMemoryPeakCount[" << category.name << "] "
                        << category.countAtPeak << '\n'
                        << "deviceMemoryExit[" << category.name << "] "
                        << category.bytes << '\n';
                }
            }
        } else {
            TF_WARN("hdClaude: could not write the stats report to '%s'",
                    path.c_str());
        }
    }

    // Reverse of construction. The path tracer holds buffers owned by the
    // allocator, which belongs to the device; releasing them out of order
    // leaks device memory that only surfaces as a validation message at
    // vkDestroyDevice (docs/implementation-notes.md).
    const auto teardownStart = std::chrono::steady_clock::now();
    _pathTracer.reset();
    _allocator.reset();
    _context.reset();
    // Timed because it is wall time a user waits through: a render of an empty
    // stage costs twenty seconds of which the delegate's own startup is under
    // five, and teardown is one of the two places the rest can be.
    HdClaudeTrace("teardown: %.0f ms releasing the device",
                  std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - teardownStart)
                      .count());
}

void HdClaudeRenderDelegate::SetRenderSetting(const TfToken& key,
                                              const VtValue& value)
{
    const auto held = _settingsMap.find(key);
    const bool changed = held == _settingsMap.end() || held->second != value;
    HdRenderDelegate::SetRenderSetting(key, value);
    if (!changed) {
        return;
    }
    for (const auto& [setting, variable] : HdClaudeEnvironmentSettings()) {
        if (setting == key) {
            hdclaude::SetEnvironmentOverride(variable, EnvironmentText(value));
        }
    }
    if (key == _tokens->trace) {
        HdClaudeUpdateTrace();
    }
    // The device, and what it was created with, is this delegate's for good.
    if (key == _tokens->device || key == _tokens->vulkanValidation ||
        key == _tokens->shaderDirectory ||
        key == _tokens->dlssRuntimeDirectory) {
        TF_WARN("hdClaude: the render setting \"%s\" is read when the renderer "
                "starts. Choose the renderer again for it to take effect.",
                key.GetText());
    }
}

void HdClaudeRenderDelegate::Initialize(const HdRenderSettingsMap& settingsMap)
{
    _store = std::make_unique<HdClaudeSceneStore>();
    _texturePool = std::make_unique<HdClaudeTexturePool>();
    // The cap is set before any material syncs, not when the render pass first
    // reads the setting: a stage whose images do not fit in memory has to be
    // reduced as it loads, and by then the first of them is already decoded.
    _texturePool->SetMaxEdge(
        HdClaudeTextureEdgeCap(TfGetenv("HDCLAUDE_TEXTURE_QUALITY", "high")));
    _resourceRegistry = std::make_shared<HdResourceRegistry>();

    // Seed the defaults for anything the host did not set, so a
    // GetRenderSetting call never falls through to a hard-coded literal at the
    // point of use and disagree with what the settings UI is showing.
    for (const HdRenderSettingDescriptor& descriptor :
         GetRenderSettingDescriptors()) {
        if (settingsMap.find(descriptor.key) == settingsMap.end()) {
            _settingsMap[descriptor.key] = descriptor.defaultValue;
        }
    }

    // Every `HDCLAUDE_*` variable is also a render setting, and this is where
    // the two are reconciled for the layers that cannot ask Hydra anything.
    //
    // `src/gpu` and `src/core` read the environment directly, by design: they
    // know nothing about OpenUSD and must not. So the delegate resolves each
    // setting here -- host value first, environment second -- and pushes the
    // answer into the override those layers consult, before the Vulkan context
    // is built and before anything below caches a flag. A viewport session and
    // a batch render are then configured identically, which is the whole point
    // of the pairing.
    for (const auto& [setting, variable] : HdClaudeEnvironmentSettings()) {
        hdclaude::SetEnvironmentOverride(
            variable, _settingsMap.count(setting) != 0
                          ? EnvironmentText(_settingsMap[setting])
                          : std::string());
    }
    HdClaudeUpdateTrace();

    try {
        hdclaude::VulkanContextOptions options;
        // Through `EnvironmentFlag`, which every layer shares, so that this
        // agrees with the trace about what a value means -- including the
        // trailing space cmd leaves on `set VAR=1 && program`.
        options.enableValidation =
            hdclaude::EnvironmentFlag("HDCLAUDE_ENABLE_VULKAN_VALIDATION");
        options.preferredDeviceName = hdclaude::EnvironmentValue("HDCLAUDE_DEVICE");

        // NGX will not initialise without instance and device extensions of its
        // own, and they can only be enabled while the instance and the device
        // are being created -- so an interactive frame that asks to be
        // reconstructed, much later, cannot arrange them. Installing the
        // provider here is what makes reconstruction possible at all; the
        // decision to *use* it stays with the render settings.
        //
        // Unconditional, and safe to be: without the SDK it names nothing, and
        // the context enables only extensions the chosen device actually has.
        // It is consulted during bootstrap alone, so a local outliving the
        // constructor is all its lifetime has to cover.
        const hdclaude::NgxRequirementProvider ngxProvider;
        options.requirementProviders.push_back(&ngxProvider);

        const auto vulkanStart = std::chrono::steady_clock::now();
        _context = std::make_unique<hdclaude::VulkanContext>(options);
        _allocator = std::make_unique<hdclaude::VulkanAllocator>(*_context);
        const auto kernelsStart = std::chrono::steady_clock::now();
        HdClaudeAddMilliseconds(
            _stageStats.startupVulkanMs,
            std::chrono::duration<double, std::milli>(kernelsStart - vulkanStart)
                .count());

        _pathTracer = std::make_unique<hdclaude::PathTracer>(
            *_context, *_allocator, ResolveShaderDirectory());
        HdClaudeAddMilliseconds(
            _stageStats.startupKernelsMs,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - kernelsStart)
                .count());
    } catch (const std::exception& error) {
        // Reported, not thrown. Hydra creates a delegate while switching
        // renderers inside a running usdview; an exception here takes the
        // application down instead of showing an empty viewport and a reason.
        _initializationError =
            std::string("the Vulkan backend did not start: ") + error.what();
        TF_RUNTIME_ERROR("hdClaude: %s", _initializationError.c_str());
        _pathTracer.reset();
        _allocator.reset();
        _context.reset();
    }

    if (_pathTracer) {
        const auto materialXStart = std::chrono::steady_clock::now();
        _materialCompiler = std::make_unique<HdClaudeMaterialCompiler>(
            _pathTracer->ShadeKernelSource(),
            _pathTracer->DisplaceKernelSource(),
            _pathTracer->ExtendKernelSource(),
            _pathTracer->ShadowKernelSource());
        _materialCompiler->SetStageStats(&_stageStats);
        const auto fallbackStart = std::chrono::steady_clock::now();
        HdClaudeAddMilliseconds(
            _stageStats.startupMaterialXMs,
            std::chrono::duration<double, std::milli>(fallbackStart -
                                                      materialXStart)
                .count());

        // The fallback is compiled up front so that a material failure during
        // Sync has something to fall back *to*. Compiling it lazily on first
        // failure would put the compile at exactly the moment the renderer is
        // already in trouble.
        hdclaude::CompiledMaterial fallback = _materialCompiler->CompileDiffuse(
            GfVec3f(0.5f, 0.5f, 0.5f), "hdclaude_fallback");
        if (fallback.spirv.empty()) {
            _initializationError =
                "the fallback material did not compile; see the errors above";
        } else {
            _store->SetFallbackMaterial(std::move(fallback));
        }

        // And the one material every unbound mesh and curve set shares, up
        // front for the same reason: it is needed by the first unbound prim,
        // and Hydra syncs those in parallel, so a lazy compile would be raced
        // for by every one of them.
        HdClaudeMaterialEntry displayColor;
        displayColor.compiled =
            _materialCompiler->CompileDisplayColor("hdclaude_display_color");
        if (displayColor.compiled.spirv.empty()) {
            displayColor.fallbackReason =
                "the displayColor material did not compile; unbound geometry "
                "is shaded with the fallback";
        }
        _store->PublishMaterial(HdClaudeDisplayColorMaterialPath(),
                                std::move(displayColor));
        HdClaudeAddMilliseconds(
            _stageStats.startupFallbackMs,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - fallbackStart)
                .count());
        HdClaudeTrace(
            "startup: %.0f ms before this delegate was constructed, then "
            "%.0f ms vulkan, %.0f ms kernels, %.0f ms materialx, "
            "%.0f ms fallback material",
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - kLibraryLoaded)
                    .count() -
                _stageStats.startupVulkanMs.load(std::memory_order_relaxed) -
                _stageStats.startupKernelsMs.load(std::memory_order_relaxed) -
                _stageStats.startupMaterialXMs.load(std::memory_order_relaxed) -
                _stageStats.startupFallbackMs.load(std::memory_order_relaxed),
            _stageStats.startupVulkanMs.load(std::memory_order_relaxed),
            _stageStats.startupKernelsMs.load(std::memory_order_relaxed),
            _stageStats.startupMaterialXMs.load(std::memory_order_relaxed),
            _stageStats.startupFallbackMs.load(std::memory_order_relaxed));
    }

    // Read once, at construction: a change of refinement level changes the
    // geometry every mesh publishes, so it is a delegate-wide decision rather
    // than something the render pass can vary per frame. Changing it means a
    // new delegate, which is what a host does when it applies a render setting
    // that alters the scene.
    HdClaudeTessellationSettings tessellation =
        HdClaudeReadTessellationEnvironment();
    // Six faces round a tube. Enough that a whisker reads as round at the size
    // curves are usually authored, cheap enough that a head of hair does not
    // pay for a smoothness nothing can see, and a setting because the right
    // answer depends on how close the camera gets.
    const int curveSides =
        std::clamp(TfGetenvInt("HDCLAUDE_CURVE_SIDES", 6), 3, 64);
    // How many straight spans a cubic curve segment becomes.
    //
    // One, and one is not the same as not evaluating: it puts both ends of
    // every segment on the actual curve, which for a B-spline is nowhere near
    // its control polygon. Hair is authored at several segments a strand and is
    // thinner than a pixel at any sane distance, so the spans are already
    // shorter than the geometry they approximate; raising this multiplies the
    // swept triangle count by exactly the same factor, and a head of fur is
    // measured in millions of segments before it starts.
    const int curveSegmentSamples =
        std::clamp(TfGetenvInt("HDCLAUDE_CURVE_SEGMENT_SAMPLES", 1), 1, 32);

    // Curves as segments the traversal kernel intersects, or as tubes of
    // triangles.
    //
    // Implicit by default. It is the exact shape rather than a faceted
    // approximation, about thirty-two bytes a segment against five hundred, and
    // on ALab's groom it is 4.6 GiB against 14.2 and 2.9 s of publish against
    // 23.1 -- on an asset whose swept form does not fit on the card, the
    // difference between a render and none.
    //
    // It was the default for a while with a crescent at every segment joint,
    // which beaded ALab's knitted yarn and patterned its fur. That was the
    // traversal kernel committing a farther generated hit over a nearer one,
    // and is fixed (roadmap open question 5). `swept` stays one setting away.
    const std::string curveGeometry =
        TfGetenv("HDCLAUDE_CURVE_GEOMETRY", "implicit");
    const bool implicitCurves = curveGeometry != "swept";

    _renderParam = std::make_unique<HdClaudeRenderParam>(
        _store.get(), _materialCompiler.get(), _texturePool.get(),
        tessellation, curveSides, curveSegmentSamples, implicitCurves,
        &_stageStats);
    _refinementQueue = std::make_unique<HdClaudeRefinementQueue>();
    _renderParam->SetRefinementQueue(_refinementQueue.get());
}

const TfTokenVector& HdClaudeRenderDelegate::GetSupportedRprimTypes() const
{
    return kSupportedRprimTypes;
}

const TfTokenVector& HdClaudeRenderDelegate::GetSupportedSprimTypes() const
{
    return kSupportedSprimTypes;
}

const TfTokenVector& HdClaudeRenderDelegate::GetSupportedBprimTypes() const
{
    return kSupportedBprimTypes;
}

TfTokenVector HdClaudeRenderDelegate::GetShaderSourceTypes() const
{
    // "mtlx" only. hdClaude shades exclusively through MaterialX code
    // generation, and claiming "glslfx" would invite Hydra to hand over
    // networks this renderer has no way to execute.
    return {_tokens->mtlxRenderContext};
}

TfTokenVector HdClaudeRenderDelegate::GetMaterialRenderContexts() const
{
    return {_tokens->mtlxRenderContext};
}

TfToken HdClaudeRenderDelegate::GetMaterialBindingPurpose() const
{
    return HdTokens->full;
}

HdRenderParam* HdClaudeRenderDelegate::GetRenderParam() const
{
    return _renderParam.get();
}

HdResourceRegistrySharedPtr HdClaudeRenderDelegate::GetResourceRegistry() const
{
    return _resourceRegistry;
}

HdRenderPassSharedPtr HdClaudeRenderDelegate::CreateRenderPass(
    HdRenderIndex* index, const HdRprimCollection& collection)
{
    return std::make_shared<HdClaudeRenderPass>(index, collection, this);
}

HdInstancer* HdClaudeRenderDelegate::CreateInstancer(HdSceneDelegate* delegate,
                                                     const SdfPath& id)
{
    // hdClaude's own, because the stock HdInstancer computes nothing: it holds
    // the primvars and the parent chain and leaves the composition to the
    // renderer. Returning the base class renders every point-instanced
    // prototype exactly once (src/hydra/instancer.h).
    return new HdClaudeInstancer(delegate, id);
}

void HdClaudeRenderDelegate::DestroyInstancer(HdInstancer* instancer)
{
    delete instancer;
}

HdRprim* HdClaudeRenderDelegate::CreateRprim(const TfToken& typeId,
                                             const SdfPath& rprimId)
{
    if (typeId == HdPrimTypeTokens->mesh) {
        return new HdClaudeMesh(rprimId);
    }
    if (typeId == HdPrimTypeTokens->basisCurves) {
        return new HdClaudeBasisCurves(rprimId);
    }
    if (typeId == HdPrimTypeTokens->particleField) {
        return new HdClaudeParticleField(rprimId);
    }
    TF_WARN("hdClaude: unsupported rprim type <%s>", typeId.GetText());
    return nullptr;
}

void HdClaudeRenderDelegate::DestroyRprim(HdRprim* rprim) { delete rprim; }

HdSprim* HdClaudeRenderDelegate::CreateSprim(const TfToken& typeId,
                                             const SdfPath& sprimId)
{
    if (typeId == HdPrimTypeTokens->camera) {
        return new HdClaudeCamera(sprimId);
    }
    if (typeId == HdPrimTypeTokens->material) {
        return new HdClaudeMaterial(sprimId);
    }
    if (typeId == HdPrimTypeTokens->extComputation) {
        // The stock prim is the whole implementation, and it is what makes
        // UsdSkel work: skinning arrives as an ExtComputation whose result is
        // the mesh points. Declining it would leave every deforming character
        // in its bind pose.
        return new HdExtComputation(sprimId);
    }
    if (IsSupportedLightType(typeId)) {
        return new HdClaudeLight(typeId, sprimId);
    }
    if (typeId == _tokens->cullVolumePrimType) {
        return new HdClaudeCullVolume(sprimId);
    }
    TF_WARN("hdClaude: unsupported sprim type <%s>", typeId.GetText());
    return nullptr;
}

HdSprim* HdClaudeRenderDelegate::CreateFallbackSprim(const TfToken& typeId)
{
    if (typeId == HdPrimTypeTokens->camera) {
        return new HdClaudeCamera(SdfPath::EmptyPath());
    }
    if (typeId == HdPrimTypeTokens->material) {
        return new HdClaudeMaterial(SdfPath::EmptyPath());
    }
    if (typeId == HdPrimTypeTokens->extComputation) {
        return new HdExtComputation(SdfPath::EmptyPath());
    }
    if (IsSupportedLightType(typeId)) {
        return new HdClaudeLight(typeId, SdfPath::EmptyPath());
    }
    if (typeId == _tokens->cullVolumePrimType) {
        return new HdClaudeCullVolume(SdfPath::EmptyPath());
    }
    return nullptr;
}

void HdClaudeRenderDelegate::DestroySprim(HdSprim* sprim) { delete sprim; }

HdBprim* HdClaudeRenderDelegate::CreateBprim(const TfToken& typeId,
                                             const SdfPath& bprimId)
{
    if (typeId == HdPrimTypeTokens->renderBuffer) {
        return new HdClaudeRenderBuffer(bprimId);
    }
    if (typeId == HdPrimTypeTokens->renderSettings) {
        return new HdClaudeRenderSettings(bprimId);
    }
    TF_WARN("hdClaude: unsupported bprim type <%s>", typeId.GetText());
    return nullptr;
}

HdBprim* HdClaudeRenderDelegate::CreateFallbackBprim(const TfToken& typeId)
{
    if (typeId == HdPrimTypeTokens->renderBuffer) {
        return new HdClaudeRenderBuffer(SdfPath::EmptyPath());
    }
    if (typeId == HdPrimTypeTokens->renderSettings) {
        return new HdClaudeRenderSettings(SdfPath::EmptyPath());
    }
    return nullptr;
}

void HdClaudeRenderDelegate::DestroyBprim(HdBprim* bprim) { delete bprim; }

void HdClaudeRenderDelegate::CommitResources(HdChangeTracker* /*tracker*/)
{
    // Nothing to do: prims publish into the scene store during Sync, and the
    // render pass takes a snapshot when the revision changes.
}

HdAovDescriptor HdClaudeRenderDelegate::GetDefaultAovDescriptor(
    const TfToken& name) const
{
    if (name == HdAovTokens->color) {
        // Float32 rather than UNorm8: the output is linear and unbounded, and
        // quantising it in the delegate would throw the range away before any
        // display transform gets to see it.
        return HdAovDescriptor(HdFormatFloat32Vec4, false,
                               VtValue(GfVec4f(0.0f)));
    }
    if (name == HdAovTokens->depth) {
        return HdAovDescriptor(HdFormatFloat32, false, VtValue(1.0f));
    }
    // The reconstruction guides, as a host can ask for them by name and look
    // at them (docs/dlss-integration.md 4). Clear values are NVIDIA's sky
    // defaults, so a pixel nothing was drawn into reads as sky reads.
    if (name == HdAovTokens->normal || name == _tokens->specularAlbedo) {
        return HdAovDescriptor(HdFormatFloat32Vec3, false,
                               VtValue(GfVec3f(0.0f)));
    }
    if (name == _tokens->diffuseAlbedo) {
        return HdAovDescriptor(HdFormatFloat32Vec3, false,
                               VtValue(GfVec3f(0.5f)));
    }
    if (name == _tokens->roughness) {
        return HdAovDescriptor(HdFormatFloat32, false, VtValue(0.0f));
    }
    if (name == HdAovTokens->primId || name == HdAovTokens->instanceId ||
        name == HdAovTokens->elementId) {
        return HdAovDescriptor(HdFormatInt32, false, VtValue(-1));
    }
    return HdAovDescriptor();
}

HdRenderSettingDescriptorList
HdClaudeRenderDelegate::GetRenderSettingDescriptors() const
{
    // Environment variables supply the defaults so the gallery scripts can set
    // them without a host that exposes a settings UI; render_claude.bat
    // documents the same names. A host that sets a value explicitly always
    // wins, because Initialize only fills in keys the host left unset.
    return {
        {"Samples per pixel", _tokens->samplesPerPixel,
         VtValue(TfGetenvInt("HDCLAUDE_SAMPLES_PER_PIXEL", 64))},
        // Eight, not four. A glass ball needs an entry, an exit, and whatever
        // it refracts through behind it; at four bounces transmissive
        // materials go dark and read as a shading bug rather than as a depth
        // limit. render_claude.bat documents the same default.
        {"Max bounces", _tokens->maxBounces,
         VtValue(TfGetenvInt("HDCLAUDE_MAX_BOUNCES", 8))},
        {"Samples per frame", _tokens->samplesPerFrame,
         VtValue(TfGetenvInt("HDCLAUDE_SAMPLES_PER_FRAME", 4))},
        // The first look at a view that has just changed, so that a camera on
        // the move is followed: one pixel in this many along each axis, for
        // this many samples, and then the whole frame from its own first
        // sample. 4, the default, traces a sixteenth of the pixels; 1 has no
        // preview. The finished frame is the one there would be without it. A
        // host that says it keeps only that one, as usdrecord does, is given
        // none, and neither is a render with Reconstruction.
        {"Preview downsample", _tokens->previewDownsample,
         VtValue(TfGetenvInt("HDCLAUDE_PREVIEW_DOWNSAMPLE", 4))},
        {"Preview samples", _tokens->previewSamples,
         VtValue(TfGetenvInt("HDCLAUDE_PREVIEW_SAMPLES", 4))},

        // Whether what moves while the camera's shutter is open is blurred.
        // The shutter is the camera prim's `shutter:open` and `shutter:close`,
        // which USD leaves both at zero: a camera that says nothing blurs
        // nothing. The samples of a pixel are shared out over this many moments
        // of it, as far as there are frames of `Samples per frame` to give one
        // each, and the scene is moved between them (docs/motion-blur.md).
        {"Motion blur", _tokens->motionBlur,
         VtValue(TfGetenvBool("HDCLAUDE_MOTION_BLUR", true))},
        {"Motion samples", _tokens->motionSamples,
         VtValue(TfGetenvInt("HDCLAUDE_MOTION_SAMPLES", 32))},

        // What a stage with no lights of its own -- no UsdLux light, no dome --
        // renders with. Emissive geometry does not count as a light.
        //
        // Accepted: facingRatio, sunSky. `facingRatio`, the default, lights
        // nothing: each surface shows its material's albedo times the cosine
        // to the eye, plus its emission, against `Fallback background`. That
        // reads as what it is -- an unlit stage -- where a stand-in sun and
        // sky made every unlit asset look lit by something nobody authored.
        // `sunSky` is that stand-in, and what the gallery and the USD tests
        // render with. Anything else is `facingRatio`, so a typo previews
        // rather than inventing light.
        {"Fallback lighting", _tokens->fallbackLighting,
         VtValue(std::string(TfGetenv("HDCLAUDE_FALLBACK_LIGHTING", "facingRatio")))},
        // The background's grey level, in linear radiance, behind a stage
        // shaded by facing ratio: 0.18, mid grey, by default, so a black
        // object is still told from the background; 0 is black. Only camera
        // rays see it: every other path ends at the surface it reaches.
        {"Fallback background", _tokens->fallbackBackground,
         VtValue(float(TfGetenvDouble("HDCLAUDE_FALLBACK_BACKGROUND", 0.18)))},

        // The RGB space colours become spectra from, and the color AOV and the
        // albedo AOVs are in. MaterialX resolves every authored colour space
        // to linear Rec.709 inside a material, as its own renderers do; this
        // is where that colour goes next. A wide space matters to a spectral
        // renderer: a saturated ACEScg colour has a negative Rec.709 component,
        // and resolving to Rec.709 would clip it before it became a spectrum.
        //
        // Accepted: lin_rec709 (the default), acescg. Set it to the space the
        // host's colour management calls scene-linear -- an ACES OCIO config's
        // scene_linear role is ACEScg -- or the host shows the image in the
        // wrong primaries. Anything else is reported and renders lin_rec709.
        // A stage whose active UsdRenderSettings prim authors
        // renderingColorSpace says it for itself, and that wins: this is the
        // renderer's own default, which the schema leaves to it.
        {"Working color space", _tokens->workingColorSpace,
         VtValue(std::string(TfGetenv("HDCLAUDE_WORKING_COLOR_SPACE", "lin_rec709")))},

        // The stand-in sun and sky, with `Fallback lighting` at sunSky. They
        // are real render settings rather than hidden constants because
        // without them an enclosed set -- which is what every studio-lit
        // gallery scene is -- renders black with no way for a user to tell
        // whether the geometry or the lighting is at fault.
        {"Environment intensity", _tokens->environmentIntensity,
         VtValue(float(TfGetenvDouble("HDCLAUDE_ENVIRONMENT_INTENSITY", 1.0)))},
        {"Sun intensity", _tokens->sunIntensity,
         VtValue(float(TfGetenvDouble("HDCLAUDE_SUN_INTENSITY", 1.0)))},

        // Which way is up, for aiming the stand-in sun.
        //
        // A Hydra scene delegate is not told the stage's up axis: usdImaging
        // passes the world as authored and there is no `HdTokens` for it. So a
        // renderer that wants to put its default sun overhead has to be told,
        // and the alternative to a setting is a hardcoded axis that is simply
        // wrong for half of USD -- hdClaude's own gallery has a Z-up scene, and
        // a Y-up sun in it shines sideways along the floor.
        {"Up axis", _tokens->upAxis,
         VtValue(std::string(TfGetenv("HDCLAUDE_UP_AXIS", "Y")))},

        // How long the stage's unit is, in metres, for the same reason: Hydra
        // does not pass `metersPerUnit` either. Only a light authored by what
        // it delivers reads it -- a power in lumens is per square metre of
        // emitter, an illuminance at a distance in metres (the draft UsdLux
        // photometric APIs, docs/usd-proposals.md) -- and such a light gets
        // the stage's own from hdClaude's UsdImaging adapter
        // (src/usdImaging). This is what stands in where no adapter ran, and
        // one set against the stage is reported. USD's fallback, centimetres,
        // by default.
        {"Meters per unit", _tokens->metersPerUnit,
         VtValue(float(TfGetenvDouble("HDCLAUDE_METERS_PER_UNIT", 0.01)))},

        // Exposure, in stops, applied to the resolved image. Zero by default,
        // so the AOV carries the radiance the renderer computed and nothing is
        // baked in; a host with its own display transform is unaffected. It
        // exists because a physically bright environment -- a studio HDRI, say
        // -- is genuinely blown out at unit exposure, and the alternative to a
        // control is quietly scaling the lighting instead.
        {"Exposure", _tokens->exposure,
         VtValue(float(TfGetenvDouble("HDCLAUDE_EXPOSURE", 0.0)))},

        // What the geometry *is*, rather than how a frame of it is traced.
        //
        // These four rebuild rprims when they change rather than taking effect
        // on the next frame, which is why the render pass resyncs the stage
        // when it sees one of them move. They are settings and not only
        // environment variables because the interesting thing to do with them
        // is flip one in a viewport and look: swept against implicit on a real
        // groom is a comparison no still frame makes for you.
        //
        // Accepted: swept, implicit. Implicit is the default: it is exact and
        // far lighter.
        {"Curve geometry", _tokens->curveGeometry,
         VtValue(std::string(TfGetenv("HDCLAUDE_CURVE_GEOMETRY", "implicit")))},
        {"Curve sides", _tokens->curveSides,
         VtValue(TfGetenvInt("HDCLAUDE_CURVE_SIDES", 6))},
        {"Curve segment samples", _tokens->curveSegmentSamples,
         VtValue(TfGetenvInt("HDCLAUDE_CURVE_SEGMENT_SAMPLES", 1))},
        // The refinement depth. A ceiling rather than the answer once
        // `Adaptive subdivision` is on.
        {"Subdivision level", _tokens->subdivisionLevel,
         VtValue(TfGetenvInt("HDCLAUDE_SUBDIVISION_LEVEL",
                             kHdClaudeDefaultSubdivisionLevel))},

        // Whether each mesh gets the level its projected size earns.
        //
        // Off by default, because turning it on changes the geometry of every
        // scene whose meshes are at more than one distance, and a default that
        // quietly makes every committed image different is the wrong default.
        // What it buys is spending refinement where it can be seen: a mesh
        // three pixels across and a mesh filling the frame are refined the
        // same amount without it.
        {"Adaptive subdivision", _tokens->adaptiveSubdivision,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_ADAPTIVE_SUBDIVISION", false))},

        // Whether each face, rather than each mesh, gets its own rate.
        //
        // A mesh is one level's worth of detail everywhere, which is the wrong
        // answer for anything that spans a range of distances by itself: a
        // ground plane, a terrain, a floor. This gives each side of each face
        // the rate its own depth earns. It implies `Adaptive subdivision`,
        // since the rates come from the sampled view, and it changes where the
        // positions come from: the limit surface rather than a refined cage,
        // which is what lets neighbouring faces be tessellated differently
        // without a crack between them.
        {"Per-face subdivision", _tokens->perFaceSubdivision,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_PER_FACE_SUBDIVISION",
                                           false))},

        // How long a refined edge should be on screen, in pixels. Smaller is
        // finer, and each halving is one more level.
        {"Subdivision edge pixels", _tokens->subdivisionEdgePixels,
         VtValue(static_cast<float>(
             TfGetenvDouble("HDCLAUDE_SUBDIVISION_EDGE_PIXELS", 4.0)))},

        // What a mesh entirely outside the frustum is held at.
        //
        // One rather than zero, and that is the whole difference between a
        // reduction and a cull: a path tracer sees geometry the camera does
        // not -- in a mirror, through glass, as a shadow, and in every
        // indirect bounce -- so dropping off-screen meshes to their control
        // cage is a defect that appears only in the scenes that have mirrors.
        {"Off-screen subdivision level", _tokens->subdivisionOffScreenLevel,
         VtValue(TfGetenvInt("HDCLAUDE_SUBDIVISION_OFFSCREEN_LEVEL", 1))},

        // The most refined faces one mesh may be given, adaptive or not.
        //
        // A cap on the *level* gives every mesh the same answer whether or not
        // it needed it; a cap on the faces says which mesh it applied to and
        // what that mesh wanted, which is what makes it actionable.
        {"Subdivision face budget", _tokens->subdivisionFaceBudget,
         VtValue(TfGetenvInt("HDCLAUDE_SUBDIVISION_FACE_BUDGET",
                             4 * 1024 * 1024))},

        // Whether a camera move re-derives the levels.
        //
        // Off, deliberately. Published geometry is what acceleration
        // structures are built over and what the accumulated film depends on,
        // so following the camera would rebuild both on every viewport nudge
        // and throw away the prototype reuse the fingerprints exist for. The
        // view is sampled once and held; `Retessellate` asks for another
        // sample explicitly.
        {"Subdivision follows camera", _tokens->subdivisionFollowsCamera,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_SUBDIVISION_FOLLOWS_CAMERA",
                                         false))},

        // Whether a mesh that is drawn already is refined while it stays so.
        //
        // The view the levels come from is known only after the first picture,
        // and refining a large scene for it takes longer than a window should
        // be held. A picture is not finished before it has all of it, so what
        // is rendered is the same either way.
        {"Background refinement", _tokens->backgroundRefinement,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_BACKGROUND_REFINEMENT",
                                         true))},

        // Bump this to derive the levels again against the camera as it is
        // now. Any change is the request; the value itself means nothing.
        {"Retessellate", _tokens->retessellate,
         VtValue(TfGetenvInt("HDCLAUDE_RETESSELLATE", 0))},

        // How many divisions a `UsdGeomSphere` becomes, round and pole to
        // pole.
        //
        // Ten and ten, which is what OpenUSD's implicit-surface scene index
        // uses as a pair of `static constexpr` values -- so the default cage
        // is the one hdClaude has always traced, point for point, and the only
        // new thing on a sphere is its texture coordinates. Raise them for a
        // sphere that fills the frame or carries a displacement: a control
        // cage of ten by ten is smooth at its limit but coarse as a surface to
        // displace.
        {"Sphere radial divisions", _tokens->sphereRadial,
         VtValue(TfGetenvInt("HDCLAUDE_SPHERE_RADIAL",
                             hdclaude::kDefaultSphereRadial))},
        {"Sphere axial divisions", _tokens->sphereAxial,
         VtValue(TfGetenvInt("HDCLAUDE_SPHERE_AXIAL",
                             hdclaude::kDefaultSphereAxial))},

        // How much of each texture is kept, as a cap on its longest edge.
        //
        // The scene's images are routinely the largest thing a stage holds:
        // ALab's 6,261 of them come to 49.6 GB, which is more than this
        // machine has, and no amount of geometry in that stage approaches it.
        // A cap on the longest edge is what makes the total independent of how
        // large the originals happened to be.
        //
        // High is the authored image and is the default, because a setting
        // that quietly changed what an asset says is what the renderer is for
        // would be the wrong default: every reduction is a different picture,
        // and the one a scene authored is the one worth defaulting to.
        //
        // Accepted: high (authored), medium (1024), low (256), or a longest
        // edge in pixels: 2048, or 2k.
        {"Texture quality", _tokens->textureQuality,
         VtValue(std::string(TfGetenv("HDCLAUDE_TEXTURE_QUALITY", "high")))},

        // The most device memory, in MB, the scene's textures may take; 0 is
        // whatever the device has free, less a tenth of it kept for the
        // geometry built after them. A texture that does not fit is not
        // uploaded, shows the placeholder colour, and is reported. Set it to
        // leave room for the host's own use of the GPU -- a viewport, or
        // another renderer -- which a device-wide figure cannot know about.
        {"Texture memory limit (MB)", _tokens->textureMemoryLimit,
         VtValue(TfGetenvInt("HDCLAUDE_TEXTURE_MEMORY_LIMIT", 0))},

        // On by default, so that a large scene opens with every texture on
        // the device: block compression keeps a texture in a quarter to an
        // eighth of the memory, and at the default ALab left 2,720 of its
        // 5,709 textures out on a 16 GB card. It is lossy -- rms 0.012 on
        // ALab's characters -- so a render that must sample the authored
        // texels exactly turns it off; the gallery and the tests do
        // (docs/implementation-notes.md, 2026-11-16 and 2026-11-18). The
        // dome's map is never compressed.
        {"Texture compression", _tokens->textureCompression,
         VtValue(TfGetenvBool("HDCLAUDE_TEXTURE_COMPRESSION", true))},

        // Bump this after writing a texture's file, to have it read again:
        // nothing tells a renderer that a file has changed. Only the ones that
        // did are read. Any change is the request; the value itself means
        // nothing. An edit to a material asks the same of that material's own
        // textures without this.
        {"Reload textures", _tokens->reloadTextures,
         VtValue(TfGetenvInt("HDCLAUDE_RELOAD_TEXTURES", 0))},

        // What the depth AOV holds, which is a question of who reads it.
        //
        // `opengl` is Hydra's: window depth in [0, 1] through the host's
        // projection, which usdview's picking decodes and Storm writes.
        // `linear` is the distance from the camera along its view axis, in
        // scene units, 3.4e38 where nothing was hit: what Houdini's viewport
        // reads from a delegate that is not Storm, as it does from Karma. The
        // Houdini package sets it, through HDCLAUDE_DEPTH_STYLE, to match the
        // `depthstyle` its UsdRenderers.json declares.
        //
        // Accepted: opengl, linear. OpenGL is the default, Hydra's own.
        {"Depth style", _tokens->depthStyle,
         VtValue(std::string(TfGetenv("HDCLAUDE_DEPTH_STYLE", "opengl")))},

        // Whether a light's own shape is rendered.
        //
        // Off, because a `UsdLux` light usually stands in for a fixture the
        // asset also models, and the bare rectangle beside the lamp it
        // represents is a shape nothing in the scene meant to show. Off
        // overrides whatever the asset authored per light rather than combining
        // with it, so a scene cannot put geometry into a render that asked for
        // none; on hands the choice back to each light.
        // How a Gaussian splat cloud is transported, and this is not a quality
        // dial: the two readings of the schema are different pictures.
        //
        // `coverage` estimates the alpha compositing `UsdVolParticleField`
        // defines, which is the appearance the asset was trained for and needs
        // no constant the schema does not supply. `volume` reads the kernel as a
        // density and lets a path travel through the cloud, which is what makes
        // splats participate in transport -- and needs a length scale the schema
        // does not give, so it looks different (docs/gaussian-splats.md 7).
        //
        // Accepted: coverage, volume. Coverage is the default, because it is the
        // format's own answer to the question.
        // Diagnostics and bootstrap. None of these changes an image except by
        // changing which device draws it, and every one of them is a thing
        // worth flipping in a viewport rather than by restarting a process with
        // a different environment -- which is the only reason they were ever
        // environment variables alone.
        {"Device", _tokens->device,
         VtValue(std::string(TfGetenv("HDCLAUDE_DEVICE", "")))},
        {"Shader directory", _tokens->shaderDirectory,
         VtValue(std::string(TfGetenv("HDCLAUDE_SHADER_DIR", "")))},
        {"Stats report", _tokens->statsReport,
         VtValue(std::string(TfGetenv("HDCLAUDE_STATS_REPORT", "")))},
        {"Vulkan validation", _tokens->vulkanValidation,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_ENABLE_VULKAN_VALIDATION"))},
        {"Trace", _tokens->trace,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_TRACE"))},
        {"Profile kernels", _tokens->profileKernels,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_PROFILE_KERNELS"))},
        {"Poison path state", _tokens->poisonPathState,
         VtValue(hdclaude::EnvironmentFlag("HDCLAUDE_POISON_PATH_STATE"))},
        {"Dump shaders", _tokens->dumpShaders,
         VtValue(std::string(TfGetenv("HDCLAUDE_DUMP_SHADERS", "")))},
        {"Frame log", _tokens->frameLog,
         VtValue(std::string(TfGetenv("HDCLAUDE_FRAME_LOG", "")))},
        {"Repeat renders", _tokens->repeatRenders,
         VtValue(TfGetenvInt("HDCLAUDE_REPEAT_RENDERS", 0))},
        {"Republish at", _tokens->republishAt,
         VtValue(TfGetenvInt("HDCLAUDE_REPUBLISH_AT", 0))},
        {"DLSS runtime directory", _tokens->dlssRuntimeDirectory,
         VtValue(std::string(TfGetenv("HDCLAUDE_DLSS_RUNTIME_DIR", "")))},
        {"Splat transport", _tokens->splatTransport,
         VtValue(std::string(TfGetenv("HDCLAUDE_SPLAT_TRANSPORT", "coverage")))},
        {"Light geometry", _tokens->lightGeometry,
         VtValue(TfGetenvBool("HDCLAUDE_LIGHT_GEOMETRY", false))},
        // Hydra's own key, which Storm and hdEmbree read and usdview's "Dome
        // Light Texture visible" and usdrecord's --enableDomeLightVisibility
        // set. On by default, as Storm's is. Off, a camera ray takes nothing
        // from the dome, which still lights the scene and still shows in
        // reflections and through glass. The image stays opaque
        // (RenderSettings::domeLightCameraVisibility). usdrecord sends off
        // unless asked otherwise, which render_claude.bat does.
        {"Dome light camera visibility",
         HdRenderSettingsTokens->domeLightCameraVisibility,
         VtValue(TfGetenvBool("HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY", true))},
        // On by default: the near plane is part of the camera, and Storm clips
        // at it. A water surface that crosses the plane splits the picture
        // (docs/camera-medium.md). Off starts every ray at the eye, so nothing
        // near the camera is hidden.
        {"Camera near clip", _tokens->cameraNearClip,
         VtValue(TfGetenvBool("HDCLAUDE_CAMERA_NEAR_CLIP", true))},
        // The other end of the same range. Nothing past it is seen directly, by
        // colour, depth or a pick, and the sky is there instead. It still lights
        // the scene and shows in reflections. Off, a camera sees any distance.
        {"Camera far clip", _tokens->cameraFarClip,
         VtValue(TfGetenvBool("HDCLAUDE_CAMERA_FAR_CLIP", true))},
        // The rim of water that climbs the glass where a water surface crosses
        // the near plane, which draws the thin band along the water line
        // (docs/camera-medium.md, "The meniscus"). In millimetres, because it is
        // a size water has whatever the stage's units: 3.9 on clean glass. Zero,
        // the default, draws none. The contact angle is the surface's with the
        // glass, 0 for clean and more for dirty or coated, up to 80; at a given
        // height a larger one is a wider, shallower rim.
        {"Meniscus height (mm)", _tokens->meniscusHeight,
         VtValue(float(TfGetenvDouble("HDCLAUDE_MENISCUS_HEIGHT", 0.0)))},
        {"Meniscus contact angle (degrees)", _tokens->meniscusContactAngle,
         VtValue(float(TfGetenvDouble("HDCLAUDE_MENISCUS_CONTACT_ANGLE", 0.0)))},
        // Lights through and off mirror-smooth surfaces: the net of light under
        // water, and what a water surface throws on a ceiling
        // (docs/caustics.md). Off, a sun puts nothing behind water or glass.
        // The second leaves it to distant lights alone. Photons a sample, and the pixels each one is spread over: more
        // photons settle sooner and cost more, a smaller radius is sharper and
        // noisier.
        {"Caustics", _tokens->caustics,
         VtValue(TfGetenvBool("HDCLAUDE_CAUSTICS", true))},
        {"Caustics from lamps", _tokens->causticLamps,
         VtValue(TfGetenvBool("HDCLAUDE_CAUSTIC_LAMPS", true))},
        {"Caustic photons per sample", _tokens->causticPhotons,
         VtValue(TfGetenvInt("HDCLAUDE_CAUSTIC_PHOTONS", 262144))},
        {"Caustic radius (pixels)", _tokens->causticRadius,
         VtValue(float(TfGetenvDouble("HDCLAUDE_CAUSTIC_RADIUS", 3.0)))},
        // On by default: a cull volume in the stage is authored intent. Off
        // ignores every one of them, for comparing a render with and without
        // them without editing the stage (docs/cull-volumes.md 4).
        {"Cull volumes", _tokens->cullVolumes,
         VtValue(TfGetenvBool("HDCLAUDE_CULL_VOLUMES", true))},
        // On by default. The top-level instance array is read once a hit
        // after its build, for the transform, and from system memory that
        // cost 3.6% of trace time on 5.98 M island placements and nothing
        // measurable on the Kitchen Set, against 64 bytes of device memory
        // a placement. Off keeps it on the device, for a stage where every
        // per cent of speed matters more than the memory.
        {"Instance data in system memory", _tokens->hostInstanceData,
         VtValue(TfGetenvBool("HDCLAUDE_HOST_INSTANCE_DATA", true))},
        // Placements one top-level structure holds at most; 0 is the
        // device's own limit, 16,777,215 on current hardware. A stage with
        // more is traced through several. A diagnostic: a small value sends
        // an ordinary stage down the path a production stage takes.
        {"TLAS chunk size", _tokens->tlasChunkSize,
         VtValue(TfGetenvInt("HDCLAUDE_TLAS_CHUNK_SIZE", 0))},

        // Reconstruction, and which model reconstructs.
        //
        // Strings rather than an enum because Hydra render settings carry
        // `VtValue` and a host renders a string as an editable field, which is
        // the only control usdview offers for something that is not a number or
        // a checkbox. The same names work as environment variables, so a batch
        // render and a viewport session are configured identically.
        //
        // "off" is a reference render: the progressive accumulation this
        // renderer has always done, converging to the truth. Everything else
        // switches the pass to interactive frames handed to a reconstruction
        // backend, which is a *different estimator* rather than a faster one
        // (docs/dlss-integration.md 6) -- so this setting changes what the
        // image is, not merely how long it takes.
        //
        // Accepted: off, dlaa, quality, balanced, performance, ultraperformance.
        {"Reconstruction", _tokens->reconstruction,
         VtValue(std::string(TfGetenv("HDCLAUDE_RECONSTRUCTION", "off")))},

        // Accepted: default, stable, transformer, transformer-alt. DLSS reads
        // the preset when its feature is built, so changing this rebuilds.
        {"Reconstruction preset", _tokens->reconstructionPreset,
         VtValue(std::string(TfGetenv("HDCLAUDE_RECONSTRUCTION_PRESET",
                                      "default")))},

        // Which reconstruction runs. Accepted: super-resolution,
        // ray-reconstruction. Super Resolution by default, which is what this
        // setting's absence always meant; Ray Reconstruction denoises as it
        // upscales and is the model built for a path-traced frame, and reads
        // the reconstruction guides to do it. Changing it rebuilds.
        {"Reconstruction model", _tokens->reconstructionModel,
         VtValue(std::string(TfGetenv("HDCLAUDE_RECONSTRUCTION_MODEL",
                                      "super-resolution")))},

        // Let DLSS estimate the frame's exposure rather than being told it.
        // Off, because being told is what its own guide asks for, and because
        // on a path-traced frame the estimate costs a measurable fraction of
        // the image's light; on, to reproduce that comparison.
        {"Reconstruction auto-exposure", _tokens->reconstructionAutoExposure,
         VtValue(TfGetenvBool("HDCLAUDE_DLSS_AUTO_EXPOSURE", false))},

        // The final-frame denoiser (docs/denoising.md). Accepted: off, oidn.
        // Off by default: a denoised image is an estimate of the converged one,
        // not the converged one, and the colour AOV holds it only when asked.
        // A reference render alone is denoised; an interactive one has a
        // reconstruction backend for that.
        {"Denoiser", _tokens->denoiser,
         VtValue(std::string(TfGetenv("HDCLAUDE_DENOISER", "off")))},
        // OIDN's quality mode. Accepted: high, balanced, fast.
        {"Denoiser quality", _tokens->denoiserQuality,
         VtValue(std::string(TfGetenv("HDCLAUDE_DENOISER_QUALITY", "high")))},
        // Where OIDN runs. Accepted: default (its own choice, the fastest it
        // supports), cpu, cuda, hip, sycl. Changing it starts OIDN again.
        {"Denoiser device", _tokens->denoiserDevice,
         VtValue(std::string(TfGetenv("HDCLAUDE_DENOISER_DEVICE", "default")))},
        // The sample count of the first denoised preview, and each doubling
        // after it, up to the finished frame, which is always denoised. 0
        // denoises the finished frame alone -- what a batch render wants, as
        // it keeps only that one.
        {"Denoise from sample", _tokens->denoiserStart,
         VtValue(TfGetenvInt("HDCLAUDE_DENOISER_START", 16))},
    };
}

std::uint64_t HdClaudeRenderDelegate::DeviceBytesAvailable() const
{
    return _allocator ? _allocator->DeviceLocalBytesAvailable() : 0;
}

std::uint64_t HdClaudeRenderDelegate::DeviceBytesSpilled() const
{
    return _allocator ? _allocator->DeviceLocalBytesSpilled() : 0;
}

void HdClaudeRenderDelegate::RecordFrameTiming(double milliseconds,
                                               std::uint32_t samples,
                                               std::uint32_t targetSamples,
                                               double accumulationSeconds)
{
    _lastFrameMilliseconds.store(milliseconds, std::memory_order_relaxed);
    _lastFrameSamples.store(samples, std::memory_order_relaxed);
    _targetSamples.store(targetSamples, std::memory_order_relaxed);
    _accumulationSeconds.store(accumulationSeconds, std::memory_order_relaxed);

    // What the frame cost in device memory, kept as a high-water mark.
    //
    // The figure is the *heap* usage the driver reports for this process, not
    // the sum of what this allocator asked for: a caller sizing a machine cares
    // what the card is holding, which includes the driver's own overhead and
    // any padding an allocation was rounded up to.
    if (_allocator) {
        const std::uint64_t used = _allocator->DeviceLocalBytesUsed();
        std::uint64_t peak = _peakDeviceBytes.load(std::memory_order_relaxed);
        while (used > peak &&
               !_peakDeviceBytes.compare_exchange_weak(
                   peak, used, std::memory_order_relaxed)) {
        }
    }
}

namespace {

bool EndsWith(const std::string& text, const char* suffix)
{
    const std::size_t length = std::char_traits<char>::length(suffix);
    return text.size() >= length &&
           text.compare(text.size() - length, length, suffix) == 0;
}

/// Bytes as a person reads them, in binary units, for a viewport line that
/// prints the text it is given.
std::string BriefBytes(double bytes)
{
    static const char* const kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    int unit = 0;
    while (bytes >= 1024.0 && unit < 4) {
        bytes /= 1024.0;
        ++unit;
    }
    return unit == 0 ? TfStringPrintf("%.0f B", bytes)
                     : TfStringPrintf("%.1f %s", bytes, kUnits[unit]);
}

/// A count as a person reads it: 1,788 as 1788 and 5,980,000 as 5.98 M.
std::string BriefCount(double count)
{
    if (count >= 1e9) {
        return TfStringPrintf("%.2f G", count / 1e9);
    }
    if (count >= 1e6) {
        return TfStringPrintf("%.2f M", count / 1e6);
    }
    return TfStringPrintf("%.0f", count);
}

}  // namespace

void HdClaudeRenderDelegate::RecordPublication(
    const hdclaude::Scene& scene, const hdclaude::PathTracer& tracer,
    const HdClaudeInstancingSummary& instancing)
{
    constexpr auto relaxed = std::memory_order_relaxed;
    HdClaudeStageStats& stages = _stageStats;
    stages.prototypes.store(scene.prototypes.size() + scene.splatPrototypes.size(),
                            relaxed);
    stages.splatPlacements.store(scene.splatInstances.size(), relaxed);
    stages.instancedRprims.store(instancing.instancedRprims, relaxed);
    stages.instancingDepth.store(instancing.depth, relaxed);
    stages.largestPlacementCount.store(instancing.largestCount, relaxed);
    {
        const std::lock_guard<std::mutex> lock(_largestPlacementMutex);
        _largestPlacementPrim = instancing.largestPath.GetString();
    }

    // The top-level structures from the structures themselves: they know
    // their sizes exactly, including an instance array placed in host memory,
    // which the device-local breakdown below would not see.
    const hdclaude::PathTracer::TopLevelSummary top = tracer.TopLevel();
    stages.tlasBytes.store(top.storageBytes, relaxed);
    stages.tlasInstanceBytes.store(top.instanceBytes, relaxed);
    stages.tlasScratchBytes.store(top.scratchBytes, relaxed);
    stages.tlasChunks.store(top.chunks, relaxed);
    stages.tlasBuildMilliseconds.store(top.buildMilliseconds, relaxed);

    // Everything else from the allocator's breakdown, by the categories its
    // debug names fold into (VulkanAllocator::DeviceLocalBreakdown). One
    // lock, here, on the thread that just did the allocating.
    std::uint64_t blas = 0;
    std::uint64_t vertex = 0;
    std::uint64_t index = 0;
    std::uint64_t tables = 0;
    if (_allocator) {
        for (const auto& category : _allocator->DeviceLocalBreakdown()) {
            const std::string& name = category.name;
            if (EndsWith(name, ".blas")) {
                blas += category.bytes;
            } else if (EndsWith(name, ".indices")) {
                index += category.bytes;
            } else if (EndsWith(name, ".positions") ||
                       EndsWith(name, ".normals") || EndsWith(name, ".uvs") ||
                       EndsWith(name, ".segments") ||
                       EndsWith(name, ".splats") ||
                       EndsWith(name, ".harmonics")) {
                vertex += category.bytes;
            } else if (name == "instanceTable" || name == "historyTable" ||
                       name == "instanceLinks" || name == "instanceCullLinks" ||
                       name == "instancePicks") {
                tables += category.bytes;
            }
        }
    }
    stages.blasBytes.store(blas, relaxed);
    stages.vertexBytes.store(vertex, relaxed);
    stages.indexBytes.store(index, relaxed);
    stages.placementTableBytes.store(tables, relaxed);
}

VtDictionary HdClaudeRenderDelegate::GetRenderStats() const
{
    VtDictionary stats;
    stats["rendererName"] = VtValue(std::string("hdClaude"));
    stats["msPerFrame"] =
        VtValue(_lastFrameMilliseconds.load(std::memory_order_relaxed));
    stats["samplesCompleted"] =
        VtValue(int(_lastFrameSamples.load(std::memory_order_relaxed)));

    if (_context) {
        stats["device"] = VtValue(_context->Capabilities().deviceName);
        stats["deviceLost"] = VtValue(_context->IsDeviceLost());
    }
    stats["deviceBytesPeak"] =
        VtValue(double(_peakDeviceBytes.load(std::memory_order_relaxed)));

    // The stages, so a slow scene says which part of it is slow. Doubles
    // throughout: VtValue carries them to any host, and a byte count large
    // enough to lose precision in one is larger than a card holds.
    stats["ingestMs"] =
        VtValue(_stageStats.ingestMilliseconds.load(std::memory_order_relaxed));
    stats["publishMs"] =
        VtValue(_stageStats.publishMilliseconds.load(std::memory_order_relaxed));
    stats["instances"] =
        VtValue(double(_stageStats.instances.load(std::memory_order_relaxed)));
    stats["triangles"] =
        VtValue(double(_stageStats.triangles.load(std::memory_order_relaxed)));
    stats["blasBuilt"] =
        VtValue(double(_stageStats.blasBuilt.load(std::memory_order_relaxed)));
    stats["blasReused"] =
        VtValue(double(_stageStats.blasReused.load(std::memory_order_relaxed)));
    stats["blasRefit"] =
        VtValue(double(_stageStats.blasRefit.load(std::memory_order_relaxed)));
    stats["texturesUploaded"] = VtValue(
        double(_stageStats.texturesUploaded.load(std::memory_order_relaxed)));
    stats["textureBytesUploaded"] = VtValue(double(
        _stageStats.textureBytesUploaded.load(std::memory_order_relaxed)));
    stats["texturesReused"] = VtValue(
        double(_stageStats.texturesReused.load(std::memory_order_relaxed)));
    stats["texturesOverBudget"] = VtValue(
        double(_stageStats.texturesOverBudget.load(std::memory_order_relaxed)));
    stats["textureBytesOverBudget"] = VtValue(double(
        _stageStats.textureBytesOverBudget.load(std::memory_order_relaxed)));
    stats["texturesCompressed"] = VtValue(
        double(_stageStats.texturesCompressed.load(std::memory_order_relaxed)));
    stats["texturesNotCompressed"] = VtValue(double(
        _stageStats.texturesNotCompressed.load(std::memory_order_relaxed)));
    stats["texturesAuthoredCompressed"] = VtValue(double(
        _stageStats.texturesAuthoredCompressed.load(std::memory_order_relaxed)));
    stats["previewFrames"] = VtValue(
        double(_stageStats.previewFrames.load(std::memory_order_relaxed)));
    stats["denoisedFrames"] = VtValue(
        double(_stageStats.denoisedFrames.load(std::memory_order_relaxed)));
    stats["denoiseMilliseconds"] = VtValue(
        _stageStats.denoiseMilliseconds.load(std::memory_order_relaxed));
    stats["cameraRays"] =
        VtValue(double(_stageStats.cameraRays.load(std::memory_order_relaxed)));
    stats["tracedRays"] =
        VtValue(double(_stageStats.tracedRays.load(std::memory_order_relaxed)));
    stats["shadowRays"] =
        VtValue(double(_stageStats.shadowRays.load(std::memory_order_relaxed)));
    // As text, because a 64-bit hash does not survive a double: everything
    // below the low eleven bits would be rounded away, and two runs that
    // disagreed could report the same figure. The other entries here are
    // counts, which a double carries exactly at these magnitudes; this one is
    // an identity, and the only useful thing to do with it is compare it.
    {
        std::ostringstream hash;
        hash << _stageStats.hitHash.load(std::memory_order_relaxed);
        stats["hitHash"] = VtValue(hash.str());
    }
    {
        std::ostringstream hash;
        hash << _stageStats.rayHash.load(std::memory_order_relaxed);
        stats["rayHash"] = VtValue(hash.str());
    }
    stats["nonFiniteSamples"] = VtValue(
        double(_stageStats.nonFiniteSamples.load(std::memory_order_relaxed)));
    stats["fogCrossingsCut"] = VtValue(
        double(_stageStats.fogCrossingsCut.load(std::memory_order_relaxed)));
    stats["fogStepsCut"] = VtValue(
        double(_stageStats.fogStepsCut.load(std::memory_order_relaxed)));
    stats["fogMajorantExceeded"] = VtValue(
        double(_stageStats.fogMajorantExceeded.load(std::memory_order_relaxed)));
    stats["traceMs"] =
        VtValue(_stageStats.traceMilliseconds.load(std::memory_order_relaxed));
    stats["subdivideMs"] =
        VtValue(_stageStats.subdivideMilliseconds.load(std::memory_order_relaxed));
    stats["meshesRefined"] =
        VtValue(double(_stageStats.meshesRefined.load(std::memory_order_relaxed)));
    stats["subdivideInputPoints"] = VtValue(
        double(_stageStats.subdivideInputPoints.load(std::memory_order_relaxed)));
    stats["subdivideOutputPoints"] = VtValue(
        double(_stageStats.subdivideOutputPoints.load(std::memory_order_relaxed)));
    stats["materialMs"] =
        VtValue(_stageStats.materialMilliseconds.load(std::memory_order_relaxed));
    stats["materialsCompiled"] = VtValue(
        double(_stageStats.materialsCompiled.load(std::memory_order_relaxed)));
    stats["materialsReused"] = VtValue(
        double(_stageStats.materialsReused.load(std::memory_order_relaxed)));
    stats["materialGenerations"] = VtValue(
        double(_stageStats.materialGenerations.load(std::memory_order_relaxed)));
    stats["materialGenerationMs"] = VtValue(
        _stageStats.materialGenerationMilliseconds.load(std::memory_order_relaxed));
    stats["materialSpirvCompiles"] = VtValue(
        double(_stageStats.materialSpirvCompiles.load(std::memory_order_relaxed)));
    stats["materialSpirvCacheHits"] = VtValue(
        double(_stageStats.materialSpirvCacheHits.load(std::memory_order_relaxed)));
    stats["traversalBuilds"] = VtValue(
        double(_stageStats.traversalBuilds.load(std::memory_order_relaxed)));
    stats["traversalMs"] = VtValue(
        _stageStats.traversalMilliseconds.load(std::memory_order_relaxed));
    stats["shadePipelines"] = VtValue(
        double(_stageStats.shadePipelines.load(std::memory_order_relaxed)));
    stats["shadePipelineMs"] = VtValue(
        _stageStats.shadePipelineMilliseconds.load(std::memory_order_relaxed));
    stats["traversalPipelines"] = VtValue(
        double(_stageStats.traversalPipelines.load(std::memory_order_relaxed)));
    stats["traversalPipelineMs"] = VtValue(
        _stageStats.traversalPipelineMilliseconds.load(std::memory_order_relaxed));
    stats["textureMs"] =
        VtValue(_stageStats.textureMilliseconds.load(std::memory_order_relaxed));
    stats["texturesLoaded"] =
        VtValue(double(_stageStats.texturesLoaded.load(std::memory_order_relaxed)));
    stats["textureBytes"] =
        VtValue(double(_stageStats.textureBytes.load(std::memory_order_relaxed)));
    // Asked once: it is a driver query (the memory budget), and every name
    // below that reports it reports this one reading.
    const double deviceUsed =
        _allocator ? double(_allocator->DeviceLocalBytesUsed()) : 0.0;
    if (_allocator) {
        stats["deviceBytesUsed"] = VtValue(deviceUsed);
        stats["deviceBytesAvailable"] =
            VtValue(double(_allocator->DeviceLocalBytesAvailable()));
    }

    // --- Instancing and what it costs on the device --------------------------
    //
    // All recorded after the last publication (RecordPublication); reading
    // them is a load each and a copy of one path.
    constexpr auto relaxed = std::memory_order_relaxed;
    const HdClaudeStageStats& stages = _stageStats;
    const double placements = double(stages.instances.load(relaxed));
    const double prototypes = double(stages.prototypes.load(relaxed));
    stats["prototypes"] = VtValue(prototypes);
    stats["splatPlacements"] =
        VtValue(double(stages.splatPlacements.load(relaxed)));
    stats["placementsPerPrototype"] =
        VtValue(prototypes > 0.0 ? placements / prototypes : 0.0);
    stats["instancedRprims"] =
        VtValue(double(stages.instancedRprims.load(relaxed)));
    stats["instancingDepth"] =
        VtValue(double(stages.instancingDepth.load(relaxed)));
    stats["largestPlacementCount"] =
        VtValue(double(stages.largestPlacementCount.load(relaxed)));
    {
        const std::lock_guard<std::mutex> lock(_largestPlacementMutex);
        stats["largestPlacementPrim"] = VtValue(_largestPlacementPrim);
    }
    stats["instancingMs"] = VtValue(stages.instancingMilliseconds.load(relaxed));
    stats["tlasBytes"] = VtValue(double(stages.tlasBytes.load(relaxed)));
    stats["tlasInstanceBytes"] =
        VtValue(double(stages.tlasInstanceBytes.load(relaxed)));
    stats["tlasScratchBytes"] =
        VtValue(double(stages.tlasScratchBytes.load(relaxed)));
    stats["tlasChunks"] = VtValue(double(stages.tlasChunks.load(relaxed)));
    stats["tlasBuildMs"] = VtValue(stages.tlasBuildMilliseconds.load(relaxed));
    stats["blasBytes"] = VtValue(double(stages.blasBytes.load(relaxed)));
    stats["placementTableBytes"] =
        VtValue(double(stages.placementTableBytes.load(relaxed)));
    stats["vertexBytes"] = VtValue(double(stages.vertexBytes.load(relaxed)));
    stats["indexBytes"] = VtValue(double(stages.indexBytes.load(relaxed)));
    // What one placement costs on the device, all of it: its share of the
    // top-level structure, the 64-byte instance it was built over, and its
    // rows in the tables shading reads. The number that says how far a flat
    // placement list can grow before a card runs out.
    stats["bytesPerPlacement"] = VtValue(
        placements > 0.0
            ? double(stages.tlasBytes.load(relaxed) +
                     stages.tlasInstanceBytes.load(relaxed) +
                     stages.placementTableBytes.load(relaxed)) /
                  placements
            : 0.0);
    const double imageBytes =
        _allocator ? double(_allocator->DeviceLocalImageBytes()) : 0.0;
    stats["imageBytes"] = VtValue(imageBytes);

    // --- Progress -------------------------------------------------------------
    const std::uint32_t samples = _lastFrameSamples.load(relaxed);
    const std::uint32_t target = _targetSamples.load(relaxed);
    stats["targetSamples"] = VtValue(double(target));
    stats["accumulationSeconds"] = VtValue(_accumulationSeconds.load(relaxed));

    // --- Under the names hosts already display -------------------------------
    //
    // usdview's GPU-stats HUD prints a fixed set of Storm's keys and nothing
    // else (Usdviewq/stageView.py, drawHUD), and Houdini's render-stats panel
    // and viewport read a fixed set of its own (HUSD_RENDERSTATS_TOKENS, and
    // UsdRenderers.json's statsdatapaths). Each is published under the name
    // that host knows, with the meaning it gives it: `primvar` is vertex data
    // and `topology` index buffers, as in Storm.
    if (_allocator) {
        stats["gpuMemoryUsed"] = VtValue(deviceUsed);
        stats["totalMemory"] = VtValue(deviceUsed);
    }
    stats["primvar"] = VtValue(double(stages.vertexBytes.load(relaxed)));
    stats["topology"] = VtValue(double(stages.indexBytes.load(relaxed)));
    stats["textureMemory"] = VtValue(imageBytes);
    stats["numCompletedSamples"] = VtValue(int(samples));
    stats["percentDone"] = VtValue(
        target > 0 ? 100.0 * std::min(1.0, double(samples) / double(target))
                   : 0.0);
    stats["totalClockTime"] = VtValue(_accumulationSeconds.load(relaxed));
    stats["peakMemory"] = VtValue(double(_peakDeviceBytes.load(relaxed)));
    stats["rendererStage"] = VtValue(std::string(
        target > 0 && samples >= target ? "Converged" : "Rendering"));

    // --- For panels and overlays -------------------------------------------
    //
    // Device memory by what holds it, as one dictionary, which is the shape
    // Houdini's StatTable draws as a breakdown (renderstats/HdClaude.qml).
    {
        VtDictionary memory;
        memory["Top-level structure"] =
            VtValue(double(stages.tlasBytes.load(relaxed)));
        memory["Placement array"] =
            VtValue(double(stages.tlasInstanceBytes.load(relaxed)));
        memory["Placement tables"] =
            VtValue(double(stages.placementTableBytes.load(relaxed)));
        memory["Bottom-level structures"] =
            VtValue(double(stages.blasBytes.load(relaxed)));
        memory["Vertices"] = VtValue(double(stages.vertexBytes.load(relaxed)));
        memory["Indices"] = VtValue(double(stages.indexBytes.load(relaxed)));
        memory["Images"] = VtValue(imageBytes);
        stats["deviceMemory"] = VtValue(memory);
    }
    // The same figures as text, for a viewport overlay that prints what it is
    // handed (UsdRenderers.json's viewstats). Formatted here because a host
    // that formats a number formats it as a number, and 5.6e9 bytes is not
    // something to read off a viewport.
    {
        VtDictionary hud;
        hud["placements"] = VtValue(TfStringPrintf(
            "%s of %s prototypes",
            BriefCount(placements).c_str(), BriefCount(prototypes).c_str()));
        hud["instancing"] = VtValue(TfStringPrintf(
            "depth %llu, largest %s",
            static_cast<unsigned long long>(stages.instancingDepth.load(relaxed)),
            BriefCount(double(stages.largestPlacementCount.load(relaxed))).c_str()));
        hud["tlas"] = VtValue(TfStringPrintf(
            "%s + %s placements, %.1f ms",
            BriefBytes(double(stages.tlasBytes.load(relaxed))).c_str(),
            BriefBytes(double(stages.tlasInstanceBytes.load(relaxed))).c_str(),
            stages.tlasBuildMilliseconds.load(relaxed)));
        hud["perPlacement"] = VtValue(BriefBytes(
            placements > 0.0
                ? double(stages.tlasBytes.load(relaxed) +
                         stages.tlasInstanceBytes.load(relaxed) +
                         stages.placementTableBytes.load(relaxed)) /
                      placements
                : 0.0));
        hud["device"] = VtValue(TfStringPrintf(
            "%s used, %s peak",
            BriefBytes(deviceUsed).c_str(),
            BriefBytes(double(_peakDeviceBytes.load(relaxed))).c_str()));
        hud["samples"] = VtValue(TfStringPrintf("%u / %u", samples, target));
        // Textures left out for memory sample the placeholder colour, so the
        // line that explains a magenta viewport is on the viewport. Houdini
        // keeps the TF_WARN that also reports it out of its shell.
        {
            const double onDevice =
                double(stages.texturesUploaded.load(relaxed) +
                       stages.texturesReused.load(relaxed));
            const double left = double(stages.texturesOverBudget.load(relaxed));
            hud["textures"] = VtValue(
                left > 0.0
                    ? TfStringPrintf(
                          "%s on device, %s did not fit (%s)",
                          BriefCount(onDevice).c_str(), BriefCount(left).c_str(),
                          BriefBytes(double(stages.textureBytesOverBudget.load(
                                         relaxed)))
                              .c_str())
                    : TfStringPrintf("%s on device",
                                     BriefCount(onDevice).c_str()));
        }
        stats["hud"] = VtValue(hud);
    }
    if (!_initializationError.empty()) {
        stats["error"] = VtValue(_initializationError);
    }

    // Materials that are not shaded as authored are named here, not only in
    // the console. A renderer that quietly substitutes a material and mentions
    // it once at startup is a renderer whose output cannot be trusted later.
    if (_store) {
        std::vector<std::string> reports = _store->FallbackReports();
        if (_texturePool) {
            const std::vector<std::string>& failures = _texturePool->Failures();
            reports.insert(reports.end(), failures.begin(), failures.end());
        }
        if (!reports.empty()) {
            VtStringArray asArray(reports.begin(), reports.end());
            stats["materialFallbacks"] = VtValue(asArray);
        }
    }
    return stats;
}

PXR_NAMESPACE_CLOSE_SCOPE
