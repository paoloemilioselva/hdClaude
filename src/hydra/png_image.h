// PNG images of sixteen bits a channel.
//
// Hio's own PNG reader hands every file over as eight bits, so a height map
// saved with sixteen arrives with 256 steps. Such a file is recognised by its
// header and decoded here, with stb_image (cmake/Dependencies.cmake). Every
// other PNG is Hio's.

#ifndef HDCLAUDE_HYDRA_PNG_IMAGE_H
#define HDCLAUDE_HYDRA_PNG_IMAGE_H

#include "hdclaude/gpu/scene.h"

#include "pxr/pxr.h"

#include <string>

PXR_NAMESPACE_OPEN_SCOPE

/// Whether the asset at `resolvedPath` is a PNG of sixteen bits a channel.
bool HdClaudeIsPng16(const std::string& resolvedPath);

/// Decode one into `out`, as linear sixteen-bit texels, bottom row first.
bool HdClaudeDecodePng16(const std::string& resolvedPath,
                         hdclaude::TextureImage* out, std::string* error);

PXR_NAMESPACE_CLOSE_SCOPE

#endif  // HDCLAUDE_HYDRA_PNG_IMAGE_H
