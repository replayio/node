#ifndef V8_REPLAY_GC_POLL_H_
#define V8_REPLAY_GC_POLL_H_

namespace v8 {
namespace internal {
class Isolate;
}  // namespace internal

namespace replayio {

// The GC runs at points which do not replay, so what it did to tracked
// FinalizationRegistries and WeakRefs, and to the embedder's objects (see
// ReplayGCRelease and ReplayGCPollParticipant in include/replayio.h), is
// recorded/replayed here
// instead, with a single value when there is nothing to describe. See
// src/replay/finalization-registry.h and src/replay/weak-refs.h.
class ReplayGCPoll {
 public:
  // Called at the end of every microtask checkpoint, when the embedder calls
  // Isolate::ClearKeptObjects(), and when the cleanup task for tracked
  // registries is done.
  static void Poll(internal::Isolate* isolate);
};

// When replaying, a weak callback or pre-finalizer runs at whichever
// collection reaches its object, which is not the recording's. That is fine
// when nothing observes what it does, or when the object's release is tracked
// (the callback calls NoteReplayGCReleaseCollected). Anything else may make
// the replay diverge, so this warns once for each callback which collected an
// object without noting a tracked release. Wrap every such callback in one.
class ReplayGCCallbackCheck {
 public:
  ReplayGCCallbackCheck();
  ~ReplayGCCallbackCheck();

  // Call after the callback when it ran for a collected object.
  void Collected(const void* callback, const char* kind);

 private:
  const bool active_;
  bool outer_noted_ = false;
};

}  // namespace replayio
}  // namespace v8

#endif  // V8_REPLAY_GC_POLL_H_
