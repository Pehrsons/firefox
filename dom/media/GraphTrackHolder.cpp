/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "GraphTrackHolder.h"

#include "MediaTrackGraph.h"
#include "mozilla/AbstractThread.h"
#include "mozilla/Logging.h"
#include "nsThreadUtils.h"

extern mozilla::LazyLogModule gMediaStreamTrackLog;
#define LOG(type, ...) \
  MOZ_LOG_FMT(gMediaStreamTrackLog, type, MOZ_LOG_EXPAND_ARGS __VA_ARGS__)

namespace mozilla::dom {

// aPort is null for a graph track without input.
static void DestroyGraphObjects(ProcessedMediaTrack* aTrack,
                                MediaInputPort* aPort) {
  MOZ_ASSERT(NS_IsMainThread());
  LOG(LogLevel::Info,
      ("GraphTrackHolder destroying graph track {}", fmt::ptr(aTrack)));
  if (aPort) {
    aPort->Destroy();
  }
  aTrack->Destroy();
}

/* static */
already_AddRefed<GraphTrackHolder> GraphTrackHolder::Create(
    mozilla::MediaTrack* aInputTrack, MediaTrackGraph* aGraph) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(aInputTrack);
  MOZ_ASSERT(aGraph);
  // Even if the input track is destroyed we need a graph track so that methods
  // like MediaStreamTrack::AddListener still work. Keeping the number of paths
  // to a minimum also helps prevent bugs elsewhere. We'll be ended through the
  // source soon enough.
  RefPtr<ProcessedMediaTrack> track = aGraph->CreateForwardedInputTrack(
      aInputTrack->mType, mozilla::MediaTrack::Flag::EnableCanonicals);
  RefPtr<MediaInputPort> port = track->AllocateInputPort(aInputTrack);
  return do_AddRef(new GraphTrackHolder(track.forget(), port.forget()));
}

/* static */
already_AddRefed<GraphTrackHolder> GraphTrackHolder::CreatePending() {
  return do_AddRef(new GraphTrackHolder(nullptr, nullptr));
}

GraphTrackHolder::GraphTrackHolder(already_AddRefed<ProcessedMediaTrack> aTrack,
                                   already_AddRefed<MediaInputPort> aPort)
    : mTrack(aTrack),
      mPort(aPort),
      mAvailable(mAvailableHolder.Ensure(__func__)) {
  if (mTrack) {
    mAvailableHolder.Resolve(mTrack, __func__);
  }
  LOG(LogLevel::Info, ("GraphTrackHolder {} created with graph track {}",
                       fmt::ptr(this), fmt::ptr(mTrack.get())));
}

void GraphTrackHolder::InitializePending(MediaSegment::Type aType,
                                         MediaTrackGraph* aGraph,
                                         mozilla::MediaTrack* aInputTrack) {
  MOZ_ASSERT(NS_IsMainThread());
  MOZ_ASSERT(!mTrack);
  MOZ_ASSERT(!mAvailableHolder.IsEmpty(),
             "InitializePending() is not called after Shutdown()");
  mTrack = aGraph->CreateForwardedInputTrack(
      aType, mozilla::MediaTrack::Flag::EnableCanonicals);
  if (aInputTrack) {
    mPort = mTrack->AllocateInputPort(aInputTrack);
  }
  mAvailableHolder.Resolve(mTrack, __func__);
  LOG(LogLevel::Info, ("GraphTrackHolder {} created with graph track {}",
                       fmt::ptr(this), fmt::ptr(mTrack.get())));
}

GraphTrackHolder::~GraphTrackHolder() {
  MOZ_ASSERT(NS_IsMainThread());
  LOG(LogLevel::Debug, ("GraphTrackHolder {} destroyed", fmt::ptr(this)));
  Shutdown();
}

void GraphTrackHolder::SetFence(GraphTrackPromise* aFence) {
  MOZ_ASSERT(aFence);
  if (!NS_IsMainThread()) {
    // The dispatch fails only during shutdown, when the graph is shut down and
    // there is nothing left to wait for.
    (void)NS_DispatchToMainThread(
        NS_NewRunnableFunction("GraphTrackHolder::SetFence",
                               [self = RefPtr(this), fence = RefPtr(aFence)] {
                                 self->SetFence(fence);
                               }));
    return;
  }
  MOZ_ASSERT(mTrack, "A holder is not shut down while its track is live");
  MOZ_ASSERT(aFence != mAvailable);
  mFenceRequest.DisconnectIfExists();
  mFence = aFence;
  // Keeps us alive until the fence has resolved.
  mFence
      ->Then(AbstractThread::MainThread(), __func__,
             [self = RefPtr(this)](
                 const GraphTrackPromise::ResolveOrRejectValue&) {
               self->OnFenceSettled();
             })
      ->Track(mFenceRequest);
}

void GraphTrackHolder::OnFenceSettled() {
  MOZ_ASSERT(NS_IsMainThread());
  mFenceRequest.Complete();
  mFence = nullptr;
}

void GraphTrackHolder::Shutdown() {
  MOZ_ASSERT(NS_IsMainThread());
  mAvailableHolder.RejectIfExists(NS_ERROR_ABORT, __func__);
  if (!mTrack) {
    return;
  }
  RefPtr<ProcessedMediaTrack> track = std::move(mTrack);
  RefPtr<MediaInputPort> port = std::move(mPort);
  if (!mFence) {
    DestroyGraphObjects(track, port);
    return;
  }
  LOG(LogLevel::Info, ("GraphTrackHolder {} waiting for its fence to destroy "
                       "graph track {}",
                       fmt::ptr(this), fmt::ptr(track.get())));
  mFence->Then(AbstractThread::MainThread(), __func__,
               [track, port](const GraphTrackPromise::ResolveOrRejectValue&) {
                 DestroyGraphObjects(track, port);
               });
}

}  // namespace mozilla::dom

#undef LOG
