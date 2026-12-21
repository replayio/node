#ifndef V8_REPLAY_REPLAY_ISOLATE_DATA_H_
#define V8_REPLAY_REPLAY_ISOLATE_DATA_H_

#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "include/v8-internal.h"
#include "include/v8.h"
#include "src/base/platform/mutex.h"

namespace v8 {
namespace replayio {

class ReplayGCPollParticipant;
class ReplayGCRelease;

// General-purpose per-Isolate data for recording and replaying.
class ReplayIsolateData {
 public:
  ReplayIsolateData() = default;
  ~ReplayIsolateData();

  ReplayIsolateData(const ReplayIsolateData&) = delete;
  ReplayIsolateData& operator=(const ReplayIsolateData&) = delete;

  // A tracked FinalizationRegistry with registered cells, watched while
  // recording so that the replay can be told when the GC collected it.
  struct RecordedFinalizationRegistry {
    ReplayIsolateData* data;
    int id;
    v8::Global<v8::Value> registry;
  };

  // GC poll state, see src/replay/gc-poll.h.

  // The embedder's participants, in the order they were added.
  std::vector<ReplayGCPollParticipant*>& gc_poll_participants() {
    return gc_poll_participants_;
  }
  // The participants which are active at the current poll, kept here so that
  // polls do not allocate.
  std::vector<ReplayGCPollParticipant*>& active_gc_poll_participants() {
    return active_gc_poll_participants_;
  }
  bool is_gc_polling() const { return is_gc_polling_; }
  void set_is_gc_polling(bool polling) { is_gc_polling_ = polling; }
  // How many AutoSuspendReplayGCPoll scopes the embedder has open.
  int gc_poll_suspended_depth() const { return gc_poll_suspended_depth_; }
  void set_gc_poll_suspended_depth(int depth) {
    gc_poll_suspended_depth_ = depth;
  }

  // Embedder releases, see ReplayGCRelease in include/replayio.h.

  int NewGCReleaseId() { return next_gc_release_id_++; }
  bool has_gc_releases() const { return !gc_releases_.empty(); }
  bool are_gc_releases_cleared() const { return gc_releases_cleared_; }
  void set_gc_releases_cleared() { gc_releases_cleared_ = true; }
  // The tracked releases, by id. Its ids are the same on both sides at every
  // poll: an id is only added or removed at points which replay. A release
  // untracked elsewhere is null.
  std::unordered_map<int, std::unique_ptr<ReplayGCRelease>>& gc_releases() {
    return gc_releases_;
  }
  // While recording, the ids the GC collected which the recording does not
  // describe yet. Guarded by the mutex, as a sweeper thread can add one.
  base::Mutex& collected_gc_releases_mutex() {
    return collected_gc_releases_mutex_;
  }
  std::vector<int>& collected_gc_releases() { return collected_gc_releases_; }
  // Whether collected_gc_releases() is non-empty, readable without the mutex.
  std::atomic<bool>& has_collected_gc_releases() {
    return has_collected_gc_releases_;
  }

  // FinalizationRegistry state, see src/replay/finalization-registry.h.

  int NewFinalizationRegistryId() { return next_finalization_registry_id_++; }
  int NewWeakCellId() { return next_weak_cell_id_++; }

  bool has_registered_weak_cells() const { return has_registered_weak_cells_; }
  void set_has_registered_weak_cells() { has_registered_weak_cells_ = true; }

  bool is_finalization_registry_cleanup_task_posted() const {
    return is_finalization_registry_cleanup_task_posted_;
  }
  void set_is_finalization_registry_cleanup_task_posted(bool posted) {
    is_finalization_registry_cleanup_task_posted_ = posted;
  }

  // While replaying, the tracked registries with registered cells, by
  // JSFinalizationRegistry::record_replay_id. An entry is dropped once the
  // recording shows that the GC collected the registry.
  std::unordered_map<int, v8::Global<v8::Value>>&
  retained_finalization_registries() {
    return retained_finalization_registries_;
  }

  // While recording, weak handles to the same set of registries.
  std::unordered_map<int, std::unique_ptr<RecordedFinalizationRegistry>>&
  recorded_finalization_registries() {
    return recorded_finalization_registries_;
  }

  // While recording, ids of registries the GC collected which the recording
  // does not describe yet.
  std::vector<int>& collected_finalization_registries() {
    return collected_finalization_registries_;
  }

  // WeakRef state, see src/replay/weak-refs.h.

  int NewWeakRefId() {
    has_tracked_weak_refs_ = true;
    return next_weak_ref_id_++;
  }
  bool has_tracked_weak_refs() const { return has_tracked_weak_refs_; }

  // While recording, ids of tracked WeakRefs whose target the GC cleared and
  // which the recording does not describe yet.
  std::vector<int>& cleared_weak_refs() { return cleared_weak_refs_; }

  // While replaying, the location of a global handle to a WeakArrayList of the
  // tracked WeakRefs, or null before the first one.
  internal::Address* tracked_weak_refs_location() const {
    return tracked_weak_refs_location_;
  }
  void set_tracked_weak_refs_location(internal::Address* location) {
    tracked_weak_refs_location_ = location;
  }

  // Off the main thread, every script compiled while compilation cache
  // lookups are recorded, by script id. A cache hit's script id is recorded,
  // and the replay, which doesn't use the cache, finds the same script here:
  // when replaying the value is an eternal handle index, so these scripts are
  // never collected. When recording it is -1, as only the ids are needed.
  std::unordered_map<int, int>& compilation_cache_scripts() {
    return compilation_cache_scripts_;
  }

  // While recording, the ids of scripts which had a function compiled, or its
  // bytecode flushed, after the script itself was compiled (see
  // src/replay/code-cache.h). Guarded by the mutex, as a GC job thread can add
  // one.
  base::Mutex& scripts_with_changed_functions_mutex() {
    return scripts_with_changed_functions_mutex_;
  }
  std::unordered_set<int>& scripts_with_changed_functions() {
    return scripts_with_changed_functions_;
  }

 private:
  std::vector<ReplayGCPollParticipant*> gc_poll_participants_;
  std::vector<ReplayGCPollParticipant*> active_gc_poll_participants_;
  bool is_gc_polling_ = false;
  int gc_poll_suspended_depth_ = 0;

  int next_gc_release_id_ = 1;
  // Set by ClearReplayGCReleases(), after which nothing is tracked.
  bool gc_releases_cleared_ = false;
  std::unordered_map<int, std::unique_ptr<ReplayGCRelease>> gc_releases_;
  base::Mutex collected_gc_releases_mutex_;
  std::vector<int> collected_gc_releases_;
  std::atomic<bool> has_collected_gc_releases_ = false;

  int next_finalization_registry_id_ = 1;
  int next_weak_cell_id_ = 1;

  // Set by the first FinalizationRegistry.prototype.register() call on a
  // tracked registry and never cleared. While unset, and without a tracked
  // WeakRef or an active participant, the ClearKeptObjects poll records
  // nothing.
  //
  // A count of outstanding registrations could stop the poll from recording
  // again once it drops to zero, as long as there is no tracked WeakRef or
  // active participant either, and shrink recordings. To be correct it would
  // have to:
  //   - decrement on callback delivery and on unregister() (per removed cell),
  //   - account for the cells of a collected registry only once the recording
  //     describes the collection, which is when replay learns about it,
  //   - ignore cells registered after diverging.
  // A mismatch desyncs the recorded value stream. Typical users keep
  // registrations outstanding for the life of the page, so the count would
  // rarely return to zero and is unlikely to be worth it.
  bool has_registered_weak_cells_ = false;

  // Whether a cleanup task for tracked registries is posted and has not run.
  bool is_finalization_registry_cleanup_task_posted_ = false;

  std::unordered_map<int, v8::Global<v8::Value>>
      retained_finalization_registries_;
  std::unordered_map<int, std::unique_ptr<RecordedFinalizationRegistry>>
      recorded_finalization_registries_;
  std::vector<int> collected_finalization_registries_;

  int next_weak_ref_id_ = 1;
  // Set by the first tracked WeakRef and never cleared. From then on the
  // ClearKeptObjects poll records a value at every microtask checkpoint.
  bool has_tracked_weak_refs_ = false;
  std::vector<int> cleared_weak_refs_;
  internal::Address* tracked_weak_refs_location_ = nullptr;

  std::unordered_map<int, int> compilation_cache_scripts_;

  base::Mutex scripts_with_changed_functions_mutex_;
  std::unordered_set<int> scripts_with_changed_functions_;
};

}  // namespace replayio
}  // namespace v8

#endif  // V8_REPLAY_REPLAY_ISOLATE_DATA_H_
