/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "gtest/gtest.h"
#include "mozilla/BasePrincipal.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/LoadInfo.h"
#include "mozilla/OriginAttributes.h"
#include "mozilla/dom/BrowsingContext.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/Element.h"
#include "mozilla/dom/PolicyContainer.h"
#include "mozilla/dom/StealthBypassCSP.h"
#include "mozilla/dom/nsCSPContext.h"
#include "mozilla/dom/nsCSPUtils.h"
#include "nsCOMPtr.h"
#include "nsDocShell.h"
#include "nsIContentPolicy.h"
#include "nsIContentSecurityPolicy.h"
#include "nsILoadInfo.h"
#include "nsIURI.h"
#include "nsNetUtil.h"
#include "nsString.h"

namespace mozilla::dom {

namespace {

struct DocFixture {
  RefPtr<BrowsingContext> mBC;
  RefPtr<nsDocShell> mDocShell;
  nsCOMPtr<Document> mDoc;
  RefPtr<BasePrincipal> mPrincipal;
  nsCOMPtr<nsIURI> mURI;

  explicit DocFixture(bool aBypassCSP) {
    MOZ_ALWAYS_SUCCEEDS(NS_NewURI(getter_AddRefs(mURI), "https://example.com/"_ns));
    mPrincipal =
        BasePrincipal::CreateContentPrincipal(mURI, OriginAttributes());
    MOZ_RELEASE_ASSERT(mPrincipal);

    mBC = BrowsingContext::CreateIndependent(BrowsingContext::Type::Content,
                                             true);
    MOZ_RELEASE_ASSERT(mBC);
    mDocShell = nsDocShell::Create(mBC);
    MOZ_RELEASE_ASSERT(mDocShell);
    MOZ_ALWAYS_SUCCEEDS(mDocShell->SetBypassCSPEnabled(aBypassCSP));

    MOZ_ALWAYS_SUCCEEDS(NS_NewDOMDocument(
        getter_AddRefs(mDoc), u""_ns, u""_ns, nullptr, mURI, mURI, mPrincipal,
        LoadedAsData::No, nullptr, DocumentFlavor::HTML));
    MOZ_RELEASE_ASSERT(mDoc);
    mDoc->SetContainer(mDocShell);
  }

  ~DocFixture() {
    if (mDoc) {
      mDoc->SetContainer(nullptr);
    }
  }

  already_AddRefed<Element> CreateElement(const nsAString& aTag) {
    RefPtr<nsAtom> atom = NS_Atomize(aTag);
    RefPtr<Element> el = mDoc->CreateHTMLElement(atom);
    MOZ_RELEASE_ASSERT(el);
    return el.forget();
  }
};

}  // namespace

TEST(StealthBypassCSP, BypassOffRefusesMarkedElementsAndScope)
{
  DocFixture f(false);
  EXPECT_FALSE(CSP_IsBypassedFor(*f.mDoc));

  RefPtr<Element> script = f.CreateElement(u"script"_ns);
  StealthMarkBypassCSPElement(script);
  EXPECT_TRUE(StealthIsBypassCSPElement(script));
  EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, script));

  {
    AutoStealthBypassCSPScope scope(f.mDoc);
    EXPECT_FALSE(AutoStealthBypassCSPScope::IsActiveFor(f.mDoc));
    EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, script));
  }
}

TEST(StealthBypassCSP, MarkedScriptAndStyleExemptWhilePageElementsAndImportMapBlocked)
{
  DocFixture f(true);
  EXPECT_TRUE(CSP_IsBypassedFor(*f.mDoc));

  RefPtr<Element> pageScript = f.CreateElement(u"script"_ns);
  RefPtr<Element> pageStyle = f.CreateElement(u"style"_ns);
  EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, pageScript));
  EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, pageStyle));

  RefPtr<Element> autoScript = f.CreateElement(u"script"_ns);
  RefPtr<Element> autoStyle = f.CreateElement(u"style"_ns);
  StealthMarkBypassCSPElement(autoScript);
  StealthMarkBypassCSPElement(autoStyle);
  EXPECT_TRUE(StealthCSPAllowsElement(f.mDoc, autoScript));
  EXPECT_TRUE(StealthCSPAllowsElement(f.mDoc, autoStyle));

  // importmap is NEVER exempted, whether type is set before or after marking,
  // and even while AutoStealthBypassCSPScope is active.
  RefPtr<Element> importMapBefore = f.CreateElement(u"script"_ns);
  IgnoredErrorResult rv;
  importMapBefore->SetAttribute(u"type"_ns, u"importmap"_ns, rv);
  StealthMarkBypassCSPElement(importMapBefore);
  EXPECT_FALSE(StealthIsBypassCSPElement(importMapBefore));
  EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, importMapBefore));

  RefPtr<Element> importMapAfter = f.CreateElement(u"script"_ns);
  StealthMarkBypassCSPElement(importMapAfter);
  importMapAfter->SetAttribute(u"type"_ns, u"importmap"_ns, rv);
  EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, importMapAfter));

  {
    AutoStealthBypassCSPScope scope(f.mDoc);
    EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, importMapBefore));
    EXPECT_FALSE(StealthCSPAllowsElement(f.mDoc, importMapAfter));
  }
}

TEST(StealthBypassCSP, ExternalLoadExemptsTaggedNodeOnlyAndKeepsDocumentFetchSubjectToCSP)
{
  DocFixture f(true);

  RefPtr<Element> pageScript = f.CreateElement(u"script"_ns);
  RefPtr<Element> autoLink = f.CreateElement(u"link"_ns);
  StealthMarkBypassCSPElement(autoLink);

  auto pageLoad = net::LoadInfo::Create(
      f.mPrincipal, f.mPrincipal, pageScript,
      nsILoadInfo::SEC_ALLOW_CROSS_ORIGIN_SEC_CONTEXT_IS_NULL,
      nsIContentPolicy::TYPE_SCRIPT);
  ASSERT_TRUE(pageLoad.isOk());
  nsCOMPtr<nsILoadInfo> pageInfo = pageLoad.unwrap();
  EXPECT_FALSE(StealthCSPAllowsLoad(pageInfo));

  auto autoLoad = net::LoadInfo::Create(
      f.mPrincipal, f.mPrincipal, autoLink,
      nsILoadInfo::SEC_ALLOW_CROSS_ORIGIN_SEC_CONTEXT_IS_NULL,
      nsIContentPolicy::TYPE_STYLESHEET);
  ASSERT_TRUE(autoLoad.isOk());
  nsCOMPtr<nsILoadInfo> autoInfo = autoLoad.unwrap();
  EXPECT_TRUE(StealthCSPAllowsLoad(autoInfo));

  // Document-scoped fetch() inside synchronous scope is NOT exempted.
  auto fetchLoad = net::LoadInfo::Create(
      f.mPrincipal, f.mPrincipal, f.mDoc,
      nsILoadInfo::SEC_ALLOW_CROSS_ORIGIN_SEC_CONTEXT_IS_NULL,
      nsIContentPolicy::TYPE_FETCH);
  ASSERT_TRUE(fetchLoad.isOk());
  nsCOMPtr<nsILoadInfo> fetchInfo = fetchLoad.unwrap();
  {
    AutoStealthBypassCSPScope scope(f.mDoc);
    EXPECT_FALSE(StealthCSPAllowsLoad(fetchInfo));
  }
}

TEST(StealthBypassCSP, EvalScopeIsDocumentScopedAndSynchronousAndMetaCSPAttaches)
{
  DocFixture f1(true);
  DocFixture f2(true);

  RefPtr<PolicyContainer> container = new PolicyContainer();
  RefPtr<nsCSPContext> csp = new nsCSPContext();
  ASSERT_EQ(csp->SetRequestContextWithDocument(f1.mDoc), NS_OK);
  container->SetCSP(csp);
  f1.mDoc->SetPolicyContainer(container);

  // Meta CSP must STILL attach even when bypassCSPEnabled == true.
  CSP_ApplyMetaCSPToDoc(*f1.mDoc, u"script-src 'self'"_ns);
  uint32_t policyCount = 0;
  ASSERT_EQ(csp->GetPolicyCount(&policyCount), NS_OK);
  EXPECT_EQ(policyCount, 1u);

  bool shouldReport = false;
  bool allowsEval = true;

  // Outside automation scope: page CSP blocks eval and reports violation.
  ASSERT_EQ(csp->GetAllowsEval(&shouldReport, &allowsEval), NS_OK);
  EXPECT_FALSE(allowsEval);
  EXPECT_TRUE(shouldReport);

  // Scope on a different document does NOT allow eval on f1.
  {
    AutoStealthBypassCSPScope otherScope(f2.mDoc);
    ASSERT_EQ(csp->GetAllowsEval(&shouldReport, &allowsEval), NS_OK);
    EXPECT_FALSE(allowsEval);
    EXPECT_TRUE(shouldReport);
  }

  // Synchronous automation scope on f1 allows eval without violation report.
  {
    AutoStealthBypassCSPScope outerScope(f1.mDoc);
    {
      AutoStealthBypassCSPScope innerScope(f1.mDoc);
      ASSERT_EQ(csp->GetAllowsEval(&shouldReport, &allowsEval), NS_OK);
      EXPECT_TRUE(allowsEval);
      EXPECT_FALSE(shouldReport);
    }
    // Still active until outerScope exits.
    ASSERT_EQ(csp->GetAllowsEval(&shouldReport, &allowsEval), NS_OK);
    EXPECT_TRUE(allowsEval);
    EXPECT_FALSE(shouldReport);
  }

  // After scope exits (e.g. async setTimeout / onclick): blocked again.
  ASSERT_EQ(csp->GetAllowsEval(&shouldReport, &allowsEval), NS_OK);
  EXPECT_FALSE(allowsEval);
  EXPECT_TRUE(shouldReport);
}

TEST(StealthBypassCSP, TokenScopeLeaveZeroPreservesEnclosingAndDocSwitchCleansOriginal)
{
  DocFixture f1(true);
  DocFixture f2(true);

  // (a) Enter(nullptr) returns 0, and Leave(0) must NOT pop an enclosing scope.
  uint64_t outerToken = AutoStealthBypassCSPScope::Enter(f1.mDoc);
  ASSERT_NE(outerToken, 0u);
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));

  uint64_t nullToken = AutoStealthBypassCSPScope::Enter(nullptr);
  EXPECT_EQ(nullToken, 0u);
  AutoStealthBypassCSPScope::Leave(nullToken);
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));

  // (b) Document switch (e.g. synchronous navigation / document.open()):
  // leaving outerToken pops ONLY original f1.mDoc without leaking it and
  // without disturbing f2.mDoc.
  uint64_t doc2Token = AutoStealthBypassCSPScope::Enter(f2.mDoc);
  ASSERT_NE(doc2Token, 0u);
  ASSERT_NE(doc2Token, outerToken);
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f2.mDoc));

  AutoStealthBypassCSPScope::Leave(outerToken);
  EXPECT_FALSE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f2.mDoc));

  // Double-leave of an already-removed token is a safe no-op.
  AutoStealthBypassCSPScope::Leave(outerToken);
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f2.mDoc));

  AutoStealthBypassCSPScope::Leave(doc2Token);
  EXPECT_FALSE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));
  EXPECT_FALSE(AutoStealthBypassCSPScope::IsActiveFor(f2.mDoc));

  // (c) Overflow beyond kMaxBypassCSPScopeDepth (64) returns 0, and Leave(0)
  // preserves all 64 active scopes.
  uint64_t tokens[64];
  for (size_t i = 0; i < 64; ++i) {
    tokens[i] = AutoStealthBypassCSPScope::Enter(f1.mDoc);
    ASSERT_NE(tokens[i], 0u);
  }
  uint64_t overflowToken = AutoStealthBypassCSPScope::Enter(f2.mDoc);
  EXPECT_EQ(overflowToken, 0u);
  EXPECT_FALSE(AutoStealthBypassCSPScope::IsActiveFor(f2.mDoc));
  AutoStealthBypassCSPScope::Leave(overflowToken);
  EXPECT_TRUE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));
  for (size_t i = 64; i > 0; --i) {
    AutoStealthBypassCSPScope::Leave(tokens[i - 1]);
  }
  EXPECT_FALSE(AutoStealthBypassCSPScope::IsActiveFor(f1.mDoc));
}

}  // namespace mozilla::dom
