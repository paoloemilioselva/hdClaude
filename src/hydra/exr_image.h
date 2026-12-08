// OpenEXR images under an extension no image plugin claims.
//
// Hio chooses an image reader by extension, and no plugin claims `.tex`. A
// RenderMan texture is an OpenEXR file under that extension -- tiled,
// MIP-mapped, `PixarTextureFormat` in its header -- so Stirling's Offline
// variant, whose 26 textures are all of that kind, rendered every one of them
// as the placeholder colour. This reads such a file by its *content*: an
// image whose extension Hio cannot open but whose first bytes are OpenEXR's
// magic number is decoded here, through OpenEXR's own C library (OpenEXRCore),
// which every OpenUSD and Houdini distribution hdClaude builds against ships.
//
// Read through Ar, a piece at a time, so a texture inside a `.usdz` is found as
// any other USD consumer finds it and a large file is never held whole. Only
// the full-resolution level is decoded: hdClaude makes its own reductions
// (texture quality), and the file's MIP chain is the file's.
//
// A file that is not OpenEXR -- RenderMan's older native texture format,
// which only RenderMan reads -- is still reported as unreadable.

#ifndef HDCLAUDE_HYDRA_EXR_IMAGE_H
#define HDCLAUDE_HYDRA_EXR_IMAGE_H

#include "hdclaude/gpu/scene.h"

#include "pxr/pxr.h"

#include <string>

PXR_NAMESPACE_OPEN_SCOPE

/// Whether this build can read OpenEXR files itself (it was configured with
/// OpenEXRCore). Without it, an EXR under an unclaimed extension is reported.
bool HdClaudeCanReadExr();

/// Whether the resolved asset starts with OpenEXR's magic number.
bool HdClaudeIsExrAsset(const std::string& resolvedPath);

/// Decode the asset's first part, full-resolution level, into half-float
/// texels: one channel for a `Y` image, four for one with `R`, `G` or `B` (a
/// missing colour channel reads zero, a missing alpha one). Stored top row
/// first, as the file stores them (`TextureImage::topDown`).
bool HdClaudeDecodeExr(const std::string& resolvedPath, hdclaude::TextureImage* out,
                       std::string* error);

/// The colour space the asset's header declares in its `colorInteropID`
/// attribute -- the Color Interop Forum's name, as OpenImageIO writes it -- or
/// an empty string when it declares none or cannot be read.
std::string HdClaudeExrColorInteropId(const std::string& resolvedPath);

PXR_NAMESPACE_CLOSE_SCOPE

#endif  // HDCLAUDE_HYDRA_EXR_IMAGE_H
