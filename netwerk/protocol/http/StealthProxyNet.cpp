/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "StealthProxyNet.h"

#include <algorithm>
#include <cstring>

#include "ConnectionEntry.h"
#include "HttpConnectionBase.h"
#include "mozilla/HashFunctions.h"
#include "mozilla/StaticPrefs_network.h"
#include "mozilla/TimeStamp.h"
#include "mozilla/net/DNS.h"
#include "mozilla/net/StealthTRRContext.h"
#include "nsAHttpConnection.h"
#include "nsAHttpTransaction.h"
#include "nsComponentManagerUtils.h"
#include "nsHttpConnectionInfo.h"
#include "nsHttpConnectionMgr.h"
#include "nsHttpHandler.h"
#include "nsHttpRequestHead.h"
#include "nsHttpResponseHead.h"
#include "nsHttpTransaction.h"
#include "nsICryptoHash.h"
#include "nsIDNSRecord.h"
#include "nsIEventTarget.h"
#include "nsIProxyInfo.h"
#include "nsISocketTransport.h"
#include "nsNetCID.h"
#include "nsPrintfCString.h"
#include "nsProxyInfo.h"
#include "nsSocketTransportService2.h"
#include "nsString.h"
#include "nsThreadUtils.h"

namespace mozilla::net {

namespace {

static constexpr size_t kMaxConnectResponseBytes = 65536;

void AppendSHA256Hex(const char* aData, size_t aLen, nsACString& aOut) {
  nsresult rv = NS_ERROR_FAILURE;
  nsCOMPtr<nsICryptoHash> hasher =
      do_CreateInstance(NS_CRYPTO_HASH_CONTRACTID, &rv);
  if (NS_SUCCEEDED(rv) && hasher &&
      NS_SUCCEEDED(hasher->Init(nsICryptoHash::SHA256)) &&
      NS_SUCCEEDED(hasher->Update(reinterpret_cast<const uint8_t*>(aData),
                                  static_cast<uint32_t>(aLen)))) {
    nsAutoCString digest;
    if (NS_SUCCEEDED(hasher->Finish(false, digest))) {
      static constexpr char kHex[] = "0123456789abcdef";
      for (uint32_t i = 0; i < digest.Length(); ++i) {
        unsigned char c = static_cast<unsigned char>(digest[i]);
        aOut.Append(kHex[(c >> 4) & 0x0f]);
        aOut.Append(kHex[c & 0x0f]);
      }
      return;
    }
  }
  aOut.Append(nsPrintfCString("%08x", HashBytes(aData, aLen)));
}

bool IsZeroAddr(const NetAddr& aAddr) {
  return (aAddr.raw.family == AF_INET && aAddr.inet.ip == 0) ||
         (aAddr.raw.family == AF_INET6 && aAddr.inet6.ip.u64[0] == 0 &&
          aAddr.inet6.ip.u64[1] == 0);
}

NetAddr NormalizeAddrForCoalescing(NetAddr aAddr) {
  if (aAddr.raw.family == AF_INET) {
    aAddr.inet.port = 0;
  } else if (aAddr.raw.family == AF_INET6) {
    aAddr.inet6.port = 0;
  }
  return aAddr;
}

}  // namespace

struct StealthProxyNetAccess {
  static already_AddRefed<ConnectionEntry> FindConnectionEntry(
      nsHttpConnectionMgr* aMgr, const nsHttpConnectionInfo* aConnInfo) {
    return aMgr ? aMgr->FindConnectionEntry(aConnInfo) : nullptr;
  }
};

bool StealthShouldFallbackToProxyDNS(const nsHttpConnectionInfo* aConnInfo,
                                     bool aProxyTransparentResolvesHost,
                                     bool aIsHttp3, bool aAlreadyFallback,
                                     const nsACString& aHost,
                                     nsIRequest::TRRMode aEffectiveTRRMode,
                                     nsITRRSkipReason::value aSkipReason) {
  if (aAlreadyFallback || aIsHttp3 || aProxyTransparentResolvesHost ||
      !aConnInfo) {
    return false;
  }
  nsProxyInfo* pi = aConnInfo->ProxyInfo();
  if (!pi || !pi->IsSOCKS() ||
      (pi->Flags() & nsIProxyInfo::TRANSPARENT_PROXY_RESOLVES_HOST)) {
    return false;
  }
  if (aEffectiveTRRMode != nsIRequest::TRR_ONLY_MODE) {
    return false;
  }
  // Never downgrade TLS certificate/security failures or HTTP responses from a
  // reachable DoH server into proxy-side hostname CONNECT.
  const bool dohTransportFailure =
      aSkipReason == TRRSkippedReason::TRR_FAILED ||
      aSkipReason == TRRSkippedReason::TRR_TIMEOUT ||
      aSkipReason == TRRSkippedReason::TRR_CHANNEL_DNS_FAIL ||
      aSkipReason == TRRSkippedReason::TRR_SEND_FAILED ||
      aSkipReason == TRRSkippedReason::TRR_NET_RESET ||
      aSkipReason == TRRSkippedReason::TRR_NET_TIMEOUT ||
      aSkipReason == TRRSkippedReason::TRR_NET_REFUSED ||
      aSkipReason == TRRSkippedReason::TRR_NET_INTERRUPT ||
      aSkipReason == TRRSkippedReason::TRR_DID_NOT_MAKE_QUERY ||
      aSkipReason == TRRSkippedReason::TRR_NOT_CONFIRMED ||
      aSkipReason == TRRSkippedReason::TRR_NO_CONNECTIVITY;
  if (!dohTransportFailure) {
    return false;
  }
  return !HostIsIPLiteral(aHost);
}

bool StealthAllowConnectHTTPSRR(const nsHttpConnectionInfo* aConnInfo,
                                nsILoadInfo* aLoadInfo) {
  return aConnInfo && aConnInfo->UsingConnect() && aConnInfo->EndToEndSSL() &&
         StealthProxyIsMandatory(false, aLoadInfo);
}

bool StealthAllowProxyHTTPSRRUpgrade(nsIProxyInfo* aProxyInfo,
                                     nsILoadInfo* aLoadInfo) {
  if (!aProxyInfo || !StealthProxyIsMandatory(false, aLoadInfo)) {
    return false;
  }
  nsCOMPtr<nsProxyInfo> pi = do_QueryInterface(aProxyInfo);
  return pi && (pi->IsHTTP() || pi->IsHTTPS());
}

nsresult StealthDriveSpeculativeConnectResponse(
    nsAHttpTransaction* aTrans, nsAHttpConnection* aConnection,
    nsAHttpSegmentWriter* aWriter, uint32_t aCount, uint32_t* aCountWritten,
    nsCString& aResponseBuf) {
  *aCountWritten = 0;
  if (!aTrans || !aConnection || !aWriter) {
    return NS_ERROR_UNEXPECTED;
  }

  char buf[4096];
  uint32_t toRead = std::min<uint32_t>(aCount, sizeof(buf));
  if (toRead == 0) {
    return NS_OK;
  }

  uint32_t n = 0;
  nsresult rv = aWriter->OnWriteSegment(buf, toRead, &n);
  if (rv == NS_BASE_STREAM_WOULD_BLOCK) {
    // Let nsHttpConnection::OnSocketReadable see mSocketInCondition ==
    // NS_BASE_STREAM_WOULD_BLOCK and re-arm ResumeRecv().
    return NS_OK;
  }
  if (NS_FAILED(rv) || n == 0) {
    aResponseBuf.Truncate();
    return rv == NS_BASE_STREAM_CLOSED || n == 0
               ? NS_ERROR_PROXY_CONNECTION_REFUSED
               : rv;
  }

  *aCountWritten = n;
  if (aResponseBuf.Length() + n > kMaxConnectResponseBytes) {
    aResponseBuf.Truncate();
    return NS_ERROR_PROXY_CONNECTION_REFUSED;
  }
  aResponseBuf.Append(buf, n);

  int32_t hdrEnd = aResponseBuf.Find("\r\n\r\n");
  uint32_t delimLen = 4;
  if (hdrEnd == kNotFound) {
    hdrEnd = aResponseBuf.Find("\n\n");
    delimLen = 2;
  }
  if (hdrEnd == kNotFound) {
    return NS_OK;
  }

  size_t totalHdrLen = static_cast<size_t>(hdrEnd) + delimLen;
  if (aResponseBuf.Length() > totalHdrLen) {
    // Unexpected trailing bytes after CONNECT headers on a speculative tunnel
    // (before client TLS ClientHello): fail closed instead of dropping bytes.
    aResponseBuf.Truncate();
    return NS_ERROR_PROXY_CONNECTION_REFUSED;
  }

  nsHttpResponseHead responseHead;
  const char* p = aResponseBuf.BeginReading();
  const char* end = p + hdrEnd;
  const char* nl =
      static_cast<const char*>(memchr(p, '\n', static_cast<size_t>(end - p)));
  const char* lineEnd = nl ? nl : end;
  const char* trimEnd = lineEnd;
  if (trimEnd > p && trimEnd[-1] == '\r') {
    --trimEnd;
  }
  size_t lineLen = static_cast<size_t>(trimEnd - p);
  nsAutoCString statusLine(p, lineLen);
  if (statusLine.IsEmpty() || statusLine.FindChar(' ') == kNotFound ||
      NS_FAILED(responseHead.ParseStatusLine(statusLine)) ||
      responseHead.Version() == HttpVersion::v0_9 ||
      responseHead.Status() != 200) {
    aResponseBuf.Truncate();
    return NS_ERROR_PROXY_CONNECTION_REFUSED;
  }

  if (nl) {
    p = nl + 1;
    while (p <= end) {
      const char* nextNl = static_cast<const char*>(
          memchr(p, '\n', static_cast<size_t>(end - p)));
      const char* hdrLineEnd = nextNl ? nextNl : end;
      const char* hdrTrimEnd = hdrLineEnd;
      if (hdrTrimEnd > p && hdrTrimEnd[-1] == '\r') {
        --hdrTrimEnd;
      }
      if (hdrTrimEnd > p) {
        nsAutoCString hdrLine(p, static_cast<size_t>(hdrTrimEnd - p));
        (void)responseHead.ParseHeaderLine(hdrLine);
      }
      if (!nextNl) {
        break;
      }
      p = nextNl + 1;
    }
  }

  aResponseBuf.Truncate();

  nsHttpRequestHead reqHead;
  reqHead.SetMethod("CONNECT"_ns);
  reqHead.SetVersion(gHttpHandler ? gHttpHandler->HttpVersion()
                                  : HttpVersion::v1_1);

  bool reset = false;
  rv = aConnection->OnHeadersAvailable(aTrans, &reqHead, &responseHead, &reset);
  if (NS_FAILED(rv)) {
    return rv;
  }
  if (!reset) {
    return NS_ERROR_PROXY_CONNECTION_REFUSED;
  }
  // Tunnel succeeded and HandleTunnelResponse scheduled OnSocketWritable to
  // drive TLS (or finish for plaintext port-80 CONNECT). Stop reading for now.
  return NS_BASE_STREAM_WOULD_BLOCK;
}

void StealthAppendProxyCoalescingScope(const nsHttpConnectionInfo* aConnInfo,
                                       nsACString& aOut) {
  if (!aConnInfo || !aConnInfo->UsingProxy()) {
    return;
  }
  aOut.AppendLiteral("|proxy=");
  if (const char* type = aConnInfo->ProxyType()) {
    aOut.Append(type);
  }
  aOut.Append(':');
  if (const char* host = aConnInfo->ProxyHost()) {
    aOut.Append(host);
  }
  aOut.Append(':');
  aOut.AppendInt(aConnInfo->ProxyPort());
  aOut.AppendLiteral("|u=");
  if (const char* user = aConnInfo->ProxyUsername()) {
    aOut.Append(user);
  }
  aOut.AppendLiteral("|p=");
  if (const char* pass = aConnInfo->ProxyPassword(); pass && *pass) {
    AppendSHA256Hex(pass, strlen(pass), aOut);
  }
  const nsCString& cik = aConnInfo->ConnectionIsolationKey();
  if (!cik.IsEmpty()) {
    aOut.AppendLiteral("|cik=");
    aOut.Append(cik);
  }
  const nsCString& auth = aConnInfo->ProxyAuthorizationHeader();
  if (!auth.IsEmpty()) {
    aOut.AppendLiteral("|auth=");
    AppendSHA256Hex(auth.get(), auth.Length(), aOut);
  }
}

bool StealthCanUseSocketDNSForCoalescing(
    const nsHttpConnectionInfo* aConnInfo) {
  if (!aConnInfo) {
    return false;
  }
  nsProxyInfo* pi = aConnInfo->ProxyInfo();
  return pi && pi->IsSOCKS() &&
         !(pi->Flags() & nsIProxyInfo::TRANSPARENT_PROXY_RESOLVES_HOST);
}

CoalescingKey StealthBuildProxyH2CoalescingKey(
    const nsHttpConnectionInfo* aConnInfo) {
  nsCString newKey;
  StealthAppendProxyCoalescingScope(aConnInfo, newKey);
  newKey.Append(aConnInfo->GetAnonymous() ? "~A:" : "~.:");
  newKey.Append(aConnInfo->GetPrivate() ? "~P:" : "~.:");
  newKey.Append(aConnInfo->GetBeConservative() ? "~C:" : "~.:");
  newKey.Append(aConnInfo->GetFallbackConnection() ? "~F:" : "~.:");
  newKey.Append(nsPrintfCString("~T:%08x:", aConnInfo->GetTlsFlags()));
  newKey.AppendInt(aConnInfo->OriginPort());
  newKey.AppendLiteral("/[");
  nsAutoCString suffix;
  aConnInfo->GetOriginAttributes().CreateSuffix(suffix);
  newKey.Append(suffix);
  newKey.AppendLiteral("]viaProxyH2");
  return CoalescingKey{HashString(newKey), std::move(newKey)};
}

bool StealthProxyCoalescingAddressesCompatible(ConnectionEntry* aEntry,
                                               HttpConnectionBase* aConn) {
  if (!aEntry || !aConn ||
      StaticPrefs::network_http_http2_aggressive_coalescing()) {
    return true;
  }
  if (aEntry->mAddresses.IsEmpty()) {
    return true;
  }

  RefPtr<ConnectionEntry> matchedEnt = aConn->OwnerEntry();
  if (!matchedEnt && gHttpHandler && gHttpHandler->ConnMgr() &&
      aConn->ConnectionInfo()) {
    matchedEnt = StealthProxyNetAccess::FindConnectionEntry(
        gHttpHandler->ConnMgr(), aConn->ConnectionInfo());
  }
  if (!matchedEnt || matchedEnt->mAddresses.IsEmpty()) {
    return true;
  }

  for (const NetAddr& a : aEntry->mAddresses) {
    NetAddr normA = NormalizeAddrForCoalescing(a);
    for (const NetAddr& b : matchedEnt->mAddresses) {
      if (normA == NormalizeAddrForCoalescing(b)) {
        return true;
      }
    }
  }
  return false;
}

void StealthFeedProxyOriginAddresses(nsHttpConnectionInfo* aConnInfo,
                                     nsIDNSAddrRecord* aAddrRecord) {
  if (!aConnInfo || !aAddrRecord || !aConnInfo->UsingHttpProxy() ||
      !OnSocketThread() || !gHttpHandler || !gHttpHandler->ConnMgr()) {
    return;
  }

  RefPtr<ConnectionEntry> ent = StealthProxyNetAccess::FindConnectionEntry(
      gHttpHandler->ConnMgr(), aConnInfo);
  if (!ent || !ent->mAddresses.IsEmpty()) {
    return;
  }

  nsTArray<NetAddr> rawAddresses;
  if (NS_FAILED(aAddrRecord->GetAddresses(rawAddresses)) ||
      rawAddresses.IsEmpty()) {
    return;
  }

  nsTArray<NetAddr> filtered;
  for (const NetAddr& addr : rawAddresses) {
    if (!IsZeroAddr(addr)) {
      filtered.AppendElement(NormalizeAddrForCoalescing(addr));
    }
  }
  if (!filtered.IsEmpty()) {
    ent->mAddresses = std::move(filtered);
  }
}

void StealthNotifyProxyOriginResolving(const nsHttpConnectionInfo* aConnInfo,
                                       nsAHttpTransaction* aTrans,
                                       nsIEventTarget* aTarget) {
  if (!aConnInfo || !aTrans || !aConnInfo->UsingHttpProxy()) {
    return;
  }
  TimeStamp now = TimeStamp::Now();
  if (nsHttpTransaction* httpTrans = aTrans->QueryHttpTransaction()) {
    httpTrans->SetDomainLookupStart(now, true);
  }
  if (OnSocketThread()) {
    aTrans->OnTransportStatus(nullptr, NS_NET_STATUS_RESOLVING_HOST, 0);
  } else if (aTarget) {
    RefPtr<nsAHttpTransaction> trans = aTrans;
    (void)aTarget->Dispatch(
        NS_NewRunnableFunction(
            "StealthNotifyProxyOriginResolving",
            [trans = std::move(trans)]() {
              trans->OnTransportStatus(nullptr, NS_NET_STATUS_RESOLVING_HOST,
                                       0);
            }),
        NS_DISPATCH_NORMAL);
  }
}

void StealthNotifyProxyOriginResolved(const nsHttpConnectionInfo* aConnInfo,
                                      nsAHttpTransaction* aTrans) {
  if (!aConnInfo || !aTrans || !aConnInfo->UsingHttpProxy()) {
    return;
  }
  if (OnSocketThread()) {
    aTrans->OnTransportStatus(nullptr, NS_NET_STATUS_RESOLVED_HOST, 0);
  } else if (nsHttpTransaction* httpTrans = aTrans->QueryHttpTransaction()) {
    httpTrans->SetDomainLookupEnd(TimeStamp::Now(), false);
  }
}

}  // namespace mozilla::net
