#include "render_pass.h"
#include "render_settings.h"

#include "hdclaude/core/color_space.h"
#include "hdclaude/core/downsample.h"
#include "hdclaude/core/environment.h"

#include <cstdlib>

#include "camera.h"
#include "material.h"
#include "retessellation_scene_index_plugin.h"
#include "sphere_scene_index.h"

#include "hdclaude/core/sphere_mesh.h"
#include "hdclaude/gpu/environment_distribution.h"
#include "render_buffer.h"
#include "render_delegate.h"
#include "refinement_queue.h"
#include "render_param.h"
#include "scene_store.h"
#include "texture_loader.h"
#include "trace.h"

#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/tf/enum.h"
#include "pxr/base/tf/getenv.h"
#include "pxr/base/tf/stringUtils.h"
#include "pxr/base/plug/plugin.h"
#include "pxr/base/plug/registry.h"
#include "pxr/base/tf/hash.h"
#include "pxr/imaging/hd/aov.h"
#include "pxr/imaging/hd/changeTracker.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/renderPassState.h"
#include "pxr/imaging/hd/sceneGlobalsSchema.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/hd/xformSchema.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <cstdio>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <limits>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

TF_DEFINE_PRIVATE_TOKENS(_tokens,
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
                         (splatTransport)
                         (curveGeometry)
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
                         (denoiser)
                         (denoiserQuality)
                         (denoiserDevice)
                         (denoiserStart)
                         (diffuseAlbedo)
                         (specularAlbedo)
                         (roughness));

/// The reconstruction setting, parsed.
///
/// A name nobody recognises is reported and refused rather than guessed at: a
/// user who typed "perf" and got a reference render with no explanation would
/// have no way to tell that from DLSS being unavailable, and the whole purpose
/// of the setting is to make those two states distinguishable.
struct ReconstructionChoice {
    bool on = false;
    hdclaude::ReconstructionQuality quality =
        hdclaude::ReconstructionQuality::NativeResolution;
    bool recognised = true;
};

std::string Lowered(const std::string& text)
{
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

/// The denoiser settings, parsed. A name nobody recognises is reported and
/// read as its default, for the reason ReconstructionChoice gives.
struct DenoiseChoice {
    bool on = false;
    hdclaude::DenoiserQuality quality = hdclaude::DenoiserQuality::High;
    hdclaude::DenoiserDevice device = hdclaude::DenoiserDevice::Default;
    std::string deviceName = "default";
    /// The first preview's sample count; 0, the finished frame alone.
    std::uint32_t start = 16;
};

/// Where a standalone install keeps the OIDN runtime: hdClaude/oidn, beside
/// hdClaude/resources (src/hydra/CMakeLists.txt). Empty when the plugin
/// cannot be found, and a directory that does not exist in a Houdini build,
/// which ships none and loads Houdini's (docs/denoising.md 2).
std::string DenoiserRuntimeDirectory()
{
    if (PlugPluginPtr plugin =
            PlugRegistry::GetInstance().GetPluginWithName("hdClaude")) {
        return (std::filesystem::path(plugin->GetResourcePath()).parent_path() /
                "oidn")
            .string();
    }
    return {};
}

ReconstructionChoice ParseReconstruction(const std::string& value)
{
    using Q = hdclaude::ReconstructionQuality;
    const std::string name = Lowered(value);
    ReconstructionChoice choice;
    if (name.empty() || name == "off" || name == "none" || name == "0") {
        return choice;
    }
    choice.on = true;
    if (name == "dlaa" || name == "native") {
        choice.quality = Q::NativeResolution;
    } else if (name == "quality") {
        choice.quality = Q::Quality;
    } else if (name == "balanced") {
        choice.quality = Q::Balanced;
    } else if (name == "performance" || name == "perf") {
        choice.quality = Q::Performance;
    } else if (name == "ultraperformance" || name == "ultra-performance" ||
               name == "ultraperf") {
        choice.quality = Q::UltraPerformance;
    } else {
        choice.on = false;
        choice.recognised = false;
    }
    return choice;
}

bool ParseModel(const std::string& value, hdclaude::ReconstructionModel* out)
{
    using M = hdclaude::ReconstructionModel;
    const std::string name = Lowered(value);
    if (name.empty() || name == "super-resolution" || name == "sr") {
        *out = M::SuperResolution;
    } else if (name == "ray-reconstruction" || name == "rr") {
        *out = M::RayReconstruction;
    } else {
        return false;
    }
    return true;
}

bool ParsePreset(const std::string& value, hdclaude::ReconstructionPreset* out)
{
    using P = hdclaude::ReconstructionPreset;
    const std::string name = Lowered(value);
    if (name.empty() || name == "default") {
        *out = P::Default;
    } else if (name == "stable" || name == "f") {
        *out = P::Stable;
    } else if (name == "transformer" || name == "k") {
        *out = P::Transformer;
    } else if (name == "transformer-alt" || name == "transformeralt" ||
               name == "j") {
        *out = P::TransformerAlternate;
    } else {
        return false;
    }
    return true;
}

/// The AOVs a pass writes, as the host bound them.
struct BoundAovs {
    HdClaudeRenderBuffer* color = nullptr;
    HdClaudeRenderBuffer* depth = nullptr;
    TfToken depthName;
    /// What the depth holds where nothing was hit: 1 for window depth, the
    /// largest float for a linear distance.
    float depthMiss = 1.0f;
    HdClaudeRenderBuffer* normal = nullptr;
    HdClaudeRenderBuffer* roughness = nullptr;
    HdClaudeRenderBuffer* diffuseAlbedo = nullptr;
    HdClaudeRenderBuffer* specularAlbedo = nullptr;
    HdClaudeRenderBuffer* primId = nullptr;
    HdClaudeRenderBuffer* instanceId = nullptr;
    HdClaudeRenderBuffer* elementId = nullptr;
};

/// The guides those AOVs are written from.
hdclaude::GuideReads GuidesFor(const BoundAovs& aovs)
{
    hdclaude::GuideReads reads;
    reads.depth = aovs.depth != nullptr;
    reads.motion = false;
    reads.surface = aovs.normal || aovs.roughness || aovs.diffuseAlbedo ||
                    aovs.specularAlbedo;
    reads.specularHitDistance = false;
    reads.pick = aovs.primId || aovs.instanceId;
    return reads;
}

/// Linear depth, in place, from the window depth the tracer measured, through
/// the projection the frame was traced with. Each pixel is taken back to the
/// view at its own centre, so an off-centre or oblique frustum is followed, and
/// the distance is along the view axis: -z in view space. Window depth is what
/// the reconstruction guides need, so it is converted on the way out rather
/// than in the kernel.
void LinearizeDepth(const GfMatrix4d& projection, unsigned int width,
                    unsigned int height, float miss, std::vector<float>* depth)
{
    const GfMatrix4d clipToView = projection.GetInverse();
    for (unsigned int y = 0; y < height; ++y) {
        const double ndcY = 2.0 * (y + 0.5) / height - 1.0;
        for (unsigned int x = 0; x < width; ++x) {
            float& value = (*depth)[static_cast<std::size_t>(y) * width + x];
            if (!(value < 1.0f)) {
                value = miss;
                continue;
            }
            const GfVec4d view =
                GfVec4d(2.0 * (x + 0.5) / width - 1.0, ndcY,
                        2.0 * double(value) - 1.0, 1.0) *
                clipToView;
            value = static_cast<float>(-view[2] / view[3]);
        }
    }
}

/// Writes one finished frame -- its image already exposed -- into the bound
/// AOVs. With `onlyEmpty`, only into buffers that hold no frame yet: a
/// frame that has finished is not written again into buffers that have it.
void WriteFrame(const BoundAovs& aovs, const hdclaude::FrameResult& frame,
                unsigned int width, unsigned int height, bool onlyEmpty)
{
    const auto wants = [onlyEmpty](HdClaudeRenderBuffer* buffer) {
        return buffer != nullptr && (!onlyEmpty || buffer->HoldsNoFrame());
    };
    const std::vector<float>& image = frame.image;
    if (wants(aovs.color) && !aovs.color->Write(image)) {
        static bool warnedColorFormat = false;
        if (!warnedColorFormat) {
            warnedColorFormat = true;
            TF_WARN("hdClaude: the color AOV is bound as %s, which hdClaude "
                    "cannot write; it keeps its allocation.",
                    TfEnum::GetName(aovs.color->GetFormat()).c_str());
        }
    }
    // Depth only when a host asked for it, and untouched on the way: it is a
    // geometric measurement rather than a picture, so no exposure and no
    // transfer function apply to it.
    //
    // And only when it describes the same grid as the colour AOV. An upscaling
    // reconstruction traces smaller than it outputs, so the depth guide is at
    // `renderWidth` x `renderHeight` while the buffer is at the output extent;
    // writing one into the other reads a correct buffer at the wrong stride.
    // The guide is real and correct, it is simply not an AOV at this size, so
    // it is withheld rather than stretched into place.
    // The reconstruction guides follow depth's rule for the same reason: they
    // describe the traced grid, so they are written only where that is the
    // buffer's grid.
    if (frame.renderWidth == width && frame.renderHeight == height) {
        if (wants(aovs.normal)) {
            aovs.normal->WriteData(frame.normalRoughness, 4, 0);
        }
        if (wants(aovs.roughness)) {
            aovs.roughness->WriteData(frame.normalRoughness, 4, 3);
        }
        if (wants(aovs.diffuseAlbedo)) {
            aovs.diffuseAlbedo->WriteData(frame.diffuseAlbedo, 3, 0);
        }
        if (wants(aovs.specularAlbedo)) {
            aovs.specularAlbedo->WriteData(frame.specularAlbedo, 3, 0);
        }
        // The picking AOVs. A host such as usdview binds them beside colour
        // and depth, and reads them back when the user clicks: the prim id
        // names the rprim through the render index, and the instance id which
        // of its instances.
        if (wants(aovs.primId)) {
            aovs.primId->WriteIds(frame.pick, 2, 0);
        }
        if (wants(aovs.instanceId)) {
            aovs.instanceId->WriteIds(frame.pick, 2, 1);
        }
    }
    // Faces are not tracked through triangulation and refinement, so no pixel
    // names one. -1, the AOV's clear value, says that; the zero a fresh buffer
    // holds would name face 0 of whatever was hit.
    if (wants(aovs.elementId)) {
        const float none = -1.0f;
        aovs.elementId->Clear(&none);
    }
    if (wants(aovs.depth) && !frame.depth.empty()) {
        if (frame.renderWidth == width && frame.renderHeight == height) {
            if (!aovs.depth->WriteScalar(frame.depth)) {
                static bool warnedDepthFormat = false;
                if (!warnedDepthFormat) {
                    warnedDepthFormat = true;
                    TF_WARN(
                        "hdClaude: the depth AOV <%s> is bound as %s, which "
                        "hdClaude cannot write; it keeps its allocation, "
                        "which a host reads as a surface on the near plane.",
                        aovs.depthName.GetText(),
                        TfEnum::GetName(aovs.depth->GetFormat()).c_str());
                }
            } else if (HdClaudeTraceEnabled()) {
                // What a host reading depth under its cursor will find: the
                // centre pixel, and the nearest surface anywhere.
                float nearest = aovs.depthMiss;
                std::size_t covered = 0;
                for (float value : frame.depth) {
                    if (value < aovs.depthMiss) {
                        nearest = std::min(nearest, value);
                        ++covered;
                    }
                }
                const std::size_t centre =
                    static_cast<std::size_t>(height / 2) * width + width / 2;
                HdClaudeTrace(
                    "depth <%s> %s: centre %.7g, nearest %.7g, %.1f%% of "
                    "pixels on a surface%s",
                    aovs.depthName.GetText(),
                    TfEnum::GetName(aovs.depth->GetFormat()).c_str(),
                    frame.depth[centre], nearest,
                    100.0 * static_cast<double>(covered) /
                        static_cast<double>(frame.depth.size()),
                    onlyEmpty ? ", into a buffer bound after the frame "
                                "finished"
                              : "");
            }
        } else {
            static bool warnedDepthExtent = false;
            if (!warnedDepthExtent) {
                warnedDepthExtent = true;
                TF_WARN(
                    "hdClaude: the depth AOV, and with it the picking AOVs, "
                    "are not written while reconstruction upscales -- the "
                    "frame was traced at %ux%u and the buffer is %ux%u. Use "
                    "the DLAA mode, which traces at the output extent.",
                    frame.renderWidth, frame.renderHeight, width, height);
            }
        }
    }
}

/// The render tag a cull volume's purpose corresponds to. The default
/// purpose is drawn under the `geometry` tag, whichever way it is spelled.
TfToken RenderTagOfPurpose(const TfToken& purpose)
{
    static const TfToken kDefault("default");
    return purpose.IsEmpty() || purpose == kDefault ? HdRenderTagTokens->geometry
                                                    : purpose;
}

/// What a pass with these render tags and this collection draws.
///
/// An rprim is drawn when its id is under one of the collection's roots and
/// none of its exclusions, and its render tag -- the render index's, which
/// Hydra keeps current even for a prim it no longer syncs -- is one of the
/// pass's tags. No tags is no filtering, as it is for Hydra's own tasks.
HdClaudeDrawSelection DrawSelection(HdRenderIndex* index,
                                    const HdRprimCollection& collection,
                                    TfTokenVector tags, std::size_t* key)
{
    std::sort(tags.begin(), tags.end());
    const SdfPathVector roots = collection.GetRootPaths();
    const SdfPathVector excludes = collection.GetExcludePaths();
    *key = TfHash::Combine(
        tags, roots, excludes,
        index ? index->GetChangeTracker().GetRenderTagVersion() : 0u);

    HdClaudeDrawSelection selection;
    selection.includesRprim = [index, tags, roots, excludes](const SdfPath& id) {
        const auto under = [&id](const SdfPath& prefix) {
            return id.HasPrefix(prefix);
        };
        if (!roots.empty() && std::none_of(roots.begin(), roots.end(), under)) {
            return false;
        }
        if (std::any_of(excludes.begin(), excludes.end(), under)) {
            return false;
        }
        if (tags.empty() || index == nullptr) {
            return true;
        }
        return std::binary_search(tags.begin(), tags.end(),
                                  index->GetRenderTag(id));
    };
    selection.includesPurpose = [tags](const TfToken& purpose) {
        return tags.empty() || std::binary_search(tags.begin(), tags.end(),
                                                  RenderTagOfPurpose(purpose));
    };
    return selection;
}

}  // namespace

std::string HdClaudeRenderPass::ResolveWorkingColorSpace()
{
    // The setting first, as the default the schema leaves to the renderer.
    // Reported once per name and rendered as lin_rec709 rather than guessed
    // at: a misspelled space would otherwise be a plausible picture in the
    // wrong primaries.
    std::string workingSpace = _renderDelegate->GetRenderSetting<std::string>(
        _tokens->workingColorSpace, std::string("lin_rec709"));
    if (hdclaude::FindWorkingColorSpace(workingSpace) == nullptr) {
        if (_reportedWorkingColorSpace != workingSpace) {
            _reportedWorkingColorSpace = workingSpace;
            TF_WARN("hdClaude: \"%s\" is not a working color space hdClaude "
                    "knows, so it renders in lin_rec709. Use one of: %s.",
                    workingSpace.c_str(),
                    TfStringJoin(hdclaude::WorkingColorSpaceNames(), ", ").c_str());
        }
        workingSpace = "lin_rec709";
    }

    // Then the stage. UsdRenderSettings.renderingColorSpace is the scene's
    // own statement of the space its shading math is in, so when the active
    // settings prim authors one hdClaude can render in, it is the working
    // space. One it cannot -- a display-referred or encoded space, or a linear
    // one hdClaude has no table for -- is reported, and the setting stands.
    const TfToken stageSpace = HdClaudeActiveRenderingColorSpace(GetRenderIndex());
    if (!stageSpace.IsEmpty()) {
        if (hdclaude::FindWorkingColorSpace(stageSpace.GetString()) != nullptr) {
            if (stageSpace.GetString() != workingSpace) {
                HdClaudeTrace("working color space %s, from the stage's "
                              "renderingColorSpace",
                              stageSpace.GetText());
            }
            workingSpace = stageSpace.GetString();
        } else if (_reportedRenderingColorSpace != stageSpace.GetString()) {
            _reportedRenderingColorSpace = stageSpace.GetString();
            TF_WARN("hdClaude: the stage's renderingColorSpace \"%s\" is not a "
                    "working color space hdClaude can render in, so it renders in "
                    "%s. Use one of: %s.",
                    stageSpace.GetText(), workingSpace.c_str(),
                    TfStringJoin(hdclaude::WorkingColorSpaceNames(), ", ").c_str());
        }
    }
    return workingSpace;
}

void HdClaudeRenderPass::ResolveMeniscus(hdclaude::RenderSettings& settings)
{
    const float height =
        _renderDelegate->GetRenderSetting<float>(_tokens->meniscusHeight, 0.0f);
    const float angle = _renderDelegate->GetRenderSetting<float>(
        _tokens->meniscusContactAngle, 0.0f);
    settings.meniscusHeight = 0.0f;
    settings.meniscusContactAngle = 0.0f;

    std::string report;
    if (!(height >= 0.0f) || !std::isfinite(height)) {
        report = TfStringPrintf("the meniscus height %g is not a height in "
                                "millimetres, so no meniscus is drawn", height);
    } else if (height > 0.0f && !settings.cameraNearClip) {
        report = "a meniscus is asked for with \"Camera near clip\" off. It is "
                 "where water meets the near plane, so none is drawn";
    } else if (height > 0.0f) {
        constexpr float kMost = hdclaude::RenderSettings::kMaxMeniscusContactAngle;
        if (angle >= 0.0f && angle <= kMost) {
            settings.meniscusContactAngle = angle;
        } else {
            report = TfStringPrintf("the meniscus contact angle %g is not between "
                                    "0 and %g degrees, so clean glass is used, 0",
                                    angle, kMost);
        }
        bool known = false;
        const double metersPerUnit =
            _renderDelegate->SceneStore()->MetersPerUnit(&known);
        settings.meniscusHeight = static_cast<float>(height * 1.0e-3 / metersPerUnit);
        if (!known) {
            report += std::string(report.empty() ? "" : "; ") +
                      TfStringPrintf("the stage's units are not known, having no "
                                     "light to carry them, so the meniscus is sized "
                                     "at %g metres per unit. Set \"Meters per unit\"",
                                     metersPerUnit);
        }
    }
    if (report != _reportedMeniscus) {
        _reportedMeniscus = report;
        if (!report.empty()) {
            TF_WARN("hdClaude: %s.", report.c_str());
        }
    }
}

void HdClaudeRenderPass::ResolveCaustics(hdclaude::RenderSettings& settings)
{
    const hdclaude::RenderSettings defaults;
    settings.caustics =
        _renderDelegate->GetRenderSetting<bool>(_tokens->caustics, defaults.caustics);
    settings.causticLamps = _renderDelegate->GetRenderSetting<bool>(
        _tokens->causticLamps, defaults.causticLamps);
    const int photons = _renderDelegate->GetRenderSetting<int>(
        _tokens->causticPhotons, static_cast<int>(defaults.causticPhotons));
    const float radius = _renderDelegate->GetRenderSetting<float>(
        _tokens->causticRadius, defaults.causticRadius);
    // Fifty-two bytes each, and a quarter more of them: a gigabyte.
    constexpr int kMostPhotons = 1 << 24;

    std::string report;
    if (photons > 0 && photons <= kMostPhotons) {
        settings.causticPhotons = static_cast<std::uint32_t>(photons);
    } else {
        settings.causticPhotons = defaults.causticPhotons;
        report = TfStringPrintf("%d caustic photons a sample is not between 1 and "
                                "%d, so %u are used",
                                photons, kMostPhotons, settings.causticPhotons);
    }
    if (radius > 0.0f && std::isfinite(radius)) {
        settings.causticRadius = radius;
    } else {
        settings.causticRadius = defaults.causticRadius;
        report += std::string(report.empty() ? "" : "; ") +
                  TfStringPrintf("a caustic radius of %g pixels is not a radius, "
                                 "so %g is used", radius, settings.causticRadius);
    }
    if (report != _reportedCaustics) {
        _reportedCaustics = report;
        if (!report.empty()) {
            TF_WARN("hdClaude: %s.", report.c_str());
        }
    }
}

void HdClaudeRenderPass::ResolvePreview(bool reconstructing)
{
    const int downsample =
        _renderDelegate->GetRenderSetting<int>(_tokens->previewDownsample, 4);
    const int samples =
        _renderDelegate->GetRenderSetting<int>(_tokens->previewSamples, 4);

    std::string report;
    _previewDownsample =
        static_cast<std::uint32_t>(std::clamp(downsample, 1, kMostPreviewDownsample));
    if (downsample != static_cast<int>(_previewDownsample)) {
        report = TfStringPrintf("a preview downsample of %d is not between 1 and %d, "
                                "so %u is used",
                                downsample, kMostPreviewDownsample, _previewDownsample);
    }
    _previewSamples = static_cast<std::uint32_t>(std::max(samples, 1));
    if (samples < 1) {
        report += std::string(report.empty() ? "" : "; ") +
                  TfStringPrintf("%d preview samples is not a number of samples, so "
                                 "1 is used", samples);
    }
    // A reconstruction backend chooses what to trace. Nothing is reported: a
    // preview is the default, so most who use one never asked for the other.
    if (reconstructing) {
        _previewDownsample = 1;
    }
    // A host that will keep only the finished frame says so: usdrecord does,
    // and everything else built on UsdAppUtilsFrameRecorder. What such a render
    // is given first is seen by nobody.
    if (!_renderDelegate->GetRenderSetting<bool>(
            HdRenderSettingsTokens->enableInteractive, true)) {
        _previewDownsample = 1;
    }
    if (report != _reportedPreview) {
        _reportedPreview = report;
        if (!report.empty()) {
            TF_WARN("hdClaude: %s.", report.c_str());
        }
    }
}

HdClaudeShutter HdClaudeRenderPass::ResolveShutter(
    const HdRenderPassStateSharedPtr& state, bool reconstructing)
{
    const int samples =
        _renderDelegate->GetRenderSetting<int>(_tokens->motionSamples, 32);
    _motionSamples = static_cast<std::uint32_t>(
        std::clamp(samples, 1, kMostMotionSamples));
    std::string report;
    if (samples != static_cast<int>(_motionSamples)) {
        report = TfStringPrintf("%d motion samples is not between 1 and %d, so %u "
                                "are used",
                                samples, kMostMotionSamples, _motionSamples);
    }
    HdClaudeShutter shutter;
    if (_renderDelegate->GetRenderSetting<bool>(_tokens->motionBlur, true)) {
        if (const HdCamera* camera = state->GetCamera()) {
            shutter.open = camera->GetShutterOpen();
            shutter.close = camera->GetShutterClose();
        }
    }
    if (!std::isfinite(shutter.open) || !std::isfinite(shutter.close) ||
        shutter.close < shutter.open) {
        report += std::string(report.empty() ? "" : "; ") +
                  TfStringPrintf("a shutter that opens at %g and closes at %g is not "
                                 "open at any time, so nothing is blurred",
                                 shutter.open, shutter.close);
        shutter = {};
    }
    if (shutter.Blurs() && reconstructing) {
        report += std::string(report.empty() ? "" : "; ") +
                  std::string("Reconstruction makes each frame of one moment, so "
                              "nothing is blurred; set Reconstruction to off");
        shutter = {};
    }
    if (report != _reportedShutter) {
        _reportedShutter = report;
        if (!report.empty()) {
            TF_WARN("hdClaude: %s.", report.c_str());
        }
    }
    return shutter;
}

bool HdClaudeRenderPass::Framing::operator==(const Framing& other) const
{
    return shutter == other.shutter && width == other.width && height == other.height &&
           sceneRevision == other.sceneRevision &&
           cullRevision == other.cullRevision &&
           settingsVersion == other.settingsVersion &&
           workingColorSpace == other.workingColorSpace &&
           currentFrame == other.currentFrame &&
           cameraExposureScale == other.cameraExposureScale &&
           selection == other.selection &&
           std::memcmp(camera.cameraToWorld, other.camera.cameraToWorld,
                       sizeof(camera.cameraToWorld)) == 0 &&
           // The whole projection, and not only the field of view it
           // implies: an off-centre shift, a new near or far plane and an
           // orthographic zoom change nothing else, and each changes every
           // pixel's ray or depth.
           std::memcmp(camera.worldToClip, other.camera.worldToClip,
                       sizeof(camera.worldToClip)) == 0 &&
           camera.tanHalfFov == other.camera.tanHalfFov &&
           camera.aspect == other.camera.aspect &&
           camera.orthographicHalfHeight == other.camera.orthographicHalfHeight;
}

HdClaudeRenderPass::HdClaudeRenderPass(HdRenderIndex* index,
                                       const HdRprimCollection& collection,
                                       HdClaudeRenderDelegate* renderDelegate)
    : HdRenderPass(index, collection), _renderDelegate(renderDelegate)
{
}

HdClaudeRenderPass::~HdClaudeRenderPass() = default;

bool HdClaudeRenderPass::IsConverged() const { return _converged; }

void HdClaudeRenderPass::_Execute(
    const HdRenderPassStateSharedPtr& renderPassState,
    const TfTokenVector& renderTags)
{
    if (!_renderDelegate || !renderPassState) {
        return;
    }

    // Every AOV starts this execute unconverged. Whatever happens below either
    // finishes the image and says so, or leaves it unconverged so the host
    // calls back.
    HdClaudeRenderBuffer* colorBuffer = nullptr;
    const HdRenderPassAovBinding* colorBinding = nullptr;
    HdClaudeRenderBuffer* depthBuffer = nullptr;
    HdClaudeRenderBuffer* normalBuffer = nullptr;
    HdClaudeRenderBuffer* roughnessBuffer = nullptr;
    HdClaudeRenderBuffer* diffuseAlbedoBuffer = nullptr;
    HdClaudeRenderBuffer* specularAlbedoBuffer = nullptr;
    HdClaudeRenderBuffer* primIdBuffer = nullptr;
    HdClaudeRenderBuffer* instanceIdBuffer = nullptr;
    HdClaudeRenderBuffer* elementIdBuffer = nullptr;
    const HdRenderPassAovBindingVector& bindings =
        renderPassState->GetAovBindings();
    TfToken depthName;
    for (const HdRenderPassAovBinding& binding : bindings) {
        auto* buffer = dynamic_cast<HdClaudeRenderBuffer*>(binding.renderBuffer);
        if (!buffer) {
            // A buffer hdClaude did not create, which it has no way to fill.
            // Said rather than skipped: a host reading it gets its own
            // allocation back, and a depth of zero is a surface at the eye.
            static bool warnedForeignBuffer = false;
            if (!warnedForeignBuffer) {
                warnedForeignBuffer = true;
                TF_WARN("hdClaude: the AOV binding \"%s\" holds %s, not a "
                        "render buffer this delegate created; it is not "
                        "written",
                        binding.aovName.GetText(),
                        binding.renderBuffer ? "a buffer of another delegate"
                                             : "no buffer");
            }
            continue;
        }
        buffer->SetConverged(false);
        if (binding.aovName == HdAovTokens->color) {
            colorBuffer = buffer;
            colorBinding = &binding;
        } else if (HdAovHasDepthSemantic(binding.aovName) ||
                   HdAovHasDepthStencilSemantic(binding.aovName)) {
            // By suffix, which is how Hydra identifies a depth binding
            // (HdRenderPassAovBinding::aovName): a host need not call it
            // exactly "depth".
            depthBuffer = buffer;
            depthName = binding.aovName;
        } else if (binding.aovName == HdAovTokens->normal) {
            normalBuffer = buffer;
        } else if (binding.aovName == _tokens->roughness) {
            roughnessBuffer = buffer;
        } else if (binding.aovName == _tokens->diffuseAlbedo) {
            diffuseAlbedoBuffer = buffer;
        } else if (binding.aovName == _tokens->specularAlbedo) {
            specularAlbedoBuffer = buffer;
        } else if (binding.aovName == HdAovTokens->primId) {
            primIdBuffer = buffer;
        } else if (binding.aovName == HdAovTokens->instanceId) {
            instanceIdBuffer = buffer;
        } else if (binding.aovName == HdAovTokens->elementId) {
            elementIdBuffer = buffer;
        }
    }

    // How a failure ends.
    //
    // Retrying is right for a transient fault and wrong for a deterministic
    // one: a host that renders until convergence will spin forever on a
    // failure that cannot succeed. So a failure is retried a bounded number of
    // times and then reported as converged -- the image is wrong either way,
    // and an application that never returns is the worse of the two. The
    // counter resets on any successful frame.
    const auto noteFailure = [&]() -> bool {
        ++_consecutiveFailures;
        if (_consecutiveFailures < kMaxConsecutiveFailures) {
            return false;
        }
        TF_RUNTIME_ERROR(
            "hdClaude: giving up after %u consecutive failures; the frame is "
            "reported complete so the host does not spin. See the errors above.",
            _consecutiveFailures);
        return true;
    };

    const auto markConverged = [&](bool converged) {
        _converged = converged;
        for (const HdRenderPassAovBinding& binding : bindings) {
            if (auto* buffer =
                    dynamic_cast<HdClaudeRenderBuffer*>(binding.renderBuffer)) {
                buffer->SetConverged(converged);
            }
        }
    };

    HdClaudeTrace("execute: %zu aov bindings", bindings.size());
    if (HdClaudeTraceEnabled()) {
        // What the host bound, said when it changes: the AOVs a host reads
        // are the ones it binds, under the names and formats it chose.
        std::string described;
        for (const HdRenderPassAovBinding& binding : bindings) {
            const HdRenderBuffer* buffer = binding.renderBuffer;
            char line[256];
            std::snprintf(
                line, sizeof(line), " \"%s\" %s %ux%u%s;",
                binding.aovName.GetText(),
                buffer ? TfEnum::GetName(buffer->GetFormat()).c_str() : "-",
                buffer ? buffer->GetWidth() : 0u,
                buffer ? buffer->GetHeight() : 0u,
                dynamic_cast<const HdClaudeRenderBuffer*>(buffer)
                    ? ""
                    : " (not an hdClaude buffer)");
            described += line;
        }
        if (described != _tracedBindings) {
            _tracedBindings = described;
            HdClaudeTrace("aov bindings:%s", described.c_str());
        }
    }
    BoundAovs bound;
    bound.color = colorBuffer;
    bound.depth = depthBuffer;
    bound.depthName = depthName;
    bound.normal = normalBuffer;
    bound.roughness = roughnessBuffer;
    bound.diffuseAlbedo = diffuseAlbedoBuffer;
    bound.specularAlbedo = specularAlbedoBuffer;
    bound.primId = primIdBuffer;
    bound.instanceId = instanceIdBuffer;
    bound.elementId = elementIdBuffer;

    // What the depth AOV holds (the delegate's `depthStyle` setting). A value
    // that is neither is said once and read as Hydra's own.
    const std::string depthStyle = _renderDelegate->GetRenderSetting<std::string>(
        _tokens->depthStyle, std::string("opengl"));
    const bool linearDepth = depthStyle == "linear";
    if (!linearDepth && depthStyle != "opengl" &&
        _reportedDepthStyle != depthStyle) {
        _reportedDepthStyle = depthStyle;
        TF_WARN("hdClaude: \"%s\" is not a depth style, so depth is window "
                "depth (opengl). Use one of: opengl, linear.",
                depthStyle.c_str());
    }
    if (linearDepth) {
        bound.depthMiss = std::numeric_limits<float>::max();
    }

    hdclaude::PathTracer* tracer = _renderDelegate->PathTracer();
    HdClaudeSceneStore* store = _renderDelegate->SceneStore();
    if (!tracer || !store) {
        // The backend never came up. The reason was reported once at
        // construction and is in render stats; repeating it per frame would
        // bury it. Nothing will change on a retry, so this is converged.
        if (colorBuffer && colorBinding) {
            colorBuffer->Clear(
                colorBinding->clearValue.IsHolding<GfVec4f>()
                    ? colorBinding->clearValue.UncheckedGet<GfVec4f>().data()
                    : nullptr);
        }
        markConverged(true);
        return;
    }

    // The frame's extent comes from whichever AOV is bound. Colour when the
    // host asks for it; otherwise a data AOV on its own, which is what a
    // viewer showing one guide binds -- returning here without colour, as this
    // once did, left a normal AOV chosen in usdview never written at all.
    HdClaudeRenderBuffer* extentBuffer = colorBuffer;
    for (HdClaudeRenderBuffer* candidate :
         {depthBuffer, normalBuffer, roughnessBuffer, diffuseAlbedoBuffer,
          specularAlbedoBuffer, primIdBuffer, instanceIdBuffer,
          elementIdBuffer}) {
        if (extentBuffer == nullptr) {
            extentBuffer = candidate;
        }
    }
    if (!extentBuffer) {
        // Nothing hdClaude produces was asked for.
        markConverged(true);
        return;
    }

    const unsigned int width = extentBuffer->GetWidth();
    const unsigned int height = extentBuffer->GetHeight();
    if (width == 0 || height == 0) {
        markConverged(true);
        return;
    }

    // --- Settings ------------------------------------------------------------
    const unsigned int settingsVersion =
        _renderDelegate->GetRenderSettingsVersion();
    const std::uint32_t targetSamples = static_cast<std::uint32_t>(
        std::clamp(_renderDelegate->GetRenderSetting<int>(
                       _tokens->samplesPerPixel, 64),
                   1, 65536));
    const std::uint32_t maxBounces = static_cast<std::uint32_t>(std::clamp(
        _renderDelegate->GetRenderSetting<int>(_tokens->maxBounces, 4), 1, 64));
    const std::uint32_t samplesPerFrame = static_cast<std::uint32_t>(std::clamp(
        _renderDelegate->GetRenderSetting<int>(_tokens->samplesPerFrame, 4), 1,
        4096));

    // --- Geometry settings ----------------------------------------------------
    //
    // These decide what an rprim *is*, so a change to one cannot take effect on
    // the next frame the way a sample count can: the prototypes were built the
    // old way during Sync and have to be built again. This is the only part of
    // the delegate holding a render index, so this is where that happens.
    //
    // Every rprim is marked rather than only the curves. Subdivision belongs to
    // meshes and curve geometry to curves, and separating them would mean
    // asking the index what type each prim is to save work in a case that
    // happens when somebody moves a slider.
    {
        const std::string curveGeometry =
            _renderDelegate->GetRenderSetting<std::string>(
                _tokens->curveGeometry, std::string("implicit"));
        // Anything but `swept` is the default, implicit, and says so once. The
        // fallback has to agree with the delegate's: a pass that read an
        // unset setting as swept would rebuild every curve on its first frame,
        // holding both forms at once on exactly the asset the default exists
        // for.
        if (curveGeometry != "swept" && curveGeometry != "implicit" &&
            _reportedCurveGeometry != curveGeometry) {
            _reportedCurveGeometry = curveGeometry;
            TF_WARN(
                "hdClaude: \"%s\" is not a curve geometry, so curves render "
                "implicit. Use one of: implicit, swept.",
                curveGeometry.c_str());
        }
        const int curveSides = std::clamp(
            _renderDelegate->GetRenderSetting<int>(_tokens->curveSides, 6), 3,
            64);
        const int curveSegmentSamples = std::clamp(
            _renderDelegate->GetRenderSetting<int>(_tokens->curveSegmentSamples,
                                                   1),
            1, 32);
        HdClaudeTessellationSettings tessellation;
        tessellation.level =
            _renderDelegate->GetRenderSetting<int>(_tokens->subdivisionLevel,
                                                   kHdClaudeDefaultSubdivisionLevel);
        tessellation.perFace = _renderDelegate->GetRenderSetting<bool>(
            _tokens->perFaceSubdivision, false);
        // Per-face needs a sampled view exactly as per-mesh does, so it turns
        // the same machinery on rather than duplicating it.
        tessellation.adaptive =
            tessellation.perFace ||
            _renderDelegate->GetRenderSetting<bool>(
                _tokens->adaptiveSubdivision, false);
        tessellation.targetEdgePixels =
            _renderDelegate->GetRenderSetting<float>(
                _tokens->subdivisionEdgePixels, 4.0f);
        tessellation.offScreenLevel = _renderDelegate->GetRenderSetting<int>(
            _tokens->subdivisionOffScreenLevel, 1);
        tessellation.maxRefinedFaces =
            static_cast<std::size_t>(std::max(
                _renderDelegate->GetRenderSetting<int>(
                    _tokens->subdivisionFaceBudget, 4 * 1024 * 1024),
                1));
        tessellation.followCamera = _renderDelegate->GetRenderSetting<bool>(
            _tokens->subdivisionFollowsCamera, false);
        tessellation.retessellate =
            _renderDelegate->GetRenderSetting<int>(_tokens->retessellate, 0);
        tessellation = HdClaudeClampTessellation(tessellation);

        // Texture quality. Unlike the geometry settings below it, this changes
        // nothing an rprim publishes: the pool re-decodes each image into the
        // slot it already holds, so every generated material's texture indices
        // stand and nothing has to be recompiled. What it does need is a
        // republication, because the scene the renderer holds carries a copy of
        // the images.
        const std::string textureQuality =
            _renderDelegate->GetRenderSetting<std::string>(
                _tokens->textureQuality, std::string("high"));
        if (!HdClaudeIsTextureQuality(textureQuality) &&
            _reportedTextureQuality != textureQuality) {
            _reportedTextureQuality = textureQuality;
            TF_WARN(
                "hdClaude: \"%s\" is not a texture quality, so textures are "
                "loaded as authored. Use one of: high, medium, low, or a "
                "longest edge in pixels such as 2048 or 2k.",
                textureQuality.c_str());
        }
        if (HdClaudeTexturePool* pool = _renderDelegate->TexturePool()) {
            if (pool->SetMaxEdge(HdClaudeTextureEdgeCap(textureQuality))) {
                _hasUploaded = false;
            }
            // Bumped to have textures written since they were read read again.
            // Any change is the request; the value itself means nothing.
            const int reloadTextures =
                _renderDelegate->GetRenderSetting<int>(_tokens->reloadTextures, 0);
            if (reloadTextures != _reloadTextures) {
                _reloadTextures = reloadTextures;
                if (pool->ReloadChanged() != 0) {
                    _hasUploaded = false;
                }
            }
        }
        // A changed limit republishes, so textures it now admits -- or no
        // longer admits -- are uploaded or dropped at once.
        const std::uint64_t textureMemoryLimit =
            static_cast<std::uint64_t>(std::max(
                0, _renderDelegate->GetRenderSetting<int>(
                       _tokens->textureMemoryLimit, 0)))
            << 20;
        if (textureMemoryLimit != _textureMemoryLimit) {
            _textureMemoryLimit = textureMemoryLimit;
            _hasUploaded = false;
        }
        const bool textureCompression = _renderDelegate->GetRenderSetting<bool>(
            _tokens->textureCompression, true);
        if (textureCompression != _textureCompression) {
            _textureCompression = textureCompression;
            _hasUploaded = false;
        }

        // How dense a converted sphere is. The scene index that does the
        // conversion owns this, because the mesh is its answer rather than the
        // mesh adapter's -- and it declares its own spheres dirty when it
        // changes, which is a resync of exactly those prims rather than of the
        // stage.
        if (HdClaudeSphereSceneIndex* spheres =
                HdClaudeFindSphereSceneIndex(GetRenderIndex())) {
            if (spheres->SetDivisions(
                    _renderDelegate->GetRenderSetting<int>(
                        _tokens->sphereRadial, hdclaude::kDefaultSphereRadial),
                    _renderDelegate->GetRenderSetting<int>(
                        _tokens->sphereAxial, hdclaude::kDefaultSphereAxial))) {
                HdClaudeTrace("sphere divisions now %d by %d",
                              spheres->GetRadialDivisions(),
                              spheres->GetAxialDivisions());
            }
        }

        auto* param = static_cast<HdClaudeRenderParam*>(
            _renderDelegate->GetRenderParam());
        if (param != nullptr) {
            param->SetBackgroundRefinement(_renderDelegate->GetRenderSetting<bool>(
                _tokens->backgroundRefinement, true));
        }
        if (param != nullptr &&
            param->SetGeometrySettings(curveGeometry != "swept", curveSides,
                                       curveSegmentSamples, tessellation)) {
            // Noted rather than acted on here. The camera the levels are
            // derived against is only known once the framing below is built,
            // and resyncing before sampling it would refine the stage twice.
            _resyncGeometry = true;
        }
    }

    // --- Reconstruction -------------------------------------------------------
    //
    // Off is the reference render this delegate has always done. On switches
    // the whole pass to interactive frames: each one is its own estimate at
    // `samplesPerFrame` samples, decorrelated from the last, and the averaging
    // that a reference render does in the film is done instead by the backend's
    // temporal history. The sample budget is spent the same way and means
    // something different, so `Samples per pixel` still bounds the sequence and
    // the last reconstructed frame is what a converged host is left looking at.
    const std::string reconstructionName =
        _renderDelegate->GetRenderSetting<std::string>(_tokens->reconstruction,
                                                       std::string("off"));
    const ReconstructionChoice reconstruction =
        ParseReconstruction(reconstructionName);
    if (!reconstruction.recognised && _reportedReconstruction != reconstructionName) {
        _reportedReconstruction = reconstructionName;
        TF_WARN(
            "hdClaude: \"%s\" is not a reconstruction mode, so this renders "
            "without reconstruction. Use one of: off, dlaa, quality, balanced, "
            "performance, ultraperformance.",
            reconstructionName.c_str());
    }

    const std::string modelName = _renderDelegate->GetRenderSetting<std::string>(
        _tokens->reconstructionModel, std::string("super-resolution"));
    hdclaude::ReconstructionModel model =
        hdclaude::ReconstructionModel::SuperResolution;
    if (!ParseModel(modelName, &model) && _reportedModel != modelName) {
        _reportedModel = modelName;
        TF_WARN(
            "hdClaude: \"%s\" is not a reconstruction model, so Super "
            "Resolution runs. Use one of: super-resolution, ray-reconstruction.",
            modelName.c_str());
    }

    const std::string presetName = _renderDelegate->GetRenderSetting<std::string>(
        _tokens->reconstructionPreset, std::string("default"));
    hdclaude::ReconstructionPreset preset =
        hdclaude::ReconstructionPreset::Default;
    if (!ParsePreset(presetName, &preset) && _reportedPreset != presetName) {
        _reportedPreset = presetName;
        TF_WARN(
            "hdClaude: \"%s\" is not a reconstruction preset, so the backend "
            "chooses its own. Use one of: default, stable (DLSS preset F), "
            "transformer (K), transformer-alt (J).",
            presetName.c_str());
    } else if (preset == hdclaude::ReconstructionPreset::Stable &&
               model == hdclaude::ReconstructionModel::RayReconstruction &&
               _reportedPreset != presetName + "/rr") {
        // Ray Reconstruction's presets are its own models, and none of them is
        // Super Resolution's convolutional F: the backend builds its default,
        // and this is where that is said rather than done quietly.
        _reportedPreset = presetName + "/rr";
        TF_WARN(
            "hdClaude: \"%s\" names Super Resolution's convolutional model, "
            "which Ray Reconstruction does not have, so Ray Reconstruction "
            "builds its default. Use default, transformer (preset E) or "
            "transformer-alt (preset D).",
            presetName.c_str());
    } else if (preset == hdclaude::ReconstructionPreset::Stable &&
               model == hdclaude::ReconstructionModel::SuperResolution &&
               _reportedPreset != presetName) {
        // Honoured as asked, and said once. SDK 310.9.1 marks preset F
        // deprecated in `nvsdk_ngx_defs.h` without removing it, so it still
        // selects the model -- until a runtime stops shipping it, at which point
        // NGX reverts to its default without saying so.
        _reportedPreset = presetName;
        TF_WARN(
            "hdClaude: \"%s\" selects DLSS preset F, which NVIDIA deprecates as "
            "of DLSS SDK 310.9.1. It is used as asked; transformer (K) is "
            "NVIDIA's recommendation.",
            presetName.c_str());
    }

    // --- Denoising ------------------------------------------------------------
    //
    // A reference render alone. An interactive frame is one decorrelated
    // estimate handed to a reconstruction backend, and denoising it as well
    // would be a second network over the first's output.
    DenoiseChoice denoise;
    {
        const std::string name = _renderDelegate->GetRenderSetting<std::string>(
            _tokens->denoiser, std::string("off"));
        const std::string lowered = Lowered(name);
        if (lowered == "oidn" || lowered == "on" || lowered == "1") {
            denoise.on = true;
        } else if (!(lowered.empty() || lowered == "off" || lowered == "none" ||
                     lowered == "0") &&
                   _reportedDenoiser != "d:" + name) {
            _reportedDenoiser = "d:" + name;
            TF_WARN("hdClaude: \"%s\" is not a denoiser, so nothing is "
                    "denoised. Use one of: off, oidn.",
                    name.c_str());
        }
        const std::string quality = Lowered(
            _renderDelegate->GetRenderSetting<std::string>(
                _tokens->denoiserQuality, std::string("high")));
        if (quality == "balanced") {
            denoise.quality = hdclaude::DenoiserQuality::Balanced;
        } else if (quality == "fast") {
            denoise.quality = hdclaude::DenoiserQuality::Fast;
        } else if (quality != "high" && quality != "default" && !quality.empty() &&
                   _reportedDenoiser != "q:" + quality) {
            _reportedDenoiser = "q:" + quality;
            TF_WARN("hdClaude: \"%s\" is not a denoiser quality, so it is "
                    "high. Use one of: high, balanced, fast.",
                    quality.c_str());
        }
        const std::string device = Lowered(
            _renderDelegate->GetRenderSetting<std::string>(
                _tokens->denoiserDevice, std::string("default")));
        using D = hdclaude::DenoiserDevice;
        if (device == "cpu") {
            denoise.device = D::Cpu;
        } else if (device == "cuda") {
            denoise.device = D::Cuda;
        } else if (device == "hip") {
            denoise.device = D::Hip;
        } else if (device == "sycl") {
            denoise.device = D::Sycl;
        } else if (device != "default" && !device.empty() &&
                   _reportedDenoiser != "v:" + device) {
            _reportedDenoiser = "v:" + device;
            TF_WARN("hdClaude: \"%s\" is not a denoiser device, so OIDN "
                    "chooses. Use one of: default, cpu, cuda, hip, sycl.",
                    device.c_str());
        }
        denoise.deviceName = denoise.device == D::Default ? "default" : device;
        denoise.start = static_cast<std::uint32_t>(std::max(
            0, _renderDelegate->GetRenderSetting<int>(_tokens->denoiserStart, 16)));
        if (denoise.on && reconstruction.on) {
            if (!_reportedDenoiseInteractive) {
                _reportedDenoiseInteractive = true;
                TF_WARN("hdClaude: the denoiser runs on a reference render, and "
                        "Reconstruction \"%s\" makes this an interactive one, "
                        "so nothing is denoised. Set Reconstruction to off to "
                        "denoise.",
                        reconstructionName.c_str());
            }
            denoise.on = false;
        }
    }

    ResolvePreview(reconstruction.on);

    // --- Framing --------------------------------------------------------------
    HdClaudeCameraResult cameraResult = HdClaudeMakeRenderCamera(
        renderPassState->GetWorldToViewMatrix(),
        renderPassState->GetProjectionMatrix());
    if (!_renderDelegate->GetRenderSetting<bool>(_tokens->cameraFarClip, true)) {
        cameraResult.camera.farDistance = 0.0f;
    }
    if (HdClaudeTraceEnabled()) {
        const GfMatrix4d projection = renderPassState->GetProjectionMatrix();
        const GfMatrix4d viewToWorld =
            renderPassState->GetWorldToViewMatrix().GetInverse();
        const HdCamera* passCamera = renderPassState->GetCamera();
        // The clip planes, read back from the projection in the OpenGL
        // convention a USD host uses: what depth 0 and depth 1 mean.
        const bool orthographic = std::abs(projection[3][3] - 1.0) < 1e-6;
        const double p22 = projection[2][2];
        const double p32 = projection[3][2];
        const double nearPlane =
            orthographic ? (p32 + 1.0) / p22 : p32 / (p22 - 1.0);
        const double farPlane =
            orthographic ? (p32 - 1.0) / p22
            : p22 == -1.0 ? std::numeric_limits<double>::infinity()
                          : p32 / (p22 + 1.0);
        // The eye and the way it looks, -Z of the camera, in the world.
        const GfVec3d eye = viewToWorld.ExtractTranslation();
        const GfVec3d forward =
            -GfVec3d(viewToWorld[2][0], viewToWorld[2][1], viewToWorld[2][2])
                 .GetNormalized();
        HdClaudeTrace("camera <%s>: %s, eye (%g, %g, %g) looking (%.4f, %.4f, "
                      "%.4f), near %g far %g; projection diagonal %g %g %g %g, "
                      "[2][3] %g [3][2] %g",
                      passCamera ? passCamera->GetId().GetText() : "none",
                      orthographic ? "orthographic" : "perspective", eye[0],
                      eye[1], eye[2], forward[0], forward[1], forward[2],
                      nearPlane, farPlane, projection[0][0], projection[1][1],
                      projection[2][2], projection[3][3], projection[2][3],
                      projection[3][2]);
    }

    // --- Materials --------------------------------------------------------------
    //
    // Compiled here, the first time a visible prim binds them, rather than at
    // material Sync -- which Hydra runs for every material in the stage, bound
    // or not. Before the revision is read, so what this compiles is part of the
    // snapshot below rather than a reason to take another one.
    HdClaudeCompileBoundMaterials(
        static_cast<HdClaudeRenderParam*>(_renderDelegate->GetRenderParam()));

    // Before either revision is read, so turning the setting over is part of
    // this frame's snapshot rather than a reason to take another.
    store->SetCullVolumesEnabled(
        _renderDelegate->GetRenderSetting<bool>(_tokens->cullVolumes, true));
    store->SetHostInstanceData(
        _renderDelegate->GetRenderSetting<bool>(_tokens->hostInstanceData, true));
    store->SetTlasChunkSize(static_cast<std::uint32_t>(std::max(
        0, _renderDelegate->GetRenderSetting<int>(_tokens->tlasChunkSize, 0))));

    // The units and up axis a light authored in lumens or lux falls back on
    // (docs/usd-proposals.md) when the stage's own were not published on it
    // by hdClaude's UsdImaging adapter: Hydra passes a delegate neither. A
    // value that is no length is said once and replaced by USD's own
    // fallback, centimetres, rather than guessed at.
    {
        double metersPerUnit = _renderDelegate->GetRenderSetting<double>(
            _tokens->metersPerUnit, 0.01);
        if (!(metersPerUnit > 0.0) || !std::isfinite(metersPerUnit)) {
            if (!_reportedMetersPerUnit) {
                _reportedMetersPerUnit = true;
                TF_WARN("hdClaude: metersPerUnit = %g is not a length, so lights "
                        "authored in lumens or lux are resolved at 0.01 metres per "
                        "unit, USD's fallback.",
                        metersPerUnit);
            }
            metersPerUnit = 0.01;
        }
        const std::string upAxis = _renderDelegate->GetRenderSetting<std::string>(
            _tokens->upAxis, std::string("Y"));
        // Set, as opposed to left at the default, so that a setting that
        // contradicts the stage can be told from one nobody touched.
        const bool metersExplicit = !TfGetenv("HDCLAUDE_METERS_PER_UNIT").empty() ||
                                    std::fabs(metersPerUnit - 0.01) > 1e-9;
        const bool zUp = upAxis == "Z" || upAxis == "z";
        const bool upExplicit = !TfGetenv("HDCLAUDE_UP_AXIS").empty() || zUp;
        store->SetStageUnits(metersPerUnit, metersExplicit, zUp, upExplicit);
    }

    // The host's time, for MaterialX's `frame` and `time` nodes. Hydra
    // publishes it as scene globals: UsdImagingGL sets the current frame each
    // render, and the stage's data source the time codes per second. A host
    // that publishes neither renders frame 0 at 24 per second.
    _currentFrame = 0.0;
    _timeCodesPerSecond = 24.0;
    if (HdSceneIndexBaseRefPtr terminal = GetRenderIndex()->GetTerminalSceneIndex()) {
        const HdSceneGlobalsSchema globals =
            HdSceneGlobalsSchema::GetFromSceneIndex(terminal);
        if (HdDoubleDataSourceHandle frameSource = globals.GetCurrentFrame()) {
            const double value = frameSource->GetTypedValue(0.0f);
            if (std::isfinite(value)) {
                _currentFrame = value;
            }
        }
        if (HdDoubleDataSourceHandle rateSource = globals.GetTimeCodesPerSecond()) {
            const double value = rateSource->GetTypedValue(0.0f);
            if (std::isfinite(value) && value > 0.0) {
                _timeCodesPerSecond = value;
            }
        }
    }

    if (_currentFrame != _tracedFrame) {
        _tracedFrame = _currentFrame;
        HdClaudeTrace("time: frame %g at %g codes a second%s", _currentFrame,
                      _timeCodesPerSecond,
                      _sceneReadsTime ? "; the scene reads it" : "");
    }

    Framing framing;
    framing.camera = cameraResult.camera;
    framing.shutter = ResolveShutter(renderPassState, reconstruction.on);
    if (auto* param = static_cast<HdClaudeRenderParam*>(
            _renderDelegate->GetRenderParam())) {
        param->SetMotionBlur(
            _renderDelegate->GetRenderSetting<bool>(_tokens->motionBlur, true));
        if (param->SetShutter(framing.shutter)) {
            // What moves, and how far, was read over another one.
            _resyncGeometry = true;
        }
    }
    framing.currentFrame = _sceneReadsTime ? _currentFrame : 0.0;
    framing.width = width;
    framing.height = height;
    // Meshes that were refined while the last frames were drawn, if all of them
    // are, before the scene is looked at. Until then nothing is finished.
    HdClaudeRefinementQueue* const refinementQueue =
        _renderDelegate->RefinementQueue();
    bool moreToRefine =
        refinementQueue != nullptr && refinementQueue->Publish(store);
    framing.sceneRevision = store->Revision();
    framing.cullRevision = store->CullRevision();
    framing.settingsVersion = settingsVersion;
    framing.workingColorSpace = ResolveWorkingColorSpace();
    // The camera prim's exposure. Unlike the framing, which comes from the
    // pass state's matrices, this exists only on the prim; a pass with no
    // camera behind it (a host handing over bare matrices) is unit exposure,
    // which is also what an HdCamera with nothing authored computes. A
    // non-finite or negative scale is the prim's error, not a picture, and
    // is treated as unauthored rather than painting the frame NaN or black.
    if (const HdCamera* passCamera = renderPassState->GetCamera()) {
        const float scale = passCamera->GetLinearExposureScale();
        if (std::isfinite(scale) && scale >= 0.0f) {
            framing.cameraExposureScale = scale;
        }
    }
    // Hydra syncs only what this pass includes, and keeps what it excluded
    // since: so what the store holds is drawn only as far as the pass's render
    // tags and collection still include it (HdClaudeDrawSelection).
    const HdClaudeDrawSelection selection = DrawSelection(
        GetRenderIndex(), GetRprimCollection(), renderTags, &framing.selection);

    // --- Tessellation ---------------------------------------------------------
    //
    // The view a refinement level is derived from is *sampled*, not followed.
    // Published geometry is what acceleration structures are built over and
    // what the accumulated film depends on, so re-deriving whenever the camera
    // moved would rebuild both on every viewport nudge and throw away the
    // prototype reuse the fingerprints exist to provide. A sample is taken
    // when there is none yet, when a refinement setting changed, when a
    // retessellate was asked for, and otherwise only when the caller turned
    // `Subdivision follows camera` on.
    if (auto* param = static_cast<HdClaudeRenderParam*>(
            _renderDelegate->GetRenderParam())) {
        const HdClaudeTessellationSettings& tessellation =
            param->Tessellation();
        if (tessellation.adaptive) {
            if (hdclaude::ShouldSampleView(
                    tessellation.adaptive, param->TessellationCamera().valid,
                    _resyncGeometry, tessellation.followCamera)) {
                hdclaude::TessellationView view;
                std::memcpy(view.cameraToWorld, cameraResult.camera.cameraToWorld,
                            sizeof(view.cameraToWorld));
                std::memcpy(view.worldToClip, cameraResult.camera.worldToClip,
                            sizeof(view.worldToClip));
                view.tanHalfFov = cameraResult.camera.tanHalfFov;
                view.orthographicHalfHeight =
                    cameraResult.camera.orthographicHalfHeight;
                view.pixelHeight = height;
                // Only when a projection was actually composed. An
                // identity world-to-clip is not a frustum containing the
                // world -- it is a unit cube at the origin, and believing it
                // would call almost every mesh off-screen. The planes are
                // extracted in the OpenGL convention, clip z in [-w, w],
                // which is what a USD host's projection is.
                static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0,
                                                    0, 0, 1, 0, 0, 0, 0, 1};
                view.hasClip =
                    std::memcmp(view.worldToClip, kIdentity,
                                sizeof(kIdentity)) != 0;
                view.valid = true;
                if (param->SetTessellationCamera(view)) {
                    _resyncGeometry = true;
                }
            }
        } else if (param->TessellationCamera().valid) {
            // Adaptive was turned off. The held view would otherwise keep
            // deciding nothing, but leaving it valid would make turning
            // adaptive back on reuse a camera from before it was turned off.
            param->SetTessellationCamera(hdclaude::TessellationView{});
        }
    }

    if (_resyncGeometry && GetRenderIndex() != nullptr) {
        _resyncGeometry = false;
        // What comes of it is there after the next sync at the soonest.
        moreToRefine = true;
        // Through hdClaude's own scene index where there is one, and only
        // through the change tracker where there is not. A render index driven
        // by scene indices refuses `MarkRprimDirty` outright, and that is the
        // pipeline `usdrecord` and `usdview` have used since OpenUSD turned
        // scene indices on by default -- so the tracker is the fallback for a
        // host still driving this through a scene delegate, not the other way
        // round (retessellation_scene_index_plugin.h).
        if (HdClaudeRetessellationSceneIndex* index =
                HdClaudeFindRetessellationSceneIndex(GetRenderIndex())) {
            const std::size_t dirtied = index->DirtyGeometry();
            HdClaudeTrace(
                "geometry settings changed; asked the scene index to resync "
                "%zu prims",
                dirtied);
        } else {
            HdChangeTracker& tracker = GetRenderIndex()->GetChangeTracker();
            for (const SdfPath& rprim : GetRenderIndex()->GetRprimIds()) {
                tracker.MarkRprimDirty(rprim, HdChangeTracker::DirtyTopology |
                                                  HdChangeTracker::DirtyPoints |
                                                  HdChangeTracker::DirtyWidths);
            }
            HdClaudeTrace("geometry settings changed; resyncing %zu rprims",
                          GetRenderIndex()->GetRprimIds().size());
        }
    }

    // A prim loads the primvars its materials read when it is synced. One whose
    // material has since been edited to read others, or that has been bound to
    // another, has to be synced again, and Hydra does not take that request
    // while it is syncing: so it is made here, and this update left undrawn
    // rather than drawn with the materials' defaults. What was drawn before
    // stays until the next.
    if (const std::vector<SdfPath> missing = store->TakePrimsMissingPrimvars();
        !missing.empty() && GetRenderIndex() != nullptr) {
        if (HdClaudeRetessellationSceneIndex* index =
                HdClaudeFindRetessellationSceneIndex(GetRenderIndex())) {
            index->DirtyPrimvars(missing);
        } else {
            for (const SdfPath& prim : missing) {
                GetRenderIndex()->GetChangeTracker().MarkRprimDirty(
                    prim, HdChangeTracker::DirtyPrimvar);
            }
        }
        HdClaudeTrace("%zu prims' materials read primvars they were not synced "
                      "with; asked for them again",
                      missing.size());
        markConverged(false);
        return;
    }

    const bool restart = !_hasFraming || framing != _framing;
    if (restart) {
        _framing = framing;
        _hasFraming = true;
        _samplesCompleted = 0;
        _previewCompleted = 0;
    }
    _targetSamples = targetSamples;

    // --- Scene upload ----------------------------------------------------------
    //
    // Under HDCLAUDE_REPUBLISH_AT: republish once, at a chosen frame.
    //
    // An interactive session that republishes and then keeps rendering
    // reaches a state tens of times faster than a batch render ever does.
    // Reproducing that offline is the only way to find out what the fast
    // state *is*, so this forces the republish a viewer would have caused.
    const int republishAt =
        std::atoi(hdclaude::EnvironmentValue("HDCLAUDE_REPUBLISH_AT").c_str());
    if (republishAt > 0 &&
        _republishedAt != republishAt &&
        _framesTraced >= static_cast<std::uint64_t>(republishAt)) {
        _republishedAt = republishAt;
        _hasUploaded = false;
    }
    // A displacement that reads the time moves its vertices with it, and that
    // is a publication; every other program reads the time as it runs.
    const bool displacedForAnotherFrame =
        _displacementReadsTime && _uploadedFrame != _currentFrame;
    if (!_hasUploaded || _uploadedRevision != framing.sceneRevision ||
        _uploadedSelection != framing.selection || displacedForAnotherFrame) {
        // Ingestion and publication are timed separately because they fail and
        // scale for different reasons: the first is a traversal on the host and
        // the second is an upload and an acceleration structure build. A single
        // figure covering both would say a heavy scene is slow to load without
        // saying which half.
        const auto ingestStart = std::chrono::steady_clock::now();
        std::vector<hdclaude::CompiledMaterial> materials;
        hdclaude::Scene scene = store->Snapshot(materials, selection);

        // The traversal kernels, for whichever of the snapshot's materials are
        // cut out. Compiled against the snapshot's own material indices, which
        // are what the library's cases name; the compiler remembers the last
        // set, so a republish that did not change them compiles nothing.
        hdclaude::TraversalPrograms traversal;
        if (HdClaudeMaterialCompiler* compiler = _renderDelegate->MaterialCompiler()) {
            HdClaudeMaterialCompiler::Traversal compiled =
                compiler->CompileTraversal(materials);
            traversal = std::move(compiled.programs);
            // The library's images are images its materials already sampled,
            // so this finds them in the pool rather than decoding them.
            HdClaudeTexturePool* pool = _renderDelegate->TexturePool();
            if (traversal.Valid() && pool && !compiled.textures.empty()) {
                std::vector<HdClaudeTexturePool::Request> requests;
                for (const auto& texture : compiled.textures) {
                    requests.push_back({texture.path, texture.colorSpace});
                }
                traversal.textureSlots = pool->AcquireAll(
                    requests, nullptr, HdClaudeTextureResidency::Deferred,
                    HdClaudeTextureFreshness::AsHeld);
            }
        }

        // The texture pool is the delegate's, not the store's: it is filled
        // as bound materials are compiled and is shared by every material that
        // names the same image, so it is copied into the snapshot here rather
        // than duplicated per material.
        if (HdClaudeTexturePool* pool = _renderDelegate->TexturePool()) {
            scene.textures = pool->Images();
        }

        // A dome authored by its illuminance, with a map: the map's integral
        // over the upper hemisphere decides its scale, and the map is only
        // here (HdClaudeSceneStore::Snapshot).
        if (!scene.pendingDomeIlluminance.empty()) {
            static const hdclaude::TextureImage kNoMap;
            const hdclaude::TextureImage* map = &kNoMap;
            if (scene.domeTexture >= 0 &&
                static_cast<std::size_t>(scene.domeTexture) < scene.textures.size() &&
                scene.textures[scene.domeTexture]) {
                map = scene.textures[scene.domeTexture].get();
            }
            double irradiance[3];
            hdclaude::EnvironmentUpperHemisphereIrradiance(
                *map, scene.domeLightToWorld, scene.upAxis, irradiance);
            for (const auto& pending : scene.pendingDomeIlluminance) {
                const double delivered = 0.2126729 * pending.color[0] * irradiance[0] +
                                         0.7151522 * pending.color[1] * irradiance[1] +
                                         0.0721750 * pending.color[2] * irradiance[2];
                if (!(delivered > 0.0) || !std::isfinite(delivered)) {
                    const std::string report =
                        pending.statement +
                        " cannot be met, because the dome and its map deliver nothing "
                        "to an upward-facing surface; it emits as authored";
                    HdClaudeTrace("%s", report.c_str());
                    store->AddSnapshotReport(report);
                    for (int i = 0; i < 3; ++i) {
                        scene.environmentColor[i] += pending.color[i];
                    }
                    continue;
                }
                const double scale = pending.lux / delivered;
                for (int i = 0; i < 3; ++i) {
                    scene.environmentColor[i] += static_cast<float>(pending.color[i] * scale);
                }
                HdClaudeTrace("%s: the map delivers %g lux per unit luminance upward; "
                              "luminance scaled by %g",
                              pending.statement.c_str(), delivered, scale);
            }
            scene.pendingDomeIlluminance.clear();
        }
        HdClaudeTrace("snapshot: %zu prototypes, %zu instances, %zu triangles, "
                      "%zu materials, %zu lights, %zu textures, "
                      "environment %.3f %.3f %.3f%s",
                      scene.prototypes.size(), scene.instances.size(),
                      scene.TotalTriangles(), materials.size(),
                      scene.lights.size(), scene.textures.size(),
                      scene.environmentColor[0], scene.environmentColor[1],
                      scene.environmentColor[2],
                      scene.hasDomeLight ? " (dome light)" : "");
        std::copy(std::begin(scene.environmentColor),
                  std::end(scene.environmentColor), std::begin(_environmentColor));
        HdClaudeStageStats& stages = _renderDelegate->StageStats();
        HdClaudeAddMilliseconds(
            stages.ingestMilliseconds,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - ingestStart)
                .count());
        stages.instances.store(scene.instances.size(),
                               std::memory_order_relaxed);
        stages.triangles.store(scene.TotalTriangles(),
                               std::memory_order_relaxed);

        const auto publishStart = std::chrono::steady_clock::now();
        try {
            tracer->SetTextureMemoryLimit(_textureMemoryLimit);
            tracer->SetTextureCompression(_textureCompression);
            if (_textureCompression && !tracer->SupportsTextureCompression() &&
                !_reportedNoCompression) {
                _reportedNoCompression = true;
                TF_WARN("hdClaude: Texture compression is on, and this device "
                        "cannot sample block-compressed images; textures are "
                        "uploaded uncompressed.");
            }
            // Whether this scene reads the host's time, so a new frame alone
            // restarts the film (Framing::currentFrame).
            _sceneReadsTime = traversal.readsTime;
            _displacementReadsTime = false;
            for (const hdclaude::CompiledMaterial& material : materials) {
                _sceneReadsTime = _sceneReadsTime || material.readsTime;
                _displacementReadsTime =
                    _displacementReadsTime || material.displaceReadsTime;
            }
            tracer->SetSceneTime(_currentFrame, _timeCodesPerSecond);
            tracer->SetScene(scene, materials, traversal);
            _posedAt = -1.0f;
            _moving.reset();
            if (framing.shutter.Blurs() && hdclaude::SceneMoves(scene)) {
                _moving = std::make_unique<MovingScene>();
                _moving->base = scene;
                _moving->base.shutterNow = static_cast<float>(
                    -framing.shutter.open /
                    (framing.shutter.close - framing.shutter.open));
                _moving->posed = _moving->base;
                _moving->posed.anotherPose = true;
                _moving->materials = materials;
                _moving->traversal = traversal;
            }
            _cameraMediumNames.clear();
            for (const hdclaude::CompiledMaterial& material : materials) {
                _cameraMediumNames.push_back(material.debugName);
            }
            HdClaudeAddMilliseconds(
                stages.publishMilliseconds,
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - publishStart)
                    .count());
            stages.blasBuilt.store(tracer->BlasBuilt(),
                                   std::memory_order_relaxed);
            stages.blasReused.store(tracer->BlasReused(),
                                    std::memory_order_relaxed);
            stages.blasRefit.store(tracer->BlasRefit(),
                                   std::memory_order_relaxed);
            stages.texturesUploaded.store(tracer->TexturesUploaded(),
                                          std::memory_order_relaxed);
            stages.textureBytesUploaded.store(tracer->TextureBytesUploaded(),
                                              std::memory_order_relaxed);
            stages.texturesReused.store(tracer->TexturesReused(),
                                        std::memory_order_relaxed);
            // Images are decoded where they are uploaded now, so this is
            // where the decode is counted: texturesLoaded and textureBytes
            // keep their meaning, images decoded and the bytes they took.
            stages.texturesLoaded.fetch_add(tracer->TexturesDecoded(),
                                            std::memory_order_relaxed);
            stages.textureBytes.fetch_add(tracer->TextureBytesDecoded(),
                                          std::memory_order_relaxed);
            stages.texturesOverBudget.store(tracer->TexturesOverBudget(),
                                            std::memory_order_relaxed);
            stages.textureBytesOverBudget.store(
                tracer->TextureBytesOverBudget(), std::memory_order_relaxed);
            stages.texturesCompressed.store(tracer->TexturesCompressed(),
                                            std::memory_order_relaxed);
            stages.texturesNotCompressed.store(tracer->TexturesNotCompressed(),
                                               std::memory_order_relaxed);
            stages.texturesAuthoredCompressed.store(
                tracer->TexturesAuthoredCompressed(), std::memory_order_relaxed);
            stages.shadePipelines.fetch_add(tracer->ShadePipelinesCreated(),
                                            std::memory_order_relaxed);
            HdClaudeAddMilliseconds(stages.shadePipelineMilliseconds,
                                    tracer->ShadePipelineMilliseconds());
            stages.traversalPipelines.fetch_add(tracer->TraversalPipelinesCreated(),
                                                std::memory_order_relaxed);
            HdClaudeAddMilliseconds(stages.traversalPipelineMilliseconds,
                                    tracer->TraversalPipelineMilliseconds());
            _renderDelegate->RecordPublication(
                scene, *tracer, _renderDelegate->SceneStore()->LastInstancing());
            // Reported, never left for the placeholder colour to explain:
            // once for each different shortfall, so a viewport redrawing the
            // same scene does not repeat it.
            if (tracer->TexturesOverBudget() != 0) {
                const double gb = 1024.0 * 1024.0 * 1024.0;
                const std::string report = TfStringPrintf(
                    "hdClaude: %u of %zu textures (%.2f GB) did not fit in the "
                    "%.2f GB of device memory textures could use, and show the "
                    "placeholder colour. Lower the Texture quality setting "
                    "(medium caps an edge at 1024 px, low at 256 px), raise the "
                    "Texture memory limit if one is set, or free GPU memory.",
                    tracer->TexturesOverBudget(), scene.textures.size(),
                    tracer->TextureBytesOverBudget() / gb,
                    tracer->TextureBudget() / gb);
                if (report != _reportedTextureBudget) {
                    _reportedTextureBudget = report;
                    TF_WARN("%s", report.c_str());
                }
            } else {
                _reportedTextureBudget.clear();
            }
            HdClaudeTrace(
                "scene published; %u prototype(s) displaced, %u reused; "
                "%u texture(s) uploaded (%llu bytes), %u kept",
                tracer->LastDisplacedCount(),
                tracer->LastDisplacementReusedCount(),
                tracer->TexturesUploaded(),
                static_cast<unsigned long long>(tracer->TextureBytesUploaded()),
                tracer->TexturesReused());
            _uploadedRevision = framing.sceneRevision;
            _uploadedSelection = framing.selection;
            _uploadedFrame = _currentFrame;
            _hasUploaded = true;
            // A published scene renumbers the volumes with it, so they are
            // uploaded again below whatever their own revision says.
            _uploadedCullRevision = 0;
        } catch (const std::exception& error) {
            // Not committed: _uploadedRevision keeps its old value, so the next
            // execute retries this revision. A failure that advanced the
            // revision would leave the viewport permanently stale with no way
            // back short of reloading the stage.
            HdClaudeTrace("scene publication failed: %s", error.what());
            TF_RUNTIME_ERROR("hdClaude: could not publish the scene: %s",
                             error.what());
            markConverged(noteFailure());
            return;
        }
    }

    // --- Cull volumes -----------------------------------------------------------
    //
    // Their placement and shape, on their own: moving a volume uploads these
    // and nothing else (docs/cull-volumes.md 3.2).
    if (_hasUploaded && _uploadedCullRevision != framing.cullRevision) {
        const std::vector<hdclaude::CullVolume> volumes =
            store->CullVolumes(selection);
        try {
            tracer->SetCullVolumes(volumes);
            _uploadedCullRevision = framing.cullRevision;
            HdClaudeTrace("cull volumes uploaded: %zu", volumes.size());
        } catch (const std::exception& error) {
            HdClaudeTrace("cull volume upload failed: %s", error.what());
            TF_RUNTIME_ERROR("hdClaude: could not upload the cull volumes: %s",
                             error.what());
            markConverged(noteFailure());
            return;
        }
    }

    // A finished frame read back only the guides its AOVs needed. An AOV bound
    // since may need another, which the device still holds; if it does not,
    // because another pass has traced since, the frame is traced again.
    if (_samplesCompleted >= _targetSamples && _hasShown &&
        _shown.width == width && _shown.height == height) {
        hdclaude::GuideReads missing = GuidesFor(bound);
        missing.depth = missing.depth && _shown.depth.empty();
        missing.surface = missing.surface && _shown.normalRoughness.empty();
        missing.pick = missing.pick && _shown.pick.empty();
        if (missing.Any()) {
            bool fetched = false;
            try {
                fetched = tracer->FetchGuides(missing, &_shown);
            } catch (const std::exception& error) {
                HdClaudeTrace("reading a guide back failed: %s", error.what());
            }
            if (!fetched) {
                _samplesCompleted = 0;
            } else if (missing.depth && linearDepth &&
                       _shown.renderWidth == width &&
                       _shown.renderHeight == height) {
                LinearizeDepth(renderPassState->GetProjectionMatrix(), width,
                               height, bound.depthMiss, &_shown.depth);
            }
        }
    }

    if (_samplesCompleted >= _targetSamples) {
        // Finished, but a buffer bound or reallocated since still has to be
        // given the frame. Left alone it reads as its allocation, and a
        // depth of zero puts the surface under every pixel at the eye.
        if (_hasShown && _shown.width == width && _shown.height == height) {
            WriteFrame(bound, _shown, width, height, /*onlyEmpty=*/true);
        }
        if (moreToRefine && refinementQueue != nullptr) {
            // Nothing to trace meanwhile, and a host that renders until it is
            // told to stop should not do so in a tight loop.
            refinementQueue->Wait(std::chrono::milliseconds(20));
        }
        markConverged(!moreToRefine);
        return;
    }

    // --- Trace -----------------------------------------------------------------
    hdclaude::RenderSettings settings;
    settings.maxBounces = maxBounces;

    // The environment the scene published: a dome light's radiance, or the
    // stand-in sky when the stage has none.
    std::copy(std::begin(_environmentColor), std::end(_environmentColor),
              std::begin(settings.environmentColor));

    // Aim the stand-in sun, which only lights a stage that has no lights of
    // its own -- `hdclaude_emitter_count` includes it exactly when the light
    // count is zero.
    //
    // 70 degrees of elevation, which is a high sun: it reaches the floor of a
    // courtyard and the back of an arcade, where a low one rakes across the
    // near wall and leaves the rest of an enclosed set to the sky alone. The
    // azimuth is 45 degrees off each horizontal axis so the light is oblique to
    // an axis-aligned building rather than square to one face of it, which is
    // what keeps a box reading as a box.
    //
    // Elevation is measured about the stage's up axis, and getting that wrong
    // does not dim the scene, it points the sun *sideways*: Pixar's Kitchen Set
    // is Z-up, and the Y-up direction this used to hardcode ran horizontally
    // through it.
    {
        const std::string upAxis = _renderDelegate->GetRenderSetting<std::string>(
            _tokens->upAxis, std::string("Y"));
        constexpr float kSinElevation = 0.93969262f;  // sin(70 degrees)
        constexpr float kHorizontal = 0.24184476f;    // cos(70) * cos(45)
        const bool zUp = (upAxis == "Z" || upAxis == "z");
        settings.sunDirection[0] = kHorizontal;
        settings.sunDirection[1] = zUp ? kHorizontal : kSinElevation;
        settings.sunDirection[2] = zUp ? kSinElevation : kHorizontal;
    }

    // Scale the sky and the stand-in sun. Both default to 1, so this changes
    // nothing until a user asks it to.
    const float environmentIntensity = std::max(
        0.0f, _renderDelegate->GetRenderSetting<float>(
                  _tokens->environmentIntensity, 1.0f));
    const float sunIntensity = std::max(
        0.0f,
        _renderDelegate->GetRenderSetting<float>(_tokens->sunIntensity, 1.0f));
    for (int i = 0; i < 3; ++i) {
        settings.environmentColor[i] *= environmentIntensity;
        settings.sunRadiance[i] *= sunIntensity;
    }

    // What a stage with no lights renders with instead of the two above. The
    // path tracer decides whether this stage is one, because it holds the
    // published light count and dome; only "sunSky" chooses the stand-in, so a
    // misspelling previews rather than lighting the stage with a sun.
    settings.fallbackLighting =
        _renderDelegate->GetRenderSetting<std::string>(
            _tokens->fallbackLighting, std::string("facingRatio")) == "sunSky"
            ? hdclaude::RenderSettings::FallbackLighting::SunSky
            : hdclaude::RenderSettings::FallbackLighting::FacingRatio;
    {
        const float background = std::max(
            0.0f, _renderDelegate->GetRenderSetting<float>(
                      _tokens->fallbackBackground, 0.18f));
        for (float& channel : settings.fallbackBackground) {
            channel = background;
        }
    }
    // The first samples of a new frame at a part of its resolution, so that a
    // camera on the move is followed. They are of another film than the rest:
    // the full resolution starts from its own first sample, and finishes as the
    // frame it would have been without them.
    const bool previewing = _previewDownsample > 1 && _samplesCompleted == 0 &&
                            _previewCompleted < _previewSamples;
    settings.firstSample = previewing ? _previewCompleted : _samplesCompleted;
    settings.samplesPerPixel = std::min(
        samplesPerFrame, previewing ? _previewSamples - _previewCompleted
                                    : _targetSamples - _samplesCompleted);
    if (previewing) {
        // Too few of them to be worth denoising, and gone at the next frame.
        denoise.on = false;
    }
    // --- The moment of the shutter this frame is of ---------------------------
    //
    // A film's samples are shared out over moments evenly spaced in the shutter,
    // and the scene and the camera are moved to each before it is traced. Every
    // moment is gone to once, in an order that any part of spreads over the whole
    // shutter, and holds as many samples as the next: so the film is the average
    // over the time the shutter is open, as it is over a pixel.
    bool cameraMoves = false;
    if (framing.shutter.Blurs()) {
        const HdCamera* const passCamera = renderPassState->GetCamera();
        HdContainerDataSourceHandle cameraPrim;
        if (const HdSceneIndexBaseRefPtr terminal =
                GetRenderIndex()->GetTerminalSceneIndex();
            terminal && passCamera != nullptr) {
            cameraPrim = terminal->GetPrim(passCamera->GetId()).dataSource;
        }
        const HdXformSchema xform = HdXformSchema::GetFromParent(cameraPrim);
        cameraMoves = xform && HdClaudeMoves(xform.GetMatrix(), framing.shutter);
        if (_moving != nullptr || cameraMoves) {
            const std::uint32_t frames =
                (_targetSamples + samplesPerFrame - 1) / samplesPerFrame;
            const std::uint32_t poses =
                std::max(1u, std::min(_motionSamples, frames));
            const std::uint32_t done = previewing ? 0 : _samplesCompleted;
            const auto pose = static_cast<std::uint32_t>(
                std::uint64_t(done) * poses / std::max(1u, _targetSamples));
            if (!previewing) {
                // None across two of them.
                const auto next = static_cast<std::uint32_t>(
                    (std::uint64_t(pose + 1) * _targetSamples + poses - 1) / poses);
                settings.samplesPerPixel =
                    std::min(settings.samplesPerPixel, std::max(1u, next - done));
            }
            const float u =
                (static_cast<float>(hdclaude::ShutterPose(pose, poses)) + 0.5f) /
                static_cast<float>(poses);
            if (_moving != nullptr && u != _posedAt) {
                const auto poseStart = std::chrono::steady_clock::now();
                try {
                    hdclaude::PoseScene(_moving->base, u, &_moving->posed);
                    tracer->SetScene(_moving->posed, _moving->materials,
                                     _moving->traversal);
                } catch (const std::exception& error) {
                    TF_RUNTIME_ERROR("hdClaude: moving the scene within the shutter "
                                     "failed: %s",
                                     error.what());
                    _hasUploaded = false;
                    markConverged(noteFailure());
                    return;
                }
                _posedAt = u;
                HdClaudeTrace(
                    "shutter: moment %u of %u, at %.3f of it, in %.0f ms", pose + 1,
                    poses, static_cast<double>(u),
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - poseStart)
                        .count());
            }
            GfMatrix4d now;
            GfMatrix4d then;
            if (cameraMoves && HdClaudeTransformAt(cameraPrim, 0.0f, &now) &&
                HdClaudeTransformAt(cameraPrim, framing.shutter.At(u), &then)) {
                // The view the host asked for, carried as far as the prim goes:
                // the pass's matrices are the authority on where it is.
                const GfMatrix4d viewToWorld =
                    renderPassState->GetWorldToViewMatrix().GetInverse() *
                    now.GetInverse() * then;
                const float farDistance = cameraResult.camera.farDistance;
                cameraResult = HdClaudeMakeRenderCamera(
                    viewToWorld.GetInverse(), renderPassState->GetProjectionMatrix());
                cameraResult.camera.farDistance = farDistance;
            }
        }
    }
    // A restart clears the film; a continuation adds to it. The two are decided
    // by the same comparison that decided whether to reset the sample count, so
    // they cannot disagree.
    settings.resetAccumulation = (settings.firstSample == 0);
    if (settings.resetAccumulation) {
        _accumulationStart = std::chrono::steady_clock::now();
    }
    settings.reconstruct = reconstruction.on;
    settings.reconstructionQuality = reconstruction.quality;
    settings.reconstructionPreset = preset;
    settings.reconstructionModel = model;
    settings.currentFrame = _currentFrame;
    settings.timeCodesPerSecond = _timeCodesPerSecond;
    settings.workingColorSpace = _framing.workingColorSpace;
    settings.lightGeometry = _renderDelegate->GetRenderSetting<bool>(
        _tokens->lightGeometry, false);
    settings.domeLightCameraVisibility = _renderDelegate->GetRenderSetting<bool>(
        HdRenderSettingsTokens->domeLightCameraVisibility, true);
    settings.cameraNearClip = _renderDelegate->GetRenderSetting<bool>(
        _tokens->cameraNearClip, true);
    ResolveMeniscus(settings);
    ResolveCaustics(settings);
    // Named rather than numbered, and matched exactly: anything that is not
    // "volume" is coverage, so a typo renders the schema's own model rather
    // than silently selecting the one that needs an invented length scale.
    settings.splatTransport =
        _renderDelegate->GetRenderSetting<std::string>(
            _tokens->splatTransport, "coverage") == "volume"
            ? hdclaude::RenderSettings::SplatTransport::Volume
            : hdclaude::RenderSettings::SplatTransport::Coverage;
    settings.reconstructionAutoExposure =
        _renderDelegate->GetRenderSetting<bool>(
            _tokens->reconstructionAutoExposure, false);

    // Denoised at the first preview and each doubling after it, and always at
    // the finished frame: a bounded number of denoises, log2 of the samples,
    // however long the accumulation runs. The guides are summed from the first
    // sample on, and read back only on a frame that is denoised.
    if (settings.resetAccumulation) {
        _hasDenoised = false;
        _nextDenoiseAt = denoise.start;
    }
    const std::uint32_t samplesAfter =
        settings.firstSample + settings.samplesPerPixel;
    const bool denoiseThisFrame =
        denoise.on &&
        (samplesAfter >= _targetSamples ||
         (denoise.start > 0 && samplesAfter >= _nextDenoiseAt));
    settings.accumulateDenoiseGuides = denoise.on;
    settings.readDenoiseGuides = denoiseThisFrame;
    settings.guides = GuidesFor(bound);

    // One pixel in this many each way, and what that leaves to trace.
    const std::uint32_t downsample = previewing ? _previewDownsample : 1u;
    const std::uint32_t tracedWidth = hdclaude::DownsampledExtent(width, downsample);
    const std::uint32_t tracedHeight = hdclaude::DownsampledExtent(height, downsample);
    HdClaudeTrace("tracing %ux%u, samples %u..%u of %u, %u bounces%s", tracedWidth,
                  tracedHeight, settings.firstSample,
                  settings.firstSample + settings.samplesPerPixel,
                  previewing ? _previewSamples : _targetSamples, settings.maxBounces,
                  previewing ? ", a preview" : "");

    // The frame-scoped entry point, not a bare Render.
    //
    // Everything that could invalidate anything travels in one struct and the
    // decision is taken once, inside the renderer -- including the ones this
    // pass already tracks, so the two cannot disagree about what a resize or a
    // scene revision implies (docs/architecture.md 4).
    hdclaude::FrameDescription description;
    description.width = width;
    description.height = height;
    description.camera = cameraResult.camera;
    description.cameraWithinShutter = cameraMoves && settings.firstSample > 0;
    description.settings = settings;
    description.downsample = downsample;
    description.sceneRevision = framing.sceneRevision;
    // Reconstruction is honoured in interactive mode alone, by contract, so
    // asking for it is what selects the mode. Nothing else in this pass chooses
    // between the two.
    description.mode = reconstruction.on ? hdclaude::RenderMode::Interactive
                                         : hdclaude::RenderMode::Reference;

    // Camera rays are the pixels times the samples and need no counter to
    // know. What they go on to spawn -- a ray per surviving bounce and a shadow
    // ray per shading event -- is written on the device and is not counted;
    // that needs an accumulator in the counters buffer and one readback after
    // the frame, which is recorded rather than estimated.
    _renderDelegate->StageStats().cameraRays.fetch_add(
        static_cast<std::uint64_t>(tracedWidth) * tracedHeight *
            settings.samplesPerPixel,
        std::memory_order_relaxed);

    const auto start = std::chrono::steady_clock::now();
    hdclaude::FrameResult frame;
    try {
        frame = tracer->EndFrame(tracer->BeginFrame(description));
    } catch (const std::exception& error) {
        HdClaudeTrace("path trace failed: %s", error.what());
        TF_RUNTIME_ERROR("hdClaude: the path trace failed: %s", error.what());
        // The sample count is not advanced, so a transient failure is retried
        // rather than baked into a committed frame. noteFailure decides when
        // retrying has stopped being useful.
        markConverged(noteFailure());
        return;
    }
    const double milliseconds =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start)
            .count();
    // A frame of the published scene now exists -- the tracer has advanced
    // its own history to it, whether or not the frame is still wanted -- so
    // its placements are the past the next publication's motion is measured
    // from.
    if (frame.Valid()) {
        store->CommitHistory();
    }

    // What the frame is a frame *of*, taken from the frame and not from
    // whatever the current extents happen to be.
    //
    // This is the check whose absence produced hdCodex A2, A1, N1 and N8: a
    // host that resized between the submit and the result would otherwise have
    // an image of one size written into a buffer of another, and nothing would
    // say so. It cannot fire today, because nothing overlaps yet and the frame
    // is finished before this line runs. It is here now so that it is already
    // right when something does.
    if (!frame.Valid() || frame.width != width || frame.height != height) {
        HdClaudeTrace("frame %llu was rendered at %ux%u but the buffer is now "
                      "%ux%u; dropping it",
                      static_cast<unsigned long long>(frame.index),
                      frame.width, frame.height, width, height);
        markConverged(noteFailure());
        return;
    }
    // Non-const: the exposure control below scales it in place, on the
    // resolved image, so the accumulated film keeps the radiance the renderer
    // computed.
    std::vector<float>& image = frame.image;

    if (HdClaudeTraceEnabled()) {
        // What the tracer actually produced, before the AOV and any display
        // transform touch it. A black viewport has two very different causes --
        // the renderer returned nothing, or something downstream ate it -- and
        // this is the line that tells them apart.
        float lowest = std::numeric_limits<float>::max();
        float highest = -std::numeric_limits<float>::max();
        double total = 0.0;
        std::size_t lit = 0;
        const std::size_t pixels = static_cast<std::size_t>(width) * height;
        for (std::size_t i = 0; i < pixels; ++i) {
            const float luminance = 0.2126f * image[i * 4 + 0] +
                                    0.7152f * image[i * 4 + 1] +
                                    0.0722f * image[i * 4 + 2];
            lowest = std::min(lowest, luminance);
            highest = std::max(highest, luminance);
            total += luminance;
            if (luminance > 1e-6f) {
                ++lit;
            }
        }
        HdClaudeTrace(
            "traced in %.1f ms; luminance min %.5f max %.5f mean %.5f, "
            "%.1f%% of pixels non-black",
            milliseconds, lowest, highest,
            pixels ? total / static_cast<double>(pixels) : 0.0,
            pixels ? 100.0 * static_cast<double>(lit) / static_cast<double>(pixels)
                   : 0.0);
    } else {
        HdClaudeTrace("traced in %.1f ms", milliseconds);
    }
    _consecutiveFailures = 0;
    ++_framesTraced;
    if (previewing) {
        _previewCompleted += settings.samplesPerPixel;
        _renderDelegate->StageStats().previewFrames.fetch_add(
            1, std::memory_order_relaxed);
    } else {
        _samplesCompleted += settings.samplesPerPixel;
    }

    // What actually reconstructed the frame, or why nothing did.
    //
    // Reported rather than left to be inferred from the picture, because the
    // two failures look alike: a mode nobody recognised and a backend that
    // could not run both leave an unreconstructed frame on screen, and at one
    // sample a frame both look like the renderer is broken. Said once per
    // distinct answer.
    if (reconstruction.on) {
        if (frame.reconstructed) {
            // Which model ran, and the exposure only where it is an input:
            // Ray Reconstruction takes none (Integration Guide 3.7), so a
            // measured value printed beside it would describe nothing it read.
            char exposure[96];
            if (model == hdclaude::ReconstructionModel::RayReconstruction) {
                std::snprintf(exposure, sizeof(exposure), "no exposure input");
            } else {
                std::snprintf(exposure, sizeof(exposure),
                              "exposure %.4g (0 means the backend measures its "
                              "own)",
                              settings.reconstructionAutoExposure
                                  ? 0.0
                                  : double(tracer->LastReconstructionExposure()));
            }
            char described[360];
            std::snprintf(described, sizeof(described),
                          "%s %s, %s, %ux%u -> %ux%u, preset \"%s\", %s",
                          frame.reconstructionBackend.c_str(),
                          model == hdclaude::ReconstructionModel::RayReconstruction
                              ? "Ray Reconstruction"
                              : "Super Resolution",
                          reconstructionName.c_str(), frame.renderWidth,
                          frame.renderHeight, frame.width, frame.height,
                          presetName.c_str(), exposure);
            if (_reportedBackend != described) {
                _reportedBackend = described;
                TF_STATUS("hdClaude: reconstructing with %s", described);
            }
        } else {
            const std::string reason = tracer->ReconstructionUnavailable();
            if (_reportedUnavailable != reason) {
                _reportedUnavailable = reason;
                TF_WARN(
                    "hdClaude: \"%s\" was asked for and no backend "
                    "reconstructed the frame: %s. The image is the interactive "
                    "estimate as traced, %u sample%s a frame, which is noisy by "
                    "construction rather than converged.",
                    reconstructionName.c_str(),
                    reason.empty() ? "no reason given" : reason.c_str(),
                    settings.samplesPerPixel,
                    settings.samplesPerPixel == 1 ? "" : "s");
            }
        }
    }

    // The denoiser, on the radiance and before exposure, as the film holds it.
    // A failure leaves the noisy image in place and says why, once; a denoiser
    // that cannot run is never a black frame.
    if (denoise.on) {
        if (denoiseThisFrame) {
            if (!_denoiser || _denoiserDeviceName != denoise.deviceName) {
                _denoiser = std::make_unique<hdclaude::Denoiser>(
                    DenoiserRuntimeDirectory(), denoise.device);
                _denoiserDeviceName = denoise.deviceName;
            }
            std::string state = _denoiser->Available()
                                    ? _denoiser->Description()
                                    : _denoiser->Unavailable();
            bool denoised = false;
            if (_denoiser->Available()) {
                hdclaude::DenoiseInputs inputs;
                inputs.width = width;
                inputs.height = height;
                inputs.color = image.data();
                const std::size_t pixels = static_cast<std::size_t>(width) * height;
                if (frame.denoiseAlbedo.size() == pixels * 3 &&
                    frame.denoiseNormal.size() == pixels * 3) {
                    inputs.albedo = frame.denoiseAlbedo.data();
                    inputs.normal = frame.denoiseNormal.data();
                }
                const auto denoiseStart = std::chrono::steady_clock::now();
                std::string error;
                std::vector<float> result;
                denoised = _denoiser->Denoise(inputs, denoise.quality, &result,
                                              &error);
                const double denoiseMs =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - denoiseStart)
                        .count();
                if (denoised) {
                    _denoised = std::move(result);
                    _hasDenoised = true;
                    HdClaudeStageStats& stages = _renderDelegate->StageStats();
                    stages.denoisedFrames.fetch_add(1, std::memory_order_relaxed);
                    HdClaudeAddMilliseconds(stages.denoiseMilliseconds, denoiseMs);
                    HdClaudeTrace("denoised %ux%u at %u samples in %.1f ms", width,
                                  height, samplesAfter, denoiseMs);
                } else {
                    // The film as traced, not an older preview passed off as
                    // this frame's denoise.
                    _hasDenoised = false;
                    state = error;
                }
            }
            // The next preview is a doubling away, counted from where this one
            // was due rather than where it landed, so a samples-per-frame that
            // does not divide it does not drift the schedule.
            while (_nextDenoiseAt <= samplesAfter && denoise.start > 0) {
                _nextDenoiseAt = std::max(_nextDenoiseAt * 2, denoise.start);
            }
            if (_reportedDenoiserState != state) {
                _reportedDenoiserState = state;
                if (denoised) {
                    TF_STATUS("hdClaude: denoising with %s", state.c_str());
                } else {
                    TF_WARN("hdClaude: the denoiser did not run: %s. The image "
                            "is the film as traced.",
                            state.c_str());
                }
            }
        }
        if (_hasDenoised && _denoised.size() == image.size()) {
            image = _denoised;
        }
    }

    // Exposure last, on the resolved image, so the accumulated film keeps the
    // radiance the renderer computed. Two factors: the camera prim's, which is
    // what the scene authored (exposure, f-stop, shutter, ISO, responsivity,
    // as HdCamera combines them), and the `Exposure` setting in stops, which
    // is the viewer's own adjustment on top of it.
    const float exposure =
        _renderDelegate->GetRenderSetting<float>(_tokens->exposure, 0.0f);
    const float scale =
        _framing.cameraExposureScale * std::pow(2.0f, exposure);
    if (scale != 1.0f) {
        for (std::size_t i = 0; i < image.size(); i += 4) {
            image[i + 0] *= scale;
            image[i + 1] *= scale;
            image[i + 2] *= scale;
        }
    }

    // This execute's projection is the one the frame was traced with, since a
    // new projection starts a new frame.
    if (linearDepth && !frame.depth.empty() &&
        frame.renderWidth == tracedWidth && frame.renderHeight == tracedHeight) {
        LinearizeDepth(renderPassState->GetProjectionMatrix(), tracedWidth,
                       tracedHeight, bound.depthMiss, &frame.depth);
    }
    // The guides of a preview over the pixels each stands for, as its image
    // already is: a host reads depth and ids under the cursor whatever the
    // resolution they were traced at.
    if (downsample > 1) {
        const auto whole = [&](auto& guide, std::size_t components) {
            guide = hdclaude::UpsampleNearest(guide, components, tracedWidth,
                                              tracedHeight, width, height);
        };
        whole(frame.depth, 1);
        whole(frame.normalRoughness, 4);
        whole(frame.diffuseAlbedo, 3);
        whole(frame.specularAlbedo, 3);
        whole(frame.pick, 2);
        frame.renderWidth = width;
        frame.renderHeight = height;
    }
    WriteFrame(bound, frame, width, height, /*onlyEmpty=*/false);
    // Kept, so a buffer the host binds or reallocates after the frame has
    // finished can still be given it.
    _shown = std::move(frame);
    _hasShown = true;

    // Taken from the tracer rather than accumulated here: it counts them on
    // the device and reads them back once, and a total kept on this side would
    // be a second answer to the same question.
    {
        HdClaudeStageStats& stages = _renderDelegate->StageStats();
        stages.tracedRays.store(tracer->TracedRays(), std::memory_order_relaxed);
        stages.shadowRays.store(tracer->ShadowRays(), std::memory_order_relaxed);
        stages.hitHash.store(tracer->HitHash(), std::memory_order_relaxed);
        stages.rayHash.store(tracer->RayHash(), std::memory_order_relaxed);
        stages.nonFiniteSamples.store(tracer->NonFiniteSamples(),
                                      std::memory_order_relaxed);
        // Once a scene, or a broken material would say it at every frame of a
        // camera move.
        if (tracer->NonFiniteSamples() > _nonFiniteSeen &&
            _reportedNonFiniteRevision != framing.sceneRevision + 1) {
            _reportedNonFiniteRevision = framing.sceneRevision + 1;
            TF_WARN("hdClaude: %llu of the last %llu samples were not finite and "
                    "were left out of the image. A material or a light has a "
                    "value that is not a number or not finite, or hdClaude has a "
                    "bug; the nonFiniteSamples render stat counts them.",
                    static_cast<unsigned long long>(tracer->NonFiniteSamples() -
                                                    _nonFiniteSeen),
                    static_cast<unsigned long long>(
                        static_cast<std::uint64_t>(tracer->LastTracedPixels()) *
                        settings.samplesPerPixel));
        }
        _nonFiniteSeen = tracer->NonFiniteSamples();

        const hdclaude::PathTracer::FogLimits& fog = tracer->FogLimitsReached();
        stages.fogCrossingsCut.store(fog.crossingsCut, std::memory_order_relaxed);
        stages.fogStepsCut.store(fog.stepsCut, std::memory_order_relaxed);
        stages.fogMajorantExceeded.store(fog.majorantExceeded,
                                         std::memory_order_relaxed);
        const std::uint64_t reached[3] = {fog.crossingsCut, fog.stepsCut,
                                          fog.majorantExceeded};
        static constexpr const char* kFogLimits[3] = {
            "%llu rays crossed more than 8 fog boundaries, and the crossings past "
            "the eighth were ignored, so fog may be missing or misplaced. Overlap "
            "or nest fewer fog volumes, or simplify their boundary meshes; the "
            "fogCrossingsCut render stat counts them.",
            "%llu rays took 1024 steps through fog without reaching its end, and "
            "went through the rest as if it were clear. The fog is far denser in "
            "one place than in most of its volume; split it into a dense volume "
            "and a thin one. The fogStepsCut render stat counts them.",
            "fog was denser at %llu points than the bound found by sampling its "
            "volume, so it renders too thin there. Its density has a peak smaller "
            "than 1/32 of the volume; give that part a volume of its own. The "
            "fogMajorantExceeded render stat counts them."};
        for (int limit = 0; limit < 3; ++limit) {
            if (reached[limit] > _fogLimitsSeen[limit] &&
                _reportedFogRevision[limit] != framing.sceneRevision + 1) {
                _reportedFogRevision[limit] = framing.sceneRevision + 1;
                TF_WARN("hdClaude: %s",
                        TfStringPrintf(kFogLimits[limit],
                                       static_cast<unsigned long long>(
                                           reached[limit] - _fogLimitsSeen[limit]))
                            .c_str());
            }
            _fogLimitsSeen[limit] = reached[limit];
        }

        // Said once each time it changes, because whether the camera is under
        // the water is decided by a probe a user cannot see, from geometry that
        // has to be closed for it to answer yes (docs/camera-medium.md).
        const int enclosing =
            tracer->CameraInMedium() ? tracer->CameraMediumMaterial() : -1;
        const bool crossesNear = tracer->CameraMediumCrossesNear();
        if (enclosing != _reportedCameraMedium ||
            crossesNear != _reportedCameraMediumCrossesNear) {
            if (enclosing >= 0 &&
                static_cast<std::size_t>(enclosing) < _cameraMediumNames.size()) {
                if (crossesNear) {
                    TF_STATUS("hdClaude: the surface of %s crosses the "
                              "camera's near plane, and the rays on its inner "
                              "side start in that material's medium",
                              _cameraMediumNames[enclosing].c_str());
                } else {
                    TF_STATUS("hdClaude: the camera is inside %s, and its rays "
                              "start in that material's medium",
                              _cameraMediumNames[enclosing].c_str());
                }
            } else if (_reportedCameraMedium >= 0) {
                TF_STATUS("hdClaude: the camera is no longer inside a medium");
            }
            _reportedCameraMedium = enclosing;
            _reportedCameraMediumCrossesNear = crossesNear;
        }
        const auto& kernels = tracer->LastKernelProfile();
        if (kernels.valid) {
            stages.kernelPrepareMs.store(kernels.prepareMs,
                                         std::memory_order_relaxed);
            stages.kernelExtendMs.store(kernels.extendMs,
                                        std::memory_order_relaxed);
            stages.kernelSortMs.store(kernels.sortMs, std::memory_order_relaxed);
            stages.kernelEnvironmentMs.store(kernels.environmentMs,
                                             std::memory_order_relaxed);
            stages.kernelShadeMs.store(kernels.shadeMs,
                                       std::memory_order_relaxed);
            stages.kernelShadowMs.store(kernels.shadowMs,
                                        std::memory_order_relaxed);
            stages.kernelFilmMs.store(kernels.filmMs, std::memory_order_relaxed);
            stages.kernelPhotonsMs.store(kernels.photonsMs,
                                         std::memory_order_relaxed);
        }
    }

    HdClaudeAddMilliseconds(_renderDelegate->StageStats().traceMilliseconds,
                            milliseconds);
    _renderDelegate->RecordFrameTiming(
        milliseconds, _samplesCompleted, _targetSamples,
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      _accumulationStart)
            .count());

    // A line per traced frame, appended, for a session nobody can attach a
    // script to.
    //
    // The teardown report is cumulative and so cannot show a renderer getting
    // *faster as it runs*, which is the thing worth catching in an
    // interactive session: what matters there is the shape of the sequence,
    // not its total. Each line carries this frame's own trace time and the
    // rays and hashes it added, so a reader can see where a cost settles and
    // whether the answers settle with it.
    //
    // Opened and closed per line rather than held: an interactive session ends
    // when someone closes a window, and a buffered stream loses the last and
    // most interesting frames when it does.
    if (const std::string path =
            hdclaude::EnvironmentValue("HDCLAUDE_FRAME_LOG");
        !path.empty()) {
        const std::uint64_t traced = tracer->TracedRays();
        const std::uint64_t peak = _renderDelegate->PeakDeviceBytes();
        const std::uint64_t available =
            _renderDelegate->DeviceBytesAvailable();
        const std::uint64_t spilled =
            _renderDelegate->DeviceBytesSpilled();
        const auto& profile = tracer->LastKernelProfile();
        const double gpuSampleMs =
            profile.valid ? profile.prepareMs + profile.extendMs +
                                profile.sortMs + profile.environmentMs +
                                profile.shadeMs + profile.shadowMs +
                                profile.filmMs + profile.photonsMs
                          : 0.0;
        HdClaudeStageStats& logStages = _renderDelegate->StageStats();
        const double subdivideNow =
            logStages.subdivideMilliseconds.load(std::memory_order_relaxed);
        const double publishNow =
            logStages.publishMilliseconds.load(std::memory_order_relaxed);
        const std::uint64_t shadow = tracer->ShadowRays();
        if (std::ofstream out{path, std::ios::app}; out) {
            if (_frameLogPath != path) {
                _frameLogPath = path;
                out << "# frame samples traceMs rays shadowRays hitHash "
                    << "rayHash width height deviceMiB availableMiB "
                    << "spilledMiB gpuSampleMs subdivideMs publishMs\n";
            }
            out << ++_frameLogIndex << ' ' << settings.samplesPerPixel
                << ' ' << std::fixed << std::setprecision(2)
                << milliseconds << std::defaultfloat << ' '
                << (traced - _frameLogTracedRays) << ' '
                << (shadow - _frameLogShadowRays) << ' '
                << tracer->HitHash() << ' ' << tracer->RayHash() << ' '
                << tracedWidth << ' ' << tracedHeight << ' '
                // The memory picture, per frame.
                //
                // A device-local allocation can be *evicted* to system
                // memory by the operating system when the card is
                // oversubscribed, and nothing in Vulkan reports that: the
                // allocation is still device-local as far as the API is
                // concerned, and the traversal reading it simply crosses
                // PCIe instead. The budget is the only thing visible from
                // here that moves when it happens, so it is on every line.
                << (peak >> 20) << ' ' << (available >> 20) << ' '
                << (spilled >> 20) << ' '
                // The GPU's own time for one sample, and the host work
                // that happened alongside this frame.
                //
                // `traceMs` is wall time on the render thread, so it counts
                // every stall as well as every dispatch. A frame whose GPU
                // time is small and whose wall time is not was waiting for
                // something, and the two columns beside it say what: Hydra
                // subdividing and publishing on the worker threads is host
                // work that competes with a render loop built out of
                // submit-and-wait.
                << std::fixed << std::setprecision(3) << gpuSampleMs
                << std::defaultfloat << ' ' << (subdivideNow - _frameLogSubdivideMs)
                << ' ' << (publishNow - _frameLogPublishMs) << '\n';
        }
        _frameLogTracedRays = traced;
        _frameLogShadowRays = shadow;
        _frameLogSubdivideMs = subdivideNow;
        _frameLogPublishMs = publishNow;
    }

    // The repeat diagnostic, decided here because this is where the image is
    // declared finished. It cannot live on the early return above: a host
    // stops calling Execute the moment IsConverged answers true, so a hook
    // that waits to be called again after convergence is never reached.
    //
    // What it buys is the only honest test of in-process reproducibility at
    // the sample count where it matters. Rendering a static stage at several
    // time codes does not test it -- nothing changes, so the accumulation is
    // correctly not reset and the later frames re-emit the first film
    // milliseconds apart -- and every other route to a second render also
    // rebuilds the acceleration structure, recompiles the shaders, or starts
    // another process.
    const bool finished = _samplesCompleted >= _targetSamples;
    if (finished && !moreToRefine) {
        const int repeats = std::max(
            0, std::atoi(
                   hdclaude::EnvironmentValue("HDCLAUDE_REPEAT_RENDERS").c_str()));
        if (repeats != _repeatsAsked) {
            _repeatsAsked = repeats;
            _repeatsRemaining = static_cast<std::uint32_t>(repeats);
        }
        if (_repeatsAsked > 0) {
            // Every render is reported, the last one included: reporting
            // only those with a repeat still to come would leave the final
            // render out of the comparison this exists for. To stderr rather
            // than through Tf, because a status message is silent unless
            // something installs a delegate to print it.
            // The trace time this render spent, taken as a delta so each
            // repeat reports its own rather than the running total. A second
            // render being faster than the first, with the same scene and
            // the same structure, is the question this answers.
            const double traceNow =
                _renderDelegate->StageStats().traceMilliseconds.load(
                    std::memory_order_relaxed);
            const double traceThis = traceNow - _repeatTraceMs;
            _repeatTraceMs = traceNow;
            std::fprintf(
                stderr,
                "hdClaude repeat: traceMs %.1f tracedRays %llu hitHash "
                "%llu rayHash %llu\n",
                traceThis,
                static_cast<unsigned long long>(tracer->TracedRays()),
                static_cast<unsigned long long>(tracer->HitHash()),
                static_cast<unsigned long long>(tracer->RayHash()));
            if (_repeatsRemaining > 0) {
                --_repeatsRemaining;
                _samplesCompleted = 0;
                tracer->ResetCounters();
                _nonFiniteSeen = 0;
                std::fill(std::begin(_fogLimitsSeen), std::end(_fogLimitsSeen), 0);
                // Camera rays are counted on this side rather than by the
                // tracer, so resetting the tracer alone leaves them
                // summing across the repeats: three renders wrote a
                // cameraRays of exactly three times the truth into a
                // committed .stats. A diagnostic that quietly corrupts the
                // file it is measured beside is worse than no diagnostic.
                _renderDelegate->StageStats().cameraRays.store(
                    0, std::memory_order_relaxed);
                markConverged(false);
                return;
            }
        }
    }

    markConverged(finished && !moreToRefine);
}

PXR_NAMESPACE_CLOSE_SCOPE
