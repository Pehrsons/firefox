/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "MediaStreamTrack.h"

#include <memory>

#include "AsyncTrackSourceProxy.h"
#include "AudioStreamTrack.h"
#include "DOMMediaStream.h"
#include "GraphTrackHolder.h"
#include "MediaSegment.h"
#include "MediaStreamError.h"
#include "MediaTrackGraph.h"
#include "MediaTrackGraphImpl.h"
#include "MediaTrackListener.h"
#include "SyncTrackSourceProxy.h"
#include "VideoStreamTrack.h"
#include "mozilla/AbstractThread.h"
#include "mozilla/BasePrincipal.h"
#include "mozilla/StaticPrefs_media.h"
#include "mozilla/dom/Promise.h"
#include "mozilla/dom/WorkerCommon.h"
#include "nsContentUtils.h"
#include "nsGlobalWindowInner.h"
#include "nsIGlobalObject.h"
#include "nsIUUIDGenerator.h"
#include "nsServiceManagerUtils.h"
#include "systemservices/MediaUtils.h"

mozilla::LazyLogModule gMediaStreamTrackLog("MediaStreamTrack");
#define LOG(type, ...) \
  MOZ_LOG_FMT(gMediaStreamTrackLog, type, MOZ_LOG_EXPAND_ARGS __VA_ARGS__)

using namespace mozilla::media;

namespace mozilla::dom {

NS_IMPL_CYCLE_COLLECTING_ADDREF(MediaStreamTrackSource)
NS_IMPL_CYCLE_COLLECTING_RELEASE(MediaStreamTrackSource)
NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(MediaStreamTrackSource)
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

NS_IMPL_CYCLE_COLLECTION_CLASS(MediaStreamTrackSource)

NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(MediaStreamTrackSource)
  tmp->Destroy();
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mPrincipal)
NS_IMPL_CYCLE_COLLECTION_UNLINK_END

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(MediaStreamTrackSource)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mPrincipal)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

MediaStreamTrackSource::MediaStreamTrackSource(mozilla::MediaTrack* aTrack,
                                               nsIPrincipal* aPrincipal,
                                               const nsString& aLabel,
                                               TrackingId aTrackingId,
                                               const nsString& aDeviceId,
                                               const nsString& aGroupId)
    : mTrack(aTrack),
      mPrincipal(aPrincipal),
      mLabel(aLabel),
      mTrackingId(std::move(aTrackingId)),
      mDeviceId(aDeviceId),
      mGroupId(aGroupId),
      mSettings(AbstractThread::GetCurrent(), MediaStreamTrackSourceSettings(),
                "MediaStreamTrackSource::mSettings"),
      mCapabilities(AbstractThread::GetCurrent(),
                    MediaStreamTrackSourceCapabilities(),
                    "MediaStreamTrackSource::mCapabilities"),
      mStopped(false) {}

MediaStreamTrackSource::~MediaStreamTrackSource() = default;

RefPtr<MediaStreamTrackSource> MediaStreamTrackSource::Clone() {
  return nullptr;
}

void MediaStreamTrackSource::RegisterSink(Sink* aSink) {
  MOZ_ASSERT(NS_IsMainThread());
  if (mStopped) {
    return;
  }
  mSinks.RemoveElementsBy([](const WeakPtr<Sink>& aElem) {
    MOZ_ASSERT(aElem, "Sink was not explicitly removed");
    return !aElem;
  });
  mSinks.AppendElement(aSink);
}

auto MediaStreamTrackSource::ApplyConstraints(
    const dom::MediaTrackConstraints& aConstraints, CallerType aCallerType)
    -> RefPtr<ApplyConstraintsPromise> {
  return ApplyConstraintsPromise::CreateAndReject(
      MakeRefPtr<MediaMgrError>(MediaMgrError::Name::OverconstrainedError, ""),
      __func__);
}

MediaStreamTrack::MediaStreamTrack(nsIGlobalObject* aGlobal,
                                   MediaStreamTrackState aReadyState,
                                   bool aMuted,
                                   const MediaTrackConstraints& aConstraints)
    : DOMEventTargetHelper(aGlobal),
      mReadyState(aReadyState),
      mEnabled(true),
      mMuted(aMuted),
      mConstraints(aConstraints),
      mOwningThread(AbstractThread::GetCurrent()),
      mWatchManager(this, mOwningThread),
      mTrackEnded(mOwningThread, false, "MediaStreamTrack::mTrackEnded"),
      mTrackPrincipalHandle(mOwningThread, PRINCIPAL_HANDLE_NONE,
                            "MediaStreamTrack::mTrackPrincipalHandle") {
  MOZ_ASSERT(NS_IsMainThread() || IsCurrentThreadRunningWorker());
  nsresult rv;
  nsCOMPtr<nsIUUIDGenerator> uuidgen =
      do_GetService("@mozilla.org/uuid-generator;1", &rv);

  nsID uuid;
  memset(&uuid, 0, sizeof(uuid));
  if (uuidgen) {
    uuidgen->GenerateUUIDInPlace(&uuid);
  }

  char chars[NSID_LENGTH];
  uuid.ToProvidedString(chars);
  mID = NS_ConvertASCIItoUTF16(chars);
}

void MediaStreamTrack::Init(SourceProxy* aSource) {
  mSource = aSource;
  mPrincipal = mSource->GetPrincipal();
  if (Ended()) {
    return;
  }
  SourceProxy::ConnectedSource connected = mSource->ConnectSource(this);
  mTrack = connected.mGraphTrack;
  MOZ_ASSERT(NS_IsMainThread() == !!mTrack);
  if (!connected.mReady) {
    ConnectGraphTrack(/* aInherited = */ false);
    return;
  }
  LOG(LogLevel::Debug,
      ("MediaStreamTrack {} waiting for its graph track", fmt::ptr(this)));
  mPendingReady = connected.mReady;
  // Disconnected when we end.
  connected.mReady
      ->Then(
          mOwningThread, __func__,
          [self = RefPtr(this)](const RefPtr<ProcessedMediaTrack>& aTrack) {
            self->mReadyRequest.Complete();
            self->mPendingReady = nullptr;
            MOZ_ASSERT(!self->mTrack || self->mTrack == aTrack);
            self->mTrack = aTrack;
            self->ConnectGraphTrack(/* aInherited = */ true);
          },
          [self = RefPtr(this)] {
            // The graph track never became available. We stay unconnected
            // until we end. mPendingReady is kept for Transfer().
            self->mReadyRequest.Complete();
          })
      ->Track(mReadyRequest);
}

void MediaStreamTrack::ConnectGraphTrack(bool aInherited) {
  NS_ASSERT_OWNINGTHREAD(MediaStreamTrack);
  MOZ_ASSERT(mTrack);
  MOZ_ASSERT(!mTrackConnected);
  MOZ_ASSERT(!Ended());
  mTrackConnected = true;
  mTrackEnded.Connect(&mTrack->CanonicalEnded());
  mWatchManager.Watch(mTrackEnded, &MediaStreamTrack::OnTrackEnded);
  // Off the main thread, only the ended state is mirrored. TODO(Bug 1991619):
  // Add listeners to mTrack and apply our disabled mode to it there too.
  if (NS_IsMainThread()) {
    mTrackPrincipalHandle.Connect(&mTrack->CanonicalPrincipalHandle());
    mWatchManager.Watch(mTrackPrincipalHandle,
                        &MediaStreamTrack::OnPrincipalHandleChanged);
    if (!mEnabled || aInherited) {
      mTrack->SetDisabledTrackMode(mEnabled ? DisabledTrackMode::ENABLED
                                            : DisabledTrackMode::SILENCE_BLACK);
    }
    for (const auto& listener : mTrackListeners) {
      mTrack->AddListener(listener);
    }
    for (const auto& listener : mDirectTrackListeners) {
      mTrack->AddDirectListener(listener);
    }
  }
}

MediaStreamTrack::~MediaStreamTrack() { Destroy(); }

nsGlobalWindowInner* MediaStreamTrack::GetOwnerWindow() const {
  nsIGlobalObject* global = GetRelevantGlobal();
  return global ? nsGlobalWindowInner::Cast(global->GetAsInnerWindow())
                : nullptr;
}

void MediaStreamTrack::Destroy() {
  SetReadyState(MediaStreamTrackState::Ended);
  // Remove all listeners -- avoid iterating over the list we're removing from
  for (const auto& listener : mTrackListeners.Clone()) {
    RemoveListener(listener);
  }
  // Do the same as above for direct listeners
  for (const auto& listener : mDirectTrackListeners.Clone()) {
    RemoveDirectListener(listener);
  }
}

NS_IMPL_CYCLE_COLLECTION_CLASS(MediaStreamTrack)

NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN_INHERITED(MediaStreamTrack,
                                                DOMEventTargetHelper)
  tmp->Destroy();
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mSource)
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mPrincipal)
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mPendingPrincipal)
  NS_IMPL_CYCLE_COLLECTION_UNLINK_WEAK_PTR
NS_IMPL_CYCLE_COLLECTION_UNLINK_END

NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN_INHERITED(MediaStreamTrack,
                                                  DOMEventTargetHelper)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mSource)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mPrincipal)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mPendingPrincipal)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END

NS_IMPL_ADDREF_INHERITED(MediaStreamTrack, DOMEventTargetHelper)
NS_IMPL_RELEASE_INHERITED(MediaStreamTrack, DOMEventTargetHelper)
NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(MediaStreamTrack)
NS_INTERFACE_MAP_END_INHERITING(DOMEventTargetHelper)

JSObject* MediaStreamTrack::WrapObject(JSContext* aCx,
                                       JS::Handle<JSObject*> aGivenProto) {
  return MediaStreamTrack_Binding::Wrap(aCx, this, aGivenProto);
}

/* static */
bool MediaStreamTrack::IsExposed(JSContext* aCx, JSObject* aGlobal) {
  // The exposure set restricts this to Window on the main thread.
  return NS_IsMainThread() ||
         StaticPrefs::media_mediastreamtrack_transferable_enabled();
}

MediaStreamTrack::TransferredData::TransferredData(
    const nsAString& aId, MediaSegment::Type aKind, const nsAString& aLabel,
    MediaStreamTrackState aReadyState, bool aEnabled, bool aMuted,
    const MediaTrackConstraints& aConstraints,
    const MediaStreamTrackSourceSettings& aSettings,
    const MediaStreamTrackSourceCapabilities& aCapabilities,
    const nsAString& aDeviceId, const nsAString& aGroupId,
    MediaSourceEnum aMediaSource, bool aHasAlpha,
    already_AddRefed<AsyncTrackSourceSink> aSource,
    already_AddRefed<GraphTrackHolder> aHolder,
    already_AddRefed<GraphTrackPromise> aReady)
    : mId(aId),
      mKind(aKind),
      mLabel(aLabel),
      mReadyState(aReadyState),
      mEnabled(aEnabled),
      mMuted(aMuted),
      mConstraints(aConstraints),
      mSettings(aSettings),
      mCapabilities(aCapabilities),
      mDeviceId(aDeviceId),
      mGroupId(aGroupId),
      mMediaSource(aMediaSource),
      mHasAlpha(aHasAlpha),
      mHolder(aHolder),
      mSource(aSource),
      mReady(aReady) {}

MediaStreamTrack::TransferredData::~TransferredData() = default;

std::unique_ptr<MediaStreamTrack::TransferredData>
MediaStreamTrack::Transfer() {
  NS_ASSERT_OWNINGTHREAD(MediaStreamTrack);
  // https://w3c.github.io/mediacapture-main/#transferable-mediastreamtrack
  // The MediaStreamTrack transfer steps, given value and dataHolder, are:

  // 1. If value.[[IsDetached]] is true, throw a "DataCloneError" DOMException.
  if (mIsDetached) {
    return nullptr;
  }

  // 2. Set dataHolder.[[agentCluster]] to the surrounding agent's agent
  //    cluster.
  // Implicit. StructuredCloneHolder only allows the transfer within the
  // process and when the clone data policy allows intra-cluster sharing.

  // 3. Set dataHolder.[[id]] to value.id.
  // 4. Set dataHolder.[[kind]] to value.kind.
  // 5. Set dataHolder.[[label]] to value.label.
  // 6. Set dataHolder.[[readyState]] to value.readyState.
  // 7. Set dataHolder.[[enabled]] to value.enabled.
  // 8. Set dataHolder.[[muted]] to value.muted.
  // 9. Set dataHolder.[[source]] to value underlying source.
  // 10. Set dataHolder.[[constraints]] to value active constraints.
  // 11. Set dataHolder.[[contentHint]] to value application-set content hint.
  //     contentHint is not implemented.
  const nsString& label = GetSource().Label();
  // The transferred track stays tied to its source through the async sink that
  // our source hands over, live or ended, with the holder. The async sink
  // registers with the real source before this track unregisters its sink, so
  // that the real source keeps a sink.
  SourceProxy::TransferredSource source = GetSource().TransferSource(mMuted);
  // The transferred track keeps borrowing our graph track, which an ended
  // track no longer has. The receiving track must not do anything to it before
  // what we queued for the graph from this thread, like disconnecting our
  // mirrors, has run, so it waits for a promise resolved from the graph, which
  // the holder waits for too. If we have not connected to the graph track yet
  // we have queued nothing, and the promise we are waiting for ourselves stands
  // for what was queued before us. It is passed on without making the holder
  // wait for it, as it may be the holder's own Available().
  RefPtr<ProcessedMediaTrack> graphTrack = mTrack;
  RefPtr<GraphTrackPromise> ready = mPendingReady;
  MozPromiseHolder<GraphTrackPromise> readyToResolve;
  if (!ready && mTrackConnected) {
    MOZ_ASSERT(source.mHolder, "A live track has a holder");
    ready = readyToResolve.Ensure(__func__);
    source.mHolder->SetFence(ready);
  }
  MOZ_ASSERT(Ended() || ready);
  auto data = std::make_unique<TransferredData>(
      mID, AsAudioStreamTrack() ? MediaSegment::AUDIO : MediaSegment::VIDEO,
      label, mReadyState, mEnabled, mMuted, mConstraints,
      GetSource().Settings(), GetSource().Capabilities(),
      GetSource().DeviceId(), GetSource().GroupId(),
      GetSource().GetMediaSource(), GetSource().HasAlpha(),
      source.mSink.forget(), source.mHolder.forget(), ready.forget());

  LOG(LogLevel::Info, ("MediaStreamTrack {} transferred", fmt::ptr(this)));

  // 12. Set value.[[IsDetached]] to true.
  mIsDetached = true;

  // 13. Set value.[[ReadyState]] to "ended" (without stopping the underlying
  //     source or firing an ended event).
  // The async sink in the TransferredData created above keeps the source alive
  // when unregistering this track's sink here. Consumers are notified like for
  // Stop() so that a containing MediaStream updates its active state, unless
  // the track had already ended and notified them.
  const bool wasLive = !Ended();
  SetReadyState(MediaStreamTrackState::Ended);
  if (wasLive) {
    NotifyEnded();
  }

  if (!readyToResolve.IsEmpty()) {
    // Everything we queued for the graph from this thread until now, like
    // disconnecting our mirrors, is queued ahead of this. The graph runs it
    // also when it is shutting down.
    MOZ_ALWAYS_SUCCEEDS(
        graphTrack->GraphImpl()->Dispatch(NS_NewRunnableFunction(
            "MediaStreamTrack::TransferReady",
            [readyToResolve = std::move(readyToResolve), graphTrack]() mutable {
              readyToResolve.Resolve(graphTrack, __func__);
            })));
  }

  return data;
}

/* static */
already_AddRefed<MediaStreamTrack> MediaStreamTrack::FromTransferred(
    nsIGlobalObject* aGlobal, TransferredData* aData) {
  MOZ_ASSERT(aGlobal);
  // https://w3c.github.io/mediacapture-main/#transferable-mediastreamtrack
  // The MediaStreamTrack transfer-receiving steps, given dataHolder and track,
  // are:

  // 1. If the surrounding agent's agent cluster is not
  //    dataHolder.[[agentCluster]], then throw a "DataCloneError" DOMException.
  // Implicit, see Transfer().

  // 9. Initialize the underlying source of track to dataHolder.[[source]].
  // Done up front since the track constructor needs the source.
  RefPtr<SourceProxy> source;
  if (NS_IsMainThread()) {
    // A clone's async sink and holder are initialized by a runnable dispatched
    // to the main thread before any message carrying the clone, so they are by
    // now.
    source = SyncTrackSourceProxy::Create(&aData->mSource->Source(),
                                          aData->mHolder.forget(),
                                          aData->mReady.forget());
  } else {
    source = AsyncTrackSourceProxy::Create(aData);
    if (!source) {
      return nullptr;
    }
  }

  // 2. Initialize track.id to dataHolder.[[id]].
  // 3. Initialize track.kind to dataHolder.[[kind]].
  // 4. Initialize track.label to dataHolder.[[label]].
  //    The label is that of the source, see MediaStreamTrack::GetLabel.
  // 5. Initialize track.readyState to dataHolder.[[readyState]].
  // 6. Initialize track.enabled to dataHolder.[[enabled]].
  // 7. Initialize track.muted to dataHolder.[[muted]].
  // 8. Set track application-set content hint to dataHolder.[[contentHint]].
  //    contentHint is not implemented.
  // 10. Set track's constraints to dataHolder.[[constraints]].
  RefPtr<MediaStreamTrack> track;
  if (aData->mKind == MediaSegment::AUDIO) {
    track = AudioStreamTrack::Create(aGlobal, source, aData->mReadyState,
                                     aData->mMuted, aData->mConstraints);
  } else {
    track = VideoStreamTrack::Create(aGlobal, source, aData->mReadyState,
                                     aData->mMuted, aData->mConstraints);
  }
  track->AssignId(aData->mId);
  track->SetEnabled(aData->mEnabled);

  if (NS_IsMainThread()) {
    // A live track has connected to the real source in Init(), which now stays
    // alive without the async sink. An ended track did not connect.
    aData->mSource->End();
  }

  LOG(LogLevel::Info,
      ("MediaStreamTrack {} created from transfer, {}", fmt::ptr(track.get()),
       NS_IsMainThread() ? "on the main thread"
                         : "proxying to the main thread"));
  return track.forget();
}

void MediaStreamTrack::GetId(nsAString& aID) const { aID = mID; }

void MediaStreamTrack::SetEnabled(bool aEnabled) {
  LOG(LogLevel::Info, ("MediaStreamTrack {} {}", fmt::ptr(this),
                       aEnabled ? "Enabled" : "Disabled"));

  if (mEnabled == aEnabled) {
    return;
  }

  mEnabled = aEnabled;

  if (Ended()) {
    return;
  }

  // TODO(Bug 1991619): Apply the disabled mode to mTrack off the main thread.
  if (mTrackConnected && NS_IsMainThread()) {
    mTrack->SetDisabledTrackMode(mEnabled ? DisabledTrackMode::ENABLED
                                          : DisabledTrackMode::SILENCE_BLACK);
  }
  NotifyEnabledChanged();
}

void MediaStreamTrack::Stop() {
  LOG(LogLevel::Info, ("MediaStreamTrack {} Stop()", fmt::ptr(this)));

  if (Ended()) {
    LOG(LogLevel::Warning,
        ("MediaStreamTrack {} Already ended", fmt::ptr(this)));
    return;
  }

  SetReadyState(MediaStreamTrackState::Ended);

  NotifyEnded();
}

void MediaStreamTrack::GetCapabilities(MediaTrackCapabilities& aResult,
                                       CallerType aCallerType) {
  const SourceProxy& source = GetSource();
  aResult = source.Capabilities().ToMediaTrackCapabilities();
  if (!source.DeviceId().IsEmpty()) {
    aResult.mDeviceId.Construct(source.DeviceId());
    aResult.mGroupId.Construct(source.GroupId());
  }
}

void MediaStreamTrack::GetConstraints(dom::MediaTrackConstraints& aResult) {
  aResult = mConstraints;
}

void MediaStreamTrack::GetSettings(dom::MediaTrackSettings& aResult,
                                   CallerType aCallerType) {
  const SourceProxy& source = GetSource();
  aResult = source.Settings().ToMediaTrackSettings();
  if (!source.DeviceId().IsEmpty()) {
    aResult.mDeviceId.Construct(source.DeviceId());
    aResult.mGroupId.Construct(source.GroupId());
  }

  // Spoof values when privacy.resistFingerprinting is true.
  if (!nsContentUtils::ShouldResistFingerprinting(
          aCallerType, GetRelevantGlobal(), RFPTarget::StreamVideoFacingMode)) {
    return;
  }
  if (aResult.mFacingMode.WasPassed()) {
    aResult.mFacingMode.Value().AssignASCII(
        GetEnumString(VideoFacingModeEnum::User));
  }
}

already_AddRefed<Promise> MediaStreamTrack::ApplyConstraints(
    const MediaTrackConstraints& aConstraints, CallerType aCallerType,
    ErrorResult& aRv) {
  if (MOZ_LOG_TEST(gMediaStreamTrackLog, LogLevel::Info)) {
    nsString str;
    aConstraints.ToJSON(str);

    LOG(LogLevel::Info, ("MediaStreamTrack {} ApplyConstraints() with "
                         "constraints {}",
                         fmt::ptr(this), NS_ConvertUTF16toUTF8(str).get()));
  }

  RefPtr<Promise> promise = Promise::Create(GetRelevantGlobal(), aRv);
  if (aRv.Failed()) {
    return nullptr;
  }

  // Forward constraints to the source.
  //
  // After GetSource().ApplyConstraints succeeds (after it's been to
  // media-thread and back), and no sooner, do we set mConstraints to the newly
  // applied values.
  //
  // The source's settings reach this thread through state mirroring, which
  // tail dispatch orders ahead of this reaction, so that getSettings() is up
  // to date when the promise resolves.

  // Keep a reference to this, to make sure it's still here when we get back.
  RefPtr<MediaStreamTrack> self(this);
  GetSource()
      .ApplyConstraints(aConstraints, aCallerType)
      ->Then(
          mOwningThread, __func__,
          [this, self, promise, aConstraints](bool aDummy) {
            mConstraints = aConstraints;
            if (!IsGlobalCurrent()) {
              return;  // Leave Promise pending after navigation by design.
            }
            promise->MaybeResolve(false);
          },
          [this, self, promise](const RefPtr<MediaMgrError>& aError) {
            if (!IsGlobalCurrent()) {
              return;  // Leave Promise pending after navigation by design.
            }
            promise->MaybeReject(
                MakeRefPtr<MediaStreamError>(GetRelevantGlobal(), *aError));
          });
  return promise.forget();
}

bool MediaStreamTrack::IsGlobalCurrent() const {
  nsIGlobalObject* global = GetRelevantGlobal();
  if (!global) {
    return false;
  }
  if (nsGlobalWindowInner* window = GetOwnerWindow()) {
    return window->IsCurrentInnerWindow();
  }
  return !global->IsDying();
}

ProcessedMediaTrack* MediaStreamTrack::GetTrack() const {
  MOZ_DIAGNOSTIC_ASSERT(!Ended());
  // Null for a track on another thread until its holder's graph track is
  // available, see Init().
  return mTrack;
}

MediaTrackGraph* MediaStreamTrack::Graph() const {
  MOZ_DIAGNOSTIC_ASSERT(!Ended());
  return mTrack->Graph();
}

MediaTrackGraphImpl* MediaStreamTrack::GraphImpl() const {
  MOZ_DIAGNOSTIC_ASSERT(!Ended());
  return mTrack->GraphImpl();
}

void MediaStreamTrack::SetPrincipal(nsIPrincipal* aPrincipal) {
  if (aPrincipal == mPrincipal) {
    return;
  }
  mPrincipal = aPrincipal;

  LOG(LogLevel::Info,
      ("MediaStreamTrack {} principal changed to {}. Now: "
       "null={}, codebase={}, expanded={}, system={}",
       fmt::ptr(this), fmt::ptr(mPrincipal.get()),
       mPrincipal->GetIsNullPrincipal(), mPrincipal->GetIsContentPrincipal(),
       mPrincipal->GetIsExpandedPrincipal(), mPrincipal->IsSystemPrincipal()));
  for (PrincipalChangeObserver<MediaStreamTrack>* observer :
       mPrincipalChangeObservers) {
    observer->PrincipalChanged(this);
  }
}

void MediaStreamTrack::PrincipalChanged() {
  if (!NS_IsMainThread()) {
    // A track on a worker has no principal, see GetPrincipal().
    return;
  }
  mPendingPrincipal = GetSource().GetPrincipal();
  nsCOMPtr<nsIPrincipal> newPrincipal = mPrincipal;
  LOG(LogLevel::Info, ("MediaStreamTrack {} Principal changed on main thread "
                       "to {} (pending). Combining with existing principal {}.",
                       fmt::ptr(this), fmt::ptr(mPendingPrincipal.get()),
                       fmt::ptr(mPrincipal.get())));
  if (nsContentUtils::CombineResourcePrincipals(&newPrincipal,
                                                mPendingPrincipal)) {
    SetPrincipal(newPrincipal);
  }
}

/**
 * mTrackPrincipalHandle mirrors the PrincipalHandle of the media flowing
 * through the MediaTrackGraph, and the following applies:
 *
 * When the main thread principal for a MediaStreamTrack changes, its principal
 * will be set to the combination of the previous principal and the new one.
 *
 * As a PrincipalHandle change later happens on the MediaTrackGraph thread, we
 * will be notified. If the latest principal on main thread matches the
 * PrincipalHandle we just saw on MTG thread, we will set the track's principal
 * to the new one.
 *
 * We know at this point that the old principal has been flushed out and data
 * under it cannot leak to consumers.
 *
 * In case of multiple changes to the main thread state, the track's principal
 * will be a combination of its old principal and all the new ones until the
 * latest main thread principal matches the PrincipalHandle on the MTG thread.
 */
void MediaStreamTrack::OnPrincipalHandleChanged() {
  MOZ_ASSERT(NS_IsMainThread());
  const PrincipalHandle& newPrincipalHandle = mTrackPrincipalHandle;
  LOG(LogLevel::Info,
      ("MediaStreamTrack {} principalHandle changed on "
       "MediaTrackGraph thread to {}. Current principal: {}, "
       "pending: {}",
       fmt::ptr(this), fmt::ptr(GetPrincipalFromHandle(newPrincipalHandle)),
       fmt::ptr(mPrincipal.get()), fmt::ptr(mPendingPrincipal.get())));
  if (PrincipalHandleMatches(newPrincipalHandle, mPendingPrincipal)) {
    SetPrincipal(mPendingPrincipal);
    mPendingPrincipal = nullptr;
  }
}

void MediaStreamTrack::MutedChanged(bool aNewState) {
  NS_ASSERT_OWNINGTHREAD(MediaStreamTrack);

  /**
   * 4.3.1 Life-cycle and Media flow - Media flow
   * To set a track's muted state to newState, the User Agent MUST run the
   * following steps:
   *  1. Let track be the MediaStreamTrack in question.
   *  2. Set track's muted attribute to newState.
   *  3. If newState is true let eventName be mute, otherwise unmute.
   *  4. Fire a simple event named eventName on track.
   */

  if (mMuted == aNewState) {
    return;
  }

  LOG(LogLevel::Info, ("MediaStreamTrack {} became {}", fmt::ptr(this),
                       aNewState ? "muted" : "unmuted"));

  mMuted = aNewState;

  if (Ended()) {
    return;
  }

  nsString eventName = aNewState ? u"mute"_ns : u"unmute"_ns;
  DispatchTrustedEvent(eventName);
}

void MediaStreamTrack::ConstraintsChanged(
    const MediaTrackConstraints& aConstraints) {
  NS_ASSERT_OWNINGTHREAD(MediaStreamTrack);
  mConstraints = aConstraints;
}

void MediaStreamTrack::NotifyEnded() {
  MOZ_ASSERT(mReadyState == MediaStreamTrackState::Ended);

  for (const auto& consumer : mConsumers.Clone()) {
    if (consumer) {
      consumer->NotifyEnded(this);
    } else {
      MOZ_ASSERT_UNREACHABLE("A consumer was not explicitly removed");
      mConsumers.RemoveElement(consumer);
    }
  }
}

void MediaStreamTrack::NotifyEnabledChanged() {
  GetSource().TrackEnabledChanged();

  for (const auto& consumer : mConsumers.Clone()) {
    if (consumer) {
      consumer->NotifyEnabledChanged(this, Enabled());
    } else {
      MOZ_ASSERT_UNREACHABLE("A consumer was not explicitly removed");
      mConsumers.RemoveElement(consumer);
    }
  }
}

bool MediaStreamTrack::AddPrincipalChangeObserver(
    PrincipalChangeObserver<MediaStreamTrack>* aObserver) {
  MOZ_ASSERT(
      NS_IsMainThread(),
      "On workers principals must be read per frame, see GetPrincipal()");
  // XXX(Bug 1631371) Check if this should use a fallible operation as it
  // pretended earlier.
  mPrincipalChangeObservers.AppendElement(aObserver);
  return true;
}

bool MediaStreamTrack::RemovePrincipalChangeObserver(
    PrincipalChangeObserver<MediaStreamTrack>* aObserver) {
  MOZ_ASSERT(
      NS_IsMainThread(),
      "On workers principals must be read per frame, see GetPrincipal()");
  return mPrincipalChangeObservers.RemoveElement(aObserver);
}

void MediaStreamTrack::AddConsumer(MediaStreamTrackConsumer* aConsumer) {
  MOZ_ASSERT(!mConsumers.Contains(aConsumer));
  mConsumers.AppendElement(aConsumer);

  // Remove destroyed consumers for cleanliness
  while (mConsumers.RemoveElement(nullptr)) {
    MOZ_ASSERT_UNREACHABLE("A consumer was not explicitly removed");
  }
}

void MediaStreamTrack::RemoveConsumer(MediaStreamTrackConsumer* aConsumer) {
  mConsumers.RemoveElement(aConsumer);

  // Remove destroyed consumers for cleanliness
  while (mConsumers.RemoveElement(nullptr)) {
    MOZ_ASSERT_UNREACHABLE("A consumer was not explicitly removed");
  }
}

void MediaStreamTrack::SetReadyState(MediaStreamTrackState aState) {
  MOZ_ASSERT(!(mReadyState == MediaStreamTrackState::Ended &&
               aState == MediaStreamTrackState::Live),
             "We don't support overriding the ready state from ended to live");

  if (Ended()) {
    return;
  }

  if (mReadyState == MediaStreamTrackState::Live &&
      aState == MediaStreamTrackState::Ended) {
    // Stop borrowing mTrack before DisconnectSource(). That may let the graph
    // track's holder destroy it, and our mirrors and listeners must be gone
    // from it on the graph thread by then.
    mWatchManager.Shutdown();
    mReadyRequest.DisconnectIfExists();
    mPendingReady = nullptr;
    mTrackEnded.DisconnectIfConnected();
    mTrackPrincipalHandle.DisconnectIfConnected();
    RefPtr<ProcessedMediaTrack> connectedTrack;
    if (mTrackConnected) {
      connectedTrack = mTrack;
      for (const auto& listener : mTrackListeners) {
        mTrack->RemoveListener(listener);
      }
      for (const auto& listener : mDirectTrackListeners) {
        mTrack->RemoveDirectListener(listener);
      }
      mTrackConnected = false;
    }
    mTrack = nullptr;
    if (mSource) {
      mSource->DisconnectSource(connectedTrack);
    }
  }

  mReadyState = aState;
}

void MediaStreamTrack::OnTrackEnded() {
  NS_ASSERT_OWNINGTHREAD(MediaStreamTrack);
  MOZ_ASSERT(mTrackEnded);
  // OverrideEnded() fires "ended" synchronously to content JS after setting
  // [[ReadyState]], so call it from its own regular task.
  mOwningThread->Dispatch(NewRunnableMethod("MediaStreamTrack::OverrideEnded",
                                            this,
                                            &MediaStreamTrack::OverrideEnded));
}

void MediaStreamTrack::OverrideEnded() {
  NS_ASSERT_OWNINGTHREAD(MediaStreamTrack);

  if (Ended()) {
    return;
  }

  LOG(LogLevel::Info, ("MediaStreamTrack {} ended", fmt::ptr(this)));

  SetReadyState(MediaStreamTrackState::Ended);

  NotifyEnded();

  DispatchTrustedEvent(u"ended"_ns);
}

void MediaStreamTrack::AddListener(MediaTrackListener* aListener) {
  LOG(LogLevel::Debug, ("MediaStreamTrack {} adding listener {}",
                        fmt::ptr(this), fmt::ptr(aListener)));
  mTrackListeners.AppendElement(aListener);

  if (Ended() || !mTrackConnected || !NS_IsMainThread()) {
    // TODO(Bug 1991619): A track borrowing its graph track from another
    // thread's holder cannot talk to it yet.
    return;
  }
  mTrack->AddListener(aListener);
}

void MediaStreamTrack::RemoveListener(MediaTrackListener* aListener) {
  LOG(LogLevel::Debug, ("MediaStreamTrack {} removing listener {}",
                        fmt::ptr(this), fmt::ptr(aListener)));
  mTrackListeners.RemoveElement(aListener);

  if (Ended() || !mTrackConnected || !NS_IsMainThread()) {
    return;
  }
  mTrack->RemoveListener(aListener);
}

void MediaStreamTrack::AddDirectListener(DirectMediaTrackListener* aListener) {
  LOG(LogLevel::Debug,
      ("MediaStreamTrack {} ({}) adding direct listener {} to "
       "track {}",
       fmt::ptr(this), AsAudioStreamTrack() ? "audio" : "video",
       fmt::ptr(aListener), fmt::ptr(mTrack.get())));
  mDirectTrackListeners.AppendElement(aListener);

  if (Ended() || !mTrackConnected || !NS_IsMainThread()) {
    // TODO(Bug 1991619): A track borrowing its graph track from another
    // thread's holder cannot talk to it yet.
    return;
  }
  mTrack->AddDirectListener(aListener);
}

void MediaStreamTrack::RemoveDirectListener(
    DirectMediaTrackListener* aListener) {
  LOG(LogLevel::Debug,
      ("MediaStreamTrack {} removing direct listener {} from track {}",
       fmt::ptr(this), fmt::ptr(aListener), fmt::ptr(mTrack.get())));
  mDirectTrackListeners.RemoveElement(aListener);

  if (Ended() || !mTrackConnected || !NS_IsMainThread()) {
    return;
  }
  mTrack->RemoveDirectListener(aListener);
}

already_AddRefed<MediaInputPort> MediaStreamTrack::ForwardTrackContentsTo(
    ProcessedMediaTrack* aTrack) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_RELEASE_ASSERT(aTrack);
  return aTrack->AllocateInputPort(mTrack);
}

}  // namespace mozilla::dom

#undef LOG
