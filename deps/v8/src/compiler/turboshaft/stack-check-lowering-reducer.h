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
  // calls nothing but this function's ticks changes them: the function keeps
  // both in variables (registers) and reloads them after every call and at
  // catch handlers. The counter is still stored at every tick, so it is exact
  // in memory whenever anything reads it.
  V<None> REDUCE(RecordReplayWasmProgressTick)(V<WordPtr> progress_counter,
                                               V<WordPtr> target_progress) {
    V<Word64> counter;
    V<Word64> target;
    if (record_replay_counter_.has_value()) {
      counter = __ GetVariable(*record_replay_counter_);
    } else {
      counter = __ Load(progress_counter, LoadOp::Kind::RawAligned(),
                        MemoryRepresentation::Uint64());
    }
    V<Word64> next = __ Word64Add(counter, 1);
    __ Store(progress_counter, next, StoreOp::Kind::RawAligned(),
             MemoryRepresentation::Uint64(), compiler::kNoWriteBarrier);
    if (record_replay_counter_.has_value()) {
      __ SetVariable(*record_replay_counter_, next);
      target = __ GetVariable(*record_replay_target_);
    } else {
      target = __ Load(target_progress, LoadOp::Kind::RawAligned(),
                       MemoryRepresentation::Uint64());
    }
    IF (UNLIKELY(__ Word64Equal(next, target))) {
      // The call the function-entry stack check makes, after which
      // REDUCE(Call) reloads the counter and target.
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
    RecordReplayFindProgressAddresses();
    Next::Analyze();
  }

  OpIndex REDUCE_INPUT_GRAPH(Load)(OpIndex ig_index, const LoadOp& load) {
    OpIndex result = Next::ReduceInputGraphLoad(ig_index, load);
    if (ig_index == record_replay_counter_address_ ||
        ig_index == record_replay_target_address_) {
      RecordReplayMaybeInitProgress(ig_index, result);
    }
    return result;
  }

  V<Any> REDUCE(Call)(V<CallTarget> callee, OptionalV<FrameState> frame_state,
                      base::Vector<const OpIndex> arguments,
                      const TSCallDescriptor* descriptor, OpEffects effects) {
    V<Any> result =
        Next::ReduceCall(callee, frame_state, arguments, descriptor, effects);
    RecordReplayReloadProgress();
    return result;
  }

  V<Object> REDUCE(CatchBlockBegin)() {
    V<Object> result = Next::ReduceCatchBlockBegin();
    RecordReplayReloadProgress();
    return result;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

 private:
#ifdef V8_ENABLE_WEBASSEMBLY
  // Replay: the graph builder loads the counter and target addresses once, in
  // the function's first block, and passes them to every tick, inlined callees'
  // included. Anything else keeps the ticks loading both from memory.
  void RecordReplayFindProgressAddresses() {
    if (!recordreplay::IsRecordingOrReplaying()) return;
    const Graph& graph = __ input_graph();
    OpIndex counter_address = OpIndex::Invalid();
    OpIndex target_address = OpIndex::Invalid();
    for (const Operation& op : graph.AllOperations()) {
      const RecordReplayWasmProgressTickOp* tick =
          op.TryCast<RecordReplayWasmProgressTickOp>();
      if (!tick) continue;
      if (!counter_address.valid()) {
        counter_address = tick->progress_counter();
        target_address = tick->target_progress();
      } else if (counter_address != tick->progress_counter() ||
                 target_address != tick->target_progress()) {
        return;
      }
    }
    if (!counter_address.valid()) return;
    bool counter_in_start_block = false;
    bool target_in_start_block = false;
    for (OpIndex index : graph.OperationIndices(graph.StartBlock())) {
      if (index == counter_address) counter_in_start_block = true;
      if (index == target_address) target_in_start_block = true;
    }
    if (!counter_in_start_block || !target_in_start_block ||
        !graph.Get(counter_address).Is<LoadOp>() ||
        !graph.Get(target_address).Is<LoadOp>()) {
      return;
    }
    record_replay_counter_address_ = counter_address;
    record_replay_target_address_ = target_address;
  }

  // Called when an address load is copied. Once both are, loads the counter
  // and target into the variables every later tick uses.
  void RecordReplayMaybeInitProgress(OpIndex ig_index, OpIndex address) {
    if (ig_index == record_replay_counter_address_) {
      record_replay_counter_address_copy_ = address;
    } else {
      record_replay_target_address_copy_ = address;
    }
    if (!record_replay_counter_address_copy_.valid() ||
        !record_replay_target_address_copy_.valid() ||
        record_replay_counter_.has_value()) {
      return;
    }
    record_replay_counter_ =
        __ NewVariable(RegisterRepresentation::Word64());
    record_replay_target_ = __ NewVariable(RegisterRepresentation::Word64());
    RecordReplayReloadProgress();
  }

  void RecordReplayReloadProgress() {
    if (!record_replay_counter_.has_value() ||
        __ generating_unreachable_operations()) {
      return;
    }
    __ SetVariable(
        *record_replay_counter_,
        __ Load(record_replay_counter_address_copy_,
                LoadOp::Kind::RawAligned().NotLoadEliminable(),
                MemoryRepresentation::Uint64()));
    __ SetVariable(
        *record_replay_target_,
        __ Load(record_replay_target_address_copy_,
                LoadOp::Kind::RawAligned().NotLoadEliminable(),
                MemoryRepresentation::Uint64()));
  }

  OpIndex record_replay_counter_address_ = OpIndex::Invalid();
  OpIndex record_replay_target_address_ = OpIndex::Invalid();
  OpIndex record_replay_counter_address_copy_ = OpIndex::Invalid();
  OpIndex record_replay_target_address_copy_ = OpIndex::Invalid();
  std::optional<Variable> record_replay_counter_;
  std::optional<Variable> record_replay_target_;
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
