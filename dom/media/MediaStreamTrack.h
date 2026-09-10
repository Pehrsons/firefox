/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef MEDIASTREAMTRACK_H_
#define MEDIASTREAMTRACK_H_

#include <memory>

#include "MediaEngineSource.h"
#include "MediaSegment.h"
#include "MediaTrackConstraints.h"
#include "PerformanceRecorder.h"
#include "PrincipalChangeObserver.h"
#include "PrincipalHandle.h"
#include "mozilla/DOMEventTargetHelper.h"
#include "mozilla/MozPromise.h"
#include "mozilla/StateMirroring.h"
#include "mozilla/StateWatching.h"
#include "mozilla/WeakPtr.h"
#include "mozilla/dom/MediaStreamTrackBinding.h"
#include "mozilla/dom/MediaTrackCapabilitiesBinding.h"
#include "mozilla/dom/MediaTrackSettingsBinding.h"
#include "mozilla/media/MediaUtils.h"
#include "nsError.h"
#include "nsID.h"
#include "nsIPrincipal.h"

namespace mozilla {

class DOMMediaStream;
class MediaEnginePhotoCallback;
class MediaInputPort;
class MediaTrack;
class MediaTrackGraph;
class MediaTrackGraphImpl;
class MediaTrackListener;
class DirectMediaTrackListener;
class PeerConnectionImpl;
class PeerIdentity;
class ProcessedMediaTrack;
class RemoteSourceStreamInfo;
class SourceStreamInfo;
class MediaMgrError;

namespace dom {

class AsyncTrackSourceSink;
class AudioStreamTrack;
class GraphTrackHolder;
class VideoStreamTrack;
class RTCStatsTimestampMaker;
enum class CallerType : uint32_t;

using MediaStreamTrackSourceSettings = MediaEngineSourceSettings;
using MediaStreamTrackSourceCapabilities = MediaEngineSourceCapabilities;

/**
 * Resolves with a graph track once its waiter may use it. See
 * GraphTrackHolder::Available() and TransferredData::mReady.
 */
using GraphTrackPromise =
    MozPromise<RefPtr<ProcessedMediaTrack>, nsresult, false>;

/**
 * Common interface through which a MediaStreamTrack can communicate with its
 * producer on the main thread.
 *
 * Kept alive by a strong ref in the SyncTrackSourceProxy of each
 * MediaStreamTrack (original and clones) sharing this source.
 */
class MediaStreamTrackSource : public nsISupports {
  NS_DECL_CYCLE_COLLECTING_ISUPPORTS
  NS_DECL_CYCLE_COLLECTION_CLASS(MediaStreamTrackSource)

 public:
  class Sink : public SupportsWeakPtr {
   public:
    /**
     * Must be constant throughout the Sink's lifetime.
     *
     * Return true to keep the MediaStreamTrackSource where this sink is
     * registered alive.
     * Return false to allow the source to stop.
     *
     * Typically SyncTrackSourceProxy returns true and other Sinks
     * (like HTMLMediaElement::StreamCaptureTrackSource) return false.
     */
    virtual bool KeepsSourceAlive() const = 0;

    /**
     * Return true to ensure that the MediaStreamTrackSource where this Sink is
     * registered is kept turned on and active.
     * Return false to allow the source to pause, and any underlying devices to
     * temporarily stop.
     *
     * When the underlying enabled state of the sink changes,
     * call MediaStreamTrackSource::SinkEnabledStateChanged().
     *
     * Typically MediaStreamTrack returns the track's enabled state and other
     * Sinks (like HTMLMediaElement::StreamCaptureTrackSource) return false so
     * control over device state remains with tracks and their enabled state.
     */
    virtual bool Enabled() const = 0;

    /**
     * Called when the principal of the MediaStreamTrackSource where this sink
     * is registered has changed.
     */
    virtual void PrincipalChanged() = 0;

    /**
     * Called when the muted state of the MediaStreamTrackSource where this sink
     * is registered has changed.
     */
    virtual void MutedChanged(bool aNewState) = 0;

    /**
     * Called when the constraints of the MediaStreamTrackSource where this sink
     * is registered has changed.
     */
    virtual void ConstraintsChanged(
        const MediaTrackConstraints& aConstraints) = 0;

    /**
     * Called when the MediaStreamTrackSource where this sink is registered has
     * stopped producing data for good, i.e., it has ended.
     */
    virtual void OverrideEnded() = 0;

   protected:
    virtual ~Sink() = default;
  };

  MediaStreamTrackSource(mozilla::MediaTrack* aTrack, nsIPrincipal* aPrincipal,
                         const nsString& aLabel, TrackingId aTrackingId)
      : MediaStreamTrackSource(aTrack, aPrincipal, aLabel,
                               std::move(aTrackingId), nsString(), nsString()) {
  }

  // The Canonicals are owned by AbstractThread::GetCurrent(), which must exist.
  MediaStreamTrackSource(mozilla::MediaTrack* aTrack, nsIPrincipal* aPrincipal,
                         const nsString& aLabel, TrackingId aTrackingId,
                         const nsString& aDeviceId, const nsString& aGroupId);

  /**
   * Use to clean up any resources that have to be cleaned before the
   * destructor is called. It is often too late in the destructor because
   * of garbage collection having removed the members already.
   */
  virtual void Destroy() {}

  /**
   * Clone this MediaStreamTrackSource. Cloned sources allow independent track
   * settings. Not supported by all source types. A source not supporting
   * cloning returns nullptr.
   */
  virtual RefPtr<MediaStreamTrackSource> Clone();

  /**
   * The MediaTrack that the producer of this source produces its media into.
   * The producer decides on its lifetime.
   */
  mozilla::MediaTrack* Track() const { return mTrack; }

  /**
   * Gets the source's MediaSourceEnum for usage by PeerConnections.
   */
  virtual MediaSourceEnum GetMediaSource() const = 0;

  /**
   * Get this TrackSource's principal.
   */
  nsIPrincipal* GetPrincipal() const { return mPrincipal; }

  /**
   * This is used in WebRTC. A peerIdentity constrained MediaStreamTrack cannot
   * be sent across the network to anything other than a peer with the provided
   * identity. If this is set, then GetPrincipal() should return an instance of
   * NullPrincipal.
   *
   * A track's PeerIdentity is immutable and will not change during the track's
   * lifetime.
   */
  virtual const PeerIdentity* GetPeerIdentity() const { return nullptr; }

  /**
   * This is used in WebRTC. The timestampMaker can convert between different
   * timestamp types used during the session.
   */
  virtual const RTCStatsTimestampMaker* GetTimestampMaker() const {
    return nullptr;
  }

  /**
   * MediaStreamTrack::GetLabel (see spec) calls through to here.
   */
  void GetLabel(nsAString& aLabel) { aLabel.Assign(mLabel); }

  /**
   * Whether this TrackSource provides video frames with an alpha channel. Only
   * applies to video sources. Used by HTMLVideoElement.
   */
  virtual bool HasAlpha() const { return false; }

  /**
   * Forwards a photo request to backends that support it. Other backends return
   * NS_ERROR_NOT_IMPLEMENTED to indicate that a MediaTrackGraph-based fallback
   * should be used.
   */
  virtual nsresult TakePhoto(MediaEnginePhotoCallback*) const {
    return NS_ERROR_NOT_IMPLEMENTED;
  }

  typedef MozPromise<bool /* aIgnored */, RefPtr<MediaMgrError>, false>
      ApplyConstraintsPromise;

  /**
   * We provide a fallback solution to ApplyConstraints() here.
   * Sources that support ApplyConstraints() will have to override it.
   */
  virtual RefPtr<ApplyConstraintsPromise> ApplyConstraints(
      const dom::MediaTrackConstraints& aConstraints, CallerType aCallerType);

  /**
   * The settings and capabilities of this source, owned by the thread it was
   * created on. Subclasses set them as their state changes so that mirrors on
   * other threads stay up to date.
   */
  AbstractCanonical<MediaStreamTrackSourceSettings>& CanonicalSettings() {
    return mSettings;
  }
  AbstractCanonical<MediaStreamTrackSourceCapabilities>&
  CanonicalCapabilities() {
    return mCapabilities;
  }
  const MediaStreamTrackSourceSettings& Settings() const {
    return mSettings.Ref();
  }
  const MediaStreamTrackSourceCapabilities& Capabilities() const {
    return mCapabilities.Ref();
  }

  /**
   * Called by the source interface when all registered sinks with
   * KeepsSourceAlive() == true have unregistered.
   *
   * Must release what the source no longer needs and that can keep other
   * objects alive: a track on a worker thread keeps the source alive through
   * a reference the main thread cycle collector cannot see.
   */
  virtual void Stop() = 0;

  /**
   * Called by the source interface when all registered sinks with
   * KeepsSourceAlive() == true become disabled.
   */
  virtual void Disable() = 0;

  /**
   * Called by the source interface when at least one registered sink with
   * KeepsSourceAlive() == true become enabled.
   */
  virtual void Enable() = 0;

  /**
   * Called when a Sink's Enabled() state changed. Will iterate through all
   * sinks and notify the source of the aggregated enabled state.
   *
   * Note that a Sink with KeepsSourceAlive() == false counts as disabled.
   */
  void SinkEnabledStateChanged() {
    if (IsEnabled()) {
      Enable();
    } else {
      Disable();
    }
  }

  /**
   * Called by each MediaStreamTrack::SourceProxy on initialization.
   */
  void RegisterSink(Sink* aSink);

  /**
   * Called by each MediaStreamTrack clone on Stop() if supported by the
   * source (us) or destruction.
   */
  void UnregisterSink(Sink* aSink) {
    MOZ_ASSERT(NS_IsMainThread());
    mSinks.RemoveElementsBy([](const WeakPtr<Sink>& aElem) {
      MOZ_ASSERT(aElem, "Sink was not explicitly removed");
      return !aElem;
    });
    if (mSinks.RemoveElement(aSink) && !IsActive()) {
      MOZ_ASSERT(!aSink->KeepsSourceAlive() || !mStopped,
                 "When the last sink keeping the source alive is removed, "
                 "we should still be live");
      Stop();
      mStopped = true;
    }
    if (!mStopped) {
      SinkEnabledStateChanged();
    }
  }

 protected:
  virtual ~MediaStreamTrackSource();

  bool IsActive() {
    for (const WeakPtr<Sink>& sink : mSinks) {
      if (sink && sink->KeepsSourceAlive()) {
        return true;
      }
    }
    return false;
  }

  bool IsEnabled() {
    for (const WeakPtr<Sink>& sink : mSinks) {
      if (sink && sink->KeepsSourceAlive() && sink->Enabled()) {
        return true;
      }
    }
    return false;
  }

  /**
   * Called by a sub class when the principal has changed.
   * Notifies all sinks.
   */
  void PrincipalChanged() {
    MOZ_ASSERT(NS_IsMainThread());
    mSinks.RemoveElementsBy([](const WeakPtr<Sink>& aElem) {
      MOZ_ASSERT(aElem, "Sink was not explicitly removed");
      return !aElem;
    });
    for (const auto& sink : mSinks.Clone()) {
      sink->PrincipalChanged();
    }
  }

  /**
   * Called by a sub class when the source's muted state has changed. Note that
   * the source is responsible for making the content black/silent during mute.
   * Notifies all sinks.
   */
  void MutedChanged(bool aNewState) {
    MOZ_ASSERT(NS_IsMainThread());
    mSinks.RemoveElementsBy([](const WeakPtr<Sink>& aElem) {
      MOZ_ASSERT(aElem, "Sink was not explicitly removed");
      return !aElem;
    });
    for (const auto& sink : mSinks.Clone()) {
      sink->MutedChanged(aNewState);
    }
  }

  /**
   * Called by a sub class when the source's applied constraints has changed.
   * Notifies all sinks.
   */
  void ConstraintsChanged(const MediaTrackConstraints& aConstraints) {
    MOZ_ASSERT(NS_IsMainThread());
    mSinks.RemoveElementsBy([](const WeakPtr<Sink>& aElem) {
      MOZ_ASSERT(aElem, "Sink was not explicitly removed");
      return !aElem;
    });
    for (const auto& sink : mSinks.Clone()) {
      sink->ConstraintsChanged(aConstraints);
    }
  }

  /**
   * Called by a sub class when the source has stopped producing data for good,
   * i.e., it has ended. Notifies all sinks.
   */
  void OverrideEnded() {
    MOZ_ASSERT(NS_IsMainThread());
    mSinks.RemoveElementsBy([](const WeakPtr<Sink>& aElem) {
      MOZ_ASSERT(aElem, "Sink was not explicitly removed");
      return !aElem;
    });
    for (const auto& sink : mSinks.Clone()) {
      sink->OverrideEnded();
    }
  }

  // The MediaTrack that the producer of this source produces its media into.
  const RefPtr<mozilla::MediaTrack> mTrack;

  // Principal identifying who may access the contents of this source.
  RefPtr<nsIPrincipal> mPrincipal;

  // Currently registered sinks.
  nsTArray<WeakPtr<Sink>> mSinks;

 public:
  // The label of the track we are the source of per the MediaStreamTrack spec.
  const nsString mLabel;

  // Set for all video sources; an id for tracking the source of the video
  // frames for this track.
  const TrackingId mTrackingId;

  // The deviceId and groupId settings. Empty for sources that don't expose
  // them.
  const nsString mDeviceId;
  const nsString mGroupId;

 protected:
  Canonical<MediaStreamTrackSourceSettings> mSettings;
  Canonical<MediaStreamTrackSourceCapabilities> mCapabilities;

  // True if all MediaStreamTrack users have unregistered from this source and
  // Stop() has been called.
  bool mStopped;
};

/**
 * Base class that consumers of a MediaStreamTrack can use to get notifications
 * about state changes in the track.
 */
class MediaStreamTrackConsumer : public SupportsWeakPtr {
 public:
  /**
   * Called when the track's readyState transitions to "ended".
   * Unlike the "ended" event exposed to script this is called for any reason,
   * including MediaStreamTrack::Stop().
   */
  virtual void NotifyEnded(MediaStreamTrack* aTrack) {};

  /**
   * Called when the track's enabled state changes.
   */
  virtual void NotifyEnabledChanged(MediaStreamTrack* aTrack, bool aEnabled) {};
};

// clang-format off
/**
 * DOM wrapper for MediaTrackGraph-MediaTracks.
 *
 * To account for cloning, a MediaStreamTrack wraps two internal (and chained)
 * MediaTracks. Its source owns the first, and its source proxy owns a
 * GraphTrackHolder that owns the second:
 *   1. The input track
 *      - Controlled by the producer of the data in the track. The producer
 *        decides on lifetime of the MediaTrack and the track inside it.
 *      - It can be any type of MediaTrack.
 *      - Contains one track only.
 *   2. mTrack
 *      - A ForwardedInputTrack representing this MediaStreamTrack.
 *      - Its data is piped from the input track through a port.
 *      - Contains one track only.
 *      - When this MediaStreamTrack is enabled/disabled this is reflected in
 *        the chunks in the track in mTrack.
 *      - When this MediaStreamTrack has ended, mTrack gets destroyed.
 *        Note that the input track is unaffected, such that any clones of
 *        mTrack can live on. When all clones are ended, this is signaled to the
 *        producer via our MediaStreamTrackSource. It is then likely to destroy
 *        the input track.
 *
 * A graphical representation of how tracks are connected when cloned follows:
 *
 * MediaStreamTrack A
 *       input track     mTrack
 *            t1 ---------> t1
 *               \
 *                -----
 * MediaStreamTrack B  \  (clone of A)
 *       input track    \ mTrack
 *            *          -> t1
 *
 *   (*) is a copy of A's input track
 *
 * Only the main thread creates and destroys graph objects. The GraphTrackHolder
 * that owns mTrack is owned by the track's source proxy, a SyncTrackSourceProxy
 * or an AsyncTrackSourceProxy. When a track is transferred, the holder moves
 * with it to the source proxy of the track on the other thread, together with
 * a AsyncTrackSourceSink that keeps the real source alive. When the receiving
 * source proxy is a SyncTrackSourceProxy, the AsyncTrackSourceSink is let go
 * once the transfer is done.
 */
// clang-format on
class MediaStreamTrack : public DOMEventTargetHelper, public SupportsWeakPtr {
  // PeerConnection and friends need to know our owning DOMStream and track id.
  friend class mozilla::PeerConnectionImpl;
  friend class mozilla::SourceStreamInfo;
  friend class mozilla::RemoteSourceStreamInfo;

 public:
  /**
   * What a MediaStreamTrack needs from its source. Each MediaStreamTrack has
   * its own SourceProxy, which lives on the thread of the track and talks to
   * the real MediaStreamTrackSource on its behalf. Only the main thread has
   * real sources. A MediaStreamTrack on the main thread has a
   * SyncTrackSourceProxy, which wraps the real source that the track shares
   * with its clones. A track received on a worker has an AsyncTrackSourceProxy
   * living on the worker thread, which proxies to the real source through the
   * track's AsyncTrackSourceSink and GraphTrackHolder.
   */
  class SourceProxy : public nsISupports {
   public:
    using Sink = MediaStreamTrackSource::Sink;
    using ApplyConstraintsPromise =
        MediaStreamTrackSource::ApplyConstraintsPromise;

    /**
     * The real source behind this proxy. Null if it is not on this thread.
     */
    virtual MediaStreamTrackSource* GetRealSource() const = 0;
    virtual nsIPrincipal* GetPrincipal() const = 0;
    virtual const nsString& Label() const = 0;
    virtual const TrackingId& GetTrackingId() const = 0;
    virtual const nsString& DeviceId() const = 0;
    virtual const nsString& GroupId() const = 0;
    virtual MediaSourceEnum GetMediaSource() const = 0;
    virtual const PeerIdentity* GetPeerIdentity() const = 0;
    virtual const RTCStatsTimestampMaker* GetTimestampMaker() const = 0;
    virtual bool HasAlpha() const = 0;
    virtual const MediaStreamTrackSourceSettings& Settings() const = 0;
    virtual const MediaStreamTrackSourceCapabilities& Capabilities() const = 0;

    /**
     * What a track gets when it connects to its source. mGraphTrack is null if
     * the proxy cannot give it on the thread of the track. mReady resolves
     * with the graph track once the track may use it, which is when what its
     * previous user queued for it has run. It is null only for a graph track
     * that nobody used before.
     */
    struct ConnectedSource {
      RefPtr<ProcessedMediaTrack> mGraphTrack;
      RefPtr<GraphTrackPromise> mReady;
    };

    /**
     * Connect aTrack, the live track this is the proxy of, to the source via
     * this proxy, so that it is told what the source tells its sinks. Returns
     * what it needs to borrow its graph track. If mGraphTrack is null, the
     * track gets its graph track when mReady resolves.
     */
    virtual ConnectedSource ConnectSource(MediaStreamTrack* aTrack) = 0;

    /**
     * Disconnect the MediaStreamTrack. aConnectedTrack is the graph track that
     * it had connected to, i.e., mirrored the state of, or null if it had not.
     */
    virtual void DisconnectSource(ProcessedMediaTrack* aConnectedTrack) = 0;

    /**
     * Called by the MediaStreamTrack when its enabled state changed.
     */
    virtual void TrackEnabledChanged() = 0;

    /**
     * Clone the proxy, for a clone of the MediaStreamTrack. On the main thread
     * the clone gets its real source synchronously: a clone of the real source
     * if it supports it, otherwise the same real source, shared. On a worker
     * the proxy creates a pending async sink and holder, and
     * AsyncTrackSourceSink::CreateClone dispatches InitializeClone to the main
     * thread. That clones or shares the real source in the same way, and
     * initializes the holder's graph track. The clone learns of it
     * asynchronously: settings and capabilities through the sink's Canonicals,
     * and its graph track through the holder's Available().
     */
    virtual RefPtr<SourceProxy> Clone() = 0;

    /**
     * What the track on the other thread is given of its source when a track is
     * transferred. mSink is the async sink of the real source, which keeps it
     * tied to the real source per the transfer steps. mHolder owns the graph
     * track, which is not shut down when the track ends as part of the
     * transfer.
     */
    struct TransferredSource {
      RefPtr<AsyncTrackSourceSink> mSink;
      RefPtr<GraphTrackHolder> mHolder;
    };

    /**
     * Hands out the source of the track that is being transferred. aMuted is
     * the muted state of the track, which the source does not expose itself.
     * See AsyncTrackSourceSink and GraphTrackHolder.
     */
    virtual TransferredSource TransferSource(bool aMuted) = 0;

    virtual RefPtr<ApplyConstraintsPromise> ApplyConstraints(
        const MediaTrackConstraints& aConstraints, CallerType aCallerType) = 0;
    virtual nsresult TakePhoto(MediaEnginePhotoCallback* aCallback) const = 0;

   protected:
    virtual ~SourceProxy() = default;

    static void PrincipalChanged(MediaStreamTrack* aTrack) {
      aTrack->PrincipalChanged();
    }
    static void MutedChanged(MediaStreamTrack* aTrack, bool aNewState) {
      aTrack->MutedChanged(aNewState);
    }
    static void ConstraintsChanged(MediaStreamTrack* aTrack,
                                   const MediaTrackConstraints& aConstraints) {
      aTrack->ConstraintsChanged(aConstraints);
    }
    static void OverrideEnded(MediaStreamTrack* aTrack) {
      aTrack->OverrideEnded();
    }
  };

  /**
   * The data holder of the MediaStreamTrack transfer steps, see
   * https://w3c.github.io/mediacapture-main/#transferable-mediastreamtrack
   *
   * Created by Transfer() on the transferring thread and consumed by
   * FromTransferred() on the receiving thread, which takes mHolder, mSource and
   * mReady. May be destroyed on any thread.
   * Keeps the underlying source alive while it exists.
   */
  struct TransferredData final {
    TransferredData(const nsAString& aId, MediaSegment::Type aKind,
                    const nsAString& aLabel, MediaStreamTrackState aReadyState,
                    bool aEnabled, bool aMuted,
                    const MediaTrackConstraints& aConstraints,
                    const MediaStreamTrackSourceSettings& aSettings,
                    const MediaStreamTrackSourceCapabilities& aCapabilities,
                    const nsAString& aDeviceId, const nsAString& aGroupId,
                    MediaSourceEnum aMediaSource, bool aHasAlpha,
                    already_AddRefed<AsyncTrackSourceSink> aSource,
                    already_AddRefed<GraphTrackHolder> aHolder,
                    already_AddRefed<GraphTrackPromise> aReady);
    ~TransferredData();

    // [[id]]
    const nsString mId;
    // [[kind]]
    const MediaSegment::Type mKind;
    // [[label]]
    const nsString mLabel;
    // [[readyState]]
    const MediaStreamTrackState mReadyState;
    // [[enabled]]
    const bool mEnabled;
    // [[muted]]
    const bool mMuted;
    // [[constraints]]
    const MediaTrackConstraints mConstraints;
    // [[contentHint]] is not implemented.

    // Snapshots of source state for a track on another thread than the
    // source, until its Mirrors of the source's Canonicals catch up.
    const MediaStreamTrackSourceSettings mSettings;
    const MediaStreamTrackSourceCapabilities mCapabilities;
    const nsString mDeviceId;
    const nsString mGroupId;
    const MediaSourceEnum mMediaSource;
    const bool mHasAlpha;

    // The holder of the MediaStreamTrack's graph track. Null if it had ended.
    // A clone's holder is pending until initialized on the main thread, which a
    // main-thread receiver sees done. A worker receiver waits on mReady
    // instead. Declared before mSource so that it is destroyed after it, as
    // mSource mirrors the graph track.
    RefPtr<GraphTrackHolder> mHolder;
    // [[source]]. The async sink of the underlying source, which keeps it alive
    // and follows it for the MediaStreamTrack while it is on another thread.
    RefPtr<AsyncTrackSourceSink> mSource;
    // Resolves with the graph track when the receiving MediaStreamTrack may use
    // it: once the MediaTrackGraph has run what the sending MediaStreamTrack
    // queued for it, or, if the sender was still waiting for its own mReady,
    // when that resolves. Null if the sender had ended.
    RefPtr<GraphTrackPromise> mReady;
  };

  NS_DECL_ISUPPORTS_INHERITED
  NS_DECL_CYCLE_COLLECTION_CLASS_INHERITED(MediaStreamTrack,
                                           DOMEventTargetHelper)

  JSObject* WrapObject(JSContext* aCx,
                       JS::Handle<JSObject*> aGivenProto) override;

  // The window of our global, or null for other globals.
  nsGlobalWindowInner* GetOwnerWindow() const;

  /**
   * WebIDL Func for MediaStreamTrack and MediaStreamTrackEvent, and through
   * DOMMediaStream::IsExposed for MediaStream.
   * Always exposed in Window. Exposed in DedicatedWorker only when the pref
   * media.mediastreamtrack.transferable.enabled is set.
   */
  static bool IsExposed(JSContext* aCx, JSObject* aGlobal);

  /**
   * The MediaStreamTrack transfer steps. Returns nullptr if the track is
   * detached, in which case the caller throws a DataCloneError. Detaches this
   * track and sets its readyState to "ended" without stopping the source.
   */
  std::unique_ptr<TransferredData> Transfer();

  /**
   * The MediaStreamTrack transfer-receiving steps. Creates a track in aGlobal
   * tied to the source of the transferred track, and takes the holder and the
   * async sink out of aData. Returns nullptr if the receiving worker is
   * shutting down.
   */
  static already_AddRefed<MediaStreamTrack> FromTransferred(
      nsIGlobalObject* aGlobal, TransferredData* aData);

  virtual AudioStreamTrack* AsAudioStreamTrack() { return nullptr; }
  virtual VideoStreamTrack* AsVideoStreamTrack() { return nullptr; }

  virtual const AudioStreamTrack* AsAudioStreamTrack() const { return nullptr; }
  virtual const VideoStreamTrack* AsVideoStreamTrack() const { return nullptr; }

  // WebIDL
  virtual void GetKind(nsAString& aKind) = 0;
  void GetId(nsAString& aID) const;
  virtual void GetLabel(nsAString& aLabel, CallerType /* aCallerType */) {
    aLabel.Assign(GetSource().Label());
  }
  bool Enabled() const { return mEnabled; }
  void SetEnabled(bool aEnabled);
  bool Muted() { return mMuted; }
  void Stop();
  void GetCapabilities(MediaTrackCapabilities& aResult, CallerType aCallerType);
  void GetConstraints(dom::MediaTrackConstraints& aResult);
  void GetSettings(dom::MediaTrackSettings& aResult, CallerType aCallerType);

  already_AddRefed<Promise> ApplyConstraints(
      const dom::MediaTrackConstraints& aConstraints, CallerType aCallerType,
      ErrorResult& aRv);
  virtual already_AddRefed<MediaStreamTrack> Clone() = 0;
  MediaStreamTrackState ReadyState() { return mReadyState; }

  IMPL_EVENT_HANDLER(mute)
  IMPL_EVENT_HANDLER(unmute)
  IMPL_EVENT_HANDLER(ended)

  /**
   * Convenience (and legacy) method for when ready state is "ended".
   */
  bool Ended() const { return mReadyState == MediaStreamTrackState::Ended; }

  /**
   * True if our global is still the current one, i.e., a window that is the
   * current inner window or a worker global that is not dying.
   */
  bool IsGlobalCurrent() const;

  /**
   * Get this track's principal. A track on a worker has no principal, so this
   * returns null there. On workers, read principals from the PrincipalHandle
   * of each frame in the MediaTrackGraph.
   */
  nsIPrincipal* GetPrincipal() const { return mPrincipal; }

  /**
   * Get this track's PeerIdentity.
   */
  const PeerIdentity* GetPeerIdentity() const {
    return GetSource().GetPeerIdentity();
  }

  /**
   * Get this track's RTCStatsTimestampMaker.
   */
  const RTCStatsTimestampMaker* GetTimestampMaker() const {
    return GetSource().GetTimestampMaker();
  }

  ProcessedMediaTrack* GetTrack() const;
  MediaTrackGraph* Graph() const;
  MediaTrackGraphImpl* GraphImpl() const;

  SourceProxy& GetSource() const {
    MOZ_RELEASE_ASSERT(mSource,
                       "The track source is only removed on destruction");
    return *mSource;
  }

  // Webrtc allows the remote side to name tracks whatever it wants, and we
  // need to surface this to content.
  void AssignId(const nsAString& aID) { mID = aID; }

  /**
   * Add a PrincipalChangeObserver to this track.
   *
   * Returns true if it was successfully added.
   *
   * Ownership of the PrincipalChangeObserver remains with the caller, and it's
   * the caller's responsibility to remove the observer before it dies.
   */
  bool AddPrincipalChangeObserver(
      PrincipalChangeObserver<MediaStreamTrack>* aObserver);

  /**
   * Remove an added PrincipalChangeObserver from this track.
   *
   * Returns true if it was successfully removed.
   */
  bool RemovePrincipalChangeObserver(
      PrincipalChangeObserver<MediaStreamTrack>* aObserver);

  /**
   * Add a MediaStreamTrackConsumer to this track.
   *
   * Adding the same consumer multiple times is prohibited.
   */
  void AddConsumer(MediaStreamTrackConsumer* aConsumer);

  /**
   * Remove an added MediaStreamTrackConsumer from this track.
   */
  void RemoveConsumer(MediaStreamTrackConsumer* aConsumer);

  /**
   * Adds a MediaTrackListener to the MediaTrackGraph representation of
   * this track.
   */
  virtual void AddListener(MediaTrackListener* aListener);

  /**
   * Removes a MediaTrackListener from the MediaTrackGraph representation
   * of this track.
   */
  void RemoveListener(MediaTrackListener* aListener);

  /**
   * Attempts to add a direct track listener to this track.
   * Callers must listen to the NotifyInstalled event to know if installing
   * the listener succeeded (tracks originating from SourceMediaTracks) or
   * failed (e.g., WebAudio originated tracks).
   */
  virtual void AddDirectListener(DirectMediaTrackListener* aListener);
  void RemoveDirectListener(DirectMediaTrackListener* aListener);

  /**
   * Sets up a MediaInputPort from the underlying track that this
   * MediaStreamTrack represents, to aTrack, and returns it.
   */
  already_AddRefed<MediaInputPort> ForwardTrackContentsTo(
      ProcessedMediaTrack* aTrack);

 protected:
  MediaStreamTrack(
      nsIGlobalObject* aGlobal,
      MediaStreamTrackState aReadyState = MediaStreamTrackState::Live,
      bool aMuted = false,
      const MediaTrackConstraints& aConstraints = MediaTrackConstraints());

  virtual ~MediaStreamTrack();

  /**
   * Notified by the MediaTrackGraph, through our owning MediaStream on the
   * main thread.
   *
   * Note that this sets the track to ended and raises the "ended" event
   * synchronously.
   */
  void OverrideEnded();

  /**
   * Gets our source proxy, and unless we are ended, our graph track from it.
   * Called once by the factory after construction.
   */
  void Init(SourceProxy* aSource);

  /**
   * Forces the ready state to a particular value, for instance when we're
   * cloning an already ended track.
   */
  virtual void SetReadyState(MediaStreamTrackState aState);

  /**
   * Called on the main thread when mTrackPrincipalHandle changes, i.e., when
   * the PrincipalHandle of the data in mTrack has changed in the
   * MediaTrackGraph. When it matches the pending principal we know that the
   * principal change has propagated to consumers.
   */
  void OnPrincipalHandleChanged();

  /**
   * Called on the owning thread when mTrackEnded changes, i.e., when mTrack
   * has ended in the MediaTrackGraph. Queues a task to end this track.
   */
  void OnTrackEnded();

  /**
   * Called when this track's readyState transitions to "ended".
   * Notifies all MediaStreamTrackConsumers that this track ended.
   */
  void NotifyEnded();

  /**
   * Called when this track's enabled state has changed.
   * Notifies all MediaStreamTrackConsumers.
   */
  void NotifyEnabledChanged();

  /**
   * Called when mSource's principal has changed.
   */
  void PrincipalChanged();

  /**
   * Called when mSource's muted state has changed.
   */
  void MutedChanged(bool aNewState);

  /**
   * Called when mSource's applied constraints has changed.
   */
  void ConstraintsChanged(const MediaTrackConstraints& aConstraints);

  /**
   * Sets this track's muted state without raising any events.
   * Only really set by cloning. See MutedChanged for runtime changes.
   */
  void SetMuted(bool aMuted) { mMuted = aMuted; }

  virtual void Destroy();

  /**
   * Sets the principal and notifies PrincipalChangeObservers if it changes.
   */
  void SetPrincipal(nsIPrincipal* aPrincipal);

  /**
   * Creates a new MediaStreamTrack with the same kind as this
   * MediaStreamTrack, and a clone of its source, or its source if that cannot
   * be cloned.
   */

  template <typename TrackType>
  already_AddRefed<MediaStreamTrack> CloneInternal() {
    RefPtr<SourceProxy> source = mSource->Clone();
    RefPtr<TrackType> newTrack = TrackType::Create(
        GetRelevantGlobal(), source, ReadyState(), Muted(), mConstraints);
    newTrack->SetEnabled(Enabled());
    newTrack->SetMuted(Muted());
    return newTrack.forget();
  }

 private:
  /**
   * Starts doing things to mTrack that are queued for the MediaTrackGraph:
   * mirroring its state and applying our enabled state and listeners, from this
   * thread. Once. Called when mTrack is ready, i.e., at once or when
   * ConnectedSource::mReady resolved. aInherited is whether another track used
   * mTrack before, which may have left it disabled.
   */
  void ConnectGraphTrack(bool aInherited);

 protected:
  nsTArray<PrincipalChangeObserver<MediaStreamTrack>*>
      mPrincipalChangeObservers;

  nsTArray<WeakPtr<MediaStreamTrackConsumer>> mConsumers;

  // The MediaTrack representing this MediaStreamTrack in the MediaTrackGraph.
  // Borrowed from the GraphTrackHolder of our source proxy, which guarantees it
  // is not destroyed until we end and call DisconnectSource() on the proxy.
  // Given to us by ConnectSource(), if we're live. Null for a track on a worker
  // until mReady has resolved, see Init(). Anything that uses mTrack must
  // handle it being null, and keep the state that ConnectGraphTrack() needs to
  // hook it up to mTrack.
  RefPtr<ProcessedMediaTrack> mTrack;
  // Whether we mirror mTrack and apply our state to it, see
  // ConnectGraphTrack().
  bool mTrackConnected = false;
  // The promise that ConnectGraphTrack() waits for, and our request for it,
  // until it has resolved or we ended.
  RefPtr<GraphTrackPromise> mPendingReady;
  MozPromiseRequestHolder<GraphTrackPromise> mReadyRequest;
  RefPtr<SourceProxy> mSource;
  nsCOMPtr<nsIPrincipal> mPrincipal;
  nsCOMPtr<nsIPrincipal> mPendingPrincipal;
  // Keep tracking MediaTrackListener and DirectMediaTrackListener,
  // so we can remove them in |Destory|.
  nsTArray<RefPtr<MediaTrackListener>> mTrackListeners;
  nsTArray<RefPtr<DirectMediaTrackListener>> mDirectTrackListeners;
  nsString mID;
  MediaStreamTrackState mReadyState;
  bool mEnabled;
  bool mMuted;
  // [[IsDetached]] per the transfer steps. Set by Transfer().
  bool mIsDetached = false;
  dom::MediaTrackConstraints mConstraints;
  // The owning thread. The main thread, or a worker thread's AbstractThread,
  // see WorkerThreadPrimaryRunnable.
  const RefPtr<AbstractThread> mOwningThread;
  WatchManager<MediaStreamTrack> mWatchManager;
  // Mirrors mTrack's ended state from the MediaTrackGraph while we're live.
  Mirror<bool> mTrackEnded;
  // Mirrors the PrincipalHandle of mTrack's most recent data while we're live.
  // Main thread only; tracks on other threads have no principal.
  Mirror<PrincipalHandle> mTrackPrincipalHandle;
};

}  // namespace dom
}  // namespace mozilla

#endif /* MEDIASTREAMTRACK_H_ */
