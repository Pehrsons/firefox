/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_SYNCTRACKSOURCEPROXY_H_
#define DOM_MEDIA_SYNCTRACKSOURCEPROXY_H_

#include "AsyncTrackSourceProxy.h"
#include "GraphTrackHolder.h"
#include "MediaStreamTrack.h"

namespace mozilla::dom {

/**
 * A proxy to the MediaStreamTrackSource of a main-thread MediaStreamTrack, 1:1
 * with that MediaStreamTrack. It reaches the real source synchronously, on the
 * source's thread.
 *
 * Only a live track is connected to its source. When it connects, the proxy
 * registers with the real source as the keep-alive sink of the track, and
 * creates a GraphTrackHolder, which owns the graph track that the track
 * borrows and that forwards the input track of the real source, unless it took
 * over the holder of a transferred track or Clone() gave it one for a clone. It
 * owns the holder until the track disconnects. While connected, it forwards
 * what the real source tells its sinks to the track, and what the track asks of
 * its source to the real source. The holder does not reference the real source,
 * which we hold strongly and traverse in the cycle collector.
 */
class SyncTrackSourceProxy final : public MediaStreamTrack::SourceProxy,
                                   public MediaStreamTrackSource::Sink {
 public:
  NS_DECL_CYCLE_COLLECTING_ISUPPORTS_FINAL
  NS_DECL_CYCLE_COLLECTION_CLASS(SyncTrackSourceProxy)

  /**
   * Creates the proxy of a track for aSource.
   */
  static already_AddRefed<SyncTrackSourceProxy> Create(
      MediaStreamTrackSource* aSource);

  /**
   * Creates the proxy of a track for aSource, with the holder of its graph
   * track, which is null if the track is ended. aReady is the promise of a
   * transfer, if any, which our track waits for before using the graph track.
   * See ConnectSource().
   */
  static already_AddRefed<SyncTrackSourceProxy> Create(
      MediaStreamTrackSource* aSource,
      already_AddRefed<GraphTrackHolder> aHolder,
      already_AddRefed<GraphTrackPromise> aReady = nullptr);

  // MediaStreamTrack::SourceProxy
  MediaStreamTrackSource* GetRealSource() const override { return mSource; }
  TransferredSource TransferSource(bool aMuted) override;
  nsIPrincipal* GetPrincipal() const override;
  const nsString& Label() const override;
  const TrackingId& GetTrackingId() const override;
  const nsString& DeviceId() const override;
  const nsString& GroupId() const override;
  MediaSourceEnum GetMediaSource() const override;
  const PeerIdentity* GetPeerIdentity() const override;
  const RTCStatsTimestampMaker* GetTimestampMaker() const override;
  bool HasAlpha() const override;
  const MediaStreamTrackSourceSettings& Settings() const override;
  const MediaStreamTrackSourceCapabilities& Capabilities() const override;
  ConnectedSource ConnectSource(MediaStreamTrack* aTrack) override;
  void DisconnectSource(ProcessedMediaTrack* aConnectedTrack) override;
  void TrackEnabledChanged() override;
  RefPtr<MediaStreamTrack::SourceProxy> Clone() override;
  RefPtr<ApplyConstraintsPromise> ApplyConstraints(
      const MediaTrackConstraints& aConstraints,
      CallerType aCallerType) override;
  nsresult TakePhoto(MediaEnginePhotoCallback* aCallback) const override;

  // MediaStreamTrackSource::Sink, for the real source
  bool KeepsSourceAlive() const override { return true; }
  bool Enabled() const override;
  void PrincipalChanged() override;
  void MutedChanged(bool aNewState) override;
  void ConstraintsChanged(const MediaTrackConstraints& aConstraints) override;
  void OverrideEnded() override;

 private:
  SyncTrackSourceProxy(MediaStreamTrackSource* aSource,
                       already_AddRefed<GraphTrackHolder> aHolder);
  ~SyncTrackSourceProxy();

  // Shuts the holder down. The track borrowing its graph track must have
  // disconnected, which is the case when it has ended.
  void ShutdownHolder();

  // Unregisters from the real source if connected. Idempotent.
  void DetachFromSource();

  // Set at creation. Cleared only when the cycle collector unlinks us, after
  // DetachFromSource().
  RefPtr<MediaStreamTrackSource> mSource;
  WeakPtr<MediaStreamTrack> mTrack;
  // Owns the graph track that our track borrows. Created in ConnectSource()
  // unless it came with a transferred track or from Clone() for a clone. Null
  // if our track was ended from the start, and after DisconnectSource(). A
  // holder that we have always has a graph track, because it is shut down only
  // by us, which then drops it, and a pending one was initialized before it
  // reached us.
  RefPtr<GraphTrackHolder> mHolder;
  // The promise of the transfer, given to our track in ConnectSource().
  RefPtr<GraphTrackPromise> mReady;
  // Whether we are registered with the real source as the sink of our track.
  bool mConnected = false;
};

}  // namespace mozilla::dom

#endif  // DOM_MEDIA_SYNCTRACKSOURCEPROXY_H_
