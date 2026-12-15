#ifndef V8_REPLAY_CODE_CACHE_H_
#define V8_REPLAY_CODE_CACHE_H_

#include "include/v8-script.h"
#include "src/common/globals.h"
#include "src/handles/handles.h"
#include "src/handles/maybe-handles.h"

namespace v8 {

namespace internal {
class AlignedCachedData;
class Isolate;
class Script;
class SharedFunctionInfo;
class String;
struct ScriptDetails;
}  // namespace internal

namespace replayio {

// V8's code caches hold bytecode, and a replay compiles scripts to other
// bytecode than the recording did: it has the instrumentation pauses need.
//
// - A cache the program makes has the bytes it had in the recording.
// - Where the recording used a cache, the replay compiles the script from its
//   source instead, which is the same code. To know that it is, caches made
//   while recording end with a description of what they were compiled from.
// - V8 only checks the length of a script's source against the cache's, so a
//   program can run code which has nothing to do with the source. Such code is
//   all there is to run, so the replay takes it from the cache too, and it has
//   no breakpoints.
// - The embedder's built-in scripts aren't instrumented on either side, so
//   their caches don't come here (see RecordReplayDeserializesCodeCache in
//   compiler.cc).

// Whether code caches are recorded/replayed at the current point.
bool AreCodeCachesRecorded();

// Takes the place of CodeSerializer::Serialize.
ScriptCompiler::CachedData* RecordReplaySerializeCodeCache(
    internal::Isolate* isolate,
    internal::Handle<internal::SharedFunctionInfo> info);

// Takes the place of CodeSerializer::Deserialize. Without a result, the caller
// compiles the script from its source, also when the cache isn't rejected.
//
// |instrumented| is whether that compile would instrument the script, and
// |with_scope_count| how many objects ScriptCompiler::CompileFunction put in
// its scope chain.
internal::MaybeDirectHandle<internal::SharedFunctionInfo>
RecordReplayDeserializeCodeCache(
    internal::Isolate* isolate, internal::AlignedCachedData* cached_data,
    internal::DirectHandle<internal::String> source,
    const internal::ScriptDetails& script_details,
    internal::MaybeDirectHandle<internal::Script> maybe_cached_script,
    bool instrumented, int with_scope_count);

}  // namespace replayio
}  // namespace v8

#endif  // V8_REPLAY_CODE_CACHE_H_
