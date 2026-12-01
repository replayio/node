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
  explicit FinalizableRelease(Finalizable* object) : object_(object) {}
  void Run() override { object_->RecordReplayFinalize(); }

 private:
  Finalizable* object_;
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
      env_->isolate(), std::make_unique<FinalizableRelease>(object), label);
}

void DeferredFinalization::Untrack(int id) {
  v8::replayio::UntrackReplayGCRelease(env_->isolate(), id);
}

void DeferredFinalization::OnCollected(int id) {
  CHECK(v8::recordreplay::IsRecording());
  v8::replayio::NoteReplayGCReleaseCollected(env_->isolate(), id);
}

bool DeferredFinalization::IsActive() const {
  if (!Enabled("AsyncWrap::EmitDestroy")) return false;
  // Destroy hooks being enabled is JS state, and so the same on both sides.
  if (env_->async_hooks()->fields()[AsyncHooks::kDestroy] != 0) return true;
  // None is: node would drop these from its next destroy immediate (see
  // AsyncWrap::DestroyAsyncIdsCallback), not keep them for a hook enabled
  // later. Only the recording has them. This drops them a little earlier, at
  // the poll instead of the immediate, so a hook enabled in between misses
  // them where node delivers them.
  destroyed_async_ids_.clear();
  return false;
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
