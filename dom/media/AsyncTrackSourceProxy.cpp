/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "AsyncTrackSourceProxy.h"

#include "MediaStreamError.h"
#include "MediaTrackGraphImpl.h"
#include "mozilla/AbstractThread.h"
#include "mozilla/AppShutdown.h"
#include "mozilla/Logging.h"
#include "mozilla/dom/WorkerCommon.h"
#include "mozilla/dom/WorkerPrivate.h"
#include "mozilla/dom/WorkerRef.h"
#include "nsThreadUtils.h"

extern mozilla::LazyLogModule gMediaStreamTrackLog;
#undef LOG
#define LOG(type, ...) \
  MOZ_LOG_FMT(gMediaStreamTrackLog, type, MOZ_LOG_EXPAND_ARGS __VA_ARGS__)

namespace mozilla::dom {

NS_IMPL_ISUPPORTS0(AsyncTrackSourceProxy)

/* static */
already_AddRefed<AsyncTrackSourceSink> AsyncTrackSourceSink::Create(
    MediaStreamTrackSource* aSource, GraphTrackHolder* aHolder, bool aEnabled,
    bool aMuted) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(aSource);
  RefPtr<AsyncTrackSourceSink> sink = new AsyncTrackSourceSink(
      aSource, aEnabled, aMuted, /* aEnded = */ !aHolder);
  if (aHolder) {
    sink->Connect(*aHolder);
  }
  return sink.forget();
}

/* static */
already_AddRefed<AsyncTrackSourceSink> AsyncTrackSourceSink::CreateClone(
    AsyncTrackSourceSink* aOriginal, GraphTrackHolder* aOriginalHolder,
    GraphTrackHolder* aHolder, bool aEnabled, bool aMuted) {
  MOZ_ASSERT(aOriginal);
  MOZ_ASSERT(!aOriginalHolder == !aHolder);
  RefPtr<AsyncTrackSourceSink> sink =
      new AsyncTrackSourceSink(nullptr, aEnabled, aMuted, /* aEnded = */ false);
  LOG(LogLevel::Debug,
      ("AsyncTrackSourceSink {} created as pending clone of {}",
       fmt::ptr(sink.get()), fmt::ptr(aOriginal)));
  // The dispatch fails only during shutdown, when a sink that stays
  // pending is harmless as nothing needs its graph track any more.
  (void)NS_DispatchToMainThread(NS_NewRunnableFunction(
      "AsyncTrackSourceSink::InitializeClone",
      [sink, original = RefPtr(aOriginal),
       originalHolder = RefPtr(aOriginalHolder), holder = RefPtr(aHolder)] {
        sink->InitializeClone(original, originalHolder, holder);
      }));
  return sink.forget();
}

AsyncTrackSourceSink::AsyncTrackSourceSink(MediaStreamTrackSource* aSource,
                                           bool aEnabled, bool aMuted,
                                           bool aEnded)
    : mSource(aSource),
      mWatchManager(this, AbstractThread::MainThread()),
      mTrackEnded(AbstractThread::MainThread(), false,
                  "AsyncTrackSourceSink::mTrackEnded"),
      mMuted(AbstractThread::MainThread(), aMuted,
             "AsyncTrackSourceSink::mMuted"),
      mEnded(AbstractThread::MainThread(), aEnded,
             "AsyncTrackSourceSink::mEnded"),
      mSourceCanonicals(AbstractThread::MainThread(), SourceCanonicals(),
                        "AsyncTrackSourceSink::mSourceCanonicals"),
      mEnabled(aEnabled) {
  LOG(LogLevel::Info,
      ("AsyncTrackSourceSink {} created for source {}{}", fmt::ptr(this),
       fmt::ptr(aSource), aEnded ? ", ended" : ""));
}

void AsyncTrackSourceSink::Connect(const GraphTrackHolder& aHolder) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(mSource);
  ProcessedMediaTrack* graphTrack = aHolder.GraphTrack();
  MOZ_ASSERT(graphTrack);
  mTrackEnded.Connect(&graphTrack->CanonicalEnded());
  mWatchManager.Watch(mTrackEnded, &AsyncTrackSourceSink::OnTrackEnded);
  mSource->RegisterSink(this);
  mSourceCanonicals =
      SourceCanonicals{.mSettings = &mSource->CanonicalSettings(),
                       .mCapabilities = &mSource->CanonicalCapabilities()};
  mSource->SinkEnabledStateChanged();
}

void AsyncTrackSourceSink::InitializeClone(AsyncTrackSourceSink* aOriginal,
                                           GraphTrackHolder* aOriginalHolder,
                                           GraphTrackHolder* aHolder) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(!mSource);
  MOZ_ASSERT(aOriginal->mSource, "A sink keeps its source once initialized");
  ProcessedMediaTrack* originalTrack =
      aOriginalHolder ? aOriginalHolder->GraphTrack() : nullptr;
  if (!originalTrack) {
    // The original has no graph track, because it was created or transferred
    // ended or its holder has shut down, so the clone starts out ended.
    LOG(LogLevel::Info,
        ("AsyncTrackSourceSink {} cannot clone {}: it has no graph track",
         fmt::ptr(this), fmt::ptr(aOriginal)));
    End();
    mSource = aOriginal->mSource;
    return;
  }
  MOZ_ASSERT(!originalTrack->IsDestroyed());
  if (aOriginal->mEnded.Ref() || aOriginal->mSource->Track()->IsDestroyed()) {
    // The original's producer has stopped, so the clone ends, without
    // registering as a sink since the source will not notify one registering
    // now. Its holder still gets a graph track, without input, because the
    // clone on the worker is live until it learns that it has ended, and may be
    // transferred while live. A live track's holder must have a graph track,
    // see SyncTrackSourceProxy and the Available() waiters.
    LOG(LogLevel::Info,
        ("AsyncTrackSourceSink {} cloning {}: it is ended, so we end too",
         fmt::ptr(this), fmt::ptr(aOriginal)));
    aHolder->InitializePending(originalTrack->mType, originalTrack->Graph(),
                               nullptr);
    End();
    mSource = aOriginal->mSource;
    return;
  }

  LOG(LogLevel::Debug, ("AsyncTrackSourceSink {} cloning sink {}",
                        fmt::ptr(this), fmt::ptr(aOriginal)));
  RefPtr<MediaStreamTrackSource> source = aOriginal->mSource->Clone();
  if (!source) {
    // The source does not support independent clones. Share it.
    source = aOriginal->mSource;
  }
  aHolder->InitializePending(source->Track()->mType, originalTrack->Graph(),
                             source->Track());
  mSource = std::move(source);
  Connect(*aHolder);
}

AsyncTrackSourceSink::~AsyncTrackSourceSink() {
  MOZ_ASSERT(NS_IsMainThread());
  LOG(LogLevel::Debug, ("AsyncTrackSourceSink {} destroyed", fmt::ptr(this)));
  End();
}

void AsyncTrackSourceSink::SetEnabled(bool aEnabled) {
  MOZ_ASSERT(NS_IsMainThread());
  if (mEnabled == aEnabled) {
    return;
  }
  mEnabled = aEnabled;
  if (mEnded.Ref() || !mSource) {
    return;
  }
  mSource->SinkEnabledStateChanged();
}

void AsyncTrackSourceSink::MutedChanged(bool aNewState) {
  MOZ_ASSERT(NS_IsMainThread());
  mMuted = aNewState;
}

void AsyncTrackSourceSink::OverrideEnded() {
  MOZ_ASSERT(NS_IsMainThread());
  End();
}

void AsyncTrackSourceSink::OnTrackEnded() {
  MOZ_ASSERT(NS_IsMainThread());
  if (!mTrackEnded) {
    // The mirror was seeded with the track's initial state.
    return;
  }
  End();
}

void AsyncTrackSourceSink::End() {
  MOZ_ASSERT(NS_IsMainThread());
  if (mEnded.Ref()) {
    return;
  }
  LOG(LogLevel::Info, ("AsyncTrackSourceSink {} ended", fmt::ptr(this)));
  // The final shutdown cycle collection runs after
  // AbstractThread::ShutdownMainThread(), and nothing mirrors the sink's
  // Canonicals by then.
  MOZ_ASSERT(AbstractThread::GetCurrent() ||
             AppShutdown::IsInOrBeyond(ShutdownPhase::XPCOMShutdownFinal));
  if (AbstractThread::GetCurrent()) {
    mEnded = true;
  }
  if (mSource) {
    mSource->UnregisterSink(this);
  }
  mWatchManager.Shutdown();
  mTrackEnded.DisconnectIfConnected();
}

/* static */
already_AddRefed<AsyncTrackSourceProxy> AsyncTrackSourceProxy::Create(
    MediaStreamTrack::TransferredData* aData) {
  RefPtr<AsyncTrackSourceProxy> source = new AsyncTrackSourceProxy(
      aData->mSource.forget(), aData->mHolder.forget(), aData->mLabel,
      aData->mMediaSource, aData->mHasAlpha, aData->mMuted, aData->mSettings,
      aData->mCapabilities, aData->mDeviceId, aData->mGroupId,
      aData->mReady.forget());

  if (aData->mReadyState == MediaStreamTrackState::Ended) {
    // An ended track never registers with the source, so there is nothing to
    // keep alive or mirror. We only keep the async sink, to pass it on.
    source->mDetached = true;
    return source.forget();
  }

  if (!source->Init(aData->mEnabled)) {
    return nullptr;
  }
  return source.forget();
}

// The current thread's AbstractThread must exist before we are created.
AsyncTrackSourceProxy::AsyncTrackSourceProxy(
    already_AddRefed<AsyncTrackSourceSink> aSink,
    already_AddRefed<GraphTrackHolder> aHolder, const nsAString& aLabel,
    MediaSourceEnum aMediaSource, bool aHasAlpha, bool aMuted,
    const MediaStreamTrackSourceSettings& aSettings,
    const MediaStreamTrackSourceCapabilities& aCapabilities,
    const nsAString& aDeviceId, const nsAString& aGroupId,
    already_AddRefed<GraphTrackPromise> aReady)
    : mHolder(aHolder),
      mSink(aSink),
      mOwningThread(AbstractThread::GetCurrent()),
      mLabel(aLabel),
      mDeviceId(aDeviceId),
      mGroupId(aGroupId),
      mMediaSource(aMediaSource),
      mHasAlpha(aHasAlpha),
      mWatchManager(this, mOwningThread),
      mMuted(mOwningThread, aMuted, "AsyncTrackSourceProxy::mMuted"),
      mEnded(mOwningThread, false, "AsyncTrackSourceProxy::mEnded"),
      mSourceCanonicals(mOwningThread, SourceCanonicals(),
                        "AsyncTrackSourceProxy::mSourceCanonicals"),
      mSettings(mOwningThread, aSettings, "AsyncTrackSourceProxy::mSettings"),
      mCapabilities(mOwningThread, aCapabilities,
                    "AsyncTrackSourceProxy::mCapabilities"),
      mReady(aReady) {
  MOZ_ASSERT(mSink);
  MOZ_ASSERT(IsCurrentThreadRunningWorker());
  LOG(LogLevel::Info,
      ("AsyncTrackSourceProxy {} created for sink {} and holder {}",
       fmt::ptr(this), fmt::ptr(mSink.get()), fmt::ptr(mHolder.get())));
}

AsyncTrackSourceProxy::~AsyncTrackSourceProxy() { DisconnectSource(nullptr); }

bool AsyncTrackSourceProxy::Init(bool aEnabled) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  MOZ_ASSERT(!mDetached);

  if (WorkerPrivate* workerPrivate = GetCurrentThreadWorkerPrivate()) {
    RefPtr<StrongWorkerRef> workerRef = StrongWorkerRef::Create(
        workerPrivate, "AsyncTrackSourceProxy", [self = RefPtr{this}] {
          LOG(LogLevel::Info, ("AsyncTrackSourceProxy {} worker is going away",
                               fmt::ptr(self.get())));
          // End our track from a regular task rather than from this
          // WorkerControlRunnable, so that what it dispatches to the graph
          // when disconnecting from it goes out in order with what
          // DisconnectSource() dispatches. mWorkerRef keeps the worker running
          // until DisconnectSource() has released it.
          self->mOwningThread->Dispatch(NS_NewRunnableFunction(
              "AsyncTrackSourceProxy::WorkerShutdown", [self] {
                if (self->mTrack) {
                  SourceProxy::OverrideEnded(self->mTrack.get());
                }
                MOZ_ASSERT(!self->mTrack);
                self->DisconnectSource(nullptr);
              }));
        });
    if (NS_WARN_IF(!workerRef)) {
      mDetached = true;
      return false;
    }
    mWorkerRef = new ThreadSafeWorkerRef(workerRef);
  }

  SetEnabled(aEnabled);
  mMuted.Connect(mSink->CanonicalMuted());
  mWatchManager.Watch(mMuted, &AsyncTrackSourceProxy::OnMutedChanged);
  mEnded.Connect(mSink->CanonicalEnded());
  mWatchManager.Watch(mEnded, &AsyncTrackSourceProxy::OnEnded);
  mSourceCanonicals.Connect(mSink->CanonicalSourceCanonicals());
  mWatchManager.Watch(mSourceCanonicals,
                      &AsyncTrackSourceProxy::OnSourceCanonicalsChanged);
  return true;
}

void AsyncTrackSourceProxy::SetEnabled(bool aEnabled) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  // The dispatch fails only during shutdown, when the sources are shut down
  // too and there is no enabled state left to follow.
  (void)NS_DispatchToMainThread(NS_NewRunnableFunction(
      "AsyncTrackSourceProxy::SetEnabled",
      [sink = mSink, aEnabled] { sink->SetEnabled(aEnabled); }));
}

MediaStreamTrack::SourceProxy::TransferredSource
AsyncTrackSourceProxy::TransferSource(bool aMuted) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  // A track transferred again stays tied to the original source only. The
  // async sink and the holder carry on with the new owner, and must not shut
  // down when our track ends as part of the transfer. An ended track has no
  // holder.
  mSourceTransferred = true;
  return {mSink, std::move(mHolder)};
}

RefPtr<MediaStreamTrack::SourceProxy> AsyncTrackSourceProxy::Clone() {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  // The cloned track starts out enabled and sets its own state through the
  // clone once created, see MediaStreamTrack::CloneInternal.
  // Without a holder our track has ended, and so will the clone.
  RefPtr<GraphTrackHolder> holder =
      mHolder ? GraphTrackHolder::CreatePending() : nullptr;
  RefPtr<AsyncTrackSourceSink> sink = AsyncTrackSourceSink::CreateClone(
      mSink, mHolder, holder, /* aEnabled = */ true, mMuted);
  RefPtr<GraphTrackPromise> ready = holder ? holder->Available() : nullptr;
  RefPtr<AsyncTrackSourceProxy> clone = new AsyncTrackSourceProxy(
      sink.forget(), holder.forget(), mLabel, mMediaSource, mHasAlpha, mMuted,
      Settings(), Capabilities(), mDeviceId, mGroupId, ready.forget());
  if (mDetached) {
    MOZ_ASSERT(!mTrack);
    // Our track has ended, and so will the clone.
    clone->mDetached = true;
    return clone;
  }
  if (!clone->Init(/* aEnabled = */ true)) {
    // The worker is shutting down, and the clone is detached.
    return clone;
  }
  LOG(LogLevel::Info, ("AsyncTrackSourceProxy {} cloned into {}",
                       fmt::ptr(this), fmt::ptr(clone.get())));
  return clone;
}

MediaStreamTrack::SourceProxy::ConnectedSource
AsyncTrackSourceProxy::ConnectSource(MediaStreamTrack* aTrack) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  MOZ_ASSERT(!mTrack);
  if (mDetached) {
    // The worker is shutting down. Our track never connects.
    return {nullptr,
            GraphTrackPromise::CreateAndReject(NS_ERROR_ABORT, __func__)};
  }
  mTrack = aTrack;
  LOG(LogLevel::Debug,
      ("AsyncTrackSourceProxy {} giving track {} to wait for its graph track",
       fmt::ptr(this), fmt::ptr(aTrack)));
  MOZ_ASSERT(mReady);
  return {nullptr, std::move(mReady)};
}

void AsyncTrackSourceProxy::DisconnectSource(
    ProcessedMediaTrack* aConnectedTrack) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  if (mDetached) {
    MOZ_ASSERT(!mTrack);
    return;
  }
  mDetached = true;
  mTrack = nullptr;
  LOG(LogLevel::Info, ("AsyncTrackSourceProxy {} detaching", fmt::ptr(this)));
  // mTrack no longer keeps the original source alive. Whether it stops is up
  // to its remaining sinks, once the async sink has unregistered from it.
  mWatchManager.Shutdown();
  for (PendingApplyConstraints& p : std::exchange(
           mPendingApplyConstraints, nsTArray<PendingApplyConstraints>())) {
    p.mHolder.Resolve(false, __func__);
  }
  mMuted.DisconnectIfConnected();
  mEnded.DisconnectIfConnected();
  mSourceCanonicals.DisconnectIfConnected();
  mSettings.DisconnectIfConnected();
  mCapabilities.DisconnectIfConnected();
  if (!mSourceTransferred) {
    // The dispatch fails only during shutdown, when the sink and the
    // holder shut down with the graph anyway.
    auto shutdownSource = [sink = mSink, holder = std::move(mHolder)] {
      (void)NS_DispatchToMainThread(NS_NewRunnableFunction(
          "AsyncTrackSourceProxy::ShutdownSource", [sink, holder] {
            sink->End();
            if (holder) {
              holder->Shutdown();
            }
          }));
    };
    if (aConnectedTrack) {
      // Shutting down the holder destroys the graph track our track borrowed.
      // Its mirrors of it disconnect through a dispatch to the graph thread, so
      // shut the holder down through a dispatch to the graph thread too, queued
      // behind those. That guarantees the mirrors are gone from the graph track
      // before it can be destroyed.
      RefPtr<MediaTrackGraphImpl> graph = aConnectedTrack->GraphImpl();
      // The graph runs this even if it is shutting down.
      MOZ_ALWAYS_SUCCEEDS(graph->Dispatch(NS_NewRunnableFunction(
          "AsyncTrackSourceProxy::ShutdownSource", shutdownSource)));
    } else {
      shutdownSource();
    }
  }
  if (mWorkerRef) {
    // Producers on other threads, the graph thread for our track's mirror of
    // the graph track, can dispatch updates to our mirrors until they have
    // processed the disconnections above. Hold the worker until a round trip
    // through each, queued behind those, is back on this thread.
    auto roundTrip = [&](AbstractThread* aThread) {
      InvokeAsync(
          aThread, __func__,
          [] { return GenericPromise::CreateAndResolve(true, __func__); })
          ->Then(mOwningThread, __func__,
                 [workerRef = mWorkerRef](
                     const GenericPromise::ResolveOrRejectValue&) {});
    };
    roundTrip(AbstractThread::MainThread());
    if (aConnectedTrack) {
      roundTrip(aConnectedTrack->GraphImpl());
    }
    mWorkerRef = nullptr;
  }
}

void AsyncTrackSourceProxy::TrackEnabledChanged() {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  // mTrack is set exactly while attached. Before ConnectSource() the track is
  // still being created and cannot call this yet.
  MOZ_ASSERT(mDetached == !mTrack);
  if (mDetached) {
    return;
  }
  SetEnabled(mTrack->Enabled());
}

RefPtr<MediaStreamTrack::SourceProxy::ApplyConstraintsPromise>
AsyncTrackSourceProxy::ApplyConstraints(
    const MediaTrackConstraints& aConstraints, CallerType aCallerType) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  if (mDetached) {
    MOZ_ASSERT(!mTrack);
    // Our track has ended. There is no observable outcome, so pretend we
    // succeeded, like LocalTrackSource does.
    return ApplyConstraintsPromise::CreateAndResolve(false, __func__);
  }
  if (mSourceReady) {
    return ProxyApplyConstraints(aConstraints, aCallerType);
  }
  // The settings mirror must connect to the source's Canonical before the
  // request reaches the main thread, so that the settings it results in are
  // mirrored here ahead of the resolution. Queue until then.
  PendingApplyConstraints& pending = *mPendingApplyConstraints.EmplaceBack(
      MediaTrackConstraints(aConstraints), aCallerType);
  return pending.mHolder.Ensure(__func__);
}

RefPtr<MediaStreamTrack::SourceProxy::ApplyConstraintsPromise>
AsyncTrackSourceProxy::ProxyApplyConstraints(
    const MediaTrackConstraints& aConstraints, CallerType aCallerType) {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  MOZ_ASSERT(!mDetached);
  MOZ_ASSERT(mSourceReady);
  return InvokeAsync(
             AbstractThread::MainThread(), __func__,
             [sink = mSink, constraints = MediaTrackConstraints(aConstraints),
              aCallerType]() -> RefPtr<ApplyConstraintsPromise> {
               MediaStreamTrackSource& source = sink->Source();
               // The source notifies its sinks of the new constraints and
               // settings from a Then() on the main thread's AbstractThread
               // when this resolves, which updates the settings Canonical.
               // Reacting from a later Then() on that same AbstractThread
               // makes tail dispatch order the mirror update ahead of our
               // resolution on the caller's thread, so getSettings() is up to
               // date.
               return source.ApplyConstraints(constraints, aCallerType)
                   ->Then(
                       AbstractThread::MainThread(), __func__,
                       [](const ApplyConstraintsPromise::ResolveOrRejectValue&
                              aValue) {
                         return ApplyConstraintsPromise::
                             CreateAndResolveOrReject(aValue, __func__);
                       });
             })
      // Resolve on this thread's AbstractThread, so that tail dispatch orders
      // the mirror updates ahead of the resolution, while holding the worker
      // alive so the result is guaranteed to land here.
      ->Then(mOwningThread, __func__,
             [workerRef = mWorkerRef](
                 const ApplyConstraintsPromise::ResolveOrRejectValue& aValue) {
               return ApplyConstraintsPromise::CreateAndResolveOrReject(
                   aValue, __func__);
             });
}

void AsyncTrackSourceProxy::OnMutedChanged() {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  if (mTrack) {
    SourceProxy::MutedChanged(mTrack.get(), mMuted);
  }
}

void AsyncTrackSourceProxy::OnEnded() {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  if (!mEnded) {
    return;
  }
  if (mTrack) {
    SourceProxy::OverrideEnded(mTrack.get());
  }
}

void AsyncTrackSourceProxy::OnSourceCanonicalsChanged() {
  NS_ASSERT_OWNINGTHREAD(AsyncTrackSourceProxy);
  const SourceCanonicals& state = mSourceCanonicals.Ref();
  if (!state.mSettings) {
    return;
  }
  MOZ_ASSERT(!mSourceReady, "The sink's source is set once");
  mSourceReady = true;
  LOG(LogLevel::Debug,
      ("AsyncTrackSourceProxy {} source ready", fmt::ptr(this)));
  mSettings.Connect(state.mSettings);
  mCapabilities.Connect(state.mCapabilities);
  // ProxyApplyConstraints() ends with a Then() on mOwningThread, so ChainTo
  // settles the page's promise on this thread, and tail dispatch still orders
  // the settings mirror update ahead of it.
  for (PendingApplyConstraints& p : std::exchange(
           mPendingApplyConstraints, nsTArray<PendingApplyConstraints>())) {
    ProxyApplyConstraints(p.mConstraints, p.mCallerType)
        ->ChainTo(p.mHolder.Steal(), __func__);
  }
}

}  // namespace mozilla::dom

#undef LOG
