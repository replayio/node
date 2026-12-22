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

// Whether a frame is at or ahead of the progress increment which enters its
// function or resumes its generator, for a replay which is ending.
//
// This is RecordReplayIsEnteringFunction with the increment itself included.
// A recording's frame at its increment has made it. A replay which ends there
// was stopped from making it, because the increment takes the counter past
// its recording's last value.
static bool RecordReplayIsAtFunctionEntry(Tagged<BytecodeArray> bytecode_array,
                                          int bytecode_offset) {
  using interpreter::Bytecode;
  const uint8_t* bytecodes = reinterpret_cast<const uint8_t*>(
      bytecode_array->GetFirstBytecodeAddress());
  bool entered = false;
  Bytecode previous = Bytecode::kIllegal;
  for (int offset = 0; offset <= bytecode_offset;) {
    Bytecode bytecode;
    int next = interpreter::BytecodeArrayBuilder::RecordReplayNextBytecodeOffset(
        bytecodes, offset, &bytecode);
    if (bytecode == Bytecode::kRecordReplayIncExecutionProgressCounter) {
      if (offset == bytecode_offset) {
        return !entered || previous == Bytecode::kResumeGenerator;
      }
      entered = true;
    }
    previous = bytecode;
    offset = next;
  }
  return !entered;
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
//
// A caller which only counts the functions asks for no offsets. A baseline
// frame finds its offset by going through its function's code from the start.
static bool RecordReplayGetFrameFunctions(
    Isolate* isolate, JavaScriptFrame* frame,
    std::vector<std::pair<Tagged<SharedFunctionInfo>, int>>* functions,
    bool offsets = true) {
  functions->clear();
  if (frame->is_unoptimized_js()) {
    functions->push_back(
        {frame->function()->shared(),
         offsets ? static_cast<UnoptimizedJSFrame*>(frame)->GetBytecodeOffset()
                 : kRecordReplayNoBytecodeOffset});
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
// They aren't known with anything of wasm on the stack either: a wasm
// function's frame, a frame of the stubs and wrappers which call into and out
// of wasm, or a wasm function which TurboFan inlined into its JavaScript
// caller (see RecordReplayGetOptimizedFrameFunctions). Wasm code which isn't
// debugged (RecordReplayWasmDebugging) has no progress increments and no
// sites, so nothing could stop a replay inside it: once it runs again, by a
// return into it or from the call which ran out of memory in it, it goes on
// until it calls JavaScript or returns, however long that takes and whatever
// it allocates. Wasm code which is debugged has frames and sites the watch for
// an abort point doesn't look at. Its progress increments are as good as any,
// and the last one before the abort can be one of them.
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
  for (StackFrameIterator it(isolate); !it.done(); it.Advance()) {
#if V8_ENABLE_WEBASSEMBLY
    if (RecordReplayIsWasmFrame(it.frame())) {
      return;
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
        return;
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

bool RecordReplayBytecodeFormMovesVariables() {
  return gRecordReplayBytecodeForm == RecordReplayBytecodeForm::kReplay;
}

bool RecordReplayBytecodeFormHasSites() {
  return gRecordReplayBytecodeForm != RecordReplayBytecodeForm::kRecording;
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
bool RecordReplayIsStopSite(const char* kind) {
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
// event in there still end it. What ran is visible to an evaluation at a pause
// at the end: with { rows: JSON.parse(text), id: ++state.id } failing in the
// parse, state.id has the value the recording never gave it.
//
// A frame which ends the replay at one of the later sites is at that site's
// bytecode, whose position a pause would show for it. The position given is
// the one of the last breakpoint or exit site with a position written before
// the abort location's operation, which is the step the recording ended in,
// or -1 where there is none, together with that site's offset in the frame's
// bytecode. With a branch between the two it can be a site of the same
// statement which the frame didn't take.
//
// Only the position a pause reports changes. The frame's scopes are still the
// ones of where it really is, so a name declared in a block the frame has
// left or entered since can resolve to another binding than at that position.
static bool RecordReplayMapAbortLocation(Isolate* isolate,
                                         Handle<SharedFunctionInfo> shared,
                                         Handle<BytecodeArray> frame_bytecode,
                                         uint64_t location,
                                         int* first_later_site,
                                         int* last_site_position,
                                         int* last_site_offset) {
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
  *last_site_position = -1;
  *last_site_offset = -1;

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
      // The exit site ahead of a suspend has no position, and the step an
      // await or yield is part of goes on after it.
      int position = InstrumentationSiteSourcePosition(site.index);
      if (position >= 0) {
        *last_site_position = position;
        *last_site_offset = stop_sites[sites_before_abort - 1];
      }
    }
  }

  if (at_loop_end) {
    *last_site_position = -1;
    *last_site_offset = -1;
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
// didn't get to (see RecordReplayMapAbortLocation), which is zero when where
// the recording aborted in the frame isn't known.
static int gRecordReplayAbortSiteOffset;
// The abort point's frame, if it is an interpreted or baseline one, with the
// source position of the step the recording ended in and the offset of that
// step's site, or -1 (see RecordReplayMapAbortLocation). A pause shows the
// frame at that position once it is past that site, however the replay ended:
// at a later site, or inside the step at a recorded event or the entry of a
// function the recording never called.
static Address gRecordReplayAbortFramePointer = kNullAddress;
static int gRecordReplayAbortSitePosition = -1;
static int gRecordReplayAbortLastSiteOffset = -1;
// The frame which ended the replay at a site the recording didn't get to, and
// the bytecode offset whose position a pause shows for it instead of that
// site's when the position above doesn't apply, or -1.
static Address gRecordReplayAbortEndFrame = kNullAddress;
static int gRecordReplayAbortEndOffset = -1;
// Where each interpreted or baseline frame was when the watch started, by
// frame pointer. A frame at or below the abort point's depth is still at that
// bytecode when it gets to the site which ends the replay, apart from what it
// ran in between without a site: it was in a call there, or at the progress
// increment which started the watch. That is the last place the recording is
// known to have had the frame at when the abort location isn't mapped, or when
// the frame is one below the abort point's.
//
// A frame which is optimized code when the watch starts isn't listed, and a
// pause shows it at the site which ended the replay: after a failure at a
// loop's back edge, say, or in a callee's return below an optimized caller.
static std::vector<std::pair<Address, int>>* gRecordReplayAbortWatchFrames;

extern bool gRecordReplayInstrumentationEnabled;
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

  // The frames RecordReplayCountStackFramesCallback counts, innermost first.
  // A region with events disallowed can also end where optimized code doesn't
  // describe its frames, or is in a wasm function inlined into it. Where the
  // abort point's frame is can't be told then, and summarizing such a frame
  // is fatal.
  std::vector<std::pair<Handle<SharedFunctionInfo>, Handle<BytecodeArray>>>
      frames;
  std::vector<std::pair<Tagged<SharedFunctionInfo>, int>> functions;
  std::vector<std::pair<Address, int>> watch_frames;
  std::vector<Address> frame_pointers;
  for (JavaScriptStackFrameIterator it(isolate); !it.done(); it.Advance()) {
    if (!RecordReplayGetFrameFunctions(isolate, it.frame(), &functions)) {
      return false;
    }
    for (auto [shared, offset] : functions) {
      if (RecordReplayIsInstrumentedFunction(shared)) {
        // The bytecode a frame summary has for the function.
        Tagged<BytecodeArray> bytecode_array =
            it.frame()->is_unoptimized_js()
                ? UnoptimizedJSFrame::cast(it.frame())->GetBytecodeArray()
                : shared->GetBytecodeArray(isolate);
        frames.push_back(
            {handle(shared, isolate), handle(bytecode_array, isolate)});
        frame_pointers.push_back(it.frame()->is_unoptimized_js()
                                     ? it.frame()->fp()
                                     : kNullAddress);
        if (it.frame()->is_unoptimized_js()) {
          watch_frames.push_back({it.frame()->fp(), offset});
        }
      }
    }
  }
  int depth = static_cast<int>(frames.size());
  if (depth < frame_depth) {
    return false;
  }

  const auto& [shared, bytecode_array] = frames[depth - frame_depth];
  if (!RecordReplayMapAbortLocation(isolate, shared, bytecode_array,
                                    frame_location,
                                    &gRecordReplayAbortSiteOffset,
                                    &gRecordReplayAbortSitePosition,
                                    &gRecordReplayAbortLastSiteOffset)) {
    gRecordReplayAbortSiteOffset = 0;
    gRecordReplayAbortSitePosition = -1;
    gRecordReplayAbortLastSiteOffset = -1;
  }
  gRecordReplayAbortFramePointer = frame_pointers[depth - frame_depth];
  if (!gRecordReplayAbortWatchFrames) {
    gRecordReplayAbortWatchFrames = new std::vector<std::pair<Address, int>>();
  }
  *gRecordReplayAbortWatchFrames = std::move(watch_frames);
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

  // Optimized code has no instrumentation sites unless it was compiled with
  // instrumentation enabled, as in RecordReplayChangeInstrument. Without
  // frames no site is asked, and the thread can be in optimized code which
  // can't be deoptimized where it is.
  if (frame_depth && !gRecordReplayInstrumentationEnabled) {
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
  int bytecode_offset = 0;
  Address frame_pointer = kNullAddress;
  std::vector<std::pair<Tagged<SharedFunctionInfo>, int>> functions;
  for (JavaScriptStackFrameIterator it(isolate); !it.done(); it.Advance()) {
    // Only the innermost function's offset is looked at.
    if (!RecordReplayGetFrameFunctions(isolate, it.frame(), &functions,
                                       /* offsets */ !depth)) {
      // Optimized code which doesn't describe its frames here. Where the
      // thread is can't be told, and the recording got at least this far.
      return true;
    }
    for (auto [shared, offset] : functions) {
      if (!RecordReplayIsInstrumentedFunction(shared)) {
        continue;
      }
      if (!depth) {
        bytecode_offset = offset;
        if (it.frame()->is_unoptimized_js()) {
          frame_pointer = it.frame()->fp();
        }
      }
      depth++;
    }
    // A frame above the abort point's, which the rest of the stack doesn't
    // change. Every site asks, so a deep recursion would otherwise walk its
    // whole stack at each of them.
    if (depth > gRecordReplayAbortFrameDepth) {
      return false;
    }
  }

  bool abort_frame = depth == gRecordReplayAbortFrameDepth;
  if (abort_frame ? bytecode_offset < gRecordReplayAbortSiteOffset
                  : depth > gRecordReplayAbortFrameDepth) {
    return false;
  }

  // The abort point's frame at a site the recording didn't get to, or a frame
  // below it. A pause at the end shows the frame where the recording left it
  // instead of at this site.
  gRecordReplayAbortEndFrame = frame_pointer;
  gRecordReplayAbortEndOffset = -1;
  if (gRecordReplayAbortWatchFrames) {
    for (auto [watch_frame_pointer, offset] : *gRecordReplayAbortWatchFrames) {
      if (watch_frame_pointer == frame_pointer) {
        gRecordReplayAbortEndOffset = offset;
      }
    }
  }
  return true;
}

void RecordReplayAbortPointNotReached() {
  gRecordReplayAbortEndFrame = kNullAddress;
  gRecordReplayAbortFramePointer = kNullAddress;
}

bool RecordReplayAbortWatchLeavesOutInnermostFunction(Isolate* isolate,
                                                      JavaScriptFrame* frame) {
  if (!gRecordReplayAbortWatch.load(std::memory_order_relaxed)) {
    return false;
  }
  DisallowGarbageCollection no_gc;
  std::vector<std::pair<Tagged<SharedFunctionInfo>, int>> functions;
  if (!RecordReplayGetFrameFunctions(isolate, frame, &functions) ||
      functions.empty()) {
    return false;
  }
  auto [shared, bytecode_offset] = functions[0];
  if (bytecode_offset == kRecordReplayNoBytecodeOffset ||
      !RecordReplayIsInstrumentedFunction(shared)) {
    return false;
  }
  Tagged<BytecodeArray> bytecode_array =
      frame->is_unoptimized_js()
          ? UnoptimizedJSFrame::cast(frame)->GetBytecodeArray()
          : shared->GetBytecodeArray(isolate);
  return RecordReplayIsAtFunctionEntry(bytecode_array, bytecode_offset);
}

bool RecordReplayAbortFrameSourcePosition(Isolate* isolate,
                                          JavaScriptFrame* frame,
                                          int* position) {
  if (!frame->is_unoptimized_js()) {
    return false;
  }
  if (frame->fp() == gRecordReplayAbortFramePointer &&
      gRecordReplayAbortSitePosition >= 0 &&
      UnoptimizedJSFrame::cast(frame)->GetBytecodeOffset() >=
          gRecordReplayAbortLastSiteOffset) {
    *position = gRecordReplayAbortSitePosition;
    return true;
  }
  if (gRecordReplayAbortEndFrame == kNullAddress ||
      frame->fp() != gRecordReplayAbortEndFrame ||
      gRecordReplayAbortEndOffset < 0) {
    return false;
  }
  HandleScope scope(isolate);
  SharedFunctionInfo::EnsureSourcePositionsAvailable(
      isolate, handle(frame->function()->shared(), isolate));
  *position = UnoptimizedJSFrame::cast(frame)->GetBytecodeArray()->SourcePosition(
      gRecordReplayAbortEndOffset);
  return true;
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
