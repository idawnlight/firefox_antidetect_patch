/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_dom_StealthBypassCSP_h
#define mozilla_dom_StealthBypassCSP_h

#include <cstdint>

#include "mozilla/Attributes.h"

class nsILoadInfo;
class nsINode;
class nsIWeakReference;

namespace mozilla::dom {

class Document;

bool CSP_IsBypassedFor(const Document& aDoc);

// Tag an automation-injected element (<script>, <style>, <link>) as exempt
// from the page's CSP when the document's docshell has bypassCSPEnabled.
// Never marks importmap scripts.
void StealthMarkBypassCSPElement(nsINode* aNode);
bool StealthIsBypassCSPElement(const nsINode* aNode);

// Thread-local RAII scope active synchronously while Juggler runs
// addScriptTag, addStyleTag, or Runtime.evaluate / callFunction on a document
// whose docshell has bypassCSPEnabled == true.
class MOZ_RAII AutoStealthBypassCSPScope final {
 public:
  explicit AutoStealthBypassCSPScope(const Document* aDoc);
  ~AutoStealthBypassCSPScope();
  AutoStealthBypassCSPScope(const AutoStealthBypassCSPScope&) = delete;
  AutoStealthBypassCSPScope& operator=(const AutoStealthBypassCSPScope&) =
      delete;

  static bool IsActiveFor(const Document* aDoc);
  static uint64_t Enter(const Document* aDoc);
  static void Leave(uint64_t aToken);

 private:
  uint64_t mToken;
};

// Inline <script> / <style> CSP exemption check. Never allows importmap.
bool StealthCSPAllowsElement(const Document* aDoc, const nsINode* aNode);

// External resource load CSP exemption check (CSPService::ConsultCSP).
bool StealthCSPAllowsLoad(nsILoadInfo* aLoadInfo);

// Synchronous automation eval() CSP exemption check (nsCSPContext::GetAllowsEval).
bool StealthCSPAllowsEval(nsIWeakReference* aLoadingContext);

}  // namespace mozilla::dom

#endif  // mozilla_dom_StealthBypassCSP_h
