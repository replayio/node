#include "node_deferred_finalization.h"

#include "async_wrap.h"
#include "env-inl.h"
#include "node.h"

namespace node {
namespace recordreplay {

namespace {

// Runs the cleanup of a tracked Finalizable, which stays alive until then on
// both sides.
class FinalizableRelease : public v8::replayio::ReplayGCRelease {
 public:
  FinalizableRelease(Finalizable* object, std::weak_ptr<void> environment)
      : object_(object), environment_(std::move(environment)) {}
  void Run() override {
    // V8 keeps the release as long as the isolate. When the Environment was
    // freed first, its cleanup already finalized the object, and some objects
    // (e.g. N-API references their module owns) stay allocated without
    // untracking.
    if (environment_.expired()) return;
    object_->RecordReplayFinalize();
  }

 private:
  Finalizable* object_;
  std::weak_ptr<void> environment_;
};

}  // anonymous namespace

DeferredFinalization::DeferredFinalization(Environment* env) : env_(env) {
  if (!v8::recordreplay::IsRecordingOrReplaying()) return;
  registered_ = true;
  v8::replayio::AddReplayGCPollParticipant(env_->isolate(), this);
}

DeferredFinalization::~DeferredFinalization() {
  if (!registered_) return;
  v8::replayio::RemoveReplayGCPollParticipant(env_->isolate(), this);
}

bool DeferredFinalization::Enabled(const char* label) {
  return v8::recordreplay::IsRecordingOrReplaying("deferred-finalization",
                                                  label);
}

bool DeferredFinalization::AddDestroyedAsyncId(double async_id) {
  if (!Enabled("AsyncWrap::EmitDestroy")) return false;
  // Runs inside the GC, so this only notes the id for the next poll. When
  // replaying, the recording names the ids to deliver.
  if (v8::recordreplay::IsRecording()) {
    destroyed_async_ids_.push_back(async_id);
  }
  return true;
}

int DeferredFinalization::Track(Finalizable* object, const char* label) {
  if (!Enabled(label) || !AreEventsRecorded()) return 0;
  return v8::replayio::TrackReplayGCRelease(
      env_->isolate(),
      std::make_unique<FinalizableRelease>(object, alive_),
      label);
}

void DeferredFinalization::Untrack(int id) {
  v8::replayio::UntrackReplayGCRelease(env_->isolate(), id);
}

void DeferredFinalization::OnCollected(int id) {
  CHECK(v8::recordreplay::IsRecording());
  v8::replayio::NoteReplayGCReleaseCollected(env_->isolate(), id);
}

bool DeferredFinalization::IsActive() const {
  // Also while no destroy hook is enabled: ids noted while one was must still
  // be drained, which drops them (see AsyncWrap::EmitDestroy), or a hook
  // enabled later would receive them.
  return Enabled("AsyncWrap::EmitDestroy");
}

bool DeferredFinalization::HasPending() const {
  return !destroyed_async_ids_.empty();
}

void DeferredFinalization::Poll() {
  std::vector<double> ids;
  ids.swap(destroyed_async_ids_);
  ids.resize(v8::recordreplay::RecordReplayValue(
      "DeferredFinalization.poll destroyed async ids", ids.size()));
  v8::recordreplay::RecordReplayBytes(
      "DeferredFinalization.poll destroyed async ids",
      ids.data(),
      ids.size() * sizeof(double));
  // Events are allowed here, so these take the regular path: onto the destroy
  // list, delivered from an immediate.
  for (double async_id : ids) {
    AsyncWrap::EmitDestroy(env_, async_id);
  }
}

}  // namespace recordreplay
}  // namespace node
