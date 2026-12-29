/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "StealthServiceWorkerDeclaration.h"

#include <utility>

#include "MainThreadUtils.h"
#include "ServiceWorkerInfo.h"
#include "ServiceWorkerManager.h"
#include "ServiceWorkerOp.h"
#include "ServiceWorkerPrivate.h"
#include "ServiceWorkerRegistrationInfo.h"
#include "mozilla/Assertions.h"
#include "mozilla/BasePrincipal.h"
#include "mozilla/OriginAttributes.h"
#include "mozilla/RefPtr.h"
#include "mozilla/dom/BrowsingContext.h"
#include "mozilla/dom/BrowsingContextGroup.h"
#include "mozilla/dom/Navigator.h"
#include "mozilla/dom/ServiceWorkerOpArgs.h"
#include "mozilla/dom/WorkerPrivate.h"
#include "nsIArray.h"
#include "nsIPrincipal.h"
#include "nsString.h"
#include "nsTArray.h"
#include "nsXULAppAPI.h"

namespace mozilla::dom {

namespace {

class StealthUpdateLanguageOverrideOp final : public ServiceWorkerOp {
  using ServiceWorkerOp::ServiceWorkerOp;

 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(StealthUpdateLanguageOverrideOp,
                                        override);

 private:
  ~StealthUpdateLanguageOverrideOp() = default;

  bool Exec(JSContext* aCx, WorkerPrivate* aWorkerPrivate) override {
    MOZ_ASSERT(aWorkerPrivate);
    aWorkerPrivate->AssertIsOnWorkerThread();
    MOZ_ASSERT(aWorkerPrivate->IsServiceWorker());
    MOZ_ASSERT(!mPromiseHolder.IsEmpty());

    const auto& args = mArgs.get_ServiceWorkerUpdateLanguageOverrideOpArgs();
    aWorkerPrivate->UpdateLanguageOverrideInternal(args.languageOverride(),
                                                   args.resolvedLanguages());
    mPromiseHolder.Resolve(NS_OK, __func__);
    return true;
  }
};

class StealthUpdateTimezoneOverrideOp final : public ServiceWorkerOp {
  using ServiceWorkerOp::ServiceWorkerOp;

 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(StealthUpdateTimezoneOverrideOp,
                                        override);

 private:
  ~StealthUpdateTimezoneOverrideOp() = default;

  bool Exec(JSContext* aCx, WorkerPrivate* aWorkerPrivate) override {
    MOZ_ASSERT(aWorkerPrivate);
    aWorkerPrivate->AssertIsOnWorkerThread();
    MOZ_ASSERT(aWorkerPrivate->IsServiceWorker());
    MOZ_ASSERT(!mPromiseHolder.IsEmpty());

    const auto& args = mArgs.get_ServiceWorkerUpdateTimezoneOverrideOpArgs();
    aWorkerPrivate->UpdateTimezoneOverrideInternal(aCx,
                                                   args.timezoneOverride());
    mPromiseHolder.Resolve(NS_OK, __func__);
    return true;
  }
};

template <typename Fn>
void ForEachMatchingServiceWorker(uint32_t aUserContextId,
                                  uint32_t aPrivateBrowsingId, Fn&& aFn) {
  AssertIsOnMainThread();
  if (!XRE_IsParentProcess()) {
    return;
  }
  RefPtr<ServiceWorkerManager> swm = ServiceWorkerManager::GetInstance();
  if (!swm) {
    return;
  }
  nsCOMPtr<nsIArray> registrations;
  if (NS_FAILED(swm->GetAllRegistrations(getter_AddRefs(registrations))) ||
      !registrations) {
    return;
  }
  uint32_t length = 0;
  if (NS_FAILED(registrations->GetLength(&length))) {
    return;
  }
  for (uint32_t i = 0; i < length; ++i) {
    nsCOMPtr<nsIServiceWorkerRegistrationInfo> iface;
    if (NS_FAILED(registrations->QueryElementAt(
            i, NS_GET_IID(nsIServiceWorkerRegistrationInfo),
            getter_AddRefs(iface))) ||
        !iface) {
      continue;
    }
    auto* reg = static_cast<ServiceWorkerRegistrationInfo*>(iface.get());
    nsIPrincipal* principal = reg->Principal();
    if (!principal) {
      continue;
    }
    const OriginAttributes& attrs =
        BasePrincipal::Cast(principal)->OriginAttributesRef();
    if (attrs.mUserContextId != aUserContextId ||
        attrs.mPrivateBrowsingId != aPrivateBrowsingId) {
      continue;
    }
    RefPtr<ServiceWorkerInfo> workers[] = {
        reg->GetEvaluating(), reg->GetInstalling(), reg->GetWaiting(),
        reg->GetActive()};
    for (const RefPtr<ServiceWorkerInfo>& swInfo : workers) {
      if (swInfo && swInfo->WorkerPrivate()) {
        aFn(swInfo->WorkerPrivate());
      }
    }
  }
}

}  // namespace

void StealthWorkerDeclaration(nsIPrincipal* aPrincipal,
                              RemoteWorkerData& aData) {
  AssertIsOnMainThread();
  MOZ_ASSERT(aPrincipal);

  // Same objects the inline code wrote through its two reference parameters.
  nsACString& aLanguage = aData.languageOverrideLocale();
  nsAString& aZone = aData.timezoneOverride();

  aLanguage.Truncate();
  aZone.Truncate();

  const OriginAttributes& attrs =
      BasePrincipal::Cast(aPrincipal)->OriginAttributesRef();

  nsTArray<RefPtr<BrowsingContextGroup>> groups;
  BrowsingContextGroup::GetAllGroups(groups);

  bool seen = false;
  bool languageAgrees = true;
  bool zoneAgrees = true;
  for (const RefPtr<BrowsingContextGroup>& group : groups) {
    for (const RefPtr<BrowsingContext>& top : group->Toplevels()) {
      if (top->IsDiscarded() || !top->IsContent()) {
        continue;
      }
      const OriginAttributes& topAttrs = top->OriginAttributesRef();
      if (topAttrs.mUserContextId != attrs.mUserContextId ||
          topAttrs.mPrivateBrowsingId != attrs.mPrivateBrowsingId) {
        continue;
      }
      if (!seen) {
        aLanguage = top->GetLanguageOverride();
        aZone = top->GetTimezoneOverride();
        seen = true;
        continue;
      }
      languageAgrees =
          languageAgrees && aLanguage.Equals(top->GetLanguageOverride());
      zoneAgrees = zoneAgrees && aZone.Equals(top->GetTimezoneOverride());
    }
  }
  if (!languageAgrees) {
    aLanguage.Truncate();
  }
  if (!zoneAgrees) {
    aZone.Truncate();
  }
}

already_AddRefed<ServiceWorkerOp> StealthCreateServiceWorkerOp(
    ServiceWorkerOpArgs&& aArgs,
    std::function<void(const ServiceWorkerOpResult&)>&& aCallback) {
  RefPtr<ServiceWorkerOp> op;
  switch (aArgs.type()) {
    case ServiceWorkerOpArgs::TServiceWorkerUpdateLanguageOverrideOpArgs:
      op = MakeRefPtr<StealthUpdateLanguageOverrideOp>(std::move(aArgs),
                                                       std::move(aCallback));
      break;
    case ServiceWorkerOpArgs::TServiceWorkerUpdateTimezoneOverrideOpArgs:
      op = MakeRefPtr<StealthUpdateTimezoneOverrideOp>(std::move(aArgs),
                                                       std::move(aCallback));
      break;
    default:
      break;
  }
  return op.forget();
}

void StealthBroadcastServiceWorkerLanguageOverride(
    uint32_t aUserContextId, uint32_t aPrivateBrowsingId,
    const nsACString& aLanguageOverride) {
  if (!XRE_IsParentProcess()) {
    return;
  }
  nsCString overrideStr(aLanguageOverride);
  nsTArray<nsString> resolvedLanguages;
  Navigator::GetAcceptLanguages(
      resolvedLanguages, overrideStr.IsEmpty() ? nullptr : &overrideStr);
  ForEachMatchingServiceWorker(
      aUserContextId, aPrivateBrowsingId,
      [&](ServiceWorkerPrivate* aWorkerPrivate) {
        aWorkerPrivate->UpdateLanguageOverride(overrideStr, resolvedLanguages);
      });
}

void StealthBroadcastServiceWorkerTimezoneOverride(
    uint32_t aUserContextId, uint32_t aPrivateBrowsingId,
    const nsAString& aTimezoneOverride) {
  if (!XRE_IsParentProcess()) {
    return;
  }
  ForEachMatchingServiceWorker(
      aUserContextId, aPrivateBrowsingId,
      [&](ServiceWorkerPrivate* aWorkerPrivate) {
        aWorkerPrivate->UpdateTimezoneOverride(aTimezoneOverride);
      });
}

}  // namespace mozilla::dom
