// Copyright 2026 Record Replay Inc. All rights reserved.

#include "src/replay/abort-point.h"

#include <optional>
#include <string_view>
#include <vector>

#include "include/replayio.h"
#include "src/base/replayio.h"
#include "src/codegen/compiler.h"
#include "src/codegen/safepoint-table.h"
#include "src/common/assert-scope.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/deoptimizer/translated-state.h"
#include "src/execution/frames-inl.h"
#include "src/execution/isolate-inl.h"
#include "src/heap/heap-inl.h"
#include "src/interpreter/bytecode-array-builder.h"
#include "src/interpreter/bytecode-array-iterator.h"
#include "src/interpreter/interpreter.h"
#include "src/objects/deoptimization-data-inl.h"
#include "src/parsing/parse-info.h"
#include "src/parsing/parsing.h"
#include "src/replay/wasm-progress.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/wasm-code-manager.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {

// Defined in debug.cc.
extern bool RecordReplayCountsJavaScriptFrame(Tagged<Script> script);
extern void EnsureIsolateContext(Isolate* isolate,
                                 std::optional<SaveAndSwitchContext>& ssc);
extern const char* InstrumentationSiteKind(int index);
extern int InstrumentationSiteSourcePosition(int index);

// Whether RecordReplayCountStackFramesCallback counts the function's frames.
//
// This goes by the script's URL, as that callback does, and the frames counted
// are taken for the ones which run instrumented bytecode: they increment the
// progress counter on entry and have sites. That is what a script is compiled
// with unless something other than its URL turns it off (see
// SetRecordReplayFlags and Script::record_replay_instrumented): a compile off
// the main thread, with events disallowed or from Replay's own scripts, and a
// streamed one (RecordReplayStreamingFlags). node streams no scripts, and
// this assumes that it first compiles none of a program's scripts in one of
// the other ways, which nothing checks. Off the main thread that is the lazy
// compile dispatcher and the tasks of a parallel compile, both of which node
// leaves off. An embedder which streams scripts would count frames here which
// the driver's instrumentation never saw, and has to go by what the script
// was compiled with instead.
static bool RecordReplayIsInstrumentedFunction(
    Tagged<SharedFunctionInfo> shared) {
  // See GetStackLocation.
  if (!shared->StartPosition() && !shared->EndPosition()) {
    return false;
  }
  return RecordReplayCountsJavaScriptFrame(Cast<Script>(shared->script()));
}

// Where a frame is in a function's bytecode, in a form a recording and its
// replays agree on: the index of the frame's bytecode among the function's
// bytecodes and a hash of all of them. The hash is what tells a replay that it
// has the recording's bytecodes, so the index alone says which one the frame
// is at.
//
// A replay's bytecode for the function differs from the recording's, by its
// instrumentation and by the variables it keeps in contexts, so no offset or
// index into one says anything about the other. A replay generates the
// recording's bytecode again instead (see RecordReplayMapAbortLocation) and
// finds the bytecode in that. The recording can't say more than this: it only
// has source positions for the functions something asked for them, and
// collecting them allocates.
static const int kRecordReplayAbortLocationIndexBits = 27;
static const int kRecordReplayAbortLocationHashBits = 36;

// What a recording's bytecode and the same bytecode generated again by a
// replay have in common. Where an enclosing function's variables are in its
// contexts differs between the two, which changes the form of a context
// slot's bytecode, and through the width of its operands whether a jump over
// it has its offset in the constant pool.
static std::string_view RecordReplayBytecodeOperation(
    interpreter::Bytecode bytecode) {
  using interpreter::Bytecode;
  switch (bytecode) {
    case Bytecode::kLdaContextSlot:
    case Bytecode::kLdaContextSlotNoCell:
    case Bytecode::kLdaImmutableContextSlot:
    case Bytecode::kLdaCurrentContextSlot:
    case Bytecode::kLdaCurrentContextSlotNoCell:
    case Bytecode::kLdaImmutableCurrentContextSlot:
      return "LdaContextSlot";
    case Bytecode::kStaContextSlot:
    case Bytecode::kStaContextSlotNoCell:
    case Bytecode::kStaCurrentContextSlot:
    case Bytecode::kStaCurrentContextSlotNoCell:
      return "StaContextSlot";
    default:
      break;
  }
  std::string_view name = interpreter::Bytecodes::ToString(bytecode);
  if (interpreter::Bytecodes::IsJumpConstant(bytecode)) {
    // The two forms of a jump differ by the suffix of the constant one's name.
    std::string_view suffix = "Constant";
    if (name.ends_with(suffix)) {
      name.remove_suffix(suffix.size());
    }
  }
  return name;
}

// A hash of the operations of a function's bytecodes, in order.
class RecordReplayBytecodeHash {
 public:
  void Add(interpreter::Bytecode bytecode) {
    for (char c : RecordReplayBytecodeOperation(bytecode)) {
      AddByte(static_cast<uint8_t>(c));
    }
    AddByte(0);
  }
  uint64_t value() const {
    return (hash_ ^ (hash_ >> 32)) &
           ((uint64_t{1} << kRecordReplayAbortLocationHashBits) - 1);
  }

 private:
  void AddByte(uint8_t byte) { hash_ = (hash_ ^ byte) * 0x100000001b3; }
  uint64_t hash_ = 0xcbf29ce484222325;
};

static bool RecordReplayAbortLocation(Tagged<BytecodeArray> bytecode_array,
                                      int bytecode_offset, uint64_t* location) {
  const uint8_t* bytecodes = reinterpret_cast<const uint8_t*>(
      bytecode_array->GetFirstBytecodeAddress());
  uint64_t index = 0;
  uint64_t count = 0;
  RecordReplayBytecodeHash hash;
  for (int offset = 0; offset < bytecode_array->length(); count++) {
    interpreter::Bytecode current;
    int next =
        interpreter::BytecodeArrayBuilder::RecordReplayNextBytecodeOffset(
            bytecodes, offset, &current);
    hash.Add(current);
    if (offset < bytecode_offset) {
      index++;
    }
    offset = next;
  }
  if (count >> kRecordReplayAbortLocationIndexBits) {
    return false;
  }
  *location = (hash.value() << kRecordReplayAbortLocationIndexBits) | index;
  return true;
}

// For a frame of a function which isn't running bytecode.
static const int kRecordReplayNoBytecodeOffset = kMinInt;

// Whether a frame is at a bytecode which follows its function's exit site, so
// that it leaves the function without another site: a Return, which can run
// out of memory in the tiering its interrupt budget check starts, or the
// suspend of a generator (see BytecodeGenerator::BuildReturn and
// BuildSuspendPoint).
static bool RecordReplayIsLeavingFunction(Tagged<BytecodeArray> bytecode_array,
                                          int bytecode_offset) {
  if (bytecode_offset < 0 || bytecode_offset >= bytecode_array->length()) {
    // Not at one of the function's bytecodes: nothing says a site follows.
    return true;
  }
  interpreter::Bytecode bytecode;
  interpreter::BytecodeArrayBuilder::RecordReplayNextBytecodeOffset(
      reinterpret_cast<const uint8_t*>(
          bytecode_array->GetFirstBytecodeAddress()),
      bytecode_offset, &bytecode);
  return bytecode == interpreter::Bytecode::kReturn ||
         bytecode == interpreter::Bytecode::kSuspendGenerator;
}

// Whether a frame is still ahead of the progress increment its function starts
// with: in the stack check on entry, or making the function's context,
// arguments object or rest array.
//
// A function counts as entered from that increment on, which is where its
// entry site is and where upstream V8 has its own hook for entering a function
// (Runtime::kTraceEnter, see BytecodeGenerator::GenerateBodyPrologue). Its
// frame is on the stack earlier than that, as it is upstream: a stack trace
// taken while the rest array is made already lists the function. A recording
// which runs out of memory there ends in the caller, at the call, and its
// replay has no point of the function, although the frame was on top of the
// stack. Showing the function as entered would take a point the recording
// never got to, with the scope the failed allocation was meant to set up.
//
// A generator or async function resuming also starts at the stack check on
// entry, and increments the progress counter again once it has restored its
// registers (see BytecodeGenerator::BuildSuspendPoint). Running out of memory
// in that stack check leaves out a frame which already ran, and the replay
// then ends at the increment. Nothing else between the stack check and the
// increment allocates, so every frame which is counted has incremented the
// counter since it got on the stack, which the driver relies on (see
// FrameIsOnStackAtAbortPoint).
static bool RecordReplayIsEnteringFunction(Tagged<BytecodeArray> bytecode_array,
                                           int bytecode_offset) {
  const uint8_t* bytecodes = reinterpret_cast<const uint8_t*>(
      bytecode_array->GetFirstBytecodeAddress());
  for (int offset = 0; offset < bytecode_array->length();) {
    if (interpreter::Bytecodes::FromByte(bytecodes[offset]) ==
        interpreter::Bytecode::kRecordReplayIncExecutionProgressCounter) {
      return bytecode_offset < offset;
    }
    offset = interpreter::BytecodeArrayBuilder::RecordReplayNextBytecodeOffset(
        bytecodes, offset);
  }
  return false;
}

// Adds the functions with a frame in an optimized frame, innermost first, each
// with its bytecode offset. Fails where the code doesn't describe its frames:
// it only does at the calls it can be deoptimized at, and e.g. a call of its
// allocation slow path is none of them. Fails as well where the frame is in a
// wasm function inlined into it.
//
// This reads the frame translation as OptimizedJSFrame::Summarize does, without
// the values it makes handles and arrays for.
static bool RecordReplayGetOptimizedFrameFunctions(
    Isolate* isolate, JavaScriptFrame* frame,
    std::vector<std::pair<Tagged<SharedFunctionInfo>, int>>* functions) {
  DisallowGarbageCollection no_gc;
  Tagged<Code> code = frame->LookupCode();
  if (code->kind() == CodeKind::BUILTIN) {
    // As OptimizedJSFrame::Summarize has it.
    functions->push_back(
        {frame->function()->shared(), kRecordReplayNoBytecodeOffset});
    return true;
  }
  int deopt_index = SafepointEntry::kNoDeoptIndex;
  Tagged<DeoptimizationData> data =
      static_cast<OptimizedJSFrame*>(frame)->GetDeoptimizationData(
          code, &deopt_index);
  if (deopt_index == SafepointEntry::kNoDeoptIndex) {
    return false;
  }

  Tagged<DeoptimizationLiteralArray> literal_array = data->LiteralArray();
  DeoptimizationFrameTranslation::Iterator it(
      data->FrameTranslation(), data->TranslationIndex(deopt_index).value());
  size_t first = functions->size();
  for (int remaining = it.EnterBeginOpcode().total_frame_count; remaining > 0;
       remaining--) {
    TranslationOpcode opcode = it.SeekNextFrame();
    using enum TranslationOpcode;
#if V8_ENABLE_WEBASSEMBLY
    if (opcode == WASM_INLINED_INTO_JS_FRAME) {
      // The frame is in a wasm function which was inlined into it, where it
      // is as a wasm frame above it would be.
      return false;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
    if (opcode == JAVASCRIPT_BUILTIN_CONTINUATION_FRAME ||
        opcode == JAVASCRIPT_BUILTIN_CONTINUATION_WITH_CATCH_FRAME ||
        !IsTranslationJsFrameOpcode(opcode)) {
      // Not a frame of a function with bytecode, which is all the frames
      // counted are.
      it.SkipOperands(TranslationOpcodeOperandCount(opcode));
      continue;
    }
    int bytecode_offset = it.NextOperand();
    Tagged<SharedFunctionInfo> shared =
        Cast<SharedFunctionInfo>(literal_array->get(it.NextOperand()));
    it.SkipOperands(TranslationOpcodeOperandCount(opcode) - 2);
    // The translation has the outermost frame first.
    functions->insert(functions->begin() + first, {shared, bytecode_offset});
  }
  return true;
}

// Gives the functions with a frame in a JavaScript frame, innermost first, each
// with its bytecode offset, without allocating on the heap as
// JavaScriptFrame::Summarize can. Fails for optimized code which doesn't
// describe its frames where it is.
static bool RecordReplayGetFrameFunctions(
    Isolate* isolate, JavaScriptFrame* frame,
    std::vector<std::pair<Tagged<SharedFunctionInfo>, int>>* functions) {
  functions->clear();
  if (frame->is_unoptimized_js()) {
    functions->push_back(
        {frame->function()->shared(),
         static_cast<UnoptimizedJSFrame*>(frame)->GetBytecodeOffset()});
    return true;
  }
  if (!frame->is_optimized_js()) {
    // A builtin's frame.
    functions->push_back(
        {frame->function()->shared(), kRecordReplayNoBytecodeOffset});
    return true;
  }
  return RecordReplayGetOptimizedFrameFunctions(isolate, frame, functions);
}

// The depths the driver takes for a main thread whose frames aren't known (see
// RecordReplayFinishRecordingBeforeAbort in its API).
static const int kRecordReplayAbortProgressUnknown = -1;
static const int kRecordReplayAbortFramesUnknown = -2;

extern bool RecordReplayProgressCanBeScrubbed();

#if V8_ENABLE_WEBASSEMBLY
// Whether a frame is a wasm function's or belongs to a call into or out of
// wasm. The wrapper compiled for an exported function has a stub's frame.
static bool RecordReplayIsWasmFrame(StackFrame* frame) {
  switch (frame->type()) {
    case StackFrame::WASM:
    case StackFrame::WASM_TO_JS:
    case StackFrame::JS_TO_WASM:
    case StackFrame::WASM_JSPI:
#if V8_ENABLE_DRUMBRAKE
    case StackFrame::WASM_INTERPRETER_ENTRY:
#endif  // V8_ENABLE_DRUMBRAKE
    case StackFrame::WASM_DEBUG_BREAK:
    case StackFrame::C_WASM_ENTRY:
    case StackFrame::WASM_STACK_ENTRY:
    case StackFrame::WASM_STACK_EXIT:
    case StackFrame::WASM_EXIT:
    case StackFrame::WASM_LIFTOFF_SETUP:
    case StackFrame::WASM_SEGMENT_START:
      return true;
    case StackFrame::TURBOFAN_STUB_WITH_CONTEXT:
      return frame->LookupCode()->kind() == CodeKind::JS_TO_WASM_FUNCTION;
    default:
      return false;
  }
}

// Whether a wasm frame (RecordReplayIsWasmFrame) is one of a plain call: a
// wasm function's, or one of the wrappers a call from JavaScript into wasm or
// from wasm into JavaScript goes through. The others belong to a function
// which hasn't been entered yet (StackFrame::WASM_LIFTOFF_SETUP, where the
// first call of a Liftoff function makes its feedback vector), to a stack
// which JSPI switches to or from, or to things a recording's main thread
// doesn't run.
static bool RecordReplayIsWasmCallFrame(StackFrame* frame) {
  switch (frame->type()) {
    case StackFrame::WASM:
    case StackFrame::WASM_TO_JS:
    case StackFrame::JS_TO_WASM:
    case StackFrame::TURBOFAN_STUB_WITH_CONTEXT:
      return true;
    default:
      return false;
  }
}

// Where a frame is in a wasm function, when the recording debugs wasm: the
// function's index and the frame's position, which is the offset in the
// module's bytes of the instruction the frame is at. A replay runs the same
// bytes and has its breakpoint sites at the same offsets, so the two compare
// as they are. The top bit tells such a location from one in bytecode (see
// kRecordReplayAbortLocationIndexBits), which doesn't use it.
static const uint64_t kRecordReplayAbortLocationWasm = uint64_t{1} << 63;

static uint64_t RecordReplayWasmAbortLocation(int function_index,
                                              int position) {
  return kRecordReplayAbortLocationWasm |
         (static_cast<uint64_t>(function_index) << 32) |
         static_cast<uint32_t>(position);
}

// For a wasm frame whose code has no position for where it is.
static const int kRecordReplayNoWasmPosition = -1;

// Whether a wasm frame's function is one a replay of this recording has on
// the instrumentation's stack. A replay only tells them by the debugging code
// its main thread runs from the start (RecordReplayIsInstrumentedWasmFrame),
// which a recording runs in no tier.
static bool RecordReplayIsDebuggedWasmFrame(StackFrame* frame) {
  return RecordReplayWasmDebugging() && frame->type() == StackFrame::WASM &&
         !RecordReplayIsNodeInternalWasm(
             WasmFrame::cast(frame)->native_module());
}

// Gives the functions with a frame in a wasm frame, innermost first, each with
// its position, as WasmFrame::Summarize has them without making handles: the
// frame's own function, and in optimized code the functions inlined into it
// where the frame is. A replay runs each of them in a frame of its own.
//
// The position is the last one the code has ahead of the frame's return
// address. Fails where that can be another call's, in optimized code, whose
// instructions aren't in the order of the function's bytes and whose position
// also says which inlined function the frame is in. A recording which debugs
// wasm ends a call's position after the call in such code (see
// RecordReplayEndsWasmCallPositions), so a call which got none finds no
// position at all.
//
// Liftoff code has no position for some of its calls either. Its instructions
// are in the order of the function's bytes, apart from the out of line code
// at its end, whose calls all have a position. So the position found for a
// call without one is of an instruction ahead of it, and a replay which ends
// after that one ends early.
//
// Fails as well for optimized code at its function's start, which is in the
// stack check it makes ahead of the function's progress increment or in the
// call that increment makes at a target: only the latter has entered the
// function for a replay. Liftoff increments the counter first.
static bool RecordReplayGetWasmFrameFunctions(
    WasmFrame* frame, std::vector<std::pair<int, int>>* functions) {
  functions->clear();
  wasm::WasmCode* code = frame->wasm_code();
  int pc_offset = static_cast<int>(frame->maybe_unauthenticated_pc() -
                                   code->instruction_start());
  SourcePosition position = code->GetSourcePositionBefore(pc_offset);
  if (code->is_liftoff()) {
    functions->push_back({code->index(), position.IsKnown()
                                             ? position.ScriptOffset()
                                             : kRecordReplayNoWasmPosition});
    return true;
  }
  if (!position.IsKnown()) {
    return false;
  }
  bool child_was_tail_call = false;
  while (position.isInlined()) {
    const auto [function_index, was_tail_call, caller_position] =
        code->GetInliningPosition(position.InliningId());
    if (!child_was_tail_call) {
      functions->push_back({function_index, position.ScriptOffset()});
    }
    position = caller_position;
    child_was_tail_call = was_tail_call;
  }
  if (!child_was_tail_call) {
    if (!position.ScriptOffset()) {
      return false;
    }
    functions->push_back({code->index(), position.ScriptOffset()});
  }
  return true;
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Where the main thread is when it runs out of heap, as the abort point the
// driver records and replays (RecordReplayFinishRecordingBeforeAbort): how many
// frames RecordReplayCountStackFramesCallback counts, and the location of the
// innermost of them (see RecordReplayAbortLocation). The depth is zero when
// there are no such frames, and negative when they aren't known.
//
// The thread's progress counter is the driver's to read, and it is the last
// value the program reached wherever the thread is: every tier increments it
// in memory. So when only the frames aren't known the depth is
// kRecordReplayAbortFramesUnknown, and a replay ends where its counter
// reaches that value. That is ahead of the abort, at the last progress
// increment before it, and nothing the recording didn't do has run by then.
// The frames on the stack there were on the recording's stack at that
// progress, though some can have returned before it aborted.
//
// The counter isn't such a value inside a
// RecordReplayScrubDivergentProgressScope, which takes it back at its end, in
// a replay as well: a replay would reach the value the recording aborted with
// and leave it again, without ending there. The depth is then
// kRecordReplayAbortProgressUnknown, which ends the recording at its last
// checkpoint. So it is during a GC: the heap is being collected, and nothing
// shows that the recording can be finished from in there.
//
// A frame which is still entering its function isn't one of them, and the
// location is its caller's, at the call. A baseline frame has the same offset
// in the builtin it returns through, whose interrupt budget check can run out
// of memory as well: it is left out the same way. Its exit site is behind it
// and nothing of it runs any more, so its caller's call is where the thread
// is, and the replay ends at the caller's next site after it either way.
// As after an interpreted Return, what the caller does with the result up to
// that site still runs: in `state.x = f()` the store completes, unless it is
// one a program can observe (a setter, a proxy), which advances the progress
// and ends the replay first.
//
// The recording never made that store: it ran out of memory in what the return
// does once the function's exit site is behind it, such as the tiering its
// interrupt budget check starts. Only a pause at the replay's final unwind
// shows the difference. A replay could end right after that exit site instead
// of at the caller's next site, when the abort location is a Return past it:
// the function's frame is popped by then, so the unwind would start in the
// caller ahead of the store. A baseline frame, which is left out here, would
// need its return told apart from its entry for the same.
//
// The thread of an entering frame has the progress its caller had there, and
// a replay which got that frame's depth would watch from the caller on, one
// frame below it, and take the caller's next site for one past the abort
// point. Without the frame, the replay ends where the function increments the
// counter, right after what ran out of memory.
//
// The frames aren't known with optimized code on the stack at a call it
// doesn't describe its frames for. Reporting the frames below that one instead
// would let a replay run the rest of the optimized function, and lines the
// recording never reached would be in it. Recovering such a frame's position
// needs the code's source positions, which this doesn't read yet.
//
// With anything of wasm on the stack (RecordReplayIsWasmFrame) they are known
// for plain calls only (RecordReplayIsWasmCallFrame). A frame of any other
// kind leaves them unknown wherever it is: a replay which got the frames below
// a function still being set up would run that function's body, which the
// recording never entered.
//
// Wasm code which isn't debugged (RecordReplayWasmDebugging) has no progress
// increments and no sites, so nothing can stop a replay inside it: once it
// runs again, by a return into it or from the call which ran out of memory in
// it, it goes on until it calls JavaScript or returns, however long that
// takes and whatever it allocates. A recording which doesn't debug wasm
// therefore knows its frames in one case: a counted JavaScript frame is above
// everything of wasm, as when a function which wasm imports runs out of
// memory, and that frame still has a site ahead of it. The replay then ends at
// that site, at a throw or at an entry, before the frame can return into
// wasm. Wasm has no part in what is counted: its frames and wrappers aren't
// JavaScript frames, and the one wrapper which is, the builtin an exported
// function runs, has a function of the wasm script, which no count includes.
// They aren't known where the frame is leaving its function
// (RecordReplayIsLeavingFunction), where it hasn't entered it yet or returns
// through baseline code, which leaves it out, where something of wasm is
// innermost, or where a wasm function was inlined into its JavaScript caller
// (see RecordReplayGetOptimizedFrameFunctions).
//
// Where they aren't known, the progress still is: wasm code which is debugged
// increments the same counter in memory, in every tier, and the last
// increment before the abort can be one of its own.
//
// A recording which debugs wasm counts its wasm functions' frames as a replay
// has them on the instrumentation's stack, and gives the innermost one's
// function and position when it is a wasm frame (see
// RecordReplayGetWasmFrameFunctions, which also says where they aren't
// known). A replay runs every one of them in debugging code, which asks the
// watch at each instruction's breakpoint site and at its exit sites, and
// increments the progress counter where it enters a function or a loop. So a
// JavaScript frame which returns into wasm past its own last site, or a
// wrapper which goes on to call a wasm function, gets no further than the
// next instruction or the function's entry. The wasm of node's own modules is
// never debugged, and its frames leave the frames unknown wherever they are.
// TurboFan inlines no wasm function into JavaScript in such a recording (see
// JSWasmInliningPhase).
//
// A wasm frame is never one which is still entering its function. Liftoff
// code increments the progress counter ahead of everything else it calls
// once its frame is set up, and optimized code at its function's start isn't
// known.
//
// An interpreted frame has saved the offset of the bytecode it is running:
// its handler saves it ahead of every call it makes, the one of an allocation
// which doesn't fit included (see RecordReplaySaveBytecodeOffset in
// MemoryOptimizationReducer). The exception is a handler written with the
// Turboshaft assembler (interpreter-generator-tsa.cc), which calls a runtime
// function without saving its offset, so its frame still has the offset of
// the last bytecode which saved one. BitwiseNot is the only such handler, it
// makes that call for a BigInt, and it is only built with
// v8_enable_experimental_tsa_builtins, which node's builds leave off.
//
// The heap is out of memory here, so nothing in this allocates on it.
void RecordReplayGetAbortFrame(Isolate* isolate, int* depth,
                               uint64_t* location) {
  *depth = kRecordReplayAbortProgressUnknown;
  *location = 0;
  if (isolate->heap()->gc_state() != Heap::NOT_IN_GC ||
      RecordReplayProgressCanBeScrubbed()) {
    return;
  }
  *depth = kRecordReplayAbortFramesUnknown;

  DisallowGarbageCollection no_gc;
  int count = 0;
  uint64_t innermost_location = 0;
  std::vector<std::pair<Tagged<SharedFunctionInfo>, int>> functions;
#if V8_ENABLE_WEBASSEMBLY
  std::vector<std::pair<int, int>> wasm_functions;
  // Whether a frame of wasm which isn't debugged can be passed over: a
  // counted frame is above it and ends the replay before returning into it.
  bool above_wasm = false;
#endif  // V8_ENABLE_WEBASSEMBLY
  for (StackFrameIterator it(isolate); !it.done(); it.Advance()) {
#if V8_ENABLE_WEBASSEMBLY
    if (RecordReplayIsWasmFrame(it.frame())) {
      if (!RecordReplayIsWasmCallFrame(it.frame())) {
        return;
      }
      if (!RecordReplayWasmDebugging()) {
        if (!above_wasm) {
          return;
        }
        continue;
      }
      if (it.frame()->type() != StackFrame::WASM) {
        continue;
      }
      if (!RecordReplayIsDebuggedWasmFrame(it.frame()) ||
          !RecordReplayGetWasmFrameFunctions(WasmFrame::cast(it.frame()),
                                             &wasm_functions)) {
        return;
      }
      for (auto [function_index, position] : wasm_functions) {
        if (!count) {
          innermost_location =
              RecordReplayWasmAbortLocation(function_index, position);
        }
        count++;
      }
      continue;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
    if (!it.frame()->is_javascript()) {
      continue;
    }
    if (!RecordReplayGetFrameFunctions(
            isolate, JavaScriptFrame::cast(it.frame()), &functions)) {
      return;
    }
    for (auto [shared, bytecode_offset] : functions) {
#if V8_ENABLE_WEBASSEMBLY
      if (IsScript(shared->script()) &&
          Cast<Script>(shared->script())->type() == Script::Type::kWasm) {
        // The builtin an exported wasm function runs.
        if (!RecordReplayWasmDebugging() && !above_wasm) {
          return;
        }
        continue;
      }
#endif  // V8_ENABLE_WEBASSEMBLY
      if (!RecordReplayIsInstrumentedFunction(shared)) {
        continue;
      }
      if (!count) {
        if (bytecode_offset == kRecordReplayNoBytecodeOffset) {
          return;
        }
        Tagged<BytecodeArray> bytecode_array =
            shared->GetBytecodeArray(isolate);
        if (RecordReplayIsEnteringFunction(bytecode_array, bytecode_offset)) {
          continue;
        }
        if (!RecordReplayAbortLocation(bytecode_array, bytecode_offset,
                                       &innermost_location)) {
          return;
        }
#if V8_ENABLE_WEBASSEMBLY
        above_wasm =
            !RecordReplayIsLeavingFunction(bytecode_array, bytecode_offset);
#endif  // V8_ENABLE_WEBASSEMBLY
      }
      count++;
    }
  }
  *depth = count;
  *location = innermost_location;
}

// How a replay generates a function's bytecode again (see
// RecordReplayGenerateBytecode). Worker threads compile their own functions
// meanwhile, which must still get the replay's bytecode.
enum class RecordReplayBytecodeForm {
  // As this replay generates bytecode.
  kReplay,
  // As its recording did, without what only a replay's bytecode has.
  kRecording,
  // As its recording did, with a replay's instrumentation sites.
  kRecordingWithSites,
};
static thread_local RecordReplayBytecodeForm gRecordReplayBytecodeForm =
    RecordReplayBytecodeForm::kReplay;

// Whether bytecode is generated with a replay's variables in contexts.
bool RecordReplayMovesVariablesForReplay() {
  return recordreplay::IsReplaying() &&
         gRecordReplayBytecodeForm == RecordReplayBytecodeForm::kReplay;
}

// Whether bytecode is generated with a replay's instrumentation sites.
bool RecordReplayInstrumentsBytecodeForReplay() {
  return recordreplay::IsReplaying() &&
         gRecordReplayBytecodeForm != RecordReplayBytecodeForm::kRecording;
}

// Generates a function's bytecode again without keeping it, and gives its
// bytes and what they were written from (interpreter::RecordReplayBytecodeLog).
//
// This is what Compiler::CollectSourcePositions does to give bytecode the
// source positions it was generated without, which relies on the bytecode
// coming out the same again. Block coverage adds counters to the bytecode
// generated while it is on, so the caller says whether the function has them.
//
// Generating it registers instrumentation and assertion sites and internalizes
// the function's strings again, which no later bytecode depends on. The sites
// are only reached through the indexes in the bytecode discarded here, and the
// indexes later functions get take the same four bytes whatever they are (see
// BytecodeSiteOffset). The strings and the parse are what any lazy compile adds
// to a replaying heap, which doesn't have to match its recording's.
static bool RecordReplayGenerateBytecode(
    Isolate* isolate, DirectHandle<SharedFunctionInfo> shared,
    RecordReplayBytecodeForm form, bool block_coverage,
    std::vector<uint8_t>* bytecodes,
    interpreter::RecordReplayBytecodeLog* log) {
  if (Cast<Script>(shared->script())->IsMaybeUnfinalized(isolate) ||
      GetCurrentStackPosition() < isolate->stack_guard()->real_climit()) {
    return false;
  }

  NullContextScope null_context_scope(isolate);
  PostponeInterruptsScope postpone(isolate);
  // The watch can start where a region with events disallowed ends, which can
  // be while an exception is on its way to its handler.
  std::optional<Isolate::ExceptionScope> exception_scope;
  if (isolate->has_exception()) {
    if (isolate->is_execution_terminating()) {
      return false;
    }
    exception_scope.emplace(isolate);
  }

  UnoptimizedCompileFlags flags =
      UnoptimizedCompileFlags::ForFunctionCompile(isolate, *shared);
  flags.set_is_reparse(true);
  flags.set_post_parallel_compile_tasks_for_eager_toplevel(false);
  flags.set_post_parallel_compile_tasks_for_lazy(false);
  flags.set_block_coverage_enabled(block_coverage);

  UnoptimizedCompileState compile_state;
  ReusableUnoptimizedCompileState reusable_state(isolate);
  ParseInfo parse_info(isolate, flags, &compile_state, &reusable_state);

  gRecordReplayBytecodeForm = form;
  bool generated =
      parsing::ParseAny(&parse_info, shared, isolate,
                        parsing::ReportStatisticsMode::kNo) &&
      interpreter::Interpreter::RecordReplayGenerateBytecode(
          &parse_info, parse_info.literal(), isolate, bytecodes, log);
  gRecordReplayBytecodeForm = RecordReplayBytecodeForm::kReplay;
  if (isolate->has_exception()) {
    isolate->clear_internal_exception();
  }
  return generated;
}

// The sites a replay which is past its recording's abort point can end at: a
// breakpoint is a step of the debugger, and an exit ends the frame.
static bool RecordReplayIsStopSite(const char* kind) {
  return !strcmp(kind, "breakpoint") || !strcmp(kind, "exit");
}

// Finds the bytecode a recording aborted at among the instrumentation sites of
// a replaying frame's bytecode, given the abort location and the frame's
// function and bytecode, and gives the offset of the first breakpoint or exit
// site after that bytecode, which is where the replay ends when the frame
// reaches it. Fails if the bytecode can't be placed among them for certain.
//
// A recording's bytecode and a replay's are written from the same operations
// apart from where their variables are, and a replay's has its sites between
// them. The function is generated twice, each with a log of what its bytecode
// was written from:
// - As the recording generated it, which says which operation the bytecode at
//   the abort location is. Its bytecodes have to be the ones the recording
//   had, by their hash, which makes the one at the abort location's index the
//   one the recording aborted at.
// - As the recording generated it with a replay's sites added. It has to have
//   the same operations, and its sites have to be the frame's sites in kind,
//   position and order. The breakpoint and exit sites written before the
//   abort location's operation are the ones the frame has ahead of whatever
//   it runs in that operation's place, and all the later ones come after it.
// Counting the sites is then enough to tell the two groups apart in the
// frame's bytecode, whose offsets are different: the later ones start at the
// offset given, which is past every site when there are none.
//
// Within a frame, bytecode only goes back to an earlier offset through a
// JumpLoop, and the bytecode ahead of every JumpLoop increments the progress
// counter. An increment past the progress the recording aborted at ends the
// replay (see the driver's IncrementProgressCounter). So from where the watch
// starts until the frame's next site, the frame only moves forward, and a site
// it reaches is past the abort location exactly if it is one of the later ones.
//
// The exception is a recording which aborted in a JumpLoop or in the increment
// ahead of it: the sites the frame reaches next are in the loop's next
// iteration, with lower offsets. The progress the recording aborted at is the
// one that increment made, or a later one from code an interrupt ran inside of
// it. Either way the watch starts after the frame got to the increment, so the
// first site the frame reaches is past the abort location whichever it is,
// and the offset given is zero.
//
// The replay can end later than at the abort location: everything the
// bytecode's operation does runs, and so does what follows it up to the next
// site. A call into instrumented code, a loop's next iteration or a recorded
// event in there still end it.
static bool RecordReplayMapAbortLocation(Isolate* isolate,
                                         Handle<SharedFunctionInfo> shared,
                                         Handle<BytecodeArray> frame_bytecode,
                                         uint64_t location,
                                         int* first_later_site) {
  using interpreter::Bytecode;
  using interpreter::RecordReplayBytecodeLog;
  replayio::AutoDisallowEvents disallow("RecordReplayMapAbortLocation");

  size_t abort_index = static_cast<size_t>(
      location & ((uint64_t{1} << kRecordReplayAbortLocationIndexBits) - 1));
  uint64_t bytecode_hash =
      (location >> kRecordReplayAbortLocationIndexBits) &
      ((uint64_t{1} << kRecordReplayAbortLocationHashBits) - 1);

  std::vector<int> frame_sites;
  std::vector<int> stop_sites;
  bool block_coverage = false;
  for (interpreter::BytecodeArrayIterator it(frame_bytecode); !it.done();
       it.Advance()) {
    if (it.current_bytecode() == Bytecode::kIncBlockCounter) {
      block_coverage = true;
    }
    if (it.current_bytecode() != Bytecode::kRecordReplayInstrumentation &&
        it.current_bytecode() !=
            Bytecode::kRecordReplayInstrumentationGenerator) {
      continue;
    }
    frame_sites.push_back(it.GetConstantPoolIndexOperand(0));
    if (RecordReplayIsStopSite(InstrumentationSiteKind(frame_sites.back()))) {
      stop_sites.push_back(it.current_offset());
    }
  }

  std::vector<uint8_t> bytecodes;
  RecordReplayBytecodeLog recording;
  if (!RecordReplayGenerateBytecode(isolate, shared,
                                    RecordReplayBytecodeForm::kRecording,
                                    block_coverage, &bytecodes, &recording) ||
      abort_index >= recording.written.size() ||
      recording.written[abort_index] < 0) {
    return false;
  }
  int abort_operation = recording.written[abort_index];
  std::vector<Bytecode> generated;
  RecordReplayBytecodeHash hash;
  for (int offset = 0; offset < static_cast<int>(bytecodes.size());) {
    Bytecode bytecode;
    offset = interpreter::BytecodeArrayBuilder::RecordReplayNextBytecodeOffset(
        bytecodes.data(), offset, &bytecode);
    generated.push_back(bytecode);
    hash.Add(bytecode);
  }
  if (generated.size() != recording.written.size() ||
      hash.value() != bytecode_hash) {
    return false;
  }
  bool at_loop_end =
      generated[abort_index] == Bytecode::kJumpLoop ||
      (generated[abort_index] ==
           Bytecode::kRecordReplayIncExecutionProgressCounter &&
       abort_index + 1 < generated.size() &&
       generated[abort_index + 1] == Bytecode::kJumpLoop);
  size_t sites_before_abort = 0;

  RecordReplayBytecodeLog with_sites;
  if (!RecordReplayGenerateBytecode(
          isolate, shared, RecordReplayBytecodeForm::kRecordingWithSites,
          block_coverage, &bytecodes, &with_sites) ||
      with_sites.operations != recording.operations ||
      with_sites.sites.size() != frame_sites.size()) {
    return false;
  }
  for (size_t i = 0; i < frame_sites.size(); i++) {
    const RecordReplayBytecodeLog::Site& site = with_sites.sites[i];
    const char* kind = InstrumentationSiteKind(site.index);
    if (strcmp(kind, InstrumentationSiteKind(frame_sites[i])) ||
        InstrumentationSiteSourcePosition(site.index) !=
            InstrumentationSiteSourcePosition(frame_sites[i])) {
      return false;
    }
    if (site.operations_before <= abort_operation &&
        RecordReplayIsStopSite(kind)) {
      sites_before_abort++;
    }
  }

  if (at_loop_end) {
    *first_later_site = 0;
  } else if (sites_before_abort < stop_sites.size()) {
    *first_later_site = stop_sites[sites_before_abort];
  } else {
    *first_later_site = kMaxInt;
  }
  return true;
}

// Set while replaying once the main thread has reached the progress its
// recording aborted at (see RecordReplayGetAbortFrame). Instrumentation sites
// then look for the first one the recording didn't reach, and every throw is
// reported to the driver (see Runtime_UnwindAndFindExceptionHandler).
//
// Compiler threads read it while they build graphs, to keep the sites which
// code compiled without instrumentation enabled leaves out. A job which read
// it before it was set is discarded by the deoptimization that follows.
std::atomic<bool> gRecordReplayAbortWatch;
static int gRecordReplayAbortFrameDepth;
// The offset of the first site of the abort point's frame which the recording
// didn't get to, which is zero when where the recording aborted in the frame
// isn't known. It is an offset in the frame's bytecode (see
// RecordReplayMapAbortLocation), or for a wasm function's frame a position in
// the module's bytes (see RecordReplayWasmAbortLocation).
static int gRecordReplayAbortSiteOffset;

extern bool gRecordReplayInstrumentationEnabled;
extern void RecordReplayUpdateWasmCallsInstrumentation();
extern void RecordReplayReachAbortPoint();

// Maps the abort location to the frame the recording aborted in, which is on
// the stack when the watch starts: between there and the abort point, frames
// are only entered with a progress increment, which is past the progress the
// recording aborted at. Fails if that frame isn't known for certain to be on
// the stack.
//
// A location which can't be placed in the frame leaves the frame unplaced. The
// replay then ends at the first breakpoint or exit site of that frame or of
// one below it. The recording got to every site ahead of that one: the frame
// was entered, and the frames above it at the start of the watch returned
// before the recording aborted in it.
static bool RecordReplayStartAbortWatch(Isolate* isolate, int frame_depth,
                                        uint64_t frame_location) {
  // Generating bytecode allocates, and a region with events disallowed can end
  // where that isn't possible.
  if (isolate->heap()->gc_state() != Heap::NOT_IN_GC) {
    return false;
  }

  std::optional<SaveAndSwitchContext> ssc;
  EnsureIsolateContext(isolate, ssc);
  HandleScope scope(isolate);

  // The frames RecordReplayCountStackFramesCallback counts, innermost first. A
  // wasm function's frame has its function's index and no bytecode.
  struct Frame {
    Handle<SharedFunctionInfo> shared;
    Handle<BytecodeArray> bytecode_array;
    int wasm_function_index = -1;
  };
  std::vector<Frame> frames;
  for (StackFrameIterator it(isolate); !it.done(); it.Advance()) {
    if (RecordReplayIsInstrumentedWasmFrame(it.frame())) {
#if V8_ENABLE_WEBASSEMBLY
      frames.push_back({{}, {}, WasmFrame::cast(it.frame())->function_index()});
#endif  // V8_ENABLE_WEBASSEMBLY
      continue;
    }
    if (!it.frame()->is_javascript()) {
      continue;
    }
    FrameSummaries summaries = JavaScriptFrame::cast(it.frame())->Summarize();
    for (int i = static_cast<int>(summaries.frames.size()) - 1; i >= 0; i--) {
      if (!summaries.frames[i].IsJavaScript()) {
        // A wasm function inlined into the frame, which isn't one of the
        // frames counted: where the abort point's frame is can't be told.
        return false;
      }
      const auto& js = summaries.frames[i].AsJavaScript();
      Handle<SharedFunctionInfo> shared(js.function()->shared(), isolate);
      if (RecordReplayIsInstrumentedFunction(*shared)) {
        frames.push_back(
            {shared, handle(js.abstract_code()->GetBytecodeArray(), isolate)});
      }
    }
  }
  int depth = static_cast<int>(frames.size());
  if (depth < frame_depth) {
    return false;
  }

  const Frame& frame = frames[depth - frame_depth];
#if V8_ENABLE_WEBASSEMBLY
  if (frame_location & kRecordReplayAbortLocationWasm) {
    // A wasm frame's sites are at its instructions' positions, so the first
    // one the recording didn't get to is the first one past its position. A
    // frame whose position the recording didn't have
    // (kRecordReplayNoWasmPosition) is past it at every site.
    int function_index = static_cast<int>((frame_location >> 32) & 0x7fffffff);
    gRecordReplayAbortSiteOffset =
        frame.wasm_function_index == function_index
            ? static_cast<int32_t>(frame_location) + 1
            : 0;
    return true;
  }
#endif  // V8_ENABLE_WEBASSEMBLY
  if (frame.wasm_function_index >= 0 ||
      !RecordReplayMapAbortLocation(isolate, frame.shared,
                                    frame.bytecode_array, frame_location,
                                    &gRecordReplayAbortSiteOffset)) {
    gRecordReplayAbortSiteOffset = 0;
  }
  return true;
}

// The replay never shows what its recording didn't get to. When the frame the
// recording aborted in can't be found, the replay ends where the watch would
// start, ahead of the abort point: the recording got at least this far.
void RecordReplayAbortWatchCallback(size_t frame_depth,
                                    uint64_t frame_location) {
  CHECK(IsMainThread() && recordreplay::IsReplaying());
  Isolate* isolate = Isolate::Current();
  gRecordReplayAbortFrameDepth = static_cast<int>(frame_depth);

  // Without frames only the driver ends the replay, at the main thread's next
  // progress increment or recorded event.
  if (frame_depth &&
      !RecordReplayStartAbortWatch(isolate, gRecordReplayAbortFrameDepth,
                                   frame_location)) {
    RecordReplayReachAbortPoint();
    return;
  }
  gRecordReplayAbortWatch.store(true, std::memory_order_relaxed);
  // Wasm debugging code only calls out at its sites while something asks.
  RecordReplayUpdateWasmCallsInstrumentation();

  // Optimized code has no instrumentation sites unless it was compiled with
  // instrumentation enabled, as in RecordReplayChangeInstrument.
  if (!gRecordReplayInstrumentationEnabled) {
    replayio::AutoDisallowEvents disallow("RecordReplayAbortWatchCallback");
    Deoptimizer::DeoptimizeAll(isolate);
  }
}

// Whether the innermost frame RecordReplayCountStackFramesCallback counts is
// past the abort point, given that it is at a breakpoint or exit site: it is
// below the abort point's frame, which has returned
// then, or it is that frame at a site the recording didn't get to
// (RecordReplayMapAbortLocation), which is any of its sites when it is
// unplaced.
// Between the abort point and such a site, frames are only entered with a
// progress increment, which ends the replay first. The frame at the abort
// point's depth is the abort point's for the same reason.
//
// An exit site of the abort point's frame is told from the ones the recording
// got to like any breakpoint site. A Return can run out of memory itself, in
// the tiering its interrupt budget check does, and its exit site is ahead of
// it.
//
// A site reached with events disallowed counts as any other. The driver ends
// the replay once they are allowed again (OnEventsAllowedWithAbortPoint).
//
// A wasm function's frame is past the abort point by its position, which is
// the site's own at a site: the recording got to the site of the instruction
// it aborted in and to none after it. Between the progress increment the
// watch starts at and the next one, the frame only moves forward through the
// function's bytes. Wasm only branches backward to the start of a loop, which
// increments the counter, as does a handler that catches. So the first site
// the frame reaches with a higher position is the first one the recording
// didn't get to. A trap or a throw ends the replay like any other throw
// during the watch, where it is reported to the driver (see
// Runtime_UnwindAndFindExceptionHandler).
bool RecordReplayIsPastAbortPoint(Isolate* isolate) {
  // Without frames only the driver ends the replay.
  if (!IsMainThread() || recordreplay::HasDivergedFromRecording() ||
      !gRecordReplayAbortFrameDepth) {
    return false;
  }

  // The frames RecordReplayCountStackFramesCallback counts, and where the
  // innermost of them is, which is the frame at the site.
  DisallowGarbageCollection no_gc;
  int depth = 0;
  int site_offset = 0;
  std::vector<std::pair<Tagged<SharedFunctionInfo>, int>> functions;
  size_t hidden_wasm_frames = RecordReplayHiddenWasmFrames();
  for (StackFrameIterator it(isolate); !it.done(); it.Advance()) {
    if (RecordReplayIsInstrumentedWasmFrame(it.frame())) {
      if (hidden_wasm_frames) {
        hidden_wasm_frames--;
        continue;
      }
#if V8_ENABLE_WEBASSEMBLY
      if (!depth) {
        site_offset = WasmFrame::cast(it.frame())->generated_code_offset();
      }
#endif  // V8_ENABLE_WEBASSEMBLY
      depth++;
      continue;
    }
    if (!it.frame()->is_javascript()) {
      continue;
    }
    if (!RecordReplayGetFrameFunctions(
            isolate, JavaScriptFrame::cast(it.frame()), &functions)) {
      // Optimized code which doesn't describe its frames here. Where the
      // thread is can't be told, and the recording got at least this far.
      return true;
    }
    for (auto [shared, offset] : functions) {
      if (!RecordReplayIsInstrumentedFunction(shared)) {
        continue;
      }
      if (!depth) {
        site_offset = offset;
      }
      depth++;
    }
  }

  return depth < gRecordReplayAbortFrameDepth ||
         (depth == gRecordReplayAbortFrameDepth &&
          site_offset >= gRecordReplayAbortSiteOffset);
}

RecordReplayAbortPointExceptionScope::RecordReplayAbortPointExceptionScope(
    Isolate* isolate)
    : isolate_(isolate) {
  if (!recordreplay::IsReplaying()) {
    return;
  }
  if (isolate->has_exception() && !isolate->is_execution_terminating()) {
    exception_ = Handle<Object>(isolate->exception(), isolate);
    isolate->clear_internal_exception();
  }
  if (isolate->has_pending_message()) {
    message_ = Handle<Object>(isolate->pending_message(), isolate);
    isolate->clear_pending_message();
  }
}

RecordReplayAbortPointExceptionScope::~RecordReplayAbortPointExceptionScope() {
  if (!message_.is_null()) {
    isolate_->set_pending_message(*message_);
  }
  if (!exception_.is_null()) {
    isolate_->set_exception(*exception_);
  }
}

}  // namespace internal
}  // namespace v8
