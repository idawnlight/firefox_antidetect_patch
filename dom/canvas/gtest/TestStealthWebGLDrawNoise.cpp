/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <cmath>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <utility>

#include "GLDefs.h"
#include "StealthWebGLDrawNoise.h"
#include "WebGLTypes.h"
#include "gtest/gtest.h"
#include "mozilla/Preferences.h"
#include "mozilla/ScopeExit.h"

namespace mozilla {

namespace {

constexpr char kSeedPref[] = "zoom.stealth.fpp.hw_seed";
constexpr char kDrawNoisePref[] = "zoom.stealth.webgl.draw_noise";

uint32_t FloatBits(float aVal) {
  uint32_t bits = 0;
  memcpy(&bits, &aVal, sizeof(bits));
  return bits;
}

}  // namespace

TEST(StealthWebGLDrawNoise, GLSL100VertexShaderWithEarlyReturnIsPerturbed)
{
  const std::string kVert100 =
      "#extension GL_OES_standard_derivatives : enable\n"
      "attribute vec4 aPos;\n"
      "uniform float uFlag;\n"
      "void main() {\n"
      "  gl_Position = aPos;\n"
      "  if (uFlag > 0.5) { return; }\n"
      "  gl_Position.x += 0.1;\n"
      "}\n";

  const std::string rewritten = StealthPerturbVertexShader(kVert100, 1234567);
  ASSERT_FALSE(rewritten.empty());
  EXPECT_EQ(rewritten.find("#extension GL_OES_standard_derivatives : enable\n"),
            0u);
  EXPECT_NE(rewritten.find("void _st_orig_main() {"), std::string::npos);
  EXPECT_NE(rewritten.find("if (uFlag > 0.5) { return; }"), std::string::npos);
  EXPECT_NE(rewritten.find("\nvoid main() {\n  _st_orig_main();\n"
                           "  gl_Position.xy += vec2("),
            std::string::npos);
  EXPECT_NE(rewritten.find(") * gl_Position.w;\n}\n"), std::string::npos);
  // GLSL ES 1.00 rejects 'f' suffix on float literals.
  const size_t vecPos = rewritten.find("vec2(");
  ASSERT_NE(vecPos, std::string::npos);
  const size_t vecEnd = rewritten.find(')', vecPos);
  ASSERT_NE(vecEnd, std::string::npos);
  const std::string vecExpr = rewritten.substr(vecPos, vecEnd - vecPos + 1);
  EXPECT_EQ(vecExpr.find('f'), std::string::npos);
}

TEST(StealthWebGLDrawNoise, GLSL300ESVertexShaderWithVoidParamAndDirectives)
{
  const std::string kVert300 =
      "#version 300 es\n"
      "#extension GL_OVR_multiview2 : require\n"
      "/* block comment mentioning void main() {} */\n"
      "in vec3 aPos;\n"
      "void /* mid */ main ( void ) {\n"
      "  // early return still gets perturbed in wrapper main\n"
      "  gl_Position = vec4(aPos, 1.0);\n"
      "  return;\n"
      "}\n";

  const std::string rewritten = StealthPerturbVertexShader(kVert300, 987654321);
  ASSERT_FALSE(rewritten.empty());
  EXPECT_EQ(rewritten.find("#version 300 es\n"), 0u);
  EXPECT_NE(rewritten.find("void /* mid */ _st_orig_main ( void ) {"),
            std::string::npos);
  EXPECT_NE(rewritten.find("/* block comment mentioning void main() {} */"),
            std::string::npos);
  EXPECT_NE(rewritten.find("\nvoid main() {\n  _st_orig_main();\n"
                           "  gl_Position.xy += vec2("),
            std::string::npos);
}

TEST(StealthWebGLDrawNoise, ForwardDeclKeptAndSwizzleWriteDetected)
{
  const std::string kVert =
      "#version 450\n"
      "void main();\n"
      "void main() {\n"
      "  gl_Position.xy = vec2(0.0, 0.0);\n"
      "  gl_Position.zw = vec2(0.0, 1.0);\n"
      "}\n";

  const std::string rewritten = StealthPerturbVertexShader(kVert, 424242);
  ASSERT_FALSE(rewritten.empty());
  EXPECT_NE(rewritten.find("void main();\n"), std::string::npos);
  EXPECT_NE(rewritten.find("void _st_orig_main() {"), std::string::npos);
}

TEST(StealthWebGLDrawNoise, NonGlPositionAndMalformedShadersAreUntouched)
{
  // Transform-feedback-only vertex shader: never writes gl_Position.
  const std::string kTransformFeedbackOnly =
      "#version 300 es\n"
      "in vec4 aIn;\n"
      "out vec4 vOut;\n"
      "void main() {\n"
      "  // gl_Position = vec4(0.0); only in a comment\n"
      "  vOut = aIn * 2.0;\n"
      "}\n";
  EXPECT_TRUE(StealthPerturbVertexShader(kTransformFeedbackOnly, 777).empty());

  // Comparison (==) is not a write to gl_Position.
  const std::string kReadOnlyGlPos =
      "void main() {\n"
      "  if (gl_Position == vec4(0.0)) { return; }\n"
      "}\n";
  EXPECT_TRUE(StealthPerturbVertexShader(kReadOnlyGlPos, 777).empty());

  // Malformed shader with unmatched brace must not be rewritten.
  const std::string kMalformed =
      "void main() {\n"
      "  gl_Position = vec4(0.0);\n";
  EXPECT_TRUE(StealthPerturbVertexShader(kMalformed, 777).empty());

  // Already rewritten shader must not be rewritten twice.
  const std::string kAlready =
      "void _st_orig_main() { gl_Position = vec4(0.0); }\n"
      "void main() { _st_orig_main(); }\n";
  EXPECT_TRUE(StealthPerturbVertexShader(kAlready, 777).empty());
}

TEST(StealthWebGLDrawNoise, HundredDistinctSeedsProduceHundredDistinctOffsets)
{
  std::set<std::pair<uint32_t, uint32_t>> seen;
  constexpr int32_t kSeeds[100] = {
      1,          2,          3,          4,          5,
      6,          7,          8,          9,          10,
      11,         12,         13,         14,         15,
      16,         17,         18,         19,         20,
      21,         22,         23,         24,         25,
      26,         27,         28,         29,         30,
      31,         32,         33,         64,         127,
      128,        255,        256,        511,        512,
      1023,       1024,       4095,       4096,       65535,
      65536,      100000,     123456,     234567,     345678,
      456789,     567890,     678901,     789012,     890123,
      901234,     1000001,    1000002,    1000003,    1000004,
      1000005,    1000006,    1000007,    1000008,    1000009,
      1000010,    16777215,   16777216,   33554432,   67108864,
      100000000,  134217728,  200000000,  268435456,  333333333,
      444444444,  536870912,  555555555,  666666666,  777777777,
      888888888,  999999999,  1073741823, 1073741824, 1200000000,
      1300000000, 1400000000, 1500000000, 1600000000, 1700000000,
      1800000000, 1900000000, 2000000000, 2100000000, 2147483640,
      2147483641, 2147483642, 2147483645, 2147483646, 2147483647};

  for (const int32_t seed : kSeeds) {
    const StealthWebGLDrawOffset off = StealthComputeWebGLDrawOffset(seed);
    // Deterministic for the same seed.
    const StealthWebGLDrawOffset repeat = StealthComputeWebGLDrawOffset(seed);
    EXPECT_EQ(FloatBits(off.dx), FloatBits(repeat.dx));
    EXPECT_EQ(FloatBits(off.dy), FloatBits(repeat.dy));
    // Non-zero and within [-1.5e-5f, +1.5e-5f].
    EXPECT_NE(off.dx, 0.0f);
    EXPECT_NE(off.dy, 0.0f);
    EXPECT_LE(std::fabs(off.dx), 1.5e-5f);
    EXPECT_LE(std::fabs(off.dy), 1.5e-5f);
    seen.emplace(FloatBits(off.dx), FloatBits(off.dy));
  }
  EXPECT_EQ(seen.size(), 100u);

  const StealthWebGLDrawOffset offZero = StealthComputeWebGLDrawOffset(0);
  EXPECT_EQ(offZero.dx, 0.0f);
  EXPECT_EQ(offZero.dy, 0.0f);
  const StealthWebGLDrawOffset offNeg = StealthComputeWebGLDrawOffset(-1);
  EXPECT_EQ(offNeg.dx, 0.0f);
  EXPECT_EQ(offNeg.dy, 0.0f);
}

TEST(StealthWebGLDrawNoise, PrefGatingAndShaderTypeAndContextGuards)
{
  auto restore = MakeScopeExit([] {
    Preferences::ClearUser(kSeedPref);
    Preferences::ClearUser(kDrawNoisePref);
  });

  const std::string kVert =
      "void main() {\n"
      "  gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
      "}\n";
  const std::string kFrag =
      "void main() {\n"
      "  gl_FragColor = vec4(1.0);\n"
      "}\n";

  // hw_seed == 0 leaves vertex shader untouched even when draw_noise == true.
  Preferences::SetInt(kSeedPref, 0);
  Preferences::SetBool(kDrawNoisePref, true);
  EXPECT_TRUE(
      StealthPerturbShaderIfEnabled(LOCAL_GL_VERTEX_SHADER, kVert, true).empty());

  // draw_noise == false leaves vertex shader untouched even when hw_seed > 0.
  Preferences::SetInt(kSeedPref, 98765);
  Preferences::SetBool(kDrawNoisePref, false);
  EXPECT_TRUE(
      StealthPerturbShaderIfEnabled(LOCAL_GL_VERTEX_SHADER, kVert, true).empty());

  // Enabled: vertex shader for content context is perturbed; fragment shader
  // and chrome/system context are untouched.
  Preferences::SetBool(kDrawNoisePref, true);
  EXPECT_FALSE(
      StealthPerturbShaderIfEnabled(LOCAL_GL_VERTEX_SHADER, kVert, true).empty());
  EXPECT_TRUE(
      StealthPerturbShaderIfEnabled(LOCAL_GL_FRAGMENT_SHADER, kFrag, true)
          .empty());
  EXPECT_TRUE(
      StealthPerturbShaderIfEnabled(LOCAL_GL_VERTEX_SHADER, kVert, false)
          .empty());

  // Internal host-less contexts (e.g. DrawTargetWebgl) never get draw noise.
  webgl::InitContextDesc desc = {};
  desc._padding = {0x53, 0x54};
  EXPECT_FALSE(StealthWebGLContextAllowsDrawNoise(nullptr, desc));
  const auto* fakeHost = reinterpret_cast<const HostWebGLContext*>(0x1);
  EXPECT_TRUE(StealthWebGLContextAllowsDrawNoise(fakeHost, desc));
  desc._padding = {0, 0};
  EXPECT_FALSE(StealthWebGLContextAllowsDrawNoise(fakeHost, desc));
}

}  // namespace mozilla
