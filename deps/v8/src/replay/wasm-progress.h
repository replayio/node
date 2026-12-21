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

namespace wasm {
class NativeModule;
}  // namespace wasm

// When recording or replaying with wasm debugging enabled, wasm code advances
// the progress counter as JS does, at function entries, loop headers and catch
// handlers, in every tier, so that checkpoints and API interrupts can land
// inside long wasm calls. Code compiled for a module is shared by every isolate
// using it, so each instance holds the addresses of the counter and target
// progress that its code ticks.

// Whether wasm debugging is enabled, which a recording opts into with the
// RECORD_REPLAY_ENABLE_WASM_DEBUGGING environment variable. It is read once,
// before any isolate exists, and getenv returns the recorded environment when
// replaying, so a replay follows the recording whatever its own environment.
// Without it, wasm runs and replays as it does when not debugging it: its code
// doesn't tick, and replay neither debugs it nor reports it to scans.
extern bool gRecordReplayWasmDebugging;
inline bool RecordReplayWasmDebugging() { return gRecordReplayWasmDebugging; }

// Whether optimized code compiled for a wasm function ends a call's position
// after the call. Upstream gives positions to the calls and instructions which
// can throw or trap, the call of an allocation which doesn't fit included, and
// a lookup at a call which got none finds the position of whatever came before
// it in the code. A recording which debugs wasm reads a frame's position when
// its main thread runs out of heap in a call, to say which function the frame
// is in and where (see RecordReplayGetWasmFrameFunctions), and has to find
// none at such a call. This adds entries to the code's source position table
// and changes none of its instructions.
bool RecordReplayEndsWasmCallPositions();

// Wasm that node's internals compile, like the SWC module that strips types
// from TypeScript or undici's HTTP parser behind fetch, is hidden like their
// JS, which has no record/replay instrumentation at all: its code doesn't
// advance progress, its script isn't announced as a source, its frames aren't
// on the instrumentation's stack and scans get no callbacks from it. The same
// bytes compiled by the program are a separate module, which ticks and is
// debugged as usual (CompileTimeImport::kRecordReplayInternal).
//
// A replay doesn't keep these modules in debug state with the rest, so they run
// the tiers they ran when recording, debugging code only while a debugger of
// the program is enabled (WasmEngine's IsolateInfo::KeepsInDebugState). JSPI
// resumes tick whatever the module, which node's internal modules never use.

// Whether the JS calling a WebAssembly compile API is node's internal code, as
// the innermost JS frame on the stack tells.
bool RecordReplayIsNodeInternalWasmCompile(Isolate* isolate);

// Whether a module was compiled by node's internals.
bool RecordReplayIsNodeInternalWasm(const wasm::NativeModule* native_module);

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
// (Runtime_RecordReplayWasmInstrumentation), breakpoint sites
// (Runtime_RecordReplayWasmBreakpoint), and which JSPI calls when a stack
// suspends or resumes. Every wasm function frame on the main thread is on the
// instrumentation's stack, as the main thread's wasm runs debugging code from
// the start when replaying. Its function id is
// "<script id>:<offset of the function body in the module>", as JS's is
// "<script id>:<source position of the function>".
bool RecordReplayIsInstrumentedWasmFrame(StackFrame* frame);
std::string RecordReplayWasmFunctionId(StackFrame* frame);

// The number of frames at the top of the stack the instrumentation is not told
// about yet, while telling it about a resumed stack's frames one at a time.
//
// A resumed JS generator or async function is a single frame, which reports
// its own resume from its bytecode while it is the top frame, so the stack
// counted then ends with it. A JSPI resume instead brings back every wasm frame
// between the promising export and the suspending import at once, and the
// import wrapper reports them outermost first. When the outer frames are
// reported, the inner ones are already on the stack, so counting skips them.
// Otherwise an outer frame's resume would get an inner frame's depth, and the
// instrumentation would repair its stack (FixBrokenStack) at every resume.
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

// Whether debugging code compiled while replaying calls the functions below
// at its sites: the replay's instrumentation is enabled, or the main thread
// watches for the point its recording aborted at, which a breakpoint or exit
// site can be past (see RecordReplayIsPastAbortPoint). Every instance on the
// main thread has the address of this.
extern bool gRecordReplayWasmCallsInstrumentation;

// Called at every breakable instruction of debugging code compiled while
// replaying, while the instrumentation is enabled, with the instruction's byte
// offset in the function body, as in the possible breakpoints the runtime
// reports for wasm scripts. The code passes its instance and function, as
// finding its frame for them would cost more than the rest of the call.
void RecordReplayWasmInstrumentBreakpoint(
    Isolate* isolate, Tagged<WasmTrustedInstanceData> trusted_data,
    int function_index, int offset);

// Called by a JSPI import wrapper before its stack suspends.
void RecordReplayWasmSuspending(Isolate* isolate);

}  // namespace internal
}  // namespace v8

#endif  // V8_REPLAY_WASM_PROGRESS_H_
