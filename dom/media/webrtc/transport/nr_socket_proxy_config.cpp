/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "nr_socket_proxy_config.h"

#include "mozilla/net/WebrtcProxyConfig.h"

#include "StealthPcUdpProxy.h"  // STEALTH-HOOK(network/proxy-udp)

namespace mozilla {

class NrSocketProxyConfig::Private {
 public:
  net::WebrtcProxyConfig mProxyConfig;
  RefPtr<net::PcUdpProxy> mStealthUdpProxy;  // STEALTH-HOOK(network/proxy-udp)
};

NrSocketProxyConfig::NrSocketProxyConfig(
    const net::WebrtcProxyConfig& aProxyConfig)
    : mPrivate(net::StealthPcUdpProxyOf(aProxyConfig, new Private({aProxyConfig}))) {}  // STEALTH-HOOK(network/proxy-udp)

NrSocketProxyConfig::NrSocketProxyConfig(NrSocketProxyConfig&& aOrig)
    : mPrivate(std::move(aOrig.mPrivate)) {}

NrSocketProxyConfig::~NrSocketProxyConfig() = default;

const net::WebrtcProxyConfig& NrSocketProxyConfig::GetConfig() const {
  return mPrivate->mProxyConfig;
}

#include "StealthNrSocketProxyConfig.inc.h"  // STEALTH-HOOK(network/proxy-udp)

bool NrSocketProxyConfig::GetForceProxy() const {
  return mPrivate->mProxyConfig.forceProxy();
}
}  // namespace mozilla
