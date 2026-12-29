/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "StealthWebGLDrawNoise.h"

#include <cmath>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <vector>

#include "ClientWebGLContext.h"
#include "double-conversion/double-to-string.h"
#include "GLContext.h"
#include "StealthDeclarationGate.h"
#include "WebGLContext.h"
#include "WebGLShader.h"
#include "WebGLShaderValidator.h"
#include "WebGLTypes.h"
#include "mozilla/StaticPrefs_zoom.h"
#include "nsIPrincipal.h"

namespace mozilla {

namespace {

constexpr uint8_t kPageContextTag0 = 0x53;  // 'S'
constexpr uint8_t kPageContextTag1 = 0x54;  // 'T'

constexpr double kMinOffsetMagnitude = 2.5e-6;
constexpr double kMaxOffsetMagnitude = 1.5e-5;

uint64_t SplitMix64(uint64_t aState) {
  aState += 0x9e3779b97f4a7c15ULL;
  aState = (aState ^ (aState >> 30)) * 0xbf58476d1ce4e5b9ULL;
  aState = (aState ^ (aState >> 27)) * 0x94d049bb133111ebULL;
  return aState ^ (aState >> 31);
}

float MapHashToOffset(uint64_t aHash) {
  const bool neg = (aHash >> 63) != 0;
  const uint32_t mantissa = static_cast<uint32_t>((aHash >> 40) & 0x7FFFFFu);
  const double unit =
      static_cast<double>(mantissa) / static_cast<double>(1u << 23);
  const double mag =
      kMinOffsetMagnitude + unit * (kMaxOffsetMagnitude - kMinOffsetMagnitude);
  return static_cast<float>(neg ? -mag : mag);
}

bool FormatGlslFloat(float aValue, std::string& aDest) {
  if (!std::isfinite(aValue)) {
    return false;
  }
  char buf[32];
  double_conversion::StringBuilder builder(buf, sizeof(buf));
  if (!double_conversion::DoubleToStringConverter::EcmaScriptConverter()
           .ToExponential(static_cast<double>(aValue), 7, &builder)) {
    return false;
  }
  const char* formatted = builder.Finalize();
  if (!formatted) {
    return false;
  }
  aDest.append(formatted);
  return true;
}

bool IsIdentStart(char aCh) {
  return (aCh >= 'A' && aCh <= 'Z') || (aCh >= 'a' && aCh <= 'z') || aCh == '_';
}

bool IsIdentChar(char aCh) {
  return IsIdentStart(aCh) || (aCh >= '0' && aCh <= '9');
}

bool IsSpace(char aCh) {
  return aCh == ' ' || aCh == '\t' || aCh == '\r' || aCh == '\n' ||
         aCh == '\f' || aCh == '\v';
}

struct Token {
  size_t start = 0;
  size_t len = 0;
  char kind = 0;  // 'I' = identifier, or punctuation char
};

class GlslScanner {
 public:
  explicit GlslScanner(std::string_view aSrc) : mSrc(aSrc) {}

  bool Next(Token& aTok) {
    SkipTrivia();
    if (mPos >= mSrc.size()) {
      return false;
    }
    const size_t start = mPos;
    const char ch = mSrc[mPos];
    if (IsIdentStart(ch)) {
      ++mPos;
      while (mPos < mSrc.size() && IsIdentChar(mSrc[mPos])) {
        ++mPos;
      }
      aTok = {start, mPos - start, 'I'};
      return true;
    }
    ++mPos;
    aTok = {start, 1, ch};
    return true;
  }

  std::string_view Text(const Token& aTok) const {
    return mSrc.substr(aTok.start, aTok.len);
  }

  bool HasUnclosedComment() const { return mUnclosedComment; }

 private:
  void SkipTrivia() {
    const size_t n = mSrc.size();
    while (mPos < n) {
      const char ch = mSrc[mPos];
      if (IsSpace(ch)) {
        if (ch == '\n') {
          mLineStart = true;
        }
        ++mPos;
        continue;
      }
      if (ch == '/' && mPos + 1 < n && mSrc[mPos + 1] == '/') {
        mPos += 2;
        while (mPos < n && mSrc[mPos] != '\n') {
          ++mPos;
        }
        continue;
      }
      if (ch == '/' && mPos + 1 < n && mSrc[mPos + 1] == '*') {
        mPos += 2;
        bool closed = false;
        while (mPos + 1 < n) {
          if (mSrc[mPos] == '\n') {
            mLineStart = true;
          }
          if (mSrc[mPos] == '*' && mSrc[mPos + 1] == '/') {
            mPos += 2;
            closed = true;
            break;
          }
          ++mPos;
        }
        if (!closed) {
          mPos = n;
          mUnclosedComment = true;
        }
        continue;
      }
      if (ch == '#' && mLineStart) {
        ++mPos;
        while (mPos < n) {
          if (mSrc[mPos] == '\\' && mPos + 1 < n) {
            if (mSrc[mPos + 1] == '\n') {
              mPos += 2;
              continue;
            }
            if (mSrc[mPos + 1] == '\r' && mPos + 2 < n &&
                mSrc[mPos + 2] == '\n') {
              mPos += 3;
              continue;
            }
          }
          if (mSrc[mPos] == '\n') {
            ++mPos;
            break;
          }
          ++mPos;
        }
        mLineStart = true;
        continue;
      }
      mLineStart = false;
      break;
    }
  }

  std::string_view mSrc;
  size_t mPos = 0;
  bool mLineStart = true;
  bool mUnclosedComment = false;
};

bool IsAssignmentAt(const Token& aTok, const Token* aNext) {
  if (aTok.kind == '=') {
    if (aNext && aNext->kind == '=' && aNext->start == aTok.start + 1) {
      return false;
    }
    return true;
  }
  if ((aTok.kind == '+' || aTok.kind == '-' || aTok.kind == '*' ||
       aTok.kind == '/') &&
      aNext && aNext->kind == '=' && aNext->start == aTok.start + 1) {
    return true;
  }
  return false;
}

}  // namespace

StealthWebGLDrawOffset StealthComputeWebGLDrawOffset(int32_t aSeed) {
  if (aSeed <= 0) {
    return {0.0f, 0.0f};
  }
  const uint64_t seedBits = static_cast<uint64_t>(static_cast<uint32_t>(aSeed));
  const uint64_t hx = SplitMix64(seedBits ^ 0x517cc1b727220a95ULL);
  const uint64_t hy = SplitMix64(hx ^ 0x9e3779b97f4a7c15ULL);
  return {MapHashToOffset(hx), MapHashToOffset(hy)};
}

std::string StealthPerturbVertexShader(const std::string& aSource,
                                       int32_t aSeed) {
  if (aSeed <= 0 || aSource.empty()) {
    return {};
  }
  if (aSource.find("_st_orig_main") != std::string::npos) {
    return {};
  }

  const std::string_view src(aSource);
  GlslScanner scanner(src);
  std::vector<Token> tokens;
  tokens.reserve(aSource.size() / 4);
  Token tok;
  while (scanner.Next(tok)) {
    tokens.push_back(tok);
  }
  if (scanner.HasUnclosedComment() || tokens.empty()) {
    return {};
  }

  bool writesGlPosition = false;
  size_t mainNameStart = std::string::npos;
  size_t mainCount = 0;
  int braceDepth = 0;

  for (size_t i = 0; i < tokens.size(); ++i) {
    const Token& cur = tokens[i];
    if (cur.kind == '{') {
      ++braceDepth;
      continue;
    }
    if (cur.kind == '}') {
      --braceDepth;
      if (braceDepth < 0) {
        return {};
      }
      continue;
    }

    if (cur.kind == 'I' && scanner.Text(cur) == "gl_Position") {
      size_t j = i + 1;
      while (j < tokens.size()) {
        if (tokens[j].kind == '.' && j + 1 < tokens.size() &&
            tokens[j + 1].kind == 'I') {
          j += 2;
          continue;
        }
        if (tokens[j].kind == '[') {
          int bracketDepth = 1;
          ++j;
          while (j < tokens.size() && bracketDepth > 0) {
            if (tokens[j].kind == '[') {
              ++bracketDepth;
            } else if (tokens[j].kind == ']') {
              --bracketDepth;
            }
            ++j;
          }
          continue;
        }
        break;
      }
      if (j < tokens.size()) {
        const Token* next = (j + 1 < tokens.size()) ? &tokens[j + 1] : nullptr;
        if (IsAssignmentAt(tokens[j], next)) {
          writesGlPosition = true;
        }
      }
      continue;
    }

    if (braceDepth == 0 && cur.kind == 'I' && scanner.Text(cur) == "void" &&
        i + 4 < tokens.size() && tokens[i + 1].kind == 'I' &&
        scanner.Text(tokens[i + 1]) == "main" && tokens[i + 2].kind == '(') {
      size_t rparen = i + 3;
      if (rparen < tokens.size() && tokens[rparen].kind == 'I' &&
          scanner.Text(tokens[rparen]) == "void") {
        ++rparen;
      }
      if (rparen + 1 < tokens.size() && tokens[rparen].kind == ')' &&
          tokens[rparen + 1].kind == '{') {
        mainNameStart = tokens[i + 1].start;
        ++mainCount;
      }
    }
  }

  if (braceDepth != 0 || !writesGlPosition || mainCount != 1 ||
      mainNameStart == std::string::npos) {
    return {};
  }

  const StealthWebGLDrawOffset offset = StealthComputeWebGLDrawOffset(aSeed);
  if (offset.dx == 0.0f && offset.dy == 0.0f) {
    return {};
  }

  std::string dxStr;
  std::string dyStr;
  if (!FormatGlslFloat(offset.dx, dxStr) ||
      !FormatGlslFloat(offset.dy, dyStr)) {
    return {};
  }

  std::string rewritten;
  rewritten.reserve(aSource.size() + 128);
  rewritten.append(aSource, 0, mainNameStart);
  rewritten.append("_st_orig_main");
  rewritten.append(aSource, mainNameStart + 4, std::string::npos);
  rewritten.append(
      "\nvoid main() {\n  _st_orig_main();\n  gl_Position.xy += vec2(");
  rewritten.append(dxStr);
  rewritten.append(", ");
  rewritten.append(dyStr);
  rewritten.append(") * gl_Position.w;\n}\n");
  return rewritten;
}

std::string StealthPerturbShaderIfEnabled(GLenum aShaderType,
                                          const std::string& aSource,
                                          bool aContextAllowsNoise) {
  if (aShaderType != LOCAL_GL_VERTEX_SHADER || !aContextAllowsNoise) {
    return {};
  }
  if (!StaticPrefs::zoom_stealth_webgl_draw_noise() ||
      !gfx::StealthEngineActive()) {
    return {};
  }
  return StealthPerturbVertexShader(aSource,
                                    StaticPrefs::zoom_stealth_fpp_hw_seed());
}

void StealthTagWebGLContextDesc(const ClientWebGLContext& aCtx,
                                webgl::InitContextDesc& aDesc) {
  nsIPrincipal* const principal = aCtx.PrincipalOrNull();
  if (principal && (principal->IsSystemPrincipal() ||
                    principal->SchemeIs("chrome") ||
                    principal->SchemeIs("resource"))) {
    aDesc._padding = {0, 0};
    return;
  }
  aDesc._padding = {kPageContextTag0, kPageContextTag1};
}

bool StealthWebGLContextAllowsDrawNoise(const HostWebGLContext* aHost,
                                        const webgl::InitContextDesc& aDesc) {
  return aHost != nullptr && aDesc._padding[0] == kPageContextTag0 &&
         aDesc._padding[1] == kPageContextTag1;
}

bool WebGLShader::StealthAllowsDrawNoise() const {
  return mContext && mContext->mStealthAllowDrawNoise;
}

void StealthWebGLShaderSource(gl::GLContext* aGL, const WebGLShader& aShader,
                              const std::array<const char*, 1>& aParts) {
  const std::string perturbed = StealthPerturbShaderIfEnabled(
      aShader.mType, aShader.CompileResults()->mObjectCode,
      aShader.StealthAllowsDrawNoise());
  if (!perturbed.empty()) {
    const char* const ptr = perturbed.c_str();
    aGL->fShaderSource(aShader.mGLName, 1, &ptr, nullptr);
    return;
  }
  aGL->fShaderSource(aShader.mGLName, aParts.size(), aParts.data(), nullptr);
}

}  // namespace mozilla
