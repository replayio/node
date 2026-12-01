#include "src/replay/gc-poll.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "include/replayio.h"
#include "src/execution/isolate.h"
#include "src/handles/handles-inl.h"
#include "src/replay/finalization-registry.h"
#include "src/replay/replay-isolate-data.h"
#include "src/replay/replayio.h"
#include "src/replay/weak-refs.h"

#if V8_OS_POSIX
#include <dlfcn.h>
#endif

namespace v8 {
namespace replayio {

namespace i = internal;

namespace {

constexpr uintptr_t kPostCleanupTask = 1 << 0;
constexpr uintptr_t kCollectedRegistries = 1 << 1;
constexpr uintptr_t kClearedWeakRefs = 1 << 2;
constexpr uintptr_t kEmbedderPending = 1 << 3;
constexpr uintptr_t kCollectedGCReleases = 1 << 4;

// Whether the replay check's innermost callback noted a tracked release.
thread_local bool noted_gc_release_in_callback = false;

// Names a callback as "<binary>+0x<offset>", which stays the same across runs
// and resolves with the binary's symbols. When replaying, dladdr only reports
// the binary the linker mapped, so it is not an event.
std::string DescribeCallback(const void* callback) {
  uintptr_t address = reinterpret_cast<uintptr_t>(callback);
  std::string binary = "unknown";
#if V8_OS_POSIX
  Dl_info info;
  if (dladdr(callback, &info) && info.dli_fname && info.dli_fbase) {
    const char* slash = strrchr(info.dli_fname, '/');
    binary = slash ? slash + 1 : info.dli_fname;
    address -= reinterpret_cast<uintptr_t>(info.dli_fbase);
  }
#endif
  char offset[24];
  snprintf(offset, sizeof(offset), "+0x%zx", static_cast<size_t>(address));
  return binary + offset;
}

void RecordReplayIds(const char* why, std::vector<int>* ids) {
  ids->resize(recordreplay::RecordReplayValue(why, ids->size()));
  recordreplay::RecordReplayBytes(why, ids->data(), ids->size() * sizeof(int));
}

void TakeCollectedGCReleases(ReplayIsolateData* data, std::vector<int>* ids) {
  base::MutexGuard lock(&data->collected_gc_releases_mutex());
  ids->swap(data->collected_gc_releases());
}

// Runs and deletes the releases with these ids. An id without a release was
// untracked since the GC collected its object.
void RunGCReleases(i::Isolate* isolate, const std::vector<int>& ids) {
  ReplayIsolateData* data = isolate->replay_data();
  i::HandleScope scope(isolate);
  for (int id : ids) {
    auto it = data->gc_releases().find(id);
    if (it == data->gc_releases().end()) continue;
    std::unique_ptr<ReplayGCRelease> release = std::move(it->second);
    data->gc_releases().erase(it);
    release->Run();
  }
}

}  // namespace

void ReplayGCPoll::Poll(i::Isolate* isolate) {
  ReplayIsolateData* data = isolate->replay_data();
  // A participant's cleanup can run embedder code which reaches another poll.
  // That poll does nothing, on both sides. So does one the embedder suspended,
  // see AutoSuspendReplayGCPoll.
  if (!data || data->is_gc_polling() || data->gc_poll_suspended_depth()) return;
  bool v8_active =
      data->has_registered_weak_cells() || data->has_tracked_weak_refs();
  std::vector<ReplayGCPollParticipant*>& participants =
      data->active_gc_poll_participants();
  participants.clear();
  for (ReplayGCPollParticipant* participant : data->gc_poll_participants()) {
    if (participant->IsActive()) participants.push_back(participant);
  }
  bool releases_active = data->has_tracked_gc_releases();
  if (!v8_active && participants.empty() && !releases_active) return;
  if (!AreEventsAvailable()) return;
  data->set_is_gc_polling(true);

  uintptr_t flags = 0;
  std::vector<int> collected_registries;
  std::vector<int> cleared_weak_refs;
  std::vector<int> collected_gc_releases;
  if (recordreplay::IsRecording()) {
    if (v8_active) {
      if (ReplayFinalizationRegistries::ShouldPostCleanupTask(isolate)) {
        flags |= kPostCleanupTask;
      }
      ReplayFinalizationRegistries::TakeCollected(isolate,
                                                  &collected_registries);
      if (!collected_registries.empty()) flags |= kCollectedRegistries;
      ReplayWeakRefs::TakeCleared(isolate, &cleared_weak_refs);
      if (!cleared_weak_refs.empty()) flags |= kClearedWeakRefs;
    }
    for (ReplayGCPollParticipant* participant : participants) {
      if (participant->HasPending()) {
        flags |= kEmbedderPending;
        break;
      }
    }
    if (releases_active) {
      TakeCollectedGCReleases(data, &collected_gc_releases);
      if (!collected_gc_releases.empty()) flags |= kCollectedGCReleases;
    }
  }
  flags = recordreplay::RecordReplayValue("GC.poll", flags);

  if (flags & kCollectedRegistries) {
    RecordReplayIds("GC.poll collected registries", &collected_registries);
    if (recordreplay::IsReplaying()) {
      ReplayFinalizationRegistries::ReleaseCollected(isolate,
                                                     collected_registries);
    }
  }
  if (flags & kClearedWeakRefs) {
    RecordReplayIds("GC.poll cleared WeakRefs", &cleared_weak_refs);
    if (recordreplay::IsReplaying()) {
      ReplayWeakRefs::ClearTargets(isolate, cleared_weak_refs);
    }
  }
  if (flags & kPostCleanupTask) {
    ReplayFinalizationRegistries::PostCleanupTask(isolate);
  }
  // Before the participants, whose own cleanup can depend on it: node delivers
  // the GC's performance entries after the cleanup of what it collected.
  if (flags & kCollectedGCReleases) {
    RecordReplayIds("GC.poll collected releases", &collected_gc_releases);
    RunGCReleases(isolate, collected_gc_releases);
  }
  if (flags & kEmbedderPending) {
    CHECK_WITH_MSG(!participants.empty(),
                   "Recorded GC poll for embedder objects without an active "
                   "participant");
    for (ReplayGCPollParticipant* participant : participants) {
      participant->Poll();
    }
  }
  data->set_is_gc_polling(false);
}

AutoSuspendReplayGCPoll::AutoSuspendReplayGCPoll(Isolate* isolate)
    : isolate_(isolate), suspended_(false) {
  if (!recordreplay::IsRecordingOrReplaying()) return;
  // Without the data there is no poll to suspend: Poll() returns before it
  // records anything. The embedder has it from the point it added its first
  // participant, which node does for every isolate it runs an Environment on,
  // and this is not the place to make it: the module code which runs in these
  // scopes includes the finalizers the heap's tear down calls, after the data
  // was destroyed along with the Globals it holds.
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate_)->replay_data();
  if (!data) return;
  suspended_ = true;
  data->set_gc_poll_suspended_depth(data->gc_poll_suspended_depth() + 1);
}

AutoSuspendReplayGCPoll::~AutoSuspendReplayGCPoll() {
  if (!suspended_) return;
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate_)->replay_data();
  // Gone once the heap's tear down has started, as for a participant.
  if (!data) return;
  data->set_gc_poll_suspended_depth(data->gc_poll_suspended_depth() - 1);
}

void AddReplayGCPollParticipant(Isolate* isolate,
                                ReplayGCPollParticipant* participant) {
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate)->EnsureReplayData();
  CHECK(!data->is_gc_polling());
  data->gc_poll_participants().push_back(participant);
}

int TrackReplayGCRelease(Isolate* v8_isolate,
                         std::unique_ptr<ReplayGCRelease> release,
                         const char* label) {
  if (!recordreplay::IsRecordingOrReplaying() || !AreEventsAvailable()) {
    return 0;
  }
  i::Isolate* isolate = reinterpret_cast<i::Isolate*>(v8_isolate);
  ReplayIsolateData* data = isolate->EnsureReplayData();
  // The embedder tore down what releases refer to.
  if (data->are_gc_releases_cleared()) return 0;
  int id = data->NewGCReleaseId();
  recordreplay::Assert("TrackReplayGCRelease %s %d", label, id);
  data->gc_releases().emplace(id, std::move(release));
  return id;
}

void NoteReplayGCReleaseCollected(Isolate* isolate, int id) {
  if (!id) return;
  if (recordreplay::IsReplaying()) {
    noted_gc_release_in_callback = true;
    return;
  }
  if (!recordreplay::IsRecording()) return;
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate)->replay_data();
  // Gone once the heap's tear down has started, whose GCs collect everything.
  if (!data) return;
  base::MutexGuard lock(&data->collected_gc_releases_mutex());
  data->collected_gc_releases().push_back(id);
}

void UntrackReplayGCRelease(Isolate* isolate, int id) {
  if (!id) return;
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate)->replay_data();
  // Gone once the heap's tear down has started, along with the releases.
  if (!data) return;
  data->gc_releases().erase(id);
}

void ClearReplayGCReleases(Isolate* isolate) {
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate)->replay_data();
  if (!data) return;
  data->set_gc_releases_cleared();
  data->gc_releases().clear();
  base::MutexGuard lock(&data->collected_gc_releases_mutex());
  data->collected_gc_releases().clear();
}

void PollReplayGCReleases(Isolate* v8_isolate) {
  i::Isolate* isolate = reinterpret_cast<i::Isolate*>(v8_isolate);
  ReplayIsolateData* data = isolate->replay_data();
  // Unlike the GC poll, this runs inside script too, but not while a poll
  // runs: a release which reaches it leaves what it collected to the next one.
  if (!data || data->is_gc_polling() || data->gc_poll_suspended_depth() ||
      !data->has_tracked_gc_releases() || !AreEventsAvailable()) {
    return;
  }
  data->set_is_gc_polling(true);
  std::vector<int> ids;
  if (recordreplay::IsRecording()) TakeCollectedGCReleases(data, &ids);
  RecordReplayIds("GC releases", &ids);
  RunGCReleases(isolate, ids);
  data->set_is_gc_polling(false);
}

void RemoveReplayGCPollParticipant(Isolate* isolate,
                                   ReplayGCPollParticipant* participant) {
  ReplayIsolateData* data =
      reinterpret_cast<i::Isolate*>(isolate)->replay_data();
  // Gone once the heap's tear down has started.
  if (!data) return;
  CHECK(!data->is_gc_polling());
  std::vector<ReplayGCPollParticipant*>& participants =
      data->gc_poll_participants();
  participants.erase(
      std::remove(participants.begin(), participants.end(), participant),
      participants.end());
}

ReplayGCCallbackCheck::ReplayGCCallbackCheck()
    : active_(recordreplay::IsReplaying()) {
  if (active_) {
    outer_noted_ = noted_gc_release_in_callback;
    noted_gc_release_in_callback = false;
  }
}

ReplayGCCallbackCheck::~ReplayGCCallbackCheck() {
  if (active_) noted_gc_release_in_callback = outer_noted_;
}

void ReplayGCCallbackCheck::Collected(const void* callback, const char* kind) {
  if (!active_ || noted_gc_release_in_callback) return;
  // Tear down collects everything, after the last point which replays.
  i::Isolate* isolate = i::Isolate::TryGetCurrent();
  if (isolate && isolate->heap()->IsTearingDown()) return;

  // Callbacks run on each heap's own thread.
  static base::Mutex* mutex = new base::Mutex();
  static auto* warned = new std::unordered_set<const void*>();
  {
    base::MutexGuard lock(mutex);
    if (!warned->insert(callback).second) return;
  }
  recordreplay::Warning(
      "UntrackedGCCallback",
      {{"kind", kind}, {"callback", DescribeCallback(callback)}});
}

}  // namespace replayio
}  // namespace v8
