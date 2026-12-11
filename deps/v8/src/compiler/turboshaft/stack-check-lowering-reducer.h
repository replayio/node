// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_STACK_CHECK_LOWERING_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_STACK_CHECK_LOWERING_REDUCER_H_

#include <optional>

#include "include/replayio.h"
#include "src/compiler/globals.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/graph.h"
#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/loop-finder.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/compiler/turboshaft/uniform-reducer-adapter.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

template <class Next>
class StackCheckLoweringReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(StackCheckLowering)

  V<None> REDUCE(JSStackCheck)(V<Context> context,
                               OptionalV<FrameState> frame_state,
                               JSStackCheckOp::Kind kind) {
    if (v8_flags.verify_write_barriers) {
      // The stack check/safepoint might trigger GC, so write barriers cannot be
      // eliminated across it.
      __ StoreOffHeap(__ IsolateField(IsolateFieldId::kLastYoungAllocation),
                      __ IntPtrConstant(0), MemoryRepresentation::UintPtr());
    }

    switch (kind) {
      case JSStackCheckOp::Kind::kFunctionEntry: {
        // Loads of the stack limit should not be load-eliminated as it can be
        // modified by another thread.
        V<WordPtr> limit =
            __ Load(__ ExternalConstant(
                        ExternalReference::address_of_jslimit(isolate())),
                    LoadOp::Kind::RawAligned().NotLoadEliminable(),
                    MemoryRepresentation::UintPtr());

        IF_NOT (LIKELY(__ StackPointerGreaterThan(
                    limit, StackCheckKind::kJSFunctionEntry))) {
          __ template CallRuntime<runtime::StackGuardWithGap>(
              frame_state.value(), context, {.gap = __ StackCheckOffset()},
              LazyDeoptOnThrow::kNo);
        }
        break;
      }
      case JSStackCheckOp::Kind::kBuiltinEntry: {
        V<WordPtr> stack_limit = __ LoadOffHeap(
            __ ExternalConstant(
                ExternalReference::address_of_jslimit(isolate())),
            MemoryRepresentation::UintPtr());
        IF_NOT (LIKELY(__ StackPointerGreaterThan(
                    stack_limit, StackCheckKind::kCodeStubAssembler))) {
          __ template CallRuntime<runtime::StackGuard>(context, {});
        }
        break;
      }
      case JSStackCheckOp::Kind::kLoop: {
        V<Word32> limit = __ Load(
            __ ExternalConstant(
                ExternalReference::address_of_no_heap_write_interrupt_request(
                    isolate())),
            LoadOp::Kind::RawAligned().NotLoadEliminable(),
            MemoryRepresentation::Uint8());

        IF_NOT (LIKELY(__ Word32Equal(limit, 0))) {
          __ template CallRuntime<runtime::HandleNoHeapWritesInterrupts>(
              frame_state.value(), context, {}, LazyDeoptOnThrow::kNo);
        }
        break;
      }
    }

    return V<None>::Invalid();
  }

#ifdef V8_ENABLE_WEBASSEMBLY
  V<None> REDUCE(WasmStackCheck)(WasmStackCheckOp::Kind kind) {
    // TODO(14108): Cache descriptor.
    const CallDescriptor* call_descriptor =
        compiler::Linkage::GetStubCallDescriptor(
            __ graph_zone(),                      // zone
            NoContextDescriptor{},                // descriptor
            0,                                    // stack parameter count
            CallDescriptor::kNoFlags,             // flags
            Operator::kNoProperties,              // properties
            StubCallMode::kCallWasmRuntimeStub);  // stub call mode
    const TSCallDescriptor* ts_call_descriptor =
        TSCallDescriptor::Create(call_descriptor, compiler::CanThrow::kNo,
                                 LazyDeoptOnThrow::kNo, __ graph_zone());

    if (kind == WasmStackCheckOp::Kind::kFunctionEntry) {
      // As an optimization, skip stack checks in leaf functions. Rely on
      // their callers checking the stack height instead.
      if (__ IsLeafFunction()) return V<None>::Invalid();

      if (v8_flags.experimental_wasm_growable_stacks) {
        // WasmStackCheck should be lowered by GrowableStacksReducer
        // in a special way.
        return Next::ReduceWasmStackCheck(kind);
      }

      // Loads of the stack limit should not be load-eliminated as it can be
      // modified by another thread.
      V<WordPtr> limit = __ Load(
          __ LoadRootRegister(), LoadOp::Kind::RawAligned().NotLoadEliminable(),
          MemoryRepresentation::UintPtr(), IsolateData::jslimit_offset());
      IF_NOT (LIKELY(
                  __ StackPointerGreaterThan(limit, StackCheckKind::kWasm))) {
        OpEffects effects =
            OpEffects().CanReadMemory().CanAllocate().CanThrowOrTrap();
        V<WordPtr> target =
            __ RelocatableWasmBuiltinCallTarget(Builtin::kWasmStackGuard);
        __ Call(target, {}, ts_call_descriptor, effects);
      }
    } else {
      DCHECK_EQ(kind, WasmStackCheckOp::Kind::kLoop);
      V<Word32> limit = __ Load(
          __ LoadRootRegister(), LoadOp::Kind::RawAligned().NotLoadEliminable(),
          MemoryRepresentation::Uint8(),
          IsolateData::no_heap_write_interrupt_request_offset());

      IF_NOT (LIKELY(__ Word32Equal(limit, 0))) {
        // Pass custom effects to the `Call` node to mark it as non-writing.
        OpEffects effects =
            OpEffects().CanReadMemory().RequiredWhenUnused().CanAllocate();
        V<WordPtr> target =
            __ RelocatableWasmBuiltinCallTarget(Builtin::kWasmStackGuardLoop);
        __ Call(target, {}, ts_call_descriptor, effects);
      }
    }
    return V<None>::Invalid();
  }

  // Replay: see RecordReplayWasmProgressTickOp. Only the main thread advances
  // the counter and moves the target, and only in the code it runs, so between
  // calls nothing but this function's ticks changes the counter. Loops without
  // calls keep it in a variable (a register): it's loaded on entering such a
  // loop and reloaded after the calls lowering adds (stack checks and ticks
  // reaching the target). Other ticks increment it in memory, as reloading it
  // after every call costs call-heavy code more than it saves. It's stored at
  // every tick, so that it is exact in memory whenever anything reads it. The
  // counter's address and the target are read through the root register, so
  // that they take no register.
  V<None> REDUCE(RecordReplayWasmProgressTick)() {
    V<Word64> counter;
    bool in_register = RecordReplayKeepsCounterInRegister();
    if (in_register) {
      counter = __ GetVariable(*record_replay_counter_);
    } else {
      counter = __ Load(RecordReplayLoadCounterAddress(),
                        LoadOp::Kind::RawAligned().NotLoadEliminable(),
                        MemoryRepresentation::Uint64());
    }
    V<Word64> next = __ Word64Add(counter, 1);
    __ Store(RecordReplayLoadCounterAddress(), next,
             StoreOp::Kind::RawAligned(), MemoryRepresentation::Uint64(),
             compiler::kNoWriteBarrier);
    if (in_register) {
      __ SetVariable(*record_replay_counter_, next);
    }
    V<Word64> target =
        __ Load(__ LoadRootRegister(),
                LoadOp::Kind::RawAligned().NotLoadEliminable(),
                MemoryRepresentation::Uint64(),
                IsolateData::record_replay_target_progress_offset());
    IF (UNLIKELY(__ Word64Equal(next, target))) {
      // The call the function-entry stack check makes, after which
      // REDUCE(Call) reloads the counter.
      const CallDescriptor* call_descriptor =
          compiler::Linkage::GetStubCallDescriptor(
              __ graph_zone(), NoContextDescriptor{}, 0,
              CallDescriptor::kNoFlags, Operator::kNoProperties,
              StubCallMode::kCallWasmRuntimeStub);
      const TSCallDescriptor* ts_call_descriptor = TSCallDescriptor::Create(
          call_descriptor, compiler::CanThrow::kNo,
          compiler::LazyDeoptOnThrow::kNo, __ graph_zone());
      __ Call(__ RelocatableWasmBuiltinCallTarget(Builtin::kWasmStackGuard),
              {}, ts_call_descriptor, OpEffects().CanCallAnything());
    }
    return V<None>::Invalid();
  }

  void Analyze() {
    RecordReplayFindCallFreeLoops();
    Next::Analyze();
  }

  V<None> REDUCE(Goto)(Block* destination, bool is_backedge) {
    if (record_replay_counter_.has_value() && !is_backedge &&
        destination->IsLoop() &&
        RecordReplayIsCallFreeLoopHeader(
            destination->OriginForLoopHeader()) &&
        !RecordReplayKeepsCounterInRegister()) {
      RecordReplayLoadCounter();
    }
    return Next::ReduceGoto(destination, is_backedge);
  }

  V<Any> REDUCE(Call)(V<CallTarget> callee, OptionalV<FrameState> frame_state,
                      base::Vector<const OpIndex> arguments,
                      const TSCallDescriptor* descriptor, OpEffects effects) {
    V<Any> result =
        Next::ReduceCall(callee, frame_state, arguments, descriptor, effects);
    if (RecordReplayKeepsCounterInRegister()) RecordReplayLoadCounter();
    return result;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

 private:
#ifdef V8_ENABLE_WEBASSEMBLY
  void RecordReplayFindCallFreeLoops() {
    if (!recordreplay::IsRecordingOrReplaying()) return;
    const Graph& graph = __ input_graph();
    bool has_ticks = false;
    for (const Operation& op : graph.AllOperations()) {
      if (op.Is<RecordReplayWasmProgressTickOp>()) {
        has_ticks = true;
        break;
      }
    }
    if (!has_ticks) return;
    LoopFinder loop_finder(__ phase_zone(), &graph, LoopFinder::Config{});
    for (const auto& [header, info] : loop_finder.LoopHeaders()) {
      ZoneSet<const Block*, LoopFinder::BlockCmp> body =
          loop_finder.GetLoopBody(header);
      bool has_call = false;
      for (const Block* block : body) {
        for (const Operation& op : graph.operations(*block)) {
          if (op.Is<CallOp>()) {
            has_call = true;
            break;
          }
        }
        if (has_call) break;
      }
      if (has_call) continue;
      if (record_replay_call_free_.empty()) {
        record_replay_call_free_.resize(graph.block_count(), false);
        record_replay_counter_ =
            __ NewVariable(RegisterRepresentation::Word64());
      }
      for (const Block* block : body) {
        record_replay_call_free_[block->index().id()] = true;
      }
    }
  }

  bool RecordReplayIsCallFreeLoopHeader(const Block* input_block) {
    return input_block && record_replay_call_free_[input_block->index().id()];
  }

  // Whether the counter is in the variable, as the code being lowered is in a
  // loop without calls.
  bool RecordReplayKeepsCounterInRegister() {
    return record_replay_counter_.has_value() &&
           record_replay_call_free_[__ current_input_block()->index().id()];
  }

  V<WordPtr> RecordReplayLoadCounterAddress() {
    return __ Load(__ LoadRootRegister(),
                   LoadOp::Kind::RawAligned().NotLoadEliminable(),
                   MemoryRepresentation::UintPtr(),
                   IsolateData::record_replay_progress_counter_offset());
  }

  void RecordReplayLoadCounter() {
    if (__ generating_unreachable_operations()) return;
    __ SetVariable(*record_replay_counter_,
                   __ Load(RecordReplayLoadCounterAddress(),
                           LoadOp::Kind::RawAligned().NotLoadEliminable(),
                           MemoryRepresentation::Uint64()));
  }

  // Indexed by input graph block: whether the block is in a loop without
  // calls (see REDUCE(RecordReplayWasmProgressTick)).
  ZoneVector<bool> record_replay_call_free_{Asm().phase_zone()};
  std::optional<Variable> record_replay_counter_;
#endif  // V8_ENABLE_WEBASSEMBLY

  Isolate* isolate() {
    if (!isolate_) isolate_ = __ data() -> isolate();
    return isolate_;
  }

  Isolate* isolate_ = nullptr;
};

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_STACK_CHECK_LOWERING_REDUCER_H_
