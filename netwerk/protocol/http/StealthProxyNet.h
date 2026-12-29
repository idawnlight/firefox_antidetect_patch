/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_net_StealthProxyNet_h
#define mozilla_net_StealthProxyNet_h

#include <cstdint>

#include "nsError.h"
#include "nsIRequest.h"
#include "nsITRRSkipReason.h"
#include "nsStringFwd.h"

class nsIDNSAddrRecord;
class nsIEventTarget;
class nsILoadInfo;
class nsIProxyInfo;

namespace mozilla::net {

struct CoalescingKey;
class ConnectionEntry;
class HttpConnectionBase;
class nsAHttpConnection;
class nsAHttpSegmentWriter;
class nsAHttpTransaction;
class nsHttpConnectionInfo;

// Item 3: Proxied DoH fallback to proxy-side hostname resolution (zero host DNS
// leak). Returns true only for a SOCKS proxy without proxy-side DNS when
// TRR_ONLY failed due to a DoH transport/connection failure (never NXDOMAIN /
// NO_ANSWERS / RCODE_FAIL) and the target is not an IP literal.
bool StealthShouldFallbackToProxyDNS(const nsHttpConnectionInfo* aConnInfo,
                                     bool aProxyTransparentResolvesHost,
                                     bool aIsHttp3, bool aAlreadyFallback,
                                     const nsACString& aHost,
                                     nsIRequest::TRRMode aEffectiveTRRMode,
                                     nsITRRSkipReason::value aSkipReason);

// Item 4: HTTPS RR inside CONNECT tunnel / HTTP-proxy HTTPS RR upgrade.
bool StealthAllowConnectHTTPSRR(const nsHttpConnectionInfo* aConnInfo,
                                nsILoadInfo* aLoadInfo);
bool StealthAllowProxyHTTPSRRUpgrade(nsIProxyInfo* aProxyInfo,
                                     nsILoadInfo* aLoadInfo);

// Item 4: Drive HTTP CONNECT tunnel response headers for SpeculativeTransaction
// while mConnection->IsProxyConnectInProgress() is true.
nsresult StealthDriveSpeculativeConnectResponse(
    nsAHttpTransaction* aTrans, nsAHttpConnection* aConnection,
    nsAHttpSegmentWriter* aWriter, uint32_t aCount, uint32_t* aCountWritten,
    nsCString& aResponseBuf);

// Item 5A: Proxy-scoped HTTP/2 connection coalescing (zero cross-proxy or
// direct/proxied coalescing).
void StealthAppendProxyCoalescingScope(const nsHttpConnectionInfo* aConnInfo,
                                       nsACString& aOut);
bool StealthCanUseSocketDNSForCoalescing(
    const nsHttpConnectionInfo* aConnInfo);
CoalescingKey StealthBuildProxyH2CoalescingKey(
    const nsHttpConnectionInfo* aConnInfo);
bool StealthProxyCoalescingAddressesCompatible(ConnectionEntry* aEntry,
                                               HttpConnectionBase* aConn);
void StealthFeedProxyOriginAddresses(nsHttpConnectionInfo* aConnInfo,
                                     nsIDNSAddrRecord* aAddrRecord);

// Item 5C: Emit origin DoH DNS timing phase events behind HTTP/HTTPS proxies.
void StealthNotifyProxyOriginResolving(const nsHttpConnectionInfo* aConnInfo,
                                       nsAHttpTransaction* aTrans,
                                       nsIEventTarget* aTarget);
void StealthNotifyProxyOriginResolved(const nsHttpConnectionInfo* aConnInfo,
                                      nsAHttpTransaction* aTrans);

}  // namespace mozilla::net

#endif  // mozilla_net_StealthProxyNet_h
