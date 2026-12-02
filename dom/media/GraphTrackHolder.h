/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_GRAPHTRACKHOLDER_H_
#define DOM_MEDIA_GRAPHTRACKHOLDER_H_

#include "MediaSegment.h"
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
 * borrows the graph track. A clone of a track on a worker gets a holder that is
 * pending until it is initialized on the main thread, see CreatePending().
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
   * Creates a holder without a graph track yet, for a clone of a track on
   * another thread. Any thread. InitializePending() gives it one on the main
   * thread, which its creator ensures happens before the holder reaches a track
   * that needs the graph track on the main thread, e.g., by being transferred.
   */
  static already_AddRefed<GraphTrackHolder> CreatePending();

  /**
   * Gives a pending holder its graph track of type aType in aGraph, forwarding
   * aInputTrack if given, and resolves Available(). Without input the graph
   * track ends at once.
   */
  void InitializePending(MediaSegment::Type aType, MediaTrackGraph* aGraph,
                         mozilla::MediaTrack* aInputTrack);

  /**
   * Makes the holder wait for aFence to settle before destroying the graph
   * track, and stay alive until then. The track that the holder is transferred
   * from ensures that aFence resolves after what it queued for the graph track.
   * Not the holder's own Available(). Any thread. Replaces an earlier fence, as
   * the transferring track's fence resolves after that.
   */
  void SetFence(GraphTrackPromise* aFence);

  /**
   * Destroys the graph track, once the fence has resolved if there is one, and
   * rejects Available() at once if the holder is still pending. Idempotent. The
   * owner keeps its reference.
   */
  void Shutdown();

  /**
   * The graph track, borrowed by the MediaStreamTrack. Non-null from creation,
   * or from InitializePending() for a pending holder, until Shutdown().
   */
  ProcessedMediaTrack* GraphTrack() const {
    MOZ_ASSERT(NS_IsMainThread());
    return mTrack;
  }

  /**
   * Resolved with the graph track as soon as there is one, i.e., on creation
   * unless the holder is pending, and by InitializePending(). Rejected if a
   * pending holder is shut down, or destroyed, before that. Any thread.
   */
  RefPtr<GraphTrackPromise> Available() const { return mAvailable; }

 private:
  GraphTrackHolder(already_AddRefed<ProcessedMediaTrack> aTrack,
                   already_AddRefed<MediaInputPort> aPort);
  ~GraphTrackHolder();

  void OnFenceSettled();

  // The MediaTrack representing the MediaStreamTrack in the MediaTrackGraph,
  // which it borrows. Set on creation, or by InitializePending(). Owned by us.
  // Destroyed only in Shutdown().
  RefPtr<ProcessedMediaTrack> mTrack;
  // The MediaInputPort connecting the input track to mTrack. Set with mTrack,
  // unless mTrack has no input. Owned by us. Destroyed only in Shutdown().
  RefPtr<MediaInputPort> mPort;
  // Settles mAvailable, and is empty once it has. Resolved at construction for
  // a holder with a graph track, resolved by InitializePending() for a pending
  // one, and rejected by Shutdown() if still pending. Written on the creating
  // thread before the holder is shared, and used only on the main thread after
  // that. Available() only reads the immutable mAvailable.
  MozPromiseHolder<GraphTrackPromise> mAvailableHolder;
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
