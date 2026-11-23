/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "SyncTrackSourceProxy.h"

#include "MediaTrackGraph.h"
#include "mozilla/Logging.h"

extern mozilla::LazyLogModule gMediaStreamTrackLog;
#undef LOG
#define LOG(type, ...) \
  MOZ_LOG_FMT(gMediaStreamTrackLog, type, MOZ_LOG_EXPAND_ARGS __VA_ARGS__)

namespace mozilla::dom {

NS_IMPL_CYCLE_COLLECTING_ADDREF(SyncTrackSourceProxy)
NS_IMPL_CYCLE_COLLECTING_RELEASE(SyncTrackSourceProxy)
NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(SyncTrackSourceProxy)
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END
NS_IMPL_CYCLE_COLLECTION_CLASS(SyncTrackSourceProxy)
NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(SyncTrackSourceProxy)
  // Our sink may still be borrowing the graph track, and unregisters before we
  // are destroyed.
  tmp->DetachFromSource();
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mSource)
  NS_IMPL_CYCLE_COLLECTION_UNLINK_WEAK_PTR
NS_IMPL_CYCLE_COLLECTION_UNLINK_END
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(SyncTrackSourceProxy)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mSource)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

/* static */
already_AddRefed<SyncTrackSourceProxy> SyncTrackSourceProxy::Create(
    MediaStreamTrackSource* aSource) {
  MOZ_ASSERT(NS_IsMainThread());
  return do_AddRef(new SyncTrackSourceProxy(aSource));
}

SyncTrackSourceProxy::SyncTrackSourceProxy(MediaStreamTrackSource* aSource)
    : mSource(aSource) {}

SyncTrackSourceProxy::~SyncTrackSourceProxy() { DestroyGraphTrack(); }

ProcessedMediaTrack* SyncTrackSourceProxy::ConnectSource(
    MediaStreamTrack* aTrack) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(!aTrack->Ended());
  MOZ_ASSERT(!mTrack);
  mTrack = aTrack;
  mSource->RegisterSink(this);
  mConnected = true;
  if (!mGraphTrack) {
    mozilla::MediaTrack* inputTrack = mSource->Track();
    MOZ_ASSERT(!inputTrack->IsDestroyed(),
               "A new track is created while its input track is live");
    CreateGraphTrack(inputTrack, inputTrack->Graph());
  }
  return mGraphTrack;
}

void SyncTrackSourceProxy::CreateGraphTrack(mozilla::MediaTrack* aInputTrack,
                                            MediaTrackGraph* aGraph) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(!mGraphTrack);
  mGraphTrack = aGraph->CreateForwardedInputTrack(
      aInputTrack->mType, mozilla::MediaTrack::Flag::EnableCanonicals);
  mPort = mGraphTrack->AllocateInputPort(aInputTrack);
}

void SyncTrackSourceProxy::DisconnectSource() {
  MOZ_ASSERT(NS_IsMainThread());
  mTrack = nullptr;
  DestroyGraphTrack();
  DetachFromSource();
}

// Our track is all that decides on whether the real source is enabled.
void SyncTrackSourceProxy::TrackEnabledChanged() {
  if (mSource) {
    mSource->SinkEnabledStateChanged();
  }
}

RefPtr<MediaStreamTrack::SourceProxy> SyncTrackSourceProxy::Clone() {
  RefPtr<MediaStreamTrackSource> source = mSource->Clone();
  if (!source) {
    source = mSource;
  }
  RefPtr<SyncTrackSourceProxy> proxy = Create(source);
  // Without a graph track our track has ended, and so will the clone. The
  // graph of our graph track is alive, unlike that of an input track that may
  // have been destroyed.
  if (mGraphTrack) {
    proxy->CreateGraphTrack(source->Track(), mGraphTrack->Graph());
  }
  return proxy;
}

nsIPrincipal* SyncTrackSourceProxy::GetPrincipal() const {
  return mSource->GetPrincipal();
}

const nsString& SyncTrackSourceProxy::Label() const { return mSource->mLabel; }

const TrackingId& SyncTrackSourceProxy::GetTrackingId() const {
  return mSource->mTrackingId;
}

const nsString& SyncTrackSourceProxy::DeviceId() const {
  return mSource->mDeviceId;
}

const nsString& SyncTrackSourceProxy::GroupId() const {
  return mSource->mGroupId;
}

MediaSourceEnum SyncTrackSourceProxy::GetMediaSource() const {
  return mSource->GetMediaSource();
}

const PeerIdentity* SyncTrackSourceProxy::GetPeerIdentity() const {
  return mSource->GetPeerIdentity();
}

const RTCStatsTimestampMaker* SyncTrackSourceProxy::GetTimestampMaker() const {
  return mSource->GetTimestampMaker();
}

bool SyncTrackSourceProxy::HasAlpha() const { return mSource->HasAlpha(); }

const MediaStreamTrackSourceSettings& SyncTrackSourceProxy::Settings() const {
  return mSource->Settings();
}

const MediaStreamTrackSourceCapabilities& SyncTrackSourceProxy::Capabilities()
    const {
  return mSource->Capabilities();
}

auto SyncTrackSourceProxy::ApplyConstraints(
    const MediaTrackConstraints& aConstraints, CallerType aCallerType)
    -> RefPtr<ApplyConstraintsPromise> {
  return mSource->ApplyConstraints(aConstraints, aCallerType);
}

nsresult SyncTrackSourceProxy::TakePhoto(
    MediaEnginePhotoCallback* aCallback) const {
  return mSource->TakePhoto(aCallback);
}

void SyncTrackSourceProxy::DestroyGraphTrack() {
  MOZ_ASSERT(NS_IsMainThread());
  if (mGraphTrack) {
    mPort->Destroy();
    mGraphTrack->Destroy();
    mPort = nullptr;
    mGraphTrack = nullptr;
  }
}

void SyncTrackSourceProxy::DetachFromSource() {
  MOZ_ASSERT(NS_IsMainThread());
  if (!mConnected) {
    return;
  }
  mConnected = false;
  LOG(LogLevel::Debug, ("SyncTrackSourceProxy {} detaching from {}",
                        fmt::ptr(this), fmt::ptr(mSource.get())));
  mSource->UnregisterSink(this);
}

bool SyncTrackSourceProxy::Enabled() const {
  return mTrack && mTrack->Enabled();
}

void SyncTrackSourceProxy::PrincipalChanged() {
  if (mTrack) {
    SourceProxy::PrincipalChanged(mTrack.get());
  }
}

void SyncTrackSourceProxy::MutedChanged(bool aNewState) {
  if (mTrack) {
    SourceProxy::MutedChanged(mTrack.get(), aNewState);
  }
}

void SyncTrackSourceProxy::ConstraintsChanged(
    const MediaTrackConstraints& aConstraints) {
  if (mTrack) {
    SourceProxy::ConstraintsChanged(mTrack.get(), aConstraints);
  }
}

void SyncTrackSourceProxy::OverrideEnded() {
  if (mTrack) {
    SourceProxy::OverrideEnded(mTrack.get());
  }
}

}  // namespace mozilla::dom

#undef LOG
