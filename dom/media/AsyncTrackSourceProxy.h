/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_ASYNCTRACKSOURCEPROXY_H_
#define DOM_MEDIA_ASYNCTRACKSOURCEPROXY_H_

#include "GraphTrackHolder.h"
#include "MediaStreamTrack.h"
#include "mozilla/StateMirroring.h"
#include "mozilla/StateWatching.h"

namespace mozilla::dom {

class ThreadSafeWorkerRef;

/**
 * The real source's sink, on the source's thread, for a track that reaches its
 * source asynchronously: in flight or on another thread. It keeps the source
 * tied to the track as if the track was created in the source's global, per the
 * MediaStreamTrack transfer steps in
 * https://w3c.github.io/mediacapture-main/#transferable-mediastreamtrack
 *
 * It is not the AsyncTrackSourceProxy itself, because a sink is called
 * synchronously on the source's thread, and the proxy lives on the track's
 * thread. GraphTrackHolder only owns graph objects.
 *
 * The source proxy of the transferring track creates it at transfer. It
 * registers as a sink of the real source before the track unregisters its own,
 * so that the source stays alive. It follows the enabled
 * state of the track on the other thread, and publishes the state of the track
 * through Canonicals for it to mirror. It ends when the source ends, or when
 * the graph track of the track ends, which is the graph track of the holder
 * that it is given.
 *
 * The AsyncTrackSourceProxy that the sink is transferred to owns it and
 * hands it on when the track is transferred again. When the track is
 * transferred to the main thread, the TransferredData holds it until the new
 * track has connected to the real source, when
 * MediaStreamTrack::FromTransferred() ends it, see End(). A clone of a
 * transferred track on a worker gets a sink that is pending until it is
 * initialized on the main thread as a clone of the original's, see
 * CreateClone().
 *
 * It is refcounted thread-safely, may be AddRefed and Released on
 * any thread and is destroyed on the main thread when the last reference is
 * released. Everything else is main thread only.
 *
 * TODO(Bug 1991618): The sink always lives on the main thread, as does
 * the source. For a source owned by a worker, e.g., a VideoTrackGenerator in a
 * worker whose track is transferred to the main thread or another worker, the
 * sink would live on the source's thread, while GraphTrackHolder stays
 * on the main thread.
 */
class AsyncTrackSourceSink final : public MediaStreamTrackSource::Sink {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING_WITH_DELETE_ON_MAIN_THREAD(
      AsyncTrackSourceSink)

  /**
   * What the sink provides to the track on another thread: the
   * Canonicals of the sink's source. Null unless the sink is live.
   */
  struct SourceCanonicals {
    RefPtr<AbstractCanonical<MediaStreamTrackSourceSettings>> mSettings;
    RefPtr<AbstractCanonical<MediaStreamTrackSourceCapabilities>> mCapabilities;
    bool operator==(const SourceCanonicals&) const = default;
  };

  /**
   * Makes the sink a sink of aSource, on behalf of the track on the other
   * thread that is being transferred. aHolder is the track's holder, which is
   * null if the track has ended, in which case the sink is ended and not
   * registered. aEnabled and aMuted are the track's states, the latter of
   * which the source does not expose itself. Takes a reference to aSource,
   * which is the source of the transferred track even if the sink has ended,
   * until destroyed.
   */
  static already_AddRefed<AsyncTrackSourceSink> Create(
      MediaStreamTrackSource* aSource, GraphTrackHolder* aHolder, bool aEnabled,
      bool aMuted);

  /**
   * Creates a pending sink for the clone of a track on another thread whose
   * sink and holder are aOriginal and aOriginalHolder, with aHolder, the
   * clone's pending holder. Any thread. aEnabled and aMuted are the clone's
   * states, which CanonicalMuted() reports until the sink is initialized on the
   * main thread, by cloning aOriginal's source where it supports that,
   * registering with it, and giving aHolder its graph track. A clone of an
   * ended original ends at once, without registering, and gets a graph track
   * without input in the original's graph, unless the original has no holder,
   * in which case aHolder is null too and the clone is ended.
   */
  static already_AddRefed<AsyncTrackSourceSink> CreateClone(
      AsyncTrackSourceSink* aOriginal, GraphTrackHolder* aOriginalHolder,
      GraphTrackHolder* aHolder, bool aEnabled, bool aMuted);

  /**
   * Ends the sink if live, which unregisters it as sink and stops
   * mirroring the graph track, and publishes that it ended. Idempotent. The
   * owner keeps its reference, which keeps the source, also for a track that is
   * transferred on. This must happen before the holder of the graph track shuts
   * down.
   */
  void End();

  /**
   * The source of the transferred track.
   */
  MediaStreamTrackSource& Source() const {
    MOZ_ASSERT(NS_IsMainThread());
    MOZ_ASSERT(mSource);
    return *mSource;
  }
  bool Ended() const {
    MOZ_ASSERT(NS_IsMainThread());
    return mEnded.Ref();
  }

  /**
   * Sets the enabled state of the track tied to this sink, which the source
   * follows if the sink is live.
   */
  void SetEnabled(bool aEnabled);

  // The sink's state, owned by the main thread, for the track on another
  // thread to mirror. The accessors may be called from any thread.
  AbstractCanonical<bool>* CanonicalMuted() { return &mMuted; }
  AbstractCanonical<bool>* CanonicalEnded() { return &mEnded; }
  AbstractCanonical<SourceCanonicals>* CanonicalSourceCanonicals() {
    return &mSourceCanonicals;
  }

  // MediaStreamTrackSource::Sink
  bool KeepsSourceAlive() const override { return true; }
  bool Enabled() const override {
    MOZ_ASSERT(NS_IsMainThread());
    return mEnabled;
  }
  // Not forwarded. The track on the other thread has no principal. Consumers
  // there check the PrincipalHandle of the data in the MediaTrackGraph.
  void PrincipalChanged() override {}
  void MutedChanged(bool aNewState) override;
  void ConstraintsChanged(const MediaTrackConstraints& aConstraints) override {}
  void OverrideEnded() override;

 private:
  // aSource is null for a pending sink. A sink is created ended
  // if there is no graph track to connect to.
  AsyncTrackSourceSink(MediaStreamTrackSource* aSource, bool aEnabled,
                       bool aMuted, bool aEnded);

  ~AsyncTrackSourceSink();

  /**
   * Makes the sink live: registers with mSource, publishes its Canonicals, and
   * ends when the graph track of aHolder, the track's holder, ends.
   */
  void Connect(const GraphTrackHolder& aHolder);

  // Initializes a pending sink and aHolder as a clone of aOriginal and
  // aOriginalHolder. Main thread.
  void InitializeClone(AsyncTrackSourceSink* aOriginal,
                       GraphTrackHolder* aOriginalHolder,
                       GraphTrackHolder* aHolder);

  // Called on the main thread when mTrackEnded changes.
  void OnTrackEnded();

  // Invisible to the cycle collector, which therefore cannot unlink the source
  // through us. We must drop it once no track needs it.
  RefPtr<MediaStreamTrackSource> mSource;
  WatchManager<AsyncTrackSourceSink> mWatchManager;
  // Mirrors the graph track's ended state from the MediaTrackGraph while live.
  Mirror<bool> mTrackEnded;
  Canonical<bool> mMuted;
  // Whether we have ended. See End().
  Canonical<bool> mEnded;
  Canonical<SourceCanonicals> mSourceCanonicals;
  bool mEnabled;
};

/**
 * The MediaStreamTrack::SourceProxy of MediaStreamTracks that were transferred
 * to a thread other than the main thread, i.e., to a dedicated worker, and of
 * their clones. It is the asynchronous counterpart of SyncTrackSourceProxy,
 * with the same ownership and responsibilities, but reaches the real source
 * asynchronously, through the thread that owns it. It lives on the receiving
 * thread and proxies to the main-thread AsyncTrackSourceSink and
 * GraphTrackHolder that came with the track, so that the original global stays
 * in control of the source per
 * https://w3c.github.io/mediacapture-main/#transferable-mediastreamtrack
 *
 * The state of the AsyncTrackSourceSink arrives through Mirrors of its
 * Canonicals and is forwarded to our track. Our track gets the graph track it
 * borrows from the holder, see ConnectSource(), and mirrors its state from the
 * MediaTrackGraph itself. Settings and capabilities are mirrored from the real
 * source once the async sink has them. Requests from our track, i.e., its
 * enabled state and constraints, are dispatched to the main thread, which hands
 * them to the async sink.
 *
 * Cloning creates a new AsyncTrackSourceProxy with a pending async sink and
 * holder, which are initialized on the main thread as a clone of ours.
 *
 * We own the async sink and the holder, unless our track was transferred
 * ended, until we detach. When our track stops (by JS) or ends (from the
 * source), we disconnect from the async sink, have it end, and have the holder
 * shut down. The async sink and the holder move on to the next owner when the
 * track is transferred, in which case they stay alive and the async sink stays
 * registered with the original source. See TransferSource().
 *
 * Worker shutdown: on a worker thread this holds a StrongWorkerRef, through a
 * ThreadSafeWorkerRef, until it has detached from the async sink and the round
 * trips through the producer threads that DisconnectSource() starts are back on
 * the worker, which is when no producer can dispatch updates to our mirrors any
 * more. The WorkerRef callback ends our track and detaches from a task on the
 * worker, which the ref keeps running for, after which nothing may touch the
 * worker thread again on this source's behalf.
 *
 * Asynchronous round trips to the main thread or the graph started from this
 * thread follow one of two patterns:
 * - Handlers whose result must land, like the outcome of applyConstraints(),
 *   capture mWorkerRef. The worker's run loop keeps going until the handler has
 *   run, and the worker will not have been destroyed underneath it.
 * - Handlers that may be dropped once we are detached track their request in a
 *   MozPromiseRequestHolder and are disconnected in DisconnectSource(), rather
 *   than relying on the dispatch failing.
 */
class AsyncTrackSourceProxy final : public MediaStreamTrack::SourceProxy {
 public:
  NS_DECL_ISUPPORTS

  /**
   * Creates a source on the current thread for the transferred track described
   * by aData, taking its async sink and holder. Returns nullptr if the current
   * worker is already shutting down.
   */
  static already_AddRefed<AsyncTrackSourceProxy> Create(
      MediaStreamTrack::TransferredData* aData);

  // MediaStreamTrack::SourceProxy
  MediaStreamTrackSource* GetRealSource() const override { return nullptr; }
  nsIPrincipal* GetPrincipal() const override { return nullptr; }
  const nsString& Label() const override { return mLabel; }
  const TrackingId& GetTrackingId() const override { return mTrackingId; }
  const nsString& DeviceId() const override { return mDeviceId; }
  const nsString& GroupId() const override { return mGroupId; }
  MediaSourceEnum GetMediaSource() const override { return mMediaSource; }
  const PeerIdentity* GetPeerIdentity() const override { return nullptr; }
  const RTCStatsTimestampMaker* GetTimestampMaker() const override {
    return nullptr;
  }
  bool HasAlpha() const override { return mHasAlpha; }
  const MediaStreamTrackSourceSettings& Settings() const override {
    return mSettings.Ref();
  }
  const MediaStreamTrackSourceCapabilities& Capabilities() const override {
    return mCapabilities.Ref();
  }
  ConnectedSource ConnectSource(MediaStreamTrack* aTrack) override;
  // Stops interacting with mSink and the worker, and ends mSink and shuts
  // mHolder down unless they were transferred. Also forgets our track.
  // Idempotent. Owner thread. Must be called after our track has ended, see the
  // implementation. aConnectedTrack is the graph track that our track had
  // connected to, if any.
  void DisconnectSource(ProcessedMediaTrack* aConnectedTrack) override;
  void TrackEnabledChanged() override;
  // Hands the async sink and the holder to the track's transfer, which makes
  // them survive our track ending.
  TransferredSource TransferSource(bool aMuted) override;
  RefPtr<MediaStreamTrack::SourceProxy> Clone() override;
  RefPtr<ApplyConstraintsPromise> ApplyConstraints(
      const MediaTrackConstraints& aConstraints,
      CallerType aCallerType) override;
  nsresult TakePhoto(MediaEnginePhotoCallback* aCallback) const override {
    return NS_ERROR_NOT_IMPLEMENTED;
  }

 private:
  AsyncTrackSourceProxy(already_AddRefed<AsyncTrackSourceSink> aSink,
                        already_AddRefed<GraphTrackHolder> aHolder,
                        const nsAString& aLabel, MediaSourceEnum aMediaSource,
                        bool aHasAlpha, bool aMuted,
                        const MediaStreamTrackSourceSettings& aSettings,
                        const MediaStreamTrackSourceCapabilities& aCapabilities,
                        const nsAString& aDeviceId, const nsAString& aGroupId,
                        already_AddRefed<GraphTrackPromise> aReady);

  using SourceCanonicals = AsyncTrackSourceSink::SourceCanonicals;

  ~AsyncTrackSourceProxy();

  // Takes a worker ref if on a worker and connects to the async sink. Returns
  // false if the worker is shutting down, in which case this is detached.
  bool Init(bool aEnabled);

  RefPtr<ApplyConstraintsPromise> ProxyApplyConstraints(
      const MediaTrackConstraints& aConstraints, CallerType aCallerType);

  // Has the async sink follow the enabled state of our track, on the main
  // thread.
  void SetEnabled(bool aEnabled);

  // Watch callbacks. Owner thread.
  void OnMutedChanged();
  void OnEnded();
  void OnSourceCanonicalsChanged();

  // Kept until we detach or are destroyed, whichever is first, or until it is
  // handed to a track transfer. Null if our track was transferred ended, and
  // once our track has ended. The holder is destroyed after the async sink,
  // which mirrors its graph track.
  RefPtr<GraphTrackHolder> mHolder;
  const RefPtr<AsyncTrackSourceSink> mSink;
  const RefPtr<AbstractThread> mOwningThread;
  WeakPtr<MediaStreamTrack> mTrack;
  const nsString mLabel;
  const TrackingId mTrackingId;
  const nsString mDeviceId;
  const nsString mGroupId;
  const MediaSourceEnum mMediaSource;
  const bool mHasAlpha;
  WatchManager<AsyncTrackSourceProxy> mWatchManager;
  // Mirrors of mSink's Canonicals, connected until DisconnectSource(). Their
  // initial values are the snapshots taken at transfer.
  Mirror<bool> mMuted;
  Mirror<bool> mEnded;
  // The Canonicals of the async sink's source.
  Mirror<SourceCanonicals> mSourceCanonicals;
  // Mirrors of the Canonicals of the async sink's source, connected from when
  // mSourceCanonicals has them until DisconnectSource().
  Mirror<MediaStreamTrackSourceSettings> mSettings;
  Mirror<MediaStreamTrackSourceCapabilities> mCapabilities;
  // applyConstraints() requests made before the source is ready, in call
  // order. Drained when the source becomes ready, or resolved as no-ops on
  // DisconnectSource().
  struct PendingApplyConstraints {
    MediaTrackConstraints mConstraints;
    CallerType mCallerType;
    MozPromiseHolder<ApplyConstraintsPromise> mHolder;
  };
  nsTArray<PendingApplyConstraints> mPendingApplyConstraints;
  // What our track waits for before it uses the graph track, until it is given
  // to it in ConnectSource(): the promise of the transfer, or the holder's
  // Available() for a clone.
  RefPtr<GraphTrackPromise> mReady;
  bool mSourceReady = false;
  // Set when on a worker thread. Null on the main thread and after
  // DisconnectSource().
  // Copies are captured by handlers that must run on this thread, see the
  // class comment.
  RefPtr<ThreadSafeWorkerRef> mWorkerRef;
  // Set when DisconnectSource() ran, or for a proxy that never gets a track.
  // mTrack is null whenever this is set.
  bool mDetached = false;
  // Set once TransferSource() handed mSink and mHolder to a track transfer.
  bool mSourceTransferred = false;
};

}  // namespace mozilla::dom

#endif  // DOM_MEDIA_ASYNCTRACKSOURCEPROXY_H_
