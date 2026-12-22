#ifndef V8_REPLAY_CODE_CACHE_H_
#define V8_REPLAY_CODE_CACHE_H_

#include "include/v8-script.h"
#include "src/common/globals.h"
#include "src/handles/handles.h"
#include "src/handles/maybe-handles.h"
#include "src/objects/tagged.h"

namespace v8 {

namespace internal {
class AlignedCachedData;
class Context;
class Isolate;
class Object;
class Script;
class SharedFunctionInfo;
class String;
struct Flag;
struct ScriptDetails;
}  // namespace internal

namespace replayio {

// V8's code caches hold bytecode, and a replay compiles scripts to other
// bytecode than the recording did: it has the instrumentation pauses need.
//
// - A cache the program makes has the bytes it had in the recording.
// - Where the recording used a cache, the replay compiles the script from its
//   source instead, which is the same code. To know that it is, caches made
//   while recording, or by a replay which diverged, have a description of what
//   they were compiled from, and other caches are rejected.
// - The embedder's built-in scripts aren't instrumented on either side, so
//   their caches are used as without recording, checked against the flags as
//   they would be without recording. Their bytecode then lacks what replaying
//   adds to uninstrumented scripts, such as activity reports, so a thread
//   looping in a built-in without calling the runtime reports no activity.
// - The flag hash caches are checked against leaves out the flags recording
//   and replaying change, so it is the same on both sides without being
//   recorded. It has the build id in it, except for the built-in scripts'
//   caches.
//
// Known limitation: caches consumed off the main thread
// (ScriptCompiler::StartConsumingCodeCache), and streaming compiles merged into
// a cached script, skip all of this. Node uses neither.

// Whether a compile creating a script with these details leaves it without
// instrumentation. Everything compiled from the script inherits the decision.
bool RecordReplayIgnoresScript(const internal::ScriptDetails& script_details);

// Whether recording or replaying changes this flag, which the flag hash leaves
// out when recording or replaying.
bool RecordReplayChangesFlag(const internal::Flag& flag);

// The flag hash a code cache is checked against: FlagList::Hash(), or for one
// of the embedder's built-in scripts when recording or replaying, the same hash
// without the build id, which is the hash without recording.
uint32_t CodeCacheFlagHash();

// The tag ScriptCompiler::CachedDataVersionTag() gives the program, which is
// recorded.
uint32_t RecordReplayCachedDataVersionTag(uint32_t tag);

// Whether CodeSerializer::Serialize hands over to
// RecordReplaySerializeCodeCache.
bool RecordReplayInterceptsSerializeCodeCache();

ScriptCompiler::CachedData* RecordReplaySerializeCodeCache(
    internal::Isolate* isolate,
    internal::Handle<internal::SharedFunctionInfo> info);

// Takes the place of CodeSerializer::Deserialize when recording or replaying.
// Without a result, the caller compiles the script from its source, also when
// the cache isn't rejected. |wrapped_context| is the context
// ScriptCompiler::CompileFunction compiles in.
internal::MaybeDirectHandle<internal::SharedFunctionInfo>
RecordReplayDeserializeCodeCache(
    internal::Isolate* isolate, internal::AlignedCachedData* cached_data,
    internal::DirectHandle<internal::String> source,
    const internal::ScriptDetails& script_details,
    internal::MaybeDirectHandle<internal::Script> maybe_cached_script,
    internal::DirectHandle<internal::Context> wrapped_context = {});

// Notes, when recording, that a function of |script| was compiled, or had its
// bytecode flushed, after the script itself was compiled.
void RecordReplayNoteFunctionsChanged(
    internal::Tagged<internal::Object> script);

}  // namespace replayio
}  // namespace v8

#endif  // V8_REPLAY_CODE_CACHE_H_
