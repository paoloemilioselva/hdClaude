/* stb_image, compiled for one thing: sixteen-bit PNG files (png_image.h).
 *
 * Static, behind two names of hdClaude's own. OpenUSD's hio carries its own
 * patched stb_image, and on Linux two sets of `stbi_` symbols in one process
 * would bind to whichever was loaded first. */

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

unsigned short* hdClaudeStbLoadPng16(const unsigned char* bytes, int size,
                                     int* width, int* height, int* channels,
                                     const char** reason)
{
    unsigned short* texels =
        stbi_load_16_from_memory(bytes, size, width, height, channels, 0);
    *reason = texels ? 0 : stbi_failure_reason();
    return texels;
}

void hdClaudeStbFree(unsigned short* texels) { stbi_image_free(texels); }
