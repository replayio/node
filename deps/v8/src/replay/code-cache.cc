#include "src/replay/code-cache.h"

#include <atomic>
#include <cstring>
#include <memory>

#include "include/replayio.h"
#include "src/base/memory.h"
#include "src/codegen/script-details.h"
#include "src/execution/isolate.h"
#include "src/flags/flags-impl.h"
#include "src/flags/flags.h"
#include "src/objects/contexts-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/script-inl.h"
#include "src/objects/shared-function-info-inl.h"
#include "src/objects/string-inl.h"
#include "src/replay/dependency-graph.h"
#include "src/replay/replayio.h"
#include "src/snapshot/code-serializer.h"
#include "src/snapshot/snapshot-utils.h"
#include "src/snapshot/snapshot.h"
#include "src/strings/string-hasher-inl.h"
#include "third_party/rapidhash-v8/secret.h"

namespace v8 {

namespace internal {
extern bool gRecordReplayAssertValues;
extern bool RecordReplayIgnoreScriptByURL(const char* url);
uint32_t ComputeFlagListHash(bool record_replay_build_id);
}  // namespace internal

namespace replayio {

using internal::AlignedCachedData;
using internal::Context;
using internal::DirectHandle;
using internal::FixedArray;
using internal::Handle;
using internal::Isolate;
using internal::MaybeDirectHandle;
using internal::MaybeHandle;
using internal::Object;
using internal::Script;
using internal::ScriptDetails;
using internal::SerializedCodeData;
using internal::SharedFunctionInfo;
using internal::String;
using internal::Tagged;

namespace {

// V8's and the embedder's built-in scripts, whichever thread compiles them.
bool IgnoresScriptByName(const ScriptDetails& script_details) {
  Handle<Object> script_name;
  if (script_details.name_obj.ToHandle(&script_name)) {
    std::unique_ptr<char[]> name_cstr =
        internal::Cast<String>(*script_name)->ToCString();
    return internal::RecordReplayIgnoreScriptByURL(name_cstr.get());
  }
  return false;
}

thread_local bool gSerializingWithoutRecordReplay = false;
thread_local bool gDeserializingBuiltinCodeCache = false;

ScriptCompiler::CachedData* SerializeWithoutRecordReplay(
    Isolate* isolate, Handle<SharedFunctionInfo> info) {
  CHECK(!gSerializingWithoutRecordReplay);
  gSerializingWithoutRecordReplay = true;
  ScriptCompiler::CachedData* data =
      internal::CodeSerializer::Serialize(isolate, info);
  gSerializingWithoutRecordReplay = false;
  return data;
}

// What a code cache was compiled from, put right after the payload of those
// made while recording, and of those made by a replay which diverged, so that
// it checks caches as the recording would. V8 only sees the cache up to there:
// debug builds check that nothing follows the payload. FlagList::Hash() has the
// recording's build in it, so a cache from another build, where bytecode can be
// different, is rejected before this is used.
struct CodeCacheOrigin {
  static constexpr uint64_t kMagic = 0x6f72696765706c79;

  uint64_t magic = kMagic;
  // Of the source and of what else the bytecode depends on.
  uint64_t source_hash = 0;
  // Whether the bytecode advances the progress counter.
  uint64_t instrumented = 0;
  // Whether it refers to instrumentation sites, which only exist in the
  // process which compiled it.
  uint64_t has_instrumentation_sites = 0;
  // Whether its functions changed after the script was compiled: a compile
  // from source compiles others, and leaves the rest for their first call.
  // Only known when recording.
  uint64_t functions_changed = 0;
  // Whether any of it may have been compiled with precise coverage, which
  // changes what the program computes: sloppy functions' arguments objects see
  // stores to parameters that a declaration shadows.
  uint64_t has_coverage = 0;
};

uint64_t HashString(Isolate* isolate, DirectHandle<String> string,
                    uint64_t seed) {
  string = String::Flatten(isolate, string);
  internal::DisallowGarbageCollection no_gc;
  String::FlatContent content = string->GetFlatContent(no_gc);
  uint64_t hash =
      content.IsOneByte()
          ? internal::detail::GetRapidHash(content.ToOneByteVector().begin(),
                                           string->length(), seed,
                                           RAPIDHASH_DEFAULT_SECRET)
          : internal::detail::GetRapidHash(content.ToUC16Vector().begin(),
                                           string->length(), seed,
                                           RAPIDHASH_DEFAULT_SECRET);
  return base::hash_combine(hash, string->length());
}

uint64_t HashSource(Isolate* isolate, DirectHandle<String> source,
                    MaybeHandle<FixedArray> maybe_wrapped_arguments,
                    int with_scope_count) {
  uint64_t hash = HashString(isolate, source, with_scope_count);
  Handle<FixedArray> wrapped_arguments;
  if (maybe_wrapped_arguments.ToHandle(&wrapped_arguments)) {
    for (int i = 0; i < wrapped_arguments->length(); i++) {
      DirectHandle<String> argument(
          internal::Cast<String>(wrapped_arguments->get(i)), isolate);
      hash = HashString(isolate, argument, hash);
    }
  }
  return hash;
}

int WithScopeCount(Tagged<SharedFunctionInfo> info) {
  int count = 0;
  if (!info->HasOuterScopeInfo()) return count;
  Tagged<internal::ScopeInfo> scope_info = info->GetOuterScopeInfo();
  while (true) {
    if (scope_info->scope_type() == internal::WITH_SCOPE) count++;
    if (!scope_info->HasOuterScopeInfo()) return count;
    scope_info = scope_info->OuterScopeInfo();
  }
}

// Asserted values refer to instrumentation sites, which only exist in the
// process which compiled the bytecode.
bool BytecodeHasInstrumentationSites() {
  return internal::gRecordReplayAssertValues ||
         internal::RecordReplayDependencyGraph::AssertsUpdates();
}

// Where the origin of a cache starts, past the end of its payload.
size_t OriginOffset(const uint8_t* data) {
  return SerializedCodeData::kHeaderSize +
         base::ReadLittleEndianValue<uint32_t>(
             reinterpret_cast<internal::Address>(data) +
             SerializedCodeData::kPayloadLengthOffset);
}

std::unique_ptr<ScriptCompiler::CachedData> AppendOrigin(
    const ScriptCompiler::CachedData& data, const CodeCacheOrigin& origin) {
  CHECK_EQ(OriginOffset(data.data), static_cast<size_t>(data.length));
  int length = data.length + sizeof(origin);
  uint8_t* buffer = internal::NewArray<uint8_t>(length);
  memcpy(buffer, data.data, data.length);
  memcpy(buffer + data.length, &origin, sizeof(origin));
  return std::make_unique<ScriptCompiler::CachedData>(
      buffer, length, ScriptCompiler::CachedData::BufferOwned);
}

// Reads the origin of a cache, if it has one, and returns the length of the
// part V8 sees. A program may have added bytes after the origin.
int ReadOrigin(const AlignedCachedData& data, CodeCacheOrigin* origin) {
  size_t length = data.length();
  if (length < SerializedCodeData::kHeaderSize) return data.length();
  size_t offset = OriginOffset(data.data());
  if (offset + sizeof(CodeCacheOrigin) > length) return data.length();
  memcpy(origin, data.data() + offset, sizeof(CodeCacheOrigin));
  if (origin->magic != CodeCacheOrigin::kMagic) return data.length();
  return static_cast<int>(offset);
}

std::unique_ptr<ScriptCompiler::CachedData> SerializeWithOrigin(
    Isolate* isolate, Handle<SharedFunctionInfo> info) {
  // The replay doesn't serialize the cache.
  AutoDisallowEvents disallow("CodeCache.Serialize");
  std::unique_ptr<ScriptCompiler::CachedData> data(
      SerializeWithoutRecordReplay(isolate, info));
  if (!data) return data;

  DirectHandle<Script> script(internal::Cast<Script>(info->script()), isolate);
  MaybeHandle<FixedArray> wrapped_arguments;
  if (script->is_wrapped()) {
    wrapped_arguments = handle(script->wrapped_arguments(), isolate);
  }
  CodeCacheOrigin origin;
  origin.source_hash = HashSource(
      isolate, direct_handle(internal::Cast<String>(script->source()), isolate),
      wrapped_arguments, WithScopeCount(*info));
  origin.instrumented = script->record_replay_instrumented();
  origin.has_instrumentation_sites = BytecodeHasInstrumentationSites();
  origin.functions_changed = script->record_replay_functions_changed();
  // Bytecode flushing stays off once coverage left best-effort mode, so any
  // function compiled since may have been compiled with it.
  origin.has_coverage = !isolate->is_best_effort_code_coverage() ||
                        isolate->disable_bytecode_flushing();
  return AppendOrigin(*data, origin);
}

// Whether the cache is accepted, given its origin (whose magic is left 0 if it
// has none), and whether the recording can run its code instead of compiling
// the script from its source as the replay does.
bool CheckCache(Isolate* isolate, AlignedCachedData* cached_data,
                const CodeCacheOrigin& origin, DirectHandle<String> source,
                const ScriptDetails& script_details, int with_scope_count,
                bool instrumented, bool* deserialize) {
  internal::HandleScope scope(isolate);
  {
    // The replay doesn't check the cache.
    AutoDisallowEvents disallow("CodeCache.Check");
    Handle<FixedArray> wrapped_arguments;
    USE(script_details.wrapped_arguments.ToHandle(&wrapped_arguments));
    internal::SerializedCodeSanityCheckResult result;
    SerializedCodeData::FromCachedData(
        isolate, cached_data,
        SerializedCodeData::SourceHash(source, wrapped_arguments,
                                       script_details.origin_options),
        &result);
    if (result != internal::SerializedCodeSanityCheckResult::kSuccess) {
      return false;
    }
  }
  // V8 only compares the length of the source with the cache's, so a program
  // can run cached code which isn't its source's (bytenode does). The replay
  // compiles the program's scripts from their source, to instrument them.
  //
  // Nor do the cache's flags say which flags its code was compiled with: a
  // program which changes flags such as --use-strict between compiling a
  // script and making its cache can get code here that the replay's compile
  // from source doesn't match. Node leaves changing flags after startup
  // undefined.
  if (origin.magic != CodeCacheOrigin::kMagic ||
      origin.source_hash != HashSource(isolate, source,
                                       script_details.wrapped_arguments,
                                       with_scope_count)) {
    return false;
  }
  // The program can use a worker's cache on the main thread or the other way
  // around, and only the main thread's code is instrumented. Instrumentation
  // sites only exist in the process which compiled the bytecode. Precise
  // coverage, when the cache was made or now, changes what a compile from
  // source produces, which the replay does. It also changes what functions
  // compiled later produce, so the recording only uses a cache with the
  // functions which the replay's compile from source compiles. Functions whose
  // bytecode V8 flushes on one side only, once the cache was used and before
  // coverage starts, still differ.
  *deserialize = origin.instrumented == instrumented &&
                 !origin.has_instrumentation_sites &&
                 !origin.functions_changed &&
                 !origin.has_coverage && !BytecodeHasInstrumentationSites() &&
                 isolate->is_best_effort_code_coverage();
  return true;
}

// Divergence makes events unavailable and is never undone, so callers check it
// after AreCodeCachesRecorded().
bool HasReplayDiverged() {
  return recordreplay::IsReplaying() &&
         recordreplay::HasDivergedFromRecording();
}

// Whether code caches are recorded/replayed at the current point. Where they
// aren't, the program's caches are rejected, except in a replay which diverged
// from its recording.
bool AreCodeCachesRecorded() {
  return recordreplay::IsRecordingOrReplaying() && AreEventsAvailable();
}

}  // namespace

bool RecordReplayIgnoresScript(const ScriptDetails& script_details) {
  return !IsMainThread() ||
         recordreplay::AreEventsDisallowed("CompileFlags") ||
         recordreplay::IsInReplayCode("CompileFlags") ||
         IgnoresScriptByName(script_details);
}

// Those set by RecordReplayApplyFlagOverrides in api.cc, some of them only when
// replaying or depending on a feature, and by the embedder
// (ApplyRecordReplayCpuFeatures in node_recordreplay.cc), which upstream's flag
// hash would include. The others it sets, and the heap limit the driver gives
// each side, are left out upstream already. A flag one side changes that is
// missing here makes the two sides compute other hashes, which a replay that
// diverged, or a wasm module serialized by the program, would see.
//
// None of them changes the bytecode a function compiles to: they tune the GC,
// the in-memory compilation cache and the memory pool, or decide whether a
// recompile reuses scope infos equal to those it would make. The two CPU
// features change machine code, which wasm's serialized modules hold, but
// recording and replaying always turn them off, and caches and modules made
// without recording don't have the build id in their hash.
bool RecordReplayChangesFlag(const internal::Flag& flag) {
  using internal::v8_flags;
  return flag.PointsTo(&v8_flags.memory_pool_timeout) ||
         flag.PointsTo(&v8_flags.compilation_cache) ||
         flag.PointsTo(&v8_flags.reuse_scope_infos) ||
         flag.PointsTo(&v8_flags.minor_gc_task) ||
         flag.PointsTo(&v8_flags.incremental_marking) ||
         flag.PointsTo(&v8_flags.incremental_marking_task) ||
         flag.PointsTo(&v8_flags.enable_avx_vnni) ||
         flag.PointsTo(&v8_flags.enable_avx_vnni_int8);
}

uint32_t CodeCacheFlagHash() {
  uint32_t flag_hash = internal::FlagList::Hash();
  if (!gDeserializingBuiltinCodeCache) return flag_hash;
  // The hash without the build id, kept with the FlagList::Hash() it was
  // computed alongside. Both change together, as they only differ by the build
  // id.
  static std::atomic<uint64_t> builtin_hash{0};
  uint64_t entry = builtin_hash.load(std::memory_order_relaxed);
  if (static_cast<uint32_t>(entry >> 32) != flag_hash) {
    entry = (uint64_t{flag_hash} << 32) |
            internal::ComputeFlagListHash(/* record_replay_build_id */ false);
    builtin_hash.store(entry, std::memory_order_relaxed);
  }
  return static_cast<uint32_t>(entry);
}

// The flag hash can still differ between the two sides: a worker which reads it
// while the main thread changes a flag can get the old or the new hash, and
// keep the old one cached, and it depends on the floating point mode of the
// thread computing it, which an addon the replay doesn't run may have changed.
// The program's caches don't depend on that, since whether one is accepted and
// the bytes of one it makes are recorded.
uint32_t RecordReplayCachedDataVersionTag(uint32_t tag) {
  if (!AreCodeCachesRecorded()) return tag;
  return static_cast<uint32_t>(
      recordreplay::RecordReplayValue("CachedDataVersionTag", tag));
}

bool RecordReplayInterceptsSerializeCodeCache() {
  return recordreplay::IsRecordingOrReplaying() &&
         !gSerializingWithoutRecordReplay;
}

ScriptCompiler::CachedData* RecordReplaySerializeCodeCache(
    Isolate* isolate, Handle<SharedFunctionInfo> info) {
  if (!AreCodeCachesRecorded() && !HasReplayDiverged()) {
    return SerializeWithoutRecordReplay(isolate, info);
  }
  internal::HandleScope scope(isolate);
  std::unique_ptr<ScriptCompiler::CachedData> data;
  if (recordreplay::IsRecording()) {
    data = SerializeWithOrigin(isolate, info);
  }
  int length = static_cast<int>(recordreplay::RecordReplayValue(
      "CodeCache.Serialize.length", data ? data->length : 0));
  if (length && recordreplay::IsReplaying()) {
    data = std::make_unique<ScriptCompiler::CachedData>(
        internal::NewArray<uint8_t>(length), length,
        ScriptCompiler::CachedData::BufferOwned);
  }
  if (length) {
    recordreplay::RecordReplayBytes("CodeCache.Serialize.data",
                                    const_cast<uint8_t*>(data->data), length);
  }
  // A replay which diverged, perhaps on another thread since the check above,
  // may not have read the cache's bytes. It makes the cache as the recording
  // does instead.
  if (HasReplayDiverged()) {
    return SerializeWithOrigin(isolate, info).release();
  }
  return length ? data.release() : nullptr;
}

MaybeDirectHandle<SharedFunctionInfo> RecordReplayDeserializeCodeCache(
    Isolate* isolate, AlignedCachedData* cached_data,
    DirectHandle<String> source, const ScriptDetails& script_details,
    MaybeDirectHandle<Script> maybe_cached_script,
    DirectHandle<Context> wrapped_context) {
  // The embedder's built-in scripts compile to the same bytecode with and
  // without recording.
  //
  // The program's own scripts with such names get the same treatment. One given
  // a cache made without recording whose code isn't its source's runs that code
  // on both sides, but if V8 flushes the bytecode, or the in-memory compilation
  // cache hands the script out again, the replay compiles it from source.
  // Caches they make while recording are made for the recording's flags, so
  // they are rejected.
  if (IgnoresScriptByName(script_details)) {
    CHECK(!gDeserializingBuiltinCodeCache);
    gDeserializingBuiltinCodeCache = true;
    MaybeDirectHandle<SharedFunctionInfo> result =
        internal::CodeSerializer::Deserialize(
            isolate, cached_data, source, script_details, maybe_cached_script);
    gDeserializingBuiltinCodeCache = false;
    return result;
  }

  DirectHandle<Script> cached_script;
  bool instrumented = maybe_cached_script.ToHandle(&cached_script)
                          ? cached_script->record_replay_instrumented()
                          : !RecordReplayIgnoresScript(script_details);
  int with_scope_count = 0;
  if (!wrapped_context.is_null()) {
    for (Tagged<Context> scope = *wrapped_context;
         internal::IsWithContext(scope); scope = scope->previous()) {
      with_scope_count++;
    }
  }

  CodeCacheOrigin origin;
  origin.magic = 0;
  AlignedCachedData v8_data(cached_data->data(),
                            ReadOrigin(*cached_data, &origin));

  if (!AreCodeCachesRecorded() && !HasReplayDiverged()) {
    // The cache's use can't be recorded, so it is rejected on both sides.
    cached_data->Reject();
    return {};
  }
  bool accepted = false;
  bool deserialize = false;
  if (recordreplay::IsRecording()) {
    accepted = CheckCache(isolate, &v8_data, origin, source, script_details,
                          with_scope_count, instrumented, &deserialize);
  }
  accepted = recordreplay::RecordReplayValue("CodeCache.Deserialize.accepted",
                                             accepted);
  // A replay which diverged, as in an evaluation at a pause, perhaps on another
  // thread since the check above, has nothing to be faithful to, and may not
  // have read whether the cache was accepted. It checks the cache as the
  // recording would, but a cache made while recording has code compiled for
  // that recording, such as the sites of its assertions, so the script is
  // compiled from its source.
  if (HasReplayDiverged()) {
    accepted = CheckCache(isolate, &v8_data, origin, source, script_details,
                          with_scope_count, instrumented, &deserialize);
    deserialize = false;
  }
  if (!accepted) {
    cached_data->Reject();
    return {};
  }
  if (!deserialize) return {};
  AutoDisallowEvents disallow("CodeCache.Deserialize");
  // V8 checks the cache again, and a flag another thread changed since the
  // check above can make it reject the cache. The program was told it was
  // accepted, as in the replay, so the script is compiled from its source.
  return internal::CodeSerializer::Deserialize(
      isolate, &v8_data, source, script_details, maybe_cached_script);
}

void RecordReplayNoteFunctionsChanged(Tagged<Object> script) {
  if (!recordreplay::IsRecording() || !internal::IsScript(script)) return;
  // Bytecode flushing calls this from whichever thread runs the GC's
  // ProcessOldCodeCandidates item, which may be a job thread. That one item
  // flushes every function, and the atomic pause it runs in keeps the
  // isolate's other threads from touching the heap, so nothing else updates
  // the script's flags at the same time and an unlocked update is safe.
  internal::Cast<Script>(script)->set_record_replay_functions_changed(true);
}

}  // namespace replayio
}  // namespace v8
