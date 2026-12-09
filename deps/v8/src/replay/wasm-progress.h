// Copyright 2026 Record Replay Inc. All rights reserved.

#ifndef V8_REPLAY_WASM_PROGRESS_H_
#define V8_REPLAY_WASM_PROGRESS_H_

#include <string>

#include "src/objects/tagged.h"

namespace v8 {
namespace internal {

class Isolate;
class StackFrame;
class WasmTrustedInstanceData;

// When recording or replaying, wasm code advances the progress counter as JS
// does, at function entries, loop headers and catch handlers, in every tier
// (--record-replay-wasm-progress), so that checkpoints and API interrupts can
// land inside long wasm calls. Code compiled for a module is shared by every
// isolate using it, so each instance holds the addresses of the counter and
// target progress that its code ticks.

// Sets the counter and target progress of a new instance.
void RecordReplayInitWasmProgress(Isolate* isolate,
                                  Tagged<WasmTrustedInstanceData> trusted_data);

// Called by the wasm stack guard, which a progress tick calls when it reaches
// the target progress. Tells the driver about it, unless it was told already
// at this progress. Returns false when an exception is pending afterwards.
bool RecordReplayWasmStackGuard(Isolate* isolate);

// Called on a JSPI stack that resumed, which ticks like a resumed generator.
// Tells the replay's instrumentation that the stack's wasm frames resumed.
void RecordReplayWasmResumed(Isolate* isolate);

// Scans track the frames on the stack with the replay's instrumentation, which
// wasm debugging code compiled while replaying calls at function entries
// (Runtime_WasmStackGuard), exits and catch handlers
// (Runtime_RecordReplayWasmInstrumentation), and which JSPI calls when a stack
// suspends or resumes. Every wasm function frame on the main thread is on the
// instrumentation's stack, as the main thread's wasm runs debugging code from
// the start when replaying. Its function id is
// "<script id>:<offset of the function body in the module>", as JS's is
// "<script id>:<source position of the function>".
bool RecordReplayIsInstrumentedWasmFrame(StackFrame* frame);
std::string RecordReplayWasmFunctionId(StackFrame* frame);

// The number of frames at the top of the stack the instrumentation is not told
// about yet, while telling it about a resumed stack's frames one at a time.
size_t RecordReplayHiddenWasmFrames();

// Called by the stack guard of debugging code compiled while replaying. Tells
// the instrumentation about the frame's entry if it's at its start.
void RecordReplayWasmMaybeInstrumentEntry(Isolate* isolate);

// Called at catch handlers and function exits of debugging code compiled while
// replaying, see Runtime_RecordReplayWasmInstrumentation. The catch handler's
// progress tick calls here too, and returns whether it reached the target
// progress, where code compiled otherwise calls the stack guard.
bool RecordReplayWasmInstrumentCatch(Isolate* isolate);
void RecordReplayWasmInstrumentExit(Isolate* isolate);

// Called by a JSPI import wrapper before its stack suspends.
void RecordReplayWasmSuspending(Isolate* isolate);

}  // namespace internal
}  // namespace v8

#endif  // V8_REPLAY_WASM_PROGRESS_H_
