// Copyright 2026 Record Replay Inc. All rights reserved.

#include "src/replay/wasm-progress.h"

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
extern uint64_t gRecordReplayLastTargetProgressReached;
extern bool gRecordReplayHasCheckpoint;
extern void RecordReplayOnTargetProgressReached();
extern bool gRecordReplayInstrumentationEnabled;
extern void RecordReplayInstrument(const char* kind, const char* function,
                                   int function_index);

namespace {
// The target progress of counters nothing reads, which is never reached.
const uint64_t kNeverReachedTargetProgress = UINT64_MAX;
const bool kInstrumentationNeverEnabled = false;

size_t gHiddenWasmFrames;

bool InstrumentationEnabled() {
  return gRecordReplayInstrumentationEnabled && recordreplay::IsReplaying() &&
         IsMainThread();
}

// Tells the instrumentation about the wasm frame which called into the
// runtime, if {filter} accepts it.
template <typename Filter>
void InstrumentTopWasmFrame(Isolate* isolate, const char* kind, Filter filter) {
  HandleScope scope(isolate);
  std::string function_id;
  {
    // The iterator owns the frame objects it returns.
    StackFrameIterator it(isolate);
    while (!it.done() && it.frame()->type() != StackFrame::WASM) it.Advance();
    CHECK(!it.done());
    WasmFrame* frame = WasmFrame::cast(it.frame());
    if (!filter(frame)) return;
    function_id = RecordReplayWasmFunctionId(frame);
  }
  RecordReplayInstrument(kind, function_id.c_str(), 0);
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

bool RecordReplayIsInstrumentedWasmFrame(StackFrame* frame) {
  return frame->type() == StackFrame::WASM &&
         WasmFrame::cast(frame)->wasm_code()->for_debugging();
}

std::string RecordReplayWasmFunctionId(StackFrame* frame) {
  WasmFrame* wasm_frame = WasmFrame::cast(frame);
  const wasm::WasmModule* module = wasm_frame->native_module()->module();
  uint32_t offset = module->functions[wasm_frame->function_index()].code.offset();
  return std::to_string(wasm_frame->script()->id()) + ":" +
         std::to_string(offset);
}

size_t RecordReplayHiddenWasmFrames() { return gHiddenWasmFrames; }

void RecordReplayWasmMaybeInstrumentEntry(Isolate* isolate) {
  if (!InstrumentationEnabled()) return;
  InstrumentTopWasmFrame(isolate, "main", [](WasmFrame* frame) {
    // The function-prologue stack check is at position 0 (see
    // LiftoffCompiler::StartFunctionBody).
    return frame->wasm_code()->for_debugging() &&
           frame->generated_code_offset() == 0;
  });
}

bool RecordReplayWasmInstrumentCatch(Isolate* isolate) {
  if (InstrumentationEnabled()) {
    InstrumentTopWasmFrame(isolate, "entry", [](WasmFrame*) { return true; });
  }
  return IsMainThread() && *gProgressCounter == gTargetProgress &&
         *gProgressCounter != gRecordReplayLastTargetProgressReached;
}

void RecordReplayWasmInstrumentExit(Isolate* isolate) {
  if (InstrumentationEnabled()) {
    InstrumentTopWasmFrame(isolate, "exit", [](WasmFrame*) { return true; });
  }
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
        &gRecordReplayInstrumentationEnabled);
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
  // The stack guard also runs for stack checks, which can follow a tick that
  // already told the driver, before the counter advances again. The driver
  // then still targets the current progress: it moves the target on only
  // when told, and always targets a progress after the current one.
  uint64_t progress = *gProgressCounter;
  if (progress != gTargetProgress ||
      progress == gRecordReplayLastTargetProgressReached) {
    return true;
  }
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
  // stack it counts meanwhile.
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
