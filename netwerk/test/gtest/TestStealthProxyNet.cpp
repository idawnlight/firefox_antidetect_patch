/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <cstring>
#include <tuple>

#include "HTTPSSVC.h"
#include "NullHttpTransaction.h"
#include "StealthProxyNet.h"
#include "TRRService.h"
#include "TimingStruct.h"
#include "gtest/gtest.h"
#include "mozilla/Maybe.h"
#include "mozilla/OriginAttributes.h"
#include "mozilla/Preferences.h"
#include "mozilla/RefPtr.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/TimeStamp.h"
#include "nsAHttpConnection.h"
#include "nsAHttpTransaction.h"
#include "nsCOMPtr.h"
#include "nsHttp.h"
#include "nsHttpConnection.h"
#include "nsHttpConnectionInfo.h"
#include "nsHttpRequestHead.h"
#include "nsHttpResponseHead.h"
#include "nsHttpTransaction.h"
#include "nsIProtocolProxyService.h"
#include "nsIProtocolHandler.h"
#include "nsIProxyInfo.h"
#include "nsIRequest.h"
#include "nsITRRSkipReason.h"
#include "nsNetCID.h"
#include "nsProxyInfo.h"
#include "nsServiceManagerUtils.h"
#include "nsString.h"
#include "nsTArray.h"

namespace mozilla::net {

struct StealthTRRServiceTestAccess {
  static void InsertEtcHostsDomain(TRRService* aService,
                                   const nsACString& aDomain) {
    MutexAutoLock lock(aService->mLock);
    aService->mEtcHostsDomains.Insert(nsCString(aDomain));
  }
  static void RemoveEtcHostsDomain(TRRService* aService,
                                   const nsACString& aDomain) {
    MutexAutoLock lock(aService->mLock);
    aService->mEtcHostsDomains.Remove(nsCString(aDomain));
  }
  static void WarmStealthDoHContext(TRRService* aService,
                                    const nsACString& aToken) {
    aService->MaybeWarmStealthDoHContext(aToken);
  }
  static bool HasWarmedContext(TRRService* aService, const nsACString& aToken) {
    return aService->mStealthWarmedContexts.Contains(nsCString(aToken));
  }
  static uint32_t WarmedContextCount(TRRService* aService) {
    return aService->mStealthWarmedContexts.Count();
  }
  static void ClearWarmedContexts(TRRService* aService) {
    aService->mStealthWarmedContexts.Clear();
  }
};

namespace {

already_AddRefed<nsProxyInfo> MakeProxy(
    const nsACString& aType, const nsACString& aHost = "proxy.test"_ns,
    int32_t aPort = 1080, const nsACString& aUser = ""_ns,
    const nsACString& aPass = ""_ns, const nsACString& aAuthHeader = ""_ns,
    const nsACString& aIsolationKey = ""_ns, uint32_t aFlags = 0) {
  nsCOMPtr<nsIProtocolProxyService> pps =
      do_GetService(NS_PROTOCOLPROXYSERVICE_CONTRACTID);
  if (!pps) {
    return nullptr;
  }
  nsCOMPtr<nsIProxyInfo> raw;
  nsresult rv = pps->NewProxyInfoWithAuth(
      aType, aHost, aPort, aUser, aPass, aAuthHeader, aIsolationKey, aFlags,
      UINT32_MAX, nullptr, getter_AddRefs(raw));
  if (NS_FAILED(rv) || !raw) {
    return nullptr;
  }
  nsCOMPtr<nsProxyInfo> pi = do_QueryInterface(raw);
  return pi.forget();
}

already_AddRefed<nsISVCBRecord> MakeTestSVCBRecord() {
  SVCB data;
  data.mSvcFieldPriority = 1;
  data.mSvcDomainName = "alt.example.test"_ns;
  data.mHasEchConfig = true;
  data.mEchConfig = "fake-ech-config-bytes"_ns;

  SvcFieldValue portField;
  portField.mValue = AsVariant(SvcParamPort{8443});
  data.mSvcFieldValue.AppendElement(portField);

  SvcFieldValue echField;
  echField.mValue = AsVariant(SvcParamEchConfig{"fake-ech-config-bytes"_ns});
  data.mSvcFieldValue.AppendElement(echField);

  auto alpn = Some(std::make_tuple("h2"_ns, SupportedAlpnRank::HTTP_2));
  RefPtr<nsISVCBRecord> rec = new SVCBRecord(data, alpn);
  return rec.forget();
}

class FakeConnectWriter final : public nsAHttpSegmentWriter {
 public:
  explicit FakeConnectWriter(nsTArray<nsCString> aChunks)
      : mChunks(std::move(aChunks)) {}

  nsresult OnWriteSegment(char* aBuf, uint32_t aCount,
                          uint32_t* aCountWritten) override {
    *aCountWritten = 0;
    if (mIndex >= mChunks.Length()) {
      return NS_BASE_STREAM_WOULD_BLOCK;
    }
    const nsCString& chunk = mChunks[mIndex];
    if (chunk.IsEmpty()) {
      ++mIndex;
      return NS_BASE_STREAM_WOULD_BLOCK;
    }
    uint32_t n = std::min<uint32_t>(aCount, chunk.Length());
    memcpy(aBuf, chunk.BeginReading(), n);
    *aCountWritten = n;
    ++mIndex;
    return NS_OK;
  }

 private:
  nsTArray<nsCString> mChunks;
  size_t mIndex = 0;
};

class FakeTunnelConnection final : public nsAHttpConnection {
 public:
  NS_DECL_ISUPPORTS_INHERITED

  bool mAllowReset = true;
  int mHeadersCalls = 0;
  uint16_t mLastStatus = 0;
  nsCString mPushedBack;

  nsresult OnHeadersAvailable(nsAHttpTransaction*, nsHttpRequestHead*,
                              nsHttpResponseHead* aResp,
                              bool* aReset) override {
    ++mHeadersCalls;
    mLastStatus = aResp ? aResp->Status() : 0;
    *aReset = mAllowReset && mLastStatus == 200;
    return NS_OK;
  }
  nsresult ResumeSend() override { return NS_OK; }
  nsresult ResumeRecv() override { return NS_OK; }
  nsresult ForceSend() override { return NS_OK; }
  nsresult ForceRecv() override { return NS_OK; }
  void CloseTransaction(nsAHttpTransaction*, nsresult) override {}
  void GetConnectionInfo(nsHttpConnectionInfo** aCI) override {
    *aCI = nullptr;
  }
  nsresult TakeTransport(nsISocketTransport**, nsIAsyncInputStream**,
                         nsIAsyncOutputStream**) override {
    return NS_ERROR_NOT_IMPLEMENTED;
  }
  WebTransportSessionBase* GetWebTransportSession(
      nsAHttpTransaction*) override {
    return nullptr;
  }
  void GetTLSSocketControl(nsITLSSocketControl** aOut) override {
    *aOut = nullptr;
  }
  bool IsPersistent() override { return true; }
  bool IsReused() override { return false; }
  void DontReuse() override {}
  nsresult PushBack(const char* aData, uint32_t aLen) override {
    mPushedBack.Append(aData, aLen);
    return NS_OK;
  }
  bool IsProxyConnectInProgress() override { return true; }
  bool LastTransactionExpectedNoContent() override { return false; }
  void SetLastTransactionExpectedNoContent(bool) override {}
  already_AddRefed<HttpConnectionBase> TakeHttpConnection() override {
    return nullptr;
  }
  already_AddRefed<HttpConnectionBase> HttpConnection() override {
    return nullptr;
  }
  nsresult GetSelfAddr(NetAddr*) override { return NS_ERROR_NOT_IMPLEMENTED; }
  nsresult GetPeerAddr(NetAddr*) override { return NS_ERROR_NOT_IMPLEMENTED; }
  bool ResolvedByTRR() override { return false; }
  nsIRequest::TRRMode EffectiveTRRMode() override {
    return nsIRequest::TRR_DEFAULT_MODE;
  }
  nsITRRSkipReason::value TRRSkipReason() override {
    return nsITRRSkipReason::TRR_UNSET;
  }
  bool GetEchConfigUsed() override { return false; }
  PRIntervalTime LastWriteTime() override { return 0; }
  HttpVersion Version() override { return HttpVersion::v1_1; }
  nsISocketTransport* Transport() override { return nullptr; }
  int64_t BytesWritten() override { return 0; }
  void SetSecurityCallbacks(nsIInterfaceRequestor*) override {}
  void CurrentBrowserIdChanged(uint64_t) override {}
  void SetTrafficCategory(HttpTrafficCategory) override {}
  void SetCloseReason(ConnectionCloseReason) override {}

 private:
  ~FakeTunnelConnection() override = default;
};

NS_IMPL_ISUPPORTS_INHERITED0(FakeTunnelConnection, nsAHttpConnection)

}  // namespace

// 1. ECH is kept on direct / "direct" proxy and cleared on socks/http/https
//    proxies while routedHost, port, and alpn are preserved.
TEST(TestStealthProxyNet, CloneAndAdoptHTTPSSVCRecordSuppressesEchBehindProxy)
{
  nsCOMPtr<nsISVCBRecord> svcb = MakeTestSVCBRecord();
  ASSERT_TRUE(svcb);

  // Direct (no proxy info): keeps ECH, routedHost, port, alpn.
  RefPtr<nsHttpConnectionInfo> directCI = new nsHttpConnectionInfo(
      "origin.example.test"_ns, 443, ""_ns, ""_ns, nullptr, OriginAttributes(),
      true);
  RefPtr<nsHttpConnectionInfo> adoptedDirect =
      directCI->CloneAndAdoptHTTPSSVCRecord(svcb);
  ASSERT_TRUE(adoptedDirect);
  EXPECT_EQ(adoptedDirect->GetEchConfig(), "fake-ech-config-bytes"_ns);
  EXPECT_EQ(adoptedDirect->GetRoutedHost(), "alt.example.test"_ns);
  EXPECT_EQ(adoptedDirect->RoutedPort(), 8443);
  EXPECT_EQ(adoptedDirect->GetNPNToken(), "h2"_ns);

  // Explicit "direct" proxy (bypass host): keeps ECH.
  RefPtr<nsProxyInfo> directProxy = MakeProxy("direct"_ns, ""_ns, -1);
  ASSERT_TRUE(directProxy);
  RefPtr<nsHttpConnectionInfo> bypassCI = new nsHttpConnectionInfo(
      "origin.example.test"_ns, 443, ""_ns, ""_ns, directProxy,
      OriginAttributes(), true);
  RefPtr<nsHttpConnectionInfo> adoptedBypass =
      bypassCI->CloneAndAdoptHTTPSSVCRecord(svcb);
  ASSERT_TRUE(adoptedBypass);
  EXPECT_EQ(adoptedBypass->GetEchConfig(), "fake-ech-config-bytes"_ns);
  EXPECT_EQ(adoptedBypass->GetRoutedHost(), "alt.example.test"_ns);
  EXPECT_EQ(adoptedBypass->RoutedPort(), 8443);
  EXPECT_EQ(adoptedBypass->GetNPNToken(), "h2"_ns);

  // Proxied ("socks", "http", "https"): clears ECH while preserving
  // routedHost, port, and alpn.
  for (const char* proxyType : {"socks", "http", "https"}) {
    RefPtr<nsProxyInfo> pi = MakeProxy(nsDependentCString(proxyType),
                                       "gw.example.test"_ns, 8080);
    ASSERT_TRUE(pi) << proxyType;
    RefPtr<nsHttpConnectionInfo> proxiedCI = new nsHttpConnectionInfo(
        "origin.example.test"_ns, 443, ""_ns, ""_ns, pi, OriginAttributes(),
        true);
    ASSERT_TRUE(proxiedCI->UsingProxy()) << proxyType;
    RefPtr<nsHttpConnectionInfo> adopted =
        proxiedCI->CloneAndAdoptHTTPSSVCRecord(svcb);
    ASSERT_TRUE(adopted) << proxyType;
    EXPECT_TRUE(adopted->GetEchConfig().IsEmpty()) << proxyType;
    EXPECT_EQ(adopted->GetRoutedHost(), "alt.example.test"_ns) << proxyType;
    EXPECT_EQ(adopted->RoutedPort(), 8443) << proxyType;
    EXPECT_EQ(adopted->GetNPNToken(), "h2"_ns) << proxyType;
  }
}

// 2. nsProxyInfo::CloneWithExtraFlags preserves all fields and adds requested
//    flags without mutating the source proxy info.
TEST(TestStealthProxyNet, ProxyInfoCloneWithExtraFlagsPreservesFieldsAndAddsFlags)
{
  RefPtr<nsProxyInfo> socks = MakeProxy(
      "socks"_ns, "socks.example.test"_ns, 1080, "alice"_ns, "s3cr3t"_ns,
      ""_ns, "cik-socks"_ns, nsIProxyInfo::CARRIES_COHERENT_UDP);
  ASSERT_TRUE(socks);

  RefPtr<nsProxyInfo> socksFallback =
      socks->CloneWithExtraFlags(nsIProxyInfo::TRANSPARENT_PROXY_RESOLVES_HOST |
                                 nsIProxyInfo::STEALTH_CONNECT_BY_NAME);
  ASSERT_TRUE(socksFallback);

  // Original is untouched.
  EXPECT_EQ(socks->Flags(),
            static_cast<uint32_t>(nsIProxyInfo::CARRIES_COHERENT_UDP));

  // Clone preserves everything and ORs the new flags.
  EXPECT_STREQ(socksFallback->Type(), "socks");
  EXPECT_EQ(socksFallback->Host(), "socks.example.test"_ns);
  EXPECT_EQ(socksFallback->Port(), 1080);
  EXPECT_EQ(socksFallback->Username(), "alice"_ns);
  EXPECT_EQ(socksFallback->Password(), "s3cr3t"_ns);
  EXPECT_EQ(socksFallback->ConnectionIsolationKey(), "cik-socks"_ns);
  EXPECT_EQ(socksFallback->Flags(),
            static_cast<uint32_t>(
                nsIProxyInfo::CARRIES_COHERENT_UDP |
                nsIProxyInfo::TRANSPARENT_PROXY_RESOLVES_HOST |
                nsIProxyInfo::STEALTH_CONNECT_BY_NAME));

  // HTTP proxy preserves ProxyAuthorizationHeader & CIK and sets
  // RESOLVE_ALWAYS_TUNNEL when ALWAYS_TUNNEL_VIA_PROXY is added.
  RefPtr<nsProxyInfo> http =
      MakeProxy("http"_ns, "http.example.test"_ns, 3128, ""_ns, ""_ns,
                "Basic YWxpY2U6cGFzcw=="_ns, "cik-http-abc"_ns, 0);
  ASSERT_TRUE(http);
  RefPtr<nsProxyInfo> httpTunnel =
      http->CloneWithExtraFlags(nsIProxyInfo::ALWAYS_TUNNEL_VIA_PROXY);
  ASSERT_TRUE(httpTunnel);
  EXPECT_EQ(httpTunnel->Host(), "http.example.test"_ns);
  EXPECT_EQ(httpTunnel->Port(), 3128);
  EXPECT_EQ(httpTunnel->ProxyAuthorizationHeader(),
            "Basic YWxpY2U6cGFzcw=="_ns);
  EXPECT_EQ(httpTunnel->ConnectionIsolationKey(), "cik-http-abc"_ns);
  EXPECT_TRUE(httpTunnel->Flags() & nsIProxyInfo::ALWAYS_TUNNEL_VIA_PROXY);
  EXPECT_TRUE(httpTunnel->ResolveFlags() &
              nsIProtocolProxyService::RESOLVE_ALWAYS_TUNNEL);
}

// 3. StealthAppendProxyCoalescingScope produces distinct keys for direct vs
//    proxy A vs proxy B vs different credentials on same host:port, and never
//    leaks plaintext passwords.
TEST(TestStealthProxyNet, ProxyCoalescingScopeIsolatesDirectAndProxiesAndAuth)
{
  OriginAttributes oa;
  RefPtr<nsHttpConnectionInfo> directCI = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, nullptr, oa, true);

  RefPtr<nsProxyInfo> piA =
      MakeProxy("socks"_ns, "gw1.example.test"_ns, 1080, "u1"_ns, "pw1"_ns);
  RefPtr<nsProxyInfo> piB =
      MakeProxy("socks"_ns, "gw2.example.test"_ns, 1080, "u1"_ns, "pw1"_ns);
  RefPtr<nsProxyInfo> piDiffUser =
      MakeProxy("socks"_ns, "gw1.example.test"_ns, 1080, "u2"_ns, "pw1"_ns);
  RefPtr<nsProxyInfo> piDiffPass =
      MakeProxy("socks"_ns, "gw1.example.test"_ns, 1080, "u1"_ns, "pw2"_ns);
  RefPtr<nsProxyInfo> piHttp1 = MakeProxy(
      "http"_ns, "gw1.example.test"_ns, 1080, ""_ns, ""_ns,
      "Basic dTE6cHcx"_ns, "cik-user1"_ns);
  RefPtr<nsProxyInfo> piHttp2 = MakeProxy(
      "http"_ns, "gw1.example.test"_ns, 1080, ""_ns, ""_ns,
      "Basic dTI6cHcy"_ns, "cik-user2"_ns);
  ASSERT_TRUE(piA && piB && piDiffUser && piDiffPass && piHttp1 && piHttp2);

  auto scopeOf = [&](nsProxyInfo* aPi) {
    RefPtr<nsHttpConnectionInfo> ci = new nsHttpConnectionInfo(
        "a.example.test"_ns, 443, ""_ns, ""_ns, aPi, oa, true);
    nsAutoCString out;
    StealthAppendProxyCoalescingScope(ci, out);
    return nsCString(out);
  };

  nsCString sDirect = scopeOf(nullptr);
  nsCString sA = scopeOf(piA);
  nsCString sB = scopeOf(piB);
  nsCString sDiffUser = scopeOf(piDiffUser);
  nsCString sDiffPass = scopeOf(piDiffPass);
  nsCString sHttp1 = scopeOf(piHttp1);
  nsCString sHttp2 = scopeOf(piHttp2);

  EXPECT_TRUE(sDirect.IsEmpty());
  EXPECT_FALSE(sA.IsEmpty());
  EXPECT_NE(sDirect, sA);
  EXPECT_NE(sA, sB);
  EXPECT_NE(sA, sDiffUser);
  EXPECT_NE(sA, sDiffPass);
  EXPECT_NE(sA, sHttp1);
  EXPECT_NE(sHttp1, sHttp2);

  // Raw passwords / auth headers must not appear in coalescing keys.
  EXPECT_EQ(sA.Find("pw1"), kNotFound);
  EXPECT_EQ(sDiffPass.Find("pw2"), kNotFound);

  // BuildOriginFrameHashKey also reflects proxy scope (no cross-proxy
  // coalescing via ORIGIN frame).
  RefPtr<nsHttpConnectionInfo> ciA = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, piA, oa, true);
  RefPtr<nsHttpConnectionInfo> ciB = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, piB, oa, true);
  CoalescingKey ofDirect = nsHttpConnectionInfo::BuildOriginFrameHashKey(
      directCI, "alt.example.test"_ns, 443);
  CoalescingKey ofA = nsHttpConnectionInfo::BuildOriginFrameHashKey(
      ciA, "alt.example.test"_ns, 443);
  CoalescingKey ofB = nsHttpConnectionInfo::BuildOriginFrameHashKey(
      ciB, "alt.example.test"_ns, 443);
  EXPECT_NE(ofDirect.mString, ofA.mString);
  EXPECT_NE(ofA.mString, ofB.mString);

  // Proxy H2 bucket keys isolate proxies and credentials.
  RefPtr<nsHttpConnectionInfo> ciHttp1 = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, piHttp1, oa, true);
  RefPtr<nsHttpConnectionInfo> ciHttp2 = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, piHttp2, oa, true);
  EXPECT_NE(StealthBuildProxyH2CoalescingKey(ciHttp1).mString,
            StealthBuildProxyH2CoalescingKey(ciHttp2).mString);

  // Same CIK with different Proxy-Authorization must still produce distinct
  // coalescing scopes and H2 bucket keys without leaking raw auth tokens.
  RefPtr<nsProxyInfo> piSameCikAuth1 = MakeProxy(
      "http"_ns, "gw1.example.test"_ns, 1080, ""_ns, ""_ns,
      "Basic dXNlcjE6cGFzczE="_ns, "cik-shared"_ns);
  RefPtr<nsProxyInfo> piSameCikAuth2 = MakeProxy(
      "http"_ns, "gw1.example.test"_ns, 1080, ""_ns, ""_ns,
      "Basic dXNlcjI6cGFzczI="_ns, "cik-shared"_ns);
  ASSERT_TRUE(piSameCikAuth1 && piSameCikAuth2);
  nsCString sSameCik1 = scopeOf(piSameCikAuth1);
  nsCString sSameCik2 = scopeOf(piSameCikAuth2);
  EXPECT_NE(sSameCik1, sSameCik2);
  EXPECT_EQ(sSameCik1.Find("dXNlcjE6cGFzczE="), kNotFound);
  EXPECT_EQ(sSameCik2.Find("dXNlcjI6cGFzczI="), kNotFound);
  RefPtr<nsHttpConnectionInfo> ciSameCik1 = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, piSameCikAuth1, oa, true);
  RefPtr<nsHttpConnectionInfo> ciSameCik2 = new nsHttpConnectionInfo(
      "a.example.test"_ns, 443, ""_ns, ""_ns, piSameCikAuth2, oa, true);
  EXPECT_NE(StealthBuildProxyH2CoalescingKey(ciSameCik1).mString,
            StealthBuildProxyH2CoalescingKey(ciSameCik2).mString);

  // Proxy H2 coalescing keys isolate private, beConservative, and tlsFlags.
  RefPtr<nsHttpConnectionInfo> ciPriv =
      ciHttp1->Mutate().SetPrivate(true).Finalize();
  RefPtr<nsHttpConnectionInfo> ciCons =
      ciHttp1->Mutate().SetBeConservative(true).Finalize();
  RefPtr<nsHttpConnectionInfo> ciTls =
      ciHttp1->Mutate().SetTlsFlags(0x00001234u).Finalize();
  nsCString kBase = StealthBuildProxyH2CoalescingKey(ciHttp1).mString;
  nsCString kPriv = StealthBuildProxyH2CoalescingKey(ciPriv).mString;
  nsCString kCons = StealthBuildProxyH2CoalescingKey(ciCons).mString;
  nsCString kTls = StealthBuildProxyH2CoalescingKey(ciTls).mString;
  EXPECT_NE(kBase, kPriv);
  EXPECT_NE(kBase, kCons);
  EXPECT_NE(kBase, kTls);
  EXPECT_NE(kPriv, kCons);
  EXPECT_NE(kPriv, kTls);
  EXPECT_NE(kCons, kTls);
}

// 4. TRRService mEtcHostsDomains is ignored when trrOnly == true (proxied
//    TRR_ONLY_MODE) and respected when trrOnly == false.
TEST(TestStealthProxyNet, EtcHostsDomainsIgnoredInTrrOnlyMode)
{
  TRRService* service = TRRService::Get();
  if (!service) {
    GTEST_SKIP() << "TRRService singleton not initialized";
  }

  const nsCString domain("stealth-etchosts-test.example"_ns);
  StealthTRRServiceTestAccess::InsertEtcHostsDomain(service, domain);
  auto cleanup = MakeScopeExit([&] {
    StealthTRRServiceTestAccess::RemoveEtcHostsDomain(service, domain);
  });

  EXPECT_FALSE(service->IsExcludedFromTRR(domain, nsIRequest::TRR_ONLY_MODE));
  EXPECT_FALSE(service->IsExcludedFromTRR(
      "sub.stealth-etchosts-test.example"_ns, nsIRequest::TRR_ONLY_MODE));
  EXPECT_TRUE(service->IsExcludedFromTRR(domain, nsIRequest::TRR_FIRST_MODE));
}

// 5. Proxied DoH fallback triggers ONLY on SOCKS5 + TRR_ONLY_MODE + DoH
//    transport failures, never on NXDOMAIN/NO_ANSWERS/RCODE_FAIL or IP literal.
TEST(TestStealthProxyNet, DohFallbackToProxyDnsRule)
{
  RefPtr<nsProxyInfo> socks = MakeProxy("socks"_ns, "gw.test"_ns, 1080);
  RefPtr<nsProxyInfo> socksTprh =
      MakeProxy("socks"_ns, "gw.test"_ns, 1080, ""_ns, ""_ns, ""_ns, ""_ns,
                nsIProxyInfo::TRANSPARENT_PROXY_RESOLVES_HOST);
  RefPtr<nsProxyInfo> http = MakeProxy("http"_ns, "gw.test"_ns, 3128);
  ASSERT_TRUE(socks && socksTprh && http);

  RefPtr<nsHttpConnectionInfo> socksCI = new nsHttpConnectionInfo(
      "example.com"_ns, 443, ""_ns, ""_ns, socks, OriginAttributes(), true);
  RefPtr<nsHttpConnectionInfo> socksTprhCI = new nsHttpConnectionInfo(
      "example.com"_ns, 443, ""_ns, ""_ns, socksTprh, OriginAttributes(), true);
  RefPtr<nsHttpConnectionInfo> httpCI = new nsHttpConnectionInfo(
      "example.com"_ns, 443, ""_ns, ""_ns, http, OriginAttributes(), true);
  RefPtr<nsHttpConnectionInfo> directCI = new nsHttpConnectionInfo(
      "example.com"_ns, 443, ""_ns, ""_ns, nullptr, OriginAttributes(), true);

  // Positive cases: DoH transport / connectivity failures under TRR_ONLY.
  for (TRRSkippedReason reason : {
           TRRSkippedReason::TRR_FAILED,
           TRRSkippedReason::TRR_TIMEOUT,
           TRRSkippedReason::TRR_CHANNEL_DNS_FAIL,
           TRRSkippedReason::TRR_SEND_FAILED,
           TRRSkippedReason::TRR_NET_REFUSED,
           TRRSkippedReason::TRR_NET_RESET,
           TRRSkippedReason::TRR_NET_TIMEOUT,
           TRRSkippedReason::TRR_NET_INTERRUPT,
           TRRSkippedReason::TRR_DID_NOT_MAKE_QUERY,
           TRRSkippedReason::TRR_NOT_CONFIRMED,
           TRRSkippedReason::TRR_NO_CONNECTIVITY,
       }) {
    EXPECT_TRUE(StealthShouldFallbackToProxyDNS(
        socksCI, false, false, false, "example.com"_ns,
        nsIRequest::TRR_ONLY_MODE, reason));
  }

  // Negative cases: authoritative DNS answers, TLS/certificate/security
  // failures, and HTTP error responses from a reachable DoH server must NOT.
  for (TRRSkippedReason reason : {
           TRRSkippedReason::TRR_NXDOMAIN,
           TRRSkippedReason::TRR_NO_ANSWERS,
           TRRSkippedReason::TRR_RCODE_FAIL,
           TRRSkippedReason::TRR_UNKNOWN_CHANNEL_FAILURE,
           TRRSkippedReason::TRR_NET_INADEQ_SEQURITY,
           TRRSkippedReason::TRR_SERVER_RESPONSE_ERR,
           TRRSkippedReason::TRR_OK,
       }) {
    EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
        socksCI, false, false, false, "example.com"_ns,
        nsIRequest::TRR_ONLY_MODE, reason));
  }

  // Negative cases: non-SOCKS, direct, already TPRH, HTTP/3, already retried,
  // IP literal, or non-TRR_ONLY mode.
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      httpCI, false, false, false, "example.com"_ns, nsIRequest::TRR_ONLY_MODE,
      TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      directCI, false, false, false, "example.com"_ns,
      nsIRequest::TRR_ONLY_MODE, TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      socksTprhCI, false, false, false, "example.com"_ns,
      nsIRequest::TRR_ONLY_MODE, TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      socksCI, true, false, false, "example.com"_ns, nsIRequest::TRR_ONLY_MODE,
      TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      socksCI, false, true, false, "example.com"_ns, nsIRequest::TRR_ONLY_MODE,
      TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      socksCI, false, false, true, "example.com"_ns, nsIRequest::TRR_ONLY_MODE,
      TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      socksCI, false, false, false, "192.0.2.1"_ns, nsIRequest::TRR_ONLY_MODE,
      TRRSkippedReason::TRR_TIMEOUT));
  EXPECT_FALSE(StealthShouldFallbackToProxyDNS(
      socksCI, false, false, false, "example.com"_ns,
      nsIRequest::TRR_FIRST_MODE, TRRSkippedReason::TRR_TIMEOUT));
}

// 6. MakeConnectString falls back to ProxyInfo::ProxyAuthorizationHeader and
//    uses RoutedHost/RoutedPort when present.
TEST(TestStealthProxyNet, MakeConnectStringUsesProxyAuthAndRoutedHost)
{
  nsCOMPtr<nsIProtocolHandler> httpHandler =
      do_GetService(NS_NETWORK_PROTOCOL_CONTRACTID_PREFIX "http");
  ASSERT_TRUE(httpHandler);

  RefPtr<nsProxyInfo> httpProxy =
      MakeProxy("http"_ns, "gw.test"_ns, 3128, ""_ns, ""_ns,
                "Basic dXNlcjpwYXNz"_ns, "cik-1"_ns);
  ASSERT_TRUE(httpProxy);

  RefPtr<nsHttpConnectionInfo> routedCI = new nsHttpConnectionInfo(
      "origin.example.test"_ns, 443, "h2"_ns, ""_ns, httpProxy,
      OriginAttributes(), "routed.example.test"_ns, 8443, false);
  RefPtr<NullHttpTransaction> trans =
      new NullHttpTransaction(routedCI, nullptr, 0, false);

  nsHttpRequestHead req;
  nsAutoCString connectStr;
  ASSERT_EQ(nsHttpConnection::MakeConnectString(trans, &req, connectStr, false),
            NS_OK);

  EXPECT_NE(connectStr.Find("CONNECT routed.example.test:8443 "), kNotFound);
  EXPECT_NE(connectStr.Find("Host: routed.example.test:8443\r\n"), kNotFound);
  EXPECT_NE(connectStr.Find("Proxy-Authorization: Basic dXNlcjpwYXNz\r\n"),
            kNotFound);
}

// 7. StealthDriveSpeculativeConnectResponse buffers chunked CONNECT headers,
//    invokes OnHeadersAvailable on strict 200 without trailing bytes, and fails
//    closed on non-200, malformed/HTTP-0.9/empty status lines, or trailing data.
TEST(TestStealthProxyNet, SpeculativeConnectResponseParser)
{
  RefPtr<nsHttpConnectionInfo> ci = new nsHttpConnectionInfo(
      "origin.example.test"_ns, 443, ""_ns, ""_ns, nullptr, OriginAttributes(),
      true);
  RefPtr<NullHttpTransaction> trans =
      new NullHttpTransaction(ci, nullptr, 0, false);

  // Split clean 200 response across chunks without trailing bytes.
  RefPtr<FakeTunnelConnection> conn = new FakeTunnelConnection();
  nsTArray<nsCString> chunks;
  chunks.AppendElement("HTTP/1.1 200 Connection "_ns);
  chunks.AppendElement("Established\r\nProxy-Agent: test\r\n"_ns);
  chunks.AppendElement("\r\n"_ns);
  FakeConnectWriter writer(std::move(chunks));

  nsCString buf;
  uint32_t written = 0;
  EXPECT_EQ(StealthDriveSpeculativeConnectResponse(trans, conn, &writer, 1024,
                                                   &written, buf),
            NS_OK);
  EXPECT_EQ(conn->mHeadersCalls, 0);
  EXPECT_EQ(StealthDriveSpeculativeConnectResponse(trans, conn, &writer, 1024,
                                                   &written, buf),
            NS_OK);
  EXPECT_EQ(conn->mHeadersCalls, 0);
  EXPECT_EQ(StealthDriveSpeculativeConnectResponse(trans, conn, &writer, 1024,
                                                   &written, buf),
            NS_BASE_STREAM_WOULD_BLOCK);
  EXPECT_EQ(conn->mHeadersCalls, 1);
  EXPECT_EQ(conn->mLastStatus, 200u);
  EXPECT_TRUE(conn->mPushedBack.IsEmpty());
  EXPECT_TRUE(buf.IsEmpty());

  // Non-200, malformed, HTTP/0.9, empty, and 200+trailing-bytes responses must
  // all fail closed with NS_ERROR_PROXY_CONNECTION_REFUSED without activating.
  const char* kFailCases[] = {
      "HTTP/1.1 407 Proxy Auth Required\r\n\r\n",
      "HTTP/1.1 403 Forbidden\r\n\r\n",
      "HTTP/1.1 BAD\r\n\r\n",
      "HTTP/1.1\r\n\r\n",
      "ERROR\r\n\r\n",
      "\r\n\r\n",
      "HTTP/1.1 200 Connection Established\r\n\r\nEXTRA",
  };
  for (const char* rawResp : kFailCases) {
    RefPtr<FakeTunnelConnection> failConn = new FakeTunnelConnection();
    nsTArray<nsCString> failChunks;
    failChunks.AppendElement(nsCString(rawResp));
    FakeConnectWriter failWriter(std::move(failChunks));
    nsCString failBuf;
    EXPECT_EQ(StealthDriveSpeculativeConnectResponse(
                  trans, failConn, &failWriter, 1024, &written, failBuf),
              NS_ERROR_PROXY_CONNECTION_REFUSED)
        << rawResp;
    EXPECT_EQ(failConn->mHeadersCalls, 0) << rawResp;
    EXPECT_TRUE(failConn->mPushedBack.IsEmpty()) << rawResp;
    EXPECT_TRUE(failBuf.IsEmpty()) << rawResp;
  }
}

// 8. nsHttpTransaction::BootstrapTimings preserves origin DoH DNS timings when
//    using an HTTP/HTTPS proxy.
TEST(TestStealthProxyNet, BootstrapTimingsPreservesOriginDoHDnsBehindHttpProxy)
{
  RefPtr<nsProxyInfo> httpProxy = MakeProxy("http"_ns, "127.0.0.1"_ns, 3128);
  ASSERT_TRUE(httpProxy);
  RefPtr<nsHttpConnectionInfo> ci = new nsHttpConnectionInfo(
      "origin.example.test"_ns, 443, ""_ns, ""_ns, httpProxy,
      OriginAttributes(), true);

  RefPtr<nsHttpTransaction> trans = new nsHttpTransaction();
  trans->UpdateConnectionInfo(ci);

  TimeStamp t0 = TimeStamp::Now();
  TimeStamp t1 = t0 + TimeDuration::FromMilliseconds(25);
  TimeStamp t2 = t0 + TimeDuration::FromMilliseconds(40);
  TimeStamp t3 = t0 + TimeDuration::FromMilliseconds(60);

  trans->SetDomainLookupStart(t0, true);
  trans->SetDomainLookupEnd(t1, false);

  // Proxy socket had null DNS timings (IP literal proxy): must not overwrite.
  TimingStruct proxySocketTimes;
  proxySocketTimes.connectStart = t2;
  proxySocketTimes.tcpConnectEnd = t3;
  proxySocketTimes.connectEnd = t3;

  trans->BootstrapTimings(proxySocketTimes);
  TimingStruct got = trans->Timings();
  EXPECT_EQ(got.domainLookupStart, t0);
  EXPECT_EQ(got.domainLookupEnd, t1);
  EXPECT_EQ(got.connectStart, t2);
  EXPECT_EQ(got.connectEnd, t3);
}

// 9. MaybeWarmStealthDoHContext never warms "*", "0" (default context),
//    malformed tokens, or contexts without a proxy.
TEST(TestStealthProxyNet, WarmStealthDoHContextSkipsDefaultAndUnproxiedContexts)
{
  TRRService* service = TRRService::Get();
  ASSERT_TRUE(service);

  const bool hadContexts =
      Preferences::HasUserValue("network.trr.stealth.contexts");
  nsAutoCString prevContexts;
  if (hadContexts) {
    Preferences::GetCString("network.trr.stealth.contexts", prevContexts);
  }
  const bool hadUri = Preferences::HasUserValue("network.trr.uri");
  nsAutoCString prevUri;
  if (hadUri) {
    Preferences::GetCString("network.trr.uri", prevUri);
  }

  auto restore = MakeScopeExit([&]() {
    StealthTRRServiceTestAccess::ClearWarmedContexts(service);
    if (hadContexts) {
      Preferences::SetCString("network.trr.stealth.contexts", prevContexts);
    } else {
      Preferences::ClearUser("network.trr.stealth.contexts");
    }
    if (hadUri) {
      Preferences::SetCString("network.trr.uri", prevUri);
    } else {
      Preferences::ClearUser("network.trr.uri");
    }
  });

  StealthTRRServiceTestAccess::ClearWarmedContexts(service);
  ASSERT_EQ(Preferences::SetCString("network.trr.uri",
                                    "https://doh.invalid/dns-query"_ns),
            NS_OK);
  ASSERT_EQ(Preferences::SetCString("network.trr.stealth.contexts", "*"_ns),
            NS_OK);
  for (const auto& rejected : {"*"_ns, "0"_ns, ""_ns, "06"_ns, "abc"_ns}) {
    StealthTRRServiceTestAccess::WarmStealthDoHContext(service, rejected);
  }
  EXPECT_EQ(StealthTRRServiceTestAccess::WarmedContextCount(service), 0u);

  ASSERT_EQ(Preferences::SetCString("network.trr.stealth.contexts", "2"_ns),
            NS_OK);
  StealthTRRServiceTestAccess::WarmStealthDoHContext(service, "7"_ns);
  EXPECT_FALSE(StealthTRRServiceTestAccess::HasWarmedContext(service, "7"_ns));
}

}  // namespace mozilla::net
