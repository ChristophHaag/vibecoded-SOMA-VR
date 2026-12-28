#pragma once

#include <GL/gl.h>

namespace vrmirror {

// Draw binocular projection-aligned combined desktop mirror (sharing
// source/desktop_combine_core_hq.inc) into the currently bound FBO 0.
// boundsL / boundsR are {tanLeft, tanDown, tanRight, tanUp} for each eye.
// Returns true if the combined draw succeeded (false -> caller may fall back to left-eye blit).
bool DrawCombined(GLuint texL, GLuint texR,
                  const float boundsL[4], const float boundsR[4],
                  int dstW, int dstH,
                  void (*logFn)(const char*, ...));

} // namespace vrmirror
