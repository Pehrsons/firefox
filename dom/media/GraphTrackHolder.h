/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef DOM_MEDIA_GRAPHTRACKHOLDER_H_
#define DOM_MEDIA_GRAPHTRACKHOLDER_H_

#include "mozilla/RefPtr.h"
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
 * released. Everything else is main thread only.
 *
 * The graph track is destroyed in Shutdown() and the destructor, so the
 * MediaStreamTrack borrowing it can rely on it until its owner shuts the holder
 * down.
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
   * Destroys the graph track. Idempotent. The owner keeps its reference.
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

 private:
  GraphTrackHolder(already_AddRefed<ProcessedMediaTrack> aTrack,
                   already_AddRefed<MediaInputPort> aPort);
  ~GraphTrackHolder();

  // The MediaTrack representing the MediaStreamTrack in the MediaTrackGraph,
  // which it borrows. Set on creation. Owned by us. Destroyed only in
  // Shutdown().
  RefPtr<ProcessedMediaTrack> mTrack;
  // The MediaInputPort connecting the input track to mTrack. Set on
  // creation. Owned by us. Destroyed only in Shutdown().
  RefPtr<MediaInputPort> mPort;
};

}  // namespace dom
}  // namespace mozilla

#endif  // DOM_MEDIA_GRAPHTRACKHOLDER_H_
