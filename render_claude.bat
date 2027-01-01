@ECHO OFF
SETLOCAL

REM Render with the hdClaude delegate. Accepts normal usdrecord arguments.
REM Camera lighting is always disabled so authored or fallback lighting is what
REM gets tested -- a default headlight would mask every lighting defect.
REM
REM The render purpose is always requested, and this is not a preference. A
REM production asset puts its real geometry under purpose="render" and keeps a
REM cheap stand-in under purpose="proxy", and usdrecord renders the "default"
REM purpose unless told otherwise -- so the default is not a subset of the right
REM answer, it is the wrong half of the stage. ALab's lab_structure01 has 36
REM render meshes and a 1636-instance PointInstancer against 2 proxy meshes:
REM without this flag it reports 25 instances and 304,698 triangles, with it
REM 2,074 and 87,749,024. The first renders in 47 seconds, succeeds, and is a
REM picture of almost nothing, which is the failure worth guarding against --
REM nothing errors and the image looks like an image. A measurement taken
REM without it describes a different scene by two orders of magnitude.
REM
REM Colour correction is always disabled for the same class of reason. The
REM delegate's AOV is scene-linear and the output must stay that way: the sRGB
REM transform belongs to the EXR-to-JPEG conversion, which is what
REM hdClaudeDisplayTransform does, and nowhere else. Letting usdrecord encode
REM the AOV instead applies a transfer function to unclamped linear radiance,
REM and raising a negative sample to a fractional power produces a NaN -- which
REM is exactly how a clean render came to look like a renderer emitting
REM thousands of non-finite pixels.

CALL "%~dp0setup_usd_env.bat"
IF ERRORLEVEL 1 EXIT /B %ERRORLEVEL%

IF "%~1"=="" (
  ECHO Usage: render_claude.bat [usdrecord options] ^<scene.usd^> ^<output.exr^>
  ECHO.
  ECHO Settings are taken from the environment. These are the names the
  ECHO delegate reads; see src/hydra/render_delegate.cpp.
  ECHO   HDCLAUDE_SAMPLES_PER_PIXEL     default 64    samples in the image
  ECHO   HDCLAUDE_SAMPLES_PER_FRAME     default 4     samples per progressive update
  ECHO   HDCLAUDE_MAX_BOUNCES           default 8     path length
  ECHO   HDCLAUDE_PREVIEW_DOWNSAMPLE    1-16, default 4; 1 is none. In a viewport,
  ECHO                                  the first samples after a change trace one
  ECHO                                  pixel in this many each way. Not used here
  ECHO   HDCLAUDE_PREVIEW_SAMPLES       default 4     how many samples that lasts
  ECHO   HDCLAUDE_MOTION_BLUR           default on; blurs what moves while the
  ECHO                                  camera's shutter is open. Needs --frames
  ECHO   HDCLAUDE_MOTION_SAMPLES        default 32; moments of the shutter
  ECHO   HDCLAUDE_SUBDIVISION_LEVEL     0-10, default 0, 0 disables refinement
  ECHO   HDCLAUDE_ADAPTIVE_SUBDIVISION  default off; the level per mesh from its
  ECHO                                  projected size, the above as a ceiling
  ECHO   HDCLAUDE_PER_FACE_SUBDIVISION  default off; a rate per face side from
  ECHO                                  its own depth, off the limit surface
  ECHO   HDCLAUDE_SUBDIVISION_EDGE_PIXELS       default 4; a refined edge's length
  ECHO   HDCLAUDE_SUBDIVISION_OFFSCREEN_LEVEL   default 1; outside the frustum
  ECHO   HDCLAUDE_SUBDIVISION_FACE_BUDGET       default 4194304 faces a mesh
  ECHO   HDCLAUDE_SUBDIVISION_FOLLOWS_CAMERA    default off; re-derive on a move
  ECHO   HDCLAUDE_BACKGROUND_REFINEMENT default on; what is drawn already stays
  ECHO                                  until all of it is refined for the view
  ECHO   HDCLAUDE_RETESSELLATE          bump it to derive again from the camera
  ECHO   HDCLAUDE_TEXTURE_QUALITY       high ^(default^), medium or low. High is
  ECHO                                  the authored image; medium and low cap
  ECHO                                  each texture's longest edge at 1024 and
  ECHO                                  256, which is a quarter and a sixteenth
  ECHO                                  of the memory per halving. Nothing is
  ECHO                                  ever enlarged, and a reduction keeps the
  ECHO                                  image's mean, so a dome light loses no
  ECHO                                  power by it
  ECHO   HDCLAUDE_TEXTURE_MEMORY_LIMIT  MB the textures may take; 0 ^(default^)
  ECHO                                  is what the GPU has free less a tenth.
  ECHO                                  A texture that does not fit shows the
  ECHO                                  placeholder colour and is reported
  ECHO   HDCLAUDE_TEXTURE_COMPRESSION   default on; block-compresses textures
  ECHO                                  ^(BC4/BC5/BC6H/BC7^) at upload: a quarter
  ECHO                                  to an eighth of the memory, and lossy.
  ECHO                                  0 uploads the authored texels exactly
  ECHO   HDCLAUDE_RELOAD_TEXTURES       bump it to read again the textures whose
  ECHO                                  files have changed; a viewport's setting
  ECHO   HDCLAUDE_CURVE_GEOMETRY        implicit ^(default^) or swept. Implicit
  ECHO                                  intersects each segment as a round cone,
  ECHO                                  exactly, and is far cheaper
  ECHO   HDCLAUDE_CURVE_SIDES           3-64, default 6, faces round a swept
  ECHO                                  tube. Unused when curves are implicit
  ECHO   HDCLAUDE_CURVE_SEGMENT_SAMPLES 1-32, default 1, straight spans per
  ECHO                                  cubic curve segment. Multiplies the
  ECHO                                  swept triangle count by its own value
  ECHO   HDCLAUDE_EXPOSURE              default 0     stops, applied after resolve
  ECHO   HDCLAUDE_FALLBACK_LIGHTING     facingRatio ^(default^) or sunSky, for a
  ECHO                                  stage with no lights. facingRatio shows
  ECHO                                  albedo times N.V, unlit; sunSky lights it
  ECHO                                  with the stand-in sun and sky
  ECHO   HDCLAUDE_FALLBACK_BACKGROUND   default 0.18  grey behind a facingRatio
  ECHO                                  stage; 0 is black
  ECHO   HDCLAUDE_WORKING_COLOR_SPACE   lin_rec709 ^(default^) or acescg: the
  ECHO                                  RGB the EXR is in, and what colours
  ECHO                                  outside Rec.709 upsample through. Pass
  ECHO                                  the same to hdClaudeDisplayTransform
  ECHO                                  --working-space
  ECHO   HDCLAUDE_ENVIRONMENT_INTENSITY default 1     stand-in sky, sunSky only
  ECHO   HDCLAUDE_SUN_INTENSITY         default 1     stand-in sun, sunSky only
  ECHO   HDCLAUDE_UP_AXIS               Y ^(default^) or Z, the stage's up axis,
  ECHO                                  which Hydra does not pass: it aims the
  ECHO                                  stand-in sun. A dome authored in lux
  ECHO                                  reads the stage's own, through
  ECHO                                  hdClaude's UsdImaging adapter
  ECHO   HDCLAUDE_METERS_PER_UNIT       default 0.01, USD's fallback. Only for
  ECHO                                  a host that does not image through
  ECHO                                  UsdImaging: a light authored in lumens
  ECHO                                  or lux reads the stage's metersPerUnit
  ECHO                                  through hdClaude's adapter, and a
  ECHO                                  setting that disagrees is reported
  ECHO   HDCLAUDE_LIGHT_GEOMETRY        default off. Off removes every light's
  ECHO                                  own shape whatever the asset authored;
  ECHO                                  on hands the choice back to each light.
  ECHO                                  Off changes what is in the picture, not
  ECHO                                  how much light is in it
  ECHO   HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY  default on. Off, the dome
  ECHO                                  is not drawn behind the subject; it
  ECHO                                  still lights it and still shows in
  ECHO                                  reflections and through glass. The
  ECHO                                  image stays opaque. Hydra's own
  ECHO                                  domeLightCameraVisibility setting
  ECHO   HDCLAUDE_CAMERA_NEAR_CLIP      default on. Nothing nearer than the
  ECHO                                  camera's near plane is seen, and a water
  ECHO                                  surface that crosses the plane splits
  ECHO                                  the picture into air and water. Off
  ECHO                                  starts every ray at the camera itself
  ECHO   HDCLAUDE_CAMERA_FAR_CLIP       default on. Nothing beyond the camera's
  ECHO                                  far plane is seen directly. It still
  ECHO                                  lights the scene and is reflected in it
  ECHO   HDCLAUDE_MENISCUS_HEIGHT       default 0, none. How far water climbs the
  ECHO                                  near plane where it crosses it, in
  ECHO                                  millimetres: 3.9 on clean glass
  ECHO   HDCLAUDE_MENISCUS_CONTACT_ANGLE  default 0, clean glass. Up to 80
  ECHO                                  degrees for dirty or coated glass: a
  ECHO                                  wider, shallower rim
  ECHO   HDCLAUDE_CAUSTICS              default on. Lights through and off
  ECHO                                  mirror-smooth water, glass and metal. Off
  ECHO                                  leaves a sun nothing to do behind them
  ECHO   HDCLAUDE_CAUSTIC_LAMPS         default on. Off, distant lights alone
  ECHO   HDCLAUDE_CAUSTIC_PHOTONS       default 262144 a sample
  ECHO   HDCLAUDE_CAUSTIC_RADIUS        default 3 pixels. Smaller is sharper and
  ECHO                                  noisier
  ECHO   HDCLAUDE_CULL_VOLUMES          default on. Off ignores every cull
  ECHO                                  volume in the stage, to compare a render
  ECHO                                  with and without them
  ECHO   HDCLAUDE_HOST_INSTANCE_DATA    default on. The top-level instance array
  ECHO                                  in system memory: 64 bytes a placement
  ECHO                                  off the GPU for a few per cent of trace
  ECHO   HDCLAUDE_DEVICE                substring of the GPU to select
  ECHO.
  ECHO Reconstruction. Off renders the progressive reference this delegate has
  ECHO always rendered; anything else switches to interactive frames handed to a
  ECHO reconstruction backend, which is a different estimator and not merely a
  ECHO faster one. Samples per pixel still bounds the sequence, and samples per
  ECHO frame is what each frame of it is traced at.
  ECHO   HDCLAUDE_RECONSTRUCTION        default off. off, dlaa, quality,
  ECHO                                  balanced, performance, ultraperformance
  ECHO   HDCLAUDE_RECONSTRUCTION_PRESET default. default, stable ^(DLSS preset
  ECHO                                  F^), transformer ^(K^), transformer-alt ^(J^)
  ECHO   HDCLAUDE_RECONSTRUCTION_MODEL  default super-resolution. super-resolution,
  ECHO                                  or ray-reconstruction, which denoises as
  ECHO                                  it upscales and reads the material guides
  ECHO   HDCLAUDE_DLSS_AUTO_EXPOSURE    let DLSS estimate the frame's exposure
  ECHO                                  instead of being told it. Off; the
  ECHO                                  measured value is reported per frame
  ECHO   HDCLAUDE_DLSS_RUNTIME_DIR      directory holding nvngx_dlss.dll, to put
  ECHO                                  a different DLSS runtime in front of the
  ECHO                                  renderer. The version is reported with
  ECHO                                  the backend's name on every frame
  ECHO.
  ECHO Denoising, of a reference render. The film is untouched; the colour
  ECHO AOV holds the denoised estimate only when asked for.
  ECHO   HDCLAUDE_DENOISER              default off. off, or oidn ^(Open Image
  ECHO                                  Denoise^)
  ECHO   HDCLAUDE_DENOISER_QUALITY      default high. high, balanced, fast
  ECHO   HDCLAUDE_DENOISER_DEVICE       default default ^(OIDN chooses^). cpu,
  ECHO                                  cuda, hip, sycl
  ECHO   HDCLAUDE_DENOISER_START        default 16. the first denoised preview's
  ECHO                                  sample count, then each doubling; the
  ECHO                                  finished frame always. 0, that alone
  ECHO   HDCLAUDE_OIDN_DIR              directory holding OpenImageDenoise, to
  ECHO                                  put a different OIDN in front of the
  ECHO                                  one installed with hdClaude
  ECHO.
  ECHO Diagnostics. Off unless set, and none of them changes an image.
  ECHO   HDCLAUDE_REPEAT_RENDERS        render the finished image n more
  ECHO                                  times in the same process, reporting
  ECHO                                  each render with its ray counts and
  ECHO                                  its hit and ray hashes
  ECHO   HDCLAUDE_POISON_PATH_STATE     fill every path buffer with a known
  ECHO                                  pattern before a frame
  ECHO   HDCLAUDE_STATS_REPORT          write the render stats to this path
  ECHO   HDCLAUDE_FRAME_LOG             append a line per traced frame to this
  ECHO                                  path: its own trace time, the rays it
  ECHO                                  added, and both hashes. Works in an
  ECHO                                  interactive session, where the stats
  ECHO                                  report is only written at exit
  ECHO   HDCLAUDE_PROFILE_KERNELS       time each kernel of one sample
  ECHO   HDCLAUDE_DUMP_SHADERS          write every generated material to this
  ECHO                                  directory as it is compiled
  ECHO   HDCLAUDE_REFINEMENT_HOLD_MS    hold a background refinement back this long,
  ECHO                                  for tests of what happens meanwhile
  ECHO   HDCLAUDE_REPUBLISH_AT          republish the scene once, at this frame
  ECHO   HDCLAUDE_TRACE                 announce each stage of a sync and a
  ECHO                                  render pass on stderr, unbuffered
  ECHO   HDCLAUDE_ENABLE_VULKAN_VALIDATION  turn the validation layer on
  ECHO   HDCLAUDE_SHADER_DIR            where the compute kernels are read from
  ECHO.
  ECHO Every one of the variables above is also a Hydra render setting of the
  ECHO same meaning, so a viewport session and a batch render are configured
  ECHO identically and either can be driven without the other. Where a host sets
  ECHO both, the render setting wins.
  EXIT /B 2
)

REM The dome is drawn unless HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY turns it off.
REM usdrecord sends Hydra's domeLightCameraVisibility setting, and sends it as
REM off unless given --enableDomeLightVisibility, so without the flag every
REM render here would hide the dome while the variable said nothing. usdrecord
REM has no flag to turn it off, so the variable decides whether it is passed.
SET "HDCLAUDE_DOME_FLAG=--enableDomeLightVisibility"
IF /I "%HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY%"=="0" SET "HDCLAUDE_DOME_FLAG="
IF /I "%HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY%"=="false" SET "HDCLAUDE_DOME_FLAG="
IF /I "%HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY%"=="off" SET "HDCLAUDE_DOME_FLAG="
IF /I "%HDCLAUDE_DOME_LIGHT_CAMERA_VISIBILITY%"=="no" SET "HDCLAUDE_DOME_FLAG="

CALL usdrecord --renderer "Claude GPU Path Tracer" --disableCameraLight --colorCorrectionMode disabled --purposes render %HDCLAUDE_DOME_FLAG% %*
EXIT /B %ERRORLEVEL%
