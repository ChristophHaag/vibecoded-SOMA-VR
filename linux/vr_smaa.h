#pragma once

#include <GL/gl.h>

namespace vrsmaa {

// Run 3-pass SMAA 1x HIGH (sharing source/smaa_shader_iu.inc + third_party/smaa/Textures)
// on the resolved eye texture `srcTex` and write the antialiased result back into `dstFbo` (w x h).
// Returns true if SMAA was applied cleanly; leaves `dstFbo` untouched on failure.
bool Process(GLuint srcTex, GLuint dstFbo, int w, int h, void (*logFn)(const char*, ...));

} // namespace vrsmaa
