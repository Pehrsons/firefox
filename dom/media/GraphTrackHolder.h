/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_GRAPHTRACKHOLDER_H_
#define DOM_MEDIA_GRAPHTRACKHOLDER_H_

#include "mozilla/MozPromise.h"
#include "mozilla/RefPtr.h"
#include "mozilla/dom/MediaStreamTrack.h"
#include "nsThreadUtils.h"

namespace mozilla {

class MediaInputPort;
class MediaTrack;
class MediaTrackGraph;
class ProcessedMediaTrack;

namespace dom {

/**
 * Owns the MediaTrackGraph track of a MediaStreamTrack, which borrows it. Only
 * the main thread creates and destroys graph objects, so this lets tracks on
 * other threads, i.e., in dedicated workers, have a graph track too.
 *
 * There is one holder, and one graph track, per MediaStreamTrack, which moves
 * with the track when it is transferred. The holder is owned by the source
 * proxy of the track, on the track's thread: a SyncTrackSourceProxy or an
 * AsyncTrackSourceProxy. The proxy shuts it down when the track no longer
 * borrows the graph track.
 *
 * The holder is refcounted thread-safely, may be AddRefed and Released on any
 * thread and is destroyed on the main thread when the last reference is
 * released. Available() may be called on any thread. Everything else is main
 * thread only.
 *
 * The graph track is destroyed in Shutdown() and the destructor, so the
 * MediaStreamTrack borrowing it can rely on it until its owner shuts the holder
 * down.
 *
 * What the previous owner of a transferred holder queued for the graph track
 * from its own thread, like disconnecting mirrors, may not have reached the
 * MediaTrackGraph when the holder is shut down by the next owner, and the graph
 * track must not be destroyed before. A transferring track therefore gives the
 * holder a fence, see SetFence(), which Shutdown() waits for, and which keeps
 * the holder alive.
 */
class GraphTrackHolder final {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING_WITH_DELETE_ON_MAIN_THREAD(
      GraphTrackHolder)

  /**
   * Creates a holder for aInputTrack, the MediaTrack that a MediaStreamTrack's
   * producer produces its media into, giving it a graph track in aGraph
   * forwarding aInputTrack. aGraph is aInputTrack's graph unless aInputTrack
   * has been destroyed.
   */
  static already_AddRefed<GraphTrackHolder> Create(
      mozilla::MediaTrack* aInputTrack, MediaTrackGraph* aGraph);

  /**
   * Makes the holder wait for aFence to settle before destroying the graph
   * track, and stay alive until then. The track that the holder is transferred
   * from ensures that aFence resolves after what it queued for the graph track.
   * Not the holder's own Available(). Any thread. Replaces an earlier fence, as
   * the transferring track's fence resolves after that.
   */
  void SetFence(GraphTrackPromise* aFence);

  /**
   * Destroys the graph track, once the fence has resolved if there is one.
   * Idempotent. The owner keeps its reference.
   */
  void Shutdown();

  /**
   * The graph track, borrowed by the MediaStreamTrack. Non-null from creation
   * until Shutdown(), and null after.
   */
  ProcessedMediaTrack* GraphTrack() const {
    MOZ_ASSERT(NS_IsMainThread());
    return mTrack;
  }

  /**
   * Resolved with the graph track on creation. Any thread.
   */
  RefPtr<GraphTrackPromise> Available() const { return mAvailable; }

 private:
  GraphTrackHolder(already_AddRefed<ProcessedMediaTrack> aTrack,
                   already_AddRefed<MediaInputPort> aPort);
  ~GraphTrackHolder();

  void OnFenceSettled();

  // The MediaTrack representing the MediaStreamTrack in the MediaTrackGraph,
  // which it borrows. Set on creation. Owned by us. Destroyed only in
  // Shutdown().
  RefPtr<ProcessedMediaTrack> mTrack;
  // The MediaInputPort connecting the input track to mTrack. Set on
  // creation. Owned by us. Destroyed only in Shutdown().
  RefPtr<MediaInputPort> mPort;
  // Immutable. See Available().
  const RefPtr<GraphTrackPromise> mAvailable;
  // Pending until the previous owner's operations on mTrack have reached the
  // MediaTrackGraph, see SetFence(), and our request for it.
  RefPtr<GraphTrackPromise> mFence;
  MozPromiseRequestHolder<GraphTrackPromise> mFenceRequest;
};

}  // namespace dom
}  // namespace mozilla

#endif  // DOM_MEDIA_GRAPHTRACKHOLDER_H_
