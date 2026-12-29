/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Automation: bypassCSP. The one place that answers whether the automation
// asked this document's docshell to ignore the policies the page itself
// sends while keeping the page's own HTTP and <meta> CSP active for
// page-originated scripts, styles, loads, and async eval().

#include "mozilla/dom/StealthBypassCSP.h"

#include "MainThreadUtils.h"
#include "mozilla/Assertions.h"
#include "mozilla/ClearOnShutdown.h"
#include "mozilla/RefPtr.h"
#include "mozilla/StaticPtr.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/Element.h"
#include "nsAtom.h"
#include "nsCOMPtr.h"
#include "nsError.h"
#include "nsGkAtoms.h"
#include "nsIDocShell.h"
#include "nsILoadInfo.h"
#include "nsINode.h"
#include "nsIScriptElement.h"
#include "nsIWeakReferenceUtils.h"

namespace mozilla::dom {

namespace {

constexpr size_t kMaxBypassCSPScopeDepth = 64;

struct BypassCSPScopeEntry {
  uint64_t mToken;
  const Document* mDoc;
};

struct BypassCSPScopeStack {
  BypassCSPScopeEntry mEntries[kMaxBypassCSPScopeDepth];
  size_t mDepth;
  uint64_t mNextToken;
};

thread_local BypassCSPScopeStack gBypassCSPScope = {{}, 0, 1};

StaticRefPtr<nsAtom> sBypassCSPElementAtom;

nsAtom* BypassCSPElementAtom(bool aCreate) {
  MOZ_ASSERT(NS_IsMainThread());
  if (!sBypassCSPElementAtom && aCreate) {
    sBypassCSPElementAtom = NS_Atomize("stealth_juggler_bypass_csp"_ns);
    ClearOnShutdown(&sBypassCSPElementAtom);
  }
  return sBypassCSPElementAtom;
}

bool IsImportMapScript(const nsINode* aNode) {
  if (!aNode) {
    return false;
  }
  if (nsCOMPtr<nsIScriptElement> scriptElem =
          do_QueryInterface(const_cast<nsINode*>(aNode))) {
    if (scriptElem->GetScriptIsImportMap()) {
      return true;
    }
    if (aNode->IsElement()) {
      nsAutoString typeAttr;
      if (aNode->AsElement()->GetAttr(nsGkAtoms::type, typeAttr)) {
        typeAttr.CompressWhitespace(true, true);
        if (typeAttr.LowerCaseEqualsASCII("importmap")) {
          return true;
        }
      }
    }
  }
  return false;
}

}  // namespace

bool CSP_IsBypassedFor(const Document& aDoc) {
  nsIDocShell* docShell = aDoc.GetDocShell();
  if (!docShell) {
    return false;
  }
  bool bypass = false;
  return NS_SUCCEEDED(docShell->GetBypassCSPEnabled(&bypass)) && bypass;
}

void StealthMarkBypassCSPElement(nsINode* aNode) {
  if (!aNode || !NS_IsMainThread()) {
    return;
  }
  if (IsImportMapScript(aNode)) {
    return;
  }
  if (nsAtom* atom = BypassCSPElementAtom(/*aCreate=*/true)) {
    aNode->SetProperty(atom, reinterpret_cast<void*>(1));
  }
}

bool StealthIsBypassCSPElement(const nsINode* aNode) {
  if (!aNode || !NS_IsMainThread()) {
    return false;
  }
  nsAtom* atom = BypassCSPElementAtom(/*aCreate=*/false);
  return atom && aNode->GetProperty(atom) != nullptr;
}

AutoStealthBypassCSPScope::AutoStealthBypassCSPScope(const Document* aDoc)
    : mToken(Enter(aDoc)) {}

AutoStealthBypassCSPScope::~AutoStealthBypassCSPScope() {
  Leave(mToken);
}

/* static */ uint64_t AutoStealthBypassCSPScope::Enter(const Document* aDoc) {
  if (!aDoc || gBypassCSPScope.mDepth >= kMaxBypassCSPScopeDepth) {
    return 0;
  }
  uint64_t token = gBypassCSPScope.mNextToken++;
  if (token == 0) {
    token = gBypassCSPScope.mNextToken++;
  }
  gBypassCSPScope.mEntries[gBypassCSPScope.mDepth++] = {token, aDoc};
  return token;
}

/* static */ void AutoStealthBypassCSPScope::Leave(uint64_t aToken) {
  if (aToken == 0 || gBypassCSPScope.mDepth == 0) {
    return;
  }
  for (size_t i = gBypassCSPScope.mDepth; i > 0; --i) {
    if (gBypassCSPScope.mEntries[i - 1].mToken == aToken) {
      for (size_t j = i; j < gBypassCSPScope.mDepth; ++j) {
        gBypassCSPScope.mEntries[j - 1] = gBypassCSPScope.mEntries[j];
      }
      gBypassCSPScope.mEntries[--gBypassCSPScope.mDepth] = {0, nullptr};
      return;
    }
  }
}

/* static */ bool AutoStealthBypassCSPScope::IsActiveFor(const Document* aDoc) {
  if (!aDoc || !CSP_IsBypassedFor(*aDoc)) {
    return false;
  }
  for (size_t i = gBypassCSPScope.mDepth; i > 0; --i) {
    if (gBypassCSPScope.mEntries[i - 1].mDoc == aDoc) {
      return true;
    }
  }
  return false;
}

bool StealthCSPAllowsElement(const Document* aDoc, const nsINode* aNode) {
  if (!aDoc || !aNode || !CSP_IsBypassedFor(*aDoc)) {
    return false;
  }
  if (IsImportMapScript(aNode)) {
    return false;
  }
  return StealthIsBypassCSPElement(aNode) ||
         AutoStealthBypassCSPScope::IsActiveFor(aDoc);
}

bool StealthCSPAllowsLoad(nsILoadInfo* aLoadInfo) {
  if (!aLoadInfo || !NS_IsMainThread()) {
    return false;
  }
  nsINode* loadingNode = aLoadInfo->LoadingNode();
  if (!loadingNode) {
    return false;
  }
  Document* doc = loadingNode->OwnerDoc();
  if (!doc || !CSP_IsBypassedFor(*doc)) {
    return false;
  }
  if (IsImportMapScript(loadingNode)) {
    return false;
  }
  if (StealthIsBypassCSPElement(loadingNode)) {
    return true;
  }
  if (AutoStealthBypassCSPScope::IsActiveFor(doc) &&
      loadingNode->IsElement() &&
      loadingNode->AsElement()->IsAnyOfHTMLElements(
          nsGkAtoms::script, nsGkAtoms::style, nsGkAtoms::link)) {
    StealthMarkBypassCSPElement(loadingNode);
    return true;
  }
  return false;
}

bool StealthCSPAllowsEval(nsIWeakReference* aLoadingContext) {
  if (!aLoadingContext || !NS_IsMainThread()) {
    return false;
  }
  nsCOMPtr<Document> doc = do_QueryReferent(aLoadingContext);
  return AutoStealthBypassCSPScope::IsActiveFor(doc);
}

}  // namespace mozilla::dom
