/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_CANVAS_STEALTHWEBGLDRAWNOISE_H_
#define DOM_CANVAS_STEALTHWEBGLDRAWNOISE_H_

#include <array>
#include <cstdint>
#include <string>

#include "GLDefs.h"

namespace mozilla {

class ClientWebGLContext;
class HostWebGLContext;
class WebGLShader;

namespace gl {
class GLContext;
}  // namespace gl

namespace webgl {
struct InitContextDesc;
}  // namespace webgl

struct StealthWebGLDrawOffset {
  float dx = 0.0f;
  float dy = 0.0f;
};

// Deterministic non-zero sub-pixel clip-space offset in [-1.5e-5f, +1.5e-5f]
// derived from the full 31-bit session seed via SplitMix64. Returns {0, 0}
// when aSeed <= 0.
StealthWebGLDrawOffset StealthComputeWebGLDrawOffset(int32_t aSeed);

// Rewrites a translated GLSL vertex shader to apply the per-seed clip-space
// offset after original main() completes (preserving early returns and top-level
// #version/#extension directives). Returns an empty string when untouched
// (seed <= 0, no gl_Position write, or non-matching/malformed main()).
std::string StealthPerturbVertexShader(const std::string& aSource,
                                       int32_t aSeed);

// Pref- and shader-type-gated wrapper around StealthPerturbVertexShader.
std::string StealthPerturbShaderIfEnabled(GLenum aShaderType,
                                          const std::string& aSource,
                                          bool aContextAllowsNoise);

// Tags InitContextDesc with whether this ClientWebGLContext is owned by web
// content (not system/chrome/resource principal). Uses existing padding bytes
// to avoid modifying WebGLTypes.h.
void StealthTagWebGLContextDesc(const ClientWebGLContext& aCtx,
                                webgl::InitContextDesc& aDesc);

// Reads the content-context tag on the host WebGLContext side. Internal
// contexts without a HostWebGLContext (e.g. DrawTargetWebgl) return false.
bool StealthWebGLContextAllowsDrawNoise(const HostWebGLContext* aHost,
                                        const webgl::InitContextDesc& aDesc);

// Uploads translated GLSL to the driver, perturbing vertex shaders for content
// contexts while leaving WebGLShader::mCompileResults->mObjectCode unaltered
// for WEBGL_debug_shaders getTranslatedShaderSource().
void StealthWebGLShaderSource(gl::GLContext* aGL, const WebGLShader& aShader,
                              const std::array<const char*, 1>& aParts);

}  // namespace mozilla

#endif  // DOM_CANVAS_STEALTHWEBGLDRAWNOISE_H_
