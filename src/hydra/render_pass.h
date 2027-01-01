#pragma once

#include "api.h"

#include "hdclaude/gpu/path_tracer.h"
#include "hdclaude/gpu/scene.h"

#include "motion.h"

#include "hdclaude/denoise/denoiser.h"
#include "pxr/imaging/hd/renderPass.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <cstddef>
#include <cstdint>
#include <string>

PXR_NAMESPACE_OPEN_SCOPE

class HdClaudeRenderDelegate;

/// Drives the path tracer for one viewport.
///
/// Progressive: each _Execute traces a slice of the sample budget and hands the
/// partial image over, so an interactive host stays responsive instead of
/// blocking for a whole image. Convergence is reported honestly -- a pass that
/// failed is not converged, and it does not commit the revision it failed on,
/// so the next execute retries rather than leaving a black viewport that
/// nothing will ever repaint (docs/lessons-from-hdcodex.md C3).
class HDCLAUDE_API HdClaudeRenderPass final : public HdRenderPass {
  public:
    HdClaudeRenderPass(HdRenderIndex* index,
                       const HdRprimCollection& collection,
                       HdClaudeRenderDelegate* renderDelegate);
    ~HdClaudeRenderPass() override;

    bool IsConverged() const override;

  protected:
    void _Execute(const HdRenderPassStateSharedPtr& renderPassState,
                  const TfTokenVector& renderTags) override;

  private:
    /// State that, when it changes, invalidates the accumulated film.
    struct Framing {
        hdclaude::RenderCamera camera;
        unsigned int width = 0;
        unsigned int height = 0;
        std::uint64_t sceneRevision = 0;
        /// The cull volumes' own revision. A volume that only moved changes
        /// this and not the scene's, so it restarts the film and uploads the
        /// volumes without publishing the scene.
        std::uint64_t cullRevision = 0;
        unsigned int settingsVersion = 0;
        /// The working colour space the frame resolves to. Part of the frame's
        /// identity because a stage's `renderingColorSpace` can change it
        /// without the render settings' version moving.
        std::string workingColorSpace;
        /// The pass camera's HdCamera::GetLinearExposureScale(): the authored
        /// exposure, f-stop, shutter, ISO and responsivity combined. Applied
        /// to the resolved image, but here because a converged pass only
        /// re-shows its last frame, so a new scale has to start a new one --
        /// as the `Exposure` setting does through the settings version.
        float cameraExposureScale = 1.0f;
        /// What the pass draws -- its render tags, its collection, and the
        /// render index's render-tag version -- as one key. A purpose turned
        /// on or off changes what is drawn while no prim republishes, so it
        /// is a reason of its own to publish and restart.
        std::size_t selection = 0;
        /// The host's time code, when the published scene reads it (a
        /// material's `frame` or `time` node), and zero otherwise: then a new
        /// frame is a new picture with nothing republished, and otherwise it
        /// changes nothing this renderer draws.
        double currentFrame = 0.0;
        /// When the shutter is open: what moves is averaged over it.
        HdClaudeShutter shutter;

        bool operator==(const Framing& other) const;
        bool operator!=(const Framing& other) const { return !(*this == other); }
    };

    HdClaudeRenderDelegate* _renderDelegate;

    Framing _framing;
    /// The host's time, from the scene globals (HdSceneGlobalsSchema) at each
    /// Execute, and whether the last published scene reads it.
    double _currentFrame = 0.0;
    double _timeCodesPerSecond = 24.0;
    bool _sceneReadsTime = false;
    /// Whether a displacement in it does, and the time it was published at.
    bool _displacementReadsTime = false;
    double _uploadedFrame = 0.0;
    double _tracedFrame = -1.0e300;
    /// The last frame written, its image exposed, for a buffer the host
    /// binds after it finished (HdClaudeRenderBuffer::HoldsNoFrame).
    hdclaude::FrameResult _shown;
    bool _hasShown = false;

    /// The denoiser, made the first time a frame is denoised and again when
    /// its device setting changes (docs/denoising.md). Starting OIDN on a GPU
    /// creates a context on it, which is why it is kept rather than made per
    /// frame.
    std::unique_ptr<hdclaude::Denoiser> _denoiser;
    std::string _denoiserDeviceName;
    /// The last denoised image, unexposed, and whether there is one for the
    /// current accumulation. Shown in the frames between two denoises, so a
    /// denoised preview does not alternate with the noisy film it came from.
    std::vector<float> _denoised;
    bool _hasDenoised = false;
    /// The sample count the next denoised preview is due at.
    std::uint32_t _nextDenoiseAt = 0;
    /// Denoiser setting values already reported as unusable, and the state --
    /// what runs, or why nothing does -- last announced.
    std::string _reportedDenoiser;
    std::string _reportedDenoiserState;
    bool _reportedDenoiseInteractive = false;
    /// The bindings last traced, so they are traced when they change.
    std::string _tracedBindings;
    /// The cull revision whose volumes the tracer holds.
    std::uint64_t _uploadedCullRevision = 0;
    /// Whether every rprim has to be resynced before the next frame.
    ///
    /// Set when a setting that decides what geometry an rprim *is* changed,
    /// and acted on after the framing is built rather than where it is
    /// noticed: the camera a refinement level is derived against is only known
    /// then, and resyncing first would refine the whole stage twice.
    bool _resyncGeometry = false;

    // --- Motion blur (docs/motion-blur.md) -------------------------------------

    /// When the shutter is open for this frame: the pass's camera's, or never
    /// where the setting, a reconstruction backend or the camera has none.
    HdClaudeShutter ResolveShutter(const HdRenderPassStateSharedPtr& state,
                                   bool reconstructing);
    std::string _reportedShutter;
    static constexpr int kMostMotionSamples = 1024;
    std::uint32_t _motionSamples = 32;
    /// What the tracer holds, if anything in it moves: the scene at the frame,
    /// the copy of it that is moved from moment to moment, and what else a scene
    /// is published with.
    struct MovingScene {
        hdclaude::Scene base;
        hdclaude::Scene posed;
        std::vector<hdclaude::CompiledMaterial> materials;
        hdclaude::TraversalPrograms traversal;
    };
    std::unique_ptr<MovingScene> _moving;
    /// Where in the shutter the tracer's scene is, or below zero at the frame.
    float _posedAt = -1.0f;
    bool _hasFraming = false;
    std::uint32_t _samplesCompleted = 0;
    /// The samples of the current frame traced at a part of its resolution,
    /// which are not among those above.
    std::uint32_t _previewCompleted = 0;
    std::uint32_t _targetSamples = 0;
    /// When the accumulation last started from no samples, for the elapsed
    /// time and ETA a host shows beside its progress bar.
    std::chrono::steady_clock::time_point _accumulationStart{};
    bool _converged = false;

    /// Diagnostic: how many more times to render the finished image over
    /// again, and what the finished ones hashed to. Set from
    /// HDCLAUDE_REPEAT_RENDERS; zero, and none of this runs.
    ///
    /// It exists because in-process reproducibility could not otherwise be
    /// tested at the sample count where it matters. A static stage rendered at
    /// several time codes does not test it: nothing has changed, so the
    /// accumulation is correctly not reset and the later frames re-emit the
    /// film the first one produced, fifty milliseconds apart. Only an explicit
    /// instruction to render it again renders it again.
    std::uint32_t _repeatsRemaining = 0;
    /// The HDCLAUDE_REPEAT_RENDERS being acted on, or already done.
    int _repeatsAsked = 0;
    /// Trace milliseconds at the last repeat boundary, so each repeat
    /// reports its own time rather than the running total.
    double _repeatTraceMs = 0.0;

    /// Frames this pass has traced, which is what HDCLAUDE_REPUBLISH_AT counts.
    std::uint64_t _framesTraced = 0;
    /// The HDCLAUDE_REPUBLISH_AT already acted on.
    int _republishedAt = 0;

    /// Per-frame log state; see HDCLAUDE_FRAME_LOG. The ray counts are
    /// running totals on the tracer, so a frame reports the difference.
    std::uint64_t _frameLogIndex = 0;
    std::string _frameLogPath;
    std::uint64_t _frameLogTracedRays = 0;
    std::uint64_t _frameLogShadowRays = 0;
    double _frameLogSubdivideMs = 0.0;
    double _frameLogPublishMs = 0.0;

    /// The scene revision actually uploaded to the path tracer. Advanced only
    /// after a successful upload, so a failed one is retried.
    std::uint64_t _uploadedRevision = 0;
    bool _hasUploaded = false;
    /// The selection key the uploaded scene was snapshotted with.
    std::size_t _uploadedSelection = 0;

    /// The environment radiance the published scene carries, remembered
    /// because the snapshot is only taken when the revision changes while the
    /// render settings are read every frame.
    float _environmentColor[3] = {0.05f, 0.07f, 0.10f};

    /// The reconstruction setting values already reported as unusable, and the
    /// reason already reported for a backend that could not run. Kept so each
    /// is said once per distinct value rather than once per frame: a host reads
    /// these settings every execute, and a warning repeated sixty times a
    /// second buries everything else in the log.
    std::string _reportedReconstruction;
    std::string _reportedPreset;
    std::string _reportedModel;
    std::string _reportedCurveGeometry;
    std::string _reportedDepthStyle;
    std::string _reportedTextureQuality;
    std::string _reportedWorkingColorSpace;
    std::string _reportedRenderingColorSpace;

    /// The working colour space this frame renders in: the active render
    /// settings prim's `renderingColorSpace` when it authors one hdClaude
    /// knows, else the `Working color space` setting. Each unusable name is
    /// reported once.
    std::string ResolveWorkingColorSpace();
    /// The texture memory limit last handed to the tracer, in bytes, and the
    /// last shortfall reported against it.
    std::uint64_t _textureMemoryLimit = 0;
    bool _textureCompression = false;
    int _reloadTextures = 0;
    bool _reportedNoCompression = false;
    /// The enclosing material last reported as the camera's medium, or -1,
    /// and the published materials' names to report it by.
    int _reportedCameraMedium = -1;
    /// The tracer's count of non-finite samples as of the last frame, and one
    /// past the scene revision they were last warned of.
    std::uint64_t _nonFiniteSeen = 0;
    std::uint64_t _reportedNonFiniteRevision = 0;
    /// The same for each limit of the fog walk, in PathTracer::FogLimits' order.
    std::uint64_t _fogLimitsSeen[3] = {};
    std::uint64_t _reportedFogRevision[3] = {};
    bool _reportedCameraMediumCrossesNear = false;
    std::vector<std::string> _cameraMediumNames;
    /// The last thing said about the meniscus settings.
    std::string _reportedMeniscus;
    /// The `meniscusHeight` and `meniscusContactAngle` settings, into
    /// `settings`: the height from millimetres to the stage's units, and a
    /// value that cannot be used reported once.
    void ResolveMeniscus(hdclaude::RenderSettings& settings);
    /// The caustics settings, into `settings`, and the last thing said about
    /// them.
    void ResolveCaustics(hdclaude::RenderSettings& settings);
    std::string _reportedCaustics;
    /// The preview settings: how many pixels each way one is traced for, one
    /// where there is to be no preview, and how many samples it lasts.
    static constexpr int kMostPreviewDownsample = 16;
    std::uint32_t _previewDownsample = 4;
    std::uint32_t _previewSamples = 4;
    std::string _reportedPreview;
    void ResolvePreview(bool reconstructing);
    std::string _reportedTextureBudget;
    bool _reportedMetersPerUnit = false;
    std::string _reportedUnavailable;
    /// What the last reconstructed frame was produced by, so a change of
    /// backend, mode or preset is announced once rather than never.
    std::string _reportedBackend;

    /// Consecutive failed executes. Bounds the retry so a deterministic
    /// failure cannot hold a render-until-converged host forever.
    static constexpr unsigned int kMaxConsecutiveFailures = 3;
    unsigned int _consecutiveFailures = 0;
};

PXR_NAMESPACE_CLOSE_SCOPE
