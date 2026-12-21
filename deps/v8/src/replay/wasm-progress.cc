// Copyright 2026 Record Replay Inc. All rights reserved.

#include "src/replay/wasm-progress.h"

#include <atomic>
#include <cstring>
#include <string>
#include <unordered_map>

#include "include/replayio.h"
#include "src/execution/frames-inl.h"
#include "src/execution/isolate.h"
#include "src/replay/replay-isolate-data.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-objects-inl.h"

namespace v8 {
namespace internal {

extern uint64_t* gProgressCounter;
extern uint64_t gTargetProgress;
extern bool gRecordReplayHasCheckpoint;
extern void RecordReplayOnTargetProgressReached();
extern bool gRecordReplayInstrumentationEnabled;
extern bool gRecordReplayWasmCallsInstrumentation;
extern std::atomic<bool> gRecordReplayAbortWatch;
extern bool RecordReplayIsPastAbortPoint(Isolate* isolate);
extern void RecordReplayReachAbortPoint();
extern void RecordReplayInstrument(const char* kind, const char* function,
                                   int function_index);
extern bool RecordReplayIgnoreScriptByURL(const char* url);

namespace {
// The target progress of counters nothing reads, which is never reached.
const uint64_t kNeverReachedTargetProgress = UINT64_MAX;
const bool kInstrumentationNeverEnabled = false;

size_t gHiddenWasmFrames;

// The function ids of the wasm functions the instrumentation was told about,
// by script id and function index. Scans call the instrumentation at every
// breakpoint site, so each id is built once. Script ids are never reused,
// unlike native module addresses. Only the main thread instruments.
std::unordered_map<uint64_t, std::string> gWasmFunctionIds;

std::string WasmFunctionId(int script_id, const wasm::WasmModule* module,
                           int function_index) {
  return std::to_string(script_id) + ":" +
         std::to_string(module->functions[function_index].code.offset());
}

const std::string& CachedWasmFunctionId(int script_id,
                                        const wasm::WasmModule* module,
                                        int function_index) {
  uint64_t key = (static_cast<uint64_t>(script_id) << 32) |
                 static_cast<uint32_t>(function_index);
  auto [entry, inserted] = gWasmFunctionIds.try_emplace(key);
  if (inserted) {
    entry->second = WasmFunctionId(script_id, module, function_index);
  }
  return entry->second;
}

// Node's bundled dependencies, which are the internals that bring their own
// wasm. Other internal code compiles wasm only for the program, like the ESM
// loader compiling the program's .wasm imports.
const char kNodeInternalDepsPrefix[] = "node:internal/deps/";

bool InstrumentationEnabled() {
  return gRecordReplayInstrumentationEnabled && recordreplay::IsReplaying() &&
         IsMainThread();
}

// Ends the replay at a breakpoint or exit site its recording didn't reach
// before it aborted, as the sites of bytecode do (see CheckAbortWatch in
// runtime-debug.cc). The frame at the site is on top of the stack.
void CheckAbortWatch(Isolate* isolate) {
  if (V8_UNLIKELY(gRecordReplayAbortWatch.load(std::memory_order_relaxed)) &&
      RecordReplayIsPastAbortPoint(isolate)) {
    RecordReplayReachAbortPoint();
  }
}

// Tells the instrumentation about the wasm frame which called into the
// runtime, if {filter} accepts it.
template <typename Filter>
void InstrumentTopWasmFrame(Isolate* isolate, const char* kind, Filter filter) {
  HandleScope scope(isolate);
  const std::string* function_id;
  {
    // The iterator owns the frame objects it returns.
    StackFrameIterator it(isolate);
    while (!it.done() && it.frame()->type() != StackFrame::WASM) it.Advance();
    CHECK(!it.done());
    WasmFrame* frame = WasmFrame::cast(it.frame());
    if (!filter(frame)) return;
    function_id = &CachedWasmFunctionId(frame->script()->id(),
                                        frame->native_module()->module(),
                                        frame->function_index());
  }
  RecordReplayInstrument(kind, function_id->c_str(), 0);
}

// Calls {callback} with the instrumented wasm frames on the active stack, from
// the top. While suspending or resuming, that is the JSPI stack, whose wasm
// frames are all instrumented: JSPI can't suspend JS frames.
template <typename Callback>
void ForEachInstrumentedFrameOnActiveStack(Isolate* isolate,
                                           Callback callback) {
  for (StackFrameIterator it(isolate, isolate->thread_local_top(),
                             StackFrameIterator::FirstStackOnly{});
       !it.done(); it.Advance()) {
    if (RecordReplayIsInstrumentedWasmFrame(it.frame())) callback(it.frame());
  }
}
}  // namespace

bool RecordReplayEndsWasmCallPositions() {
  return RecordReplayWasmDebugging() && recordreplay::IsRecording();
}

bool RecordReplayIsNodeInternalWasmCompile(Isolate* isolate) {
  // Frames are summarized so that a function inlined into its caller, which
  // depends on tier-up timing, is still found.
  HandleScope scope(isolate);
  for (JavaScriptStackFrameIterator it(isolate); !it.done(); it.Advance()) {
    FrameSummaries summaries = it.frame()->Summarize();
    for (auto summary = summaries.frames.rbegin();
         summary != summaries.frames.rend(); ++summary) {
      Tagged<Object> script = *summary->script();
      if (!IsScript(script)) continue;
      Tagged<Object> name = Cast<Script>(script)->name();
      if (!IsString(name)) return false;
      std::unique_ptr<char[]> url = Cast<String>(name)->ToCString();
      return !strncmp(url.get(), kNodeInternalDepsPrefix,
                      sizeof(kNodeInternalDepsPrefix) - 1) &&
             RecordReplayIgnoreScriptByURL(url.get());
    }
  }
  return false;
}

bool RecordReplayIsNodeInternalWasm(const wasm::NativeModule* native_module) {
  return native_module->compile_imports().contains(
      wasm::CompileTimeImport::kRecordReplayInternal);
}

bool RecordReplayIsInstrumentedWasmFrame(StackFrame* frame) {
  if (!RecordReplayWasmDebugging() || frame->type() != StackFrame::WASM) {
    return false;
  }
  WasmFrame* wasm_frame = WasmFrame::cast(frame);
  return wasm_frame->wasm_code()->for_debugging() &&
         !RecordReplayIsNodeInternalWasm(wasm_frame->native_module());
}

std::string RecordReplayWasmFunctionId(StackFrame* frame) {
  WasmFrame* wasm_frame = WasmFrame::cast(frame);
  return WasmFunctionId(wasm_frame->script()->id(),
                        wasm_frame->native_module()->module(),
                        wasm_frame->function_index());
}

size_t RecordReplayHiddenWasmFrames() { return gHiddenWasmFrames; }

void RecordReplayWasmMaybeInstrumentEntry(Isolate* isolate) {
  if (!InstrumentationEnabled()) return;
  InstrumentTopWasmFrame(isolate, "main", [](WasmFrame* frame) {
    // The function-prologue stack check is at position 0 (see
    // LiftoffCompiler::StartFunctionBody).
    return RecordReplayIsInstrumentedWasmFrame(frame) &&
           frame->generated_code_offset() == 0;
  });
}

bool RecordReplayWasmInstrumentCatch(Isolate* isolate) {
  if (InstrumentationEnabled()) {
    InstrumentTopWasmFrame(isolate, "entry", [](WasmFrame*) { return true; });
  }
  return IsMainThread() && *gProgressCounter == gTargetProgress;
}

void RecordReplayWasmInstrumentExit(Isolate* isolate) {
  CheckAbortWatch(isolate);
  if (InstrumentationEnabled()) {
    InstrumentTopWasmFrame(isolate, "exit", [](WasmFrame*) { return true; });
  }
}

void RecordReplayWasmInstrumentBreakpoint(
    Isolate* isolate, Tagged<WasmTrustedInstanceData> trusted_data,
    int function_index, int offset) {
  CheckAbortWatch(isolate);
  if (!InstrumentationEnabled()) return;
  HandleScope scope(isolate);
  const std::string& function_id =
      CachedWasmFunctionId(trusted_data->module_object()->script()->id(),
                           trusted_data->module(), function_index);
  RecordReplayInstrument("breakpoint", function_id.c_str(), offset);
}

void RecordReplayWasmSuspending(Isolate* isolate) {
  if (!InstrumentationEnabled()) return;
  std::vector<std::string> function_ids;
  ForEachInstrumentedFrameOnActiveStack(isolate, [&](StackFrame* frame) {
    function_ids.push_back(RecordReplayWasmFunctionId(frame));
  });
  for (const std::string& function_id : function_ids) {
    RecordReplayInstrument("exit", function_id.c_str(), 0);
  }
}

void RecordReplayInitWasmProgress(
    Isolate* isolate, Tagged<WasmTrustedInstanceData> trusted_data) {
  // Only the main thread's JS advances progress, and so only the main
  // thread's wasm does. Other isolates' code ticks a counter of their own, so
  // that workers running the same code don't write a shared cache line.
  //
  // An instance created before the first checkpoint never advances progress,
  // as nothing may before it (RecordReplayBeforeFirstCheckpoint). Node takes
  // the first checkpoint before running any script that can create one.
  if (recordreplay::IsRecordingOrReplaying() && IsMainThread() &&
      gRecordReplayHasCheckpoint) {
    trusted_data->set_record_replay_progress_counter(gProgressCounter);
    trusted_data->set_record_replay_target_progress(&gTargetProgress);
    trusted_data->set_record_replay_instrumentation_enabled(
        &gRecordReplayWasmCallsInstrumentation);
  } else {
    trusted_data->set_record_replay_progress_counter(
        isolate->EnsureReplayData()->wasm_progress_counter());
    trusted_data->set_record_replay_target_progress(
        &kNeverReachedTargetProgress);
    trusted_data->set_record_replay_instrumentation_enabled(
        &kInstrumentationNeverEnabled);
  }
}

bool RecordReplayWasmStackGuard(Isolate* isolate) {
  if (!recordreplay::IsRecordingOrReplaying() || !IsMainThread()) return true;
  // The stack guard also runs for stack checks and interrupts, so it reports
  // only when the counter is at the target. Only a tick can make that true,
  // because once told, the driver always moves the target past the counter.
  if (*gProgressCounter != gTargetProgress) return true;
  HandleScope scope(isolate);
  RecordReplayOnTargetProgressReached();
  return !isolate->has_exception();
}

void RecordReplayWasmResumed(Isolate* isolate) {
  if (!recordreplay::IsRecordingOrReplaying() || !IsMainThread() ||
      !gRecordReplayHasCheckpoint) {
    return;
  }
  HandleScope scope(isolate);
  if (++*gProgressCounter == gTargetProgress) {
    RecordReplayOnTargetProgressReached();
  }
  // Tell the instrumentation about the resumed frames from the outermost, as
  // they were entered. The frames not told about yet are left out of the
  // stack it counts meanwhile (see RecordReplayHiddenWasmFrames).
  if (InstrumentationEnabled()) {
    // The iterator reuses its frame objects, so keep the function ids.
    std::vector<std::string> function_ids;
    ForEachInstrumentedFrameOnActiveStack(isolate, [&](StackFrame* frame) {
      function_ids.push_back(RecordReplayWasmFunctionId(frame));
    });
    for (size_t i = function_ids.size(); i > 0; i--) {
      gHiddenWasmFrames = i - 1;
      RecordReplayInstrument("entry", function_ids[i - 1].c_str(), 0);
    }
    gHiddenWasmFrames = 0;
  }
}

}  // namespace internal
}  // namespace v8
