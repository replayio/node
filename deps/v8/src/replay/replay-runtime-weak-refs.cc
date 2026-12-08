#include "include/replayio.h"
#include "src/execution/arguments-inl.h"
#include "src/objects/js-weak-refs-inl.h"
#include "src/replay/finalization-registry.h"
#include "src/replay/replayio.h"
#include "src/replay/weak-refs.h"
#include "src/runtime/runtime-utils.h"

namespace v8 {
namespace internal {

RUNTIME_FUNCTION(Runtime_RecordReplayWeakRefConstruct) {
  HandleScope scope(isolate);
  DCHECK_EQ(1, args.length());
  replayio::ReplayWeakRefs::OnConstruct(isolate, args.at<JSWeakRef>(0));
  return ReadOnlyRoots(isolate).undefined_value();
}

// Called from WeakRef.prototype.deref(). Records/replays target liveness so
// the result is deterministic. When replaying, the GC keeps the target alive
// (see MarkingVisitorBase::VisitJSWeakRef) until it is observed dead here or
// ReplayGCPoll::Poll replays the recording's GC clearing it.
RUNTIME_FUNCTION(Runtime_RecordReplayWeakRefDeref) {
  HandleScope scope(isolate);
  DCHECK_EQ(1, args.length());
  Handle<JSWeakRef> weak_ref = args.at<JSWeakRef>(0);

  Handle<Object> target(weak_ref->target(), isolate);
  // The driver passes the value through where events are unavailable, e.g.
  // while evaluating in a replay pause, warning on every call.
  if (!replayio::AreEventsAvailable()) return *target;

  // Whether the recording's GC cleared the target where the replay's can
  // still have it, which nearly no deref finds.
  uintptr_t cleared = 0;
  if (recordreplay::IsRecording() && IsUndefined(*target, isolate)) {
    cleared = replayio::ReplayWeakRefs::IsClearedUnreplayed(isolate, *weak_ref);
  }
  cleared =
      recordreplay::RecordReplaySparseValue("JSWeakRef.deref cleared", cleared);
  if (cleared && !IsUndefined(*target, isolate)) {
    DCHECK(recordreplay::IsReplaying());
    weak_ref->set_target(ReadOnlyRoots(isolate).undefined_value());
    target = isolate->factory()->undefined_value();
  }
  recordreplay::Assert("JSWeakRef.deref %d", !IsUndefined(*target, isolate));
  return *target;
}

RUNTIME_FUNCTION(Runtime_RecordReplayFinalizationRegistryConstruct) {
  HandleScope scope(isolate);
  DCHECK_EQ(1, args.length());
  replayio::ReplayFinalizationRegistries::OnConstruct(
      isolate, args.at<JSFinalizationRegistry>(0));
  return ReadOnlyRoots(isolate).undefined_value();
}

RUNTIME_FUNCTION(Runtime_RecordReplayFinalizationRegistryRegister) {
  HandleScope scope(isolate);
  DCHECK_EQ(2, args.length());
  replayio::ReplayFinalizationRegistries::OnRegister(
      isolate, args.at<JSFinalizationRegistry>(0), args.at<WeakCell>(1));
  return ReadOnlyRoots(isolate).undefined_value();
}

}  // namespace internal
}  // namespace v8
