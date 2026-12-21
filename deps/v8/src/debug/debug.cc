// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/debug/debug.h"

#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

#include "include/replayio.h"
#include "src/api/api-inl.h"
#include "src/base/platform/mutex.h"
#include "src/base/replayio.h"
#include "src/builtins/builtins.h"
#include "src/codegen/compilation-cache.h"
#include "src/codegen/compiler.h"
#include "src/common/assert-scope.h"
#include "src/common/globals.h"
#include "src/common/message-template.h"
#include "src/debug/debug-coverage.h"
#include "src/debug/debug-evaluate.h"
#include "src/debug/liveedit.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/execution.h"
#include "src/execution/frames-inl.h"
#include "src/execution/frames.h"
#include "src/execution/isolate-inl.h"
#include "src/execution/protectors-inl.h"
#include "src/execution/v8threads.h"
#include "src/flags/flags.h"
#include "src/handles/global-handles-inl.h"
#include "src/heap/heap-inl.h"  // For NextDebuggingId.
#include "src/init/bootstrapper.h"
#include "src/inspector/v8-debugger-agent-impl.h"
#include "src/inspector/v8-inspector-impl.h"
#include "src/inspector/v8-inspector-session-impl.h"
#include "src/inspector/v8-runtime-agent-impl.h"
#include "src/interpreter/bytecode-array-iterator.h"
#include "src/json/json-parser.h"
#include "src/json/json-stringifier.h"
#include "src/logging/counters.h"
#include "src/logging/runtime-call-stats-scope.h"
#include "src/objects/api-callbacks-inl.h"
#include "src/objects/debug-objects-inl.h"
#include "src/objects/js-generator-inl.h"
#include "src/objects/js-promise-inl.h"
#include "src/objects/promise-inl.h"
#include "src/objects/slots.h"
#include "src/replay/dependency-graph.h"
#include "src/snapshot/embedded/embedded-data.h"
#include "src/tasks/task-utils.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/replay/wasm-progress.h"
#include "src/wasm/wasm-debug.h"
#include "src/wasm/wasm-disassembler.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/utils/sha-256.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {

class Debug::TemporaryObjectsTracker : public HeapObjectAllocationTracker {
 public:
  TemporaryObjectsTracker() = default;
  ~TemporaryObjectsTracker() override = default;
  TemporaryObjectsTracker(const TemporaryObjectsTracker&) = delete;
  TemporaryObjectsTracker& operator=(const TemporaryObjectsTracker&) = delete;

  void AllocationEvent(Address addr, int size) override {
    if (disabled) return;
    AddRegion(addr, addr + size);
  }

  void MoveEvent(Address from, Address to, int size) override {
    if (from == to) return;
    base::MutexGuard guard(&mutex_);
    if (RemoveFromRegions(from, from + size)) {
      // We had the object tracked as temporary, so we will track the
      // new location as temporary, too.
      AddRegion(to, to + size);
    } else {
      // The object we moved is a non-temporary, so the new location is also
      // non-temporary. Thus we remove everything we track there (because it
      // must have become dead).
      RemoveFromRegions(to, to + size);
    }
  }

  bool HasObject(DirectHandle<HeapObject> obj) {
    if (IsJSObject(*obj) && Cast<JSObject>(obj)->GetEmbedderFieldCount()) {
      // Embedder may store any pointers using embedder fields and implements
      // non trivial logic, e.g. create wrappers lazily and store pointer to
      // native object inside embedder field. We should consider all objects
      // with embedder fields as non temporary.
      return false;
    }
    Address addr = obj->address();
    return HasRegionContainingObject(addr, addr + obj->Size());
  }

  bool disabled = false;

 private:
  bool HasRegionContainingObject(Address start, Address end) {
    // Check if there is a region that contains (overlaps) this object's space.
    auto it = FindOverlappingRegion(start, end, false);
    // If there is, we expect the region to contain the entire object.
    DCHECK_IMPLIES(it != regions_.end(),
                   it->second <= start && end <= it->first);
    return it != regions_.end();
  }

  // This function returns any one of the overlapping regions (there might be
  // multiple). If {include_adjacent} is true, it will also consider regions
  // that have no overlap but are directly connected.
  std::map<Address, Address>::iterator FindOverlappingRegion(
      Address start, Address end, bool include_adjacent) {
    // Region A = [start, end) overlaps with an existing region [existing_start,
    // existing_end) iff (start <= existing_end) && (existing_start <= end).
    // Since we index {regions_} by end address, we can find a candidate that
    // satisfies the first condition using lower_bound.
    if (include_adjacent) {
      auto it = regions_.lower_bound(start);
      if (it == regions_.end()) return regions_.end();
      if (it->second <= end) return it;
    } else {
      auto it = regions_.upper_bound(start);
      if (it == regions_.end()) return regions_.end();
      if (it->second < end) return it;
    }
    return regions_.end();
  }

  void AddRegion(Address start, Address end) {
    DCHECK_LT(start, end);

    // Region [start, end) can be combined with an existing region if they
    // overlap.
    while (true) {
      auto it = FindOverlappingRegion(start, end, true);
      // If there is no such region, we don't need to merge anything.
      if (it == regions_.end()) break;

      // Otherwise, we found an overlapping region. We remove the old one and
      // add the new region recursively (to handle cases where the new region
      // overlaps multiple existing ones).
      start = std::min(start, it->second);
      end = std::max(end, it->first);
      regions_.erase(it);
    }

    // Add the new (possibly combined) region.
    regions_.emplace(end, start);
  }

  bool RemoveFromRegions(Address start, Address end) {
    // Check if we have anything that overlaps with [start, end).
    auto it = FindOverlappingRegion(start, end, false);
    if (it == regions_.end()) return false;

    // We need to update all overlapping regions.
    for (; it != regions_.end();
         it = FindOverlappingRegion(start, end, false)) {
      Address existing_start = it->second;
      Address existing_end = it->first;
      // If we remove the region [start, end) from an existing region
      // [existing_start, existing_end), there can be at most 2 regions left:
      regions_.erase(it);
      // The one before {start} is: [existing_start, start)
      if (existing_start < start) AddRegion(existing_start, start);
      // And the one after {end} is: [end, existing_end)
      if (end < existing_end) AddRegion(end, existing_end);
    }
    return true;
  }

  // Tracking addresses is not enough, because a single allocation may combine
  // multiple objects due to allocation folding. We track both start and end
  // (exclusive) address of regions. We index by end address for faster lookup.
  // Map: end address => start address
  std::map<Address, Address> regions_;
  base::Mutex mutex_;
};

Debug::Debug(Isolate* isolate)
    : is_active_(false),
      hook_on_function_call_(false),
      is_suppressed_(false),
      break_disabled_(false),
      break_points_active_(true),
      break_on_caught_exception_(false),
      break_on_uncaught_exception_(false),
      side_effect_check_failed_(false),
      debug_infos_(isolate),
      isolate_(isolate),
      isolate_id_(0) {
  ThreadInit();
}

Debug::~Debug() { DCHECK_NULL(debug_delegate_); }

BreakLocation BreakLocation::FromFrame(Handle<DebugInfo> debug_info,
                                       JavaScriptFrame* frame) {
  if (debug_info->CanBreakAtEntry()) {
    return BreakLocation(Debug::kBreakAtEntryPosition, DEBUG_BREAK_AT_ENTRY);
  }
  auto summary = FrameSummary::GetTop(frame).AsJavaScript();
  int offset = summary.code_offset();
  DirectHandle<AbstractCode> abstract_code = summary.abstract_code();
  BreakIterator it(debug_info);
  it.SkipTo(BreakIndexFromCodeOffset(debug_info, abstract_code, offset));
  return it.GetBreakLocation();
}

bool BreakLocation::IsPausedInJsFunctionEntry(JavaScriptFrame* frame) {
  auto summary = FrameSummary::GetTop(frame);
  return summary.code_offset() == kFunctionEntryBytecodeOffset;
}

MaybeDirectHandle<FixedArray> Debug::CheckBreakPointsForLocations(
    Handle<DebugInfo> debug_info, std::vector<BreakLocation>& break_locations,
    bool* has_break_points) {
  DirectHandle<FixedArray> break_points_hit =
      isolate_->factory()->NewFixedArray(
          debug_info->GetBreakPointCount(isolate_));
  int break_points_hit_count = 0;
  bool has_break_points_at_all = false;
  for (size_t i = 0; i < break_locations.size(); i++) {
    bool location_has_break_points;
    MaybeDirectHandle<FixedArray> check_result = CheckBreakPoints(
        debug_info, &break_locations[i], &location_has_break_points);
    has_break_points_at_all |= location_has_break_points;
    if (!check_result.is_null()) {
      DirectHandle<FixedArray> break_points_current_hit =
          check_result.ToHandleChecked();
      int num_objects = break_points_current_hit->length();
      for (int j = 0; j < num_objects; ++j) {
        break_points_hit->set(break_points_hit_count++,
                              break_points_current_hit->get(j));
      }
    }
  }
  *has_break_points = has_break_points_at_all;
  if (break_points_hit_count == 0) return {};

  break_points_hit->RightTrim(isolate_, break_points_hit_count);
  return break_points_hit;
}

void BreakLocation::AllAtCurrentStatement(
    Handle<DebugInfo> debug_info, JavaScriptFrame* frame,
    std::vector<BreakLocation>* result_out) {
  DCHECK(!debug_info->CanBreakAtEntry());
  auto summary = FrameSummary::GetTop(frame).AsJavaScript();
  int offset = summary.code_offset();
  DirectHandle<AbstractCode> abstract_code = summary.abstract_code();
  PtrComprCageBase cage_base = GetPtrComprCageBase(*debug_info);
  if (IsCode(*abstract_code, cage_base)) offset = offset - 1;
  int statement_position;
  {
    BreakIterator it(debug_info);
    it.SkipTo(BreakIndexFromCodeOffset(debug_info, abstract_code, offset));
    statement_position = it.statement_position();
  }
  for (BreakIterator it(debug_info); !it.Done(); it.Next()) {
    if (it.statement_position() == statement_position) {
      result_out->push_back(it.GetBreakLocation());
    }
  }
}

Tagged<JSGeneratorObject> BreakLocation::GetGeneratorObjectForSuspendedFrame(
    JavaScriptFrame* frame) const {
  DCHECK(IsSuspend());
  DCHECK_GE(generator_obj_reg_index_, 0);

  Tagged<Object> generator_obj =
      UnoptimizedJSFrame::cast(frame)->ReadInterpreterRegister(
          generator_obj_reg_index_);

  return Cast<JSGeneratorObject>(generator_obj);
}

int BreakLocation::BreakIndexFromCodeOffset(
    Handle<DebugInfo> debug_info, DirectHandle<AbstractCode> abstract_code,
    int offset) {
  // Run through all break points to locate the one closest to the address.
  int closest_break = 0;
  int distance = kMaxInt;
  DCHECK(kFunctionEntryBytecodeOffset <= offset &&
         offset < abstract_code->Size());
  for (BreakIterator it(debug_info); !it.Done(); it.Next()) {
    // Check if this break point is closer that what was previously found.
    if (it.code_offset() <= offset && offset - it.code_offset() < distance) {
      closest_break = it.break_index();
      distance = offset - it.code_offset();
      // Check whether we can't get any closer.
      if (distance == 0) break;
    }
  }
  return closest_break;
}

bool BreakLocation::HasBreakPoint(Isolate* isolate,
                                  Handle<DebugInfo> debug_info) const {
  // First check whether there is a break point with the same source position.
  if (!debug_info->HasBreakInfo() ||
      !debug_info->HasBreakPoint(isolate, position_)) {
    return false;
  }
  if (debug_info->CanBreakAtEntry()) {
    DCHECK_EQ(Debug::kBreakAtEntryPosition, position_);
    return debug_info->BreakAtEntry();
  } else {
    // Then check whether a break point at that source position would have
    // the same code offset. Otherwise it's just a break location that we can
    // step to, but not actually a location where we can put a break point.
    DCHECK(IsBytecodeArray(*abstract_code_, isolate));
    BreakIterator it(debug_info);
    it.SkipToPosition(position_);
    return it.code_offset() == code_offset_;
  }
}

debug::BreakLocationType BreakLocation::type() const {
  switch (type_) {
    case DEBUGGER_STATEMENT:
      return debug::kDebuggerStatementBreakLocation;
    case DEBUG_BREAK_SLOT_AT_CALL:
      return debug::kCallBreakLocation;
    case DEBUG_BREAK_SLOT_AT_RETURN:
      return debug::kReturnBreakLocation;

    // Externally, suspend breaks should look like normal breaks.
    case DEBUG_BREAK_SLOT_AT_SUSPEND:
    default:
      return debug::kCommonBreakLocation;
  }
}

BreakIterator::BreakIterator(Handle<DebugInfo> debug_info)
    : debug_info_(debug_info),
      break_index_(-1),
      source_position_iterator_(
          debug_info->DebugBytecodeArray(Isolate::Current())
              ->SourcePositionTable()) {
  position_ = debug_info->shared()->StartPosition();
  statement_position_ = position_;
  // There is at least one break location.
  DCHECK(!Done());
  Next();
}

int BreakIterator::BreakIndexFromPosition(int source_position) {
  for (; !Done(); Next()) {
    if (GetDebugBreakType() == DEBUG_BREAK_SLOT_AT_SUSPEND) continue;
    if (source_position <= position()) {
      int first_break = break_index();
      for (; !Done(); Next()) {
        if (GetDebugBreakType() == DEBUG_BREAK_SLOT_AT_SUSPEND) continue;
        if (source_position == position()) return break_index();
      }
      return first_break;
    }
  }
  return break_index();
}

void BreakIterator::Next() {
  DisallowGarbageCollection no_gc;
  DCHECK(!Done());
  bool first = break_index_ == -1;
  while (!Done()) {
    if (!first) source_position_iterator_.Advance();
    first = false;
    if (Done()) return;
    if (!source_position_iterator_.is_breakable()) continue;
    position_ = source_position_iterator_.source_position().ScriptOffset();
    if (source_position_iterator_.is_statement()) {
      statement_position_ = position_;
    }
    DCHECK_LE(0, position_);
    DCHECK_LE(0, statement_position_);

    DebugBreakType type = GetDebugBreakType();
    if (type != NOT_DEBUG_BREAK) break;
  }
  break_index_++;
}

DebugBreakType BreakIterator::GetDebugBreakType() {
  Tagged<BytecodeArray> bytecode_array =
      debug_info_->OriginalBytecodeArray(Isolate::Current());
  interpreter::Bytecode bytecode =
      interpreter::Bytecodes::FromByte(bytecode_array->get(code_offset()));

  // Make sure we read the actual bytecode, not a prefix scaling bytecode.
  if (interpreter::Bytecodes::IsPrefixScalingBytecode(bytecode)) {
    bytecode = interpreter::Bytecodes::FromByte(
        bytecode_array->get(code_offset() + 1));
  }

  if (bytecode == interpreter::Bytecode::kDebugger) {
    return DEBUGGER_STATEMENT;
  } else if (bytecode == interpreter::Bytecode::kReturn) {
    return DEBUG_BREAK_SLOT_AT_RETURN;
  } else if (bytecode == interpreter::Bytecode::kSuspendGenerator) {
    // SuspendGenerator should always only carry an expression position that
    // is used in stack trace construction, but should never be a breakable
    // position reported to the debugger front-end.
    DCHECK(!source_position_iterator_.is_statement());
    return DEBUG_BREAK_SLOT_AT_SUSPEND;
  } else if (interpreter::Bytecodes::IsCallOrConstruct(bytecode)) {
    return DEBUG_BREAK_SLOT_AT_CALL;
  } else if (source_position_iterator_.is_statement()) {
    return DEBUG_BREAK_SLOT;
  } else {
    return NOT_DEBUG_BREAK;
  }
}

void BreakIterator::SkipToPosition(int position) {
  BreakIterator it(debug_info_);
  SkipTo(it.BreakIndexFromPosition(position));
}

void BreakIterator::SetDebugBreak() {
  DCHECK(GetDebugBreakType() >= DEBUGGER_STATEMENT);
  Isolate* isolate = Isolate::Current();
  HandleScope scope(isolate);
  Handle<BytecodeArray> bytecode_array(debug_info_->DebugBytecodeArray(isolate),
                                       isolate);
  interpreter::BytecodeArrayIterator(bytecode_array, code_offset())
      .ApplyDebugBreak();
}

void BreakIterator::ClearDebugBreak() {
  DCHECK(GetDebugBreakType() >= DEBUGGER_STATEMENT);
  Isolate* isolate = Isolate::Current();
  Tagged<BytecodeArray> bytecode_array =
      debug_info_->DebugBytecodeArray(isolate);
  Tagged<BytecodeArray> original = debug_info_->OriginalBytecodeArray(isolate);
  bytecode_array->set(code_offset(), original->get(code_offset()));
}

BreakLocation BreakIterator::GetBreakLocation() {
  Isolate* isolate = Isolate::Current();
  Handle<AbstractCode> code(
      Cast<AbstractCode>(debug_info_->DebugBytecodeArray(isolate)), isolate);
  DebugBreakType type = GetDebugBreakType();
  int generator_object_reg_index = -1;
  int generator_suspend_id = -1;
  if (type == DEBUG_BREAK_SLOT_AT_SUSPEND) {
    // For suspend break, we'll need the generator object to be able to step
    // over the suspend as if it didn't return. We get the interpreter register
    // index that holds the generator object by reading it directly off the
    // bytecode array, and we'll read the actual generator object off the
    // interpreter stack frame in GetGeneratorObjectForSuspendedFrame.
    Tagged<BytecodeArray> bytecode_array =
        debug_info_->OriginalBytecodeArray(isolate);
    interpreter::BytecodeArrayIterator iterator(handle(bytecode_array, isolate),
                                                code_offset());

    DCHECK_EQ(iterator.current_bytecode(),
              interpreter::Bytecode::kSuspendGenerator);
    interpreter::Register generator_obj_reg = iterator.GetRegisterOperand(0);
    generator_object_reg_index = generator_obj_reg.index();

    // Also memorize the suspend ID, to be able to decide whether
    // we are paused on the implicit initial yield later.
    generator_suspend_id = iterator.GetUnsignedImmediateOperand(3);
  }
  return BreakLocation(code, type, code_offset(), position_,
                       generator_object_reg_index, generator_suspend_id);
}

// Threading support.
void Debug::ThreadInit() {
  thread_local_.break_frame_id_ = StackFrameId::NO_ID;
  thread_local_.last_step_action_ = StepNone;
  thread_local_.last_statement_position_ = kNoSourcePosition;
  thread_local_.last_bytecode_offset_ = kFunctionEntryBytecodeOffset;
  thread_local_.last_frame_count_ = -1;
  thread_local_.fast_forward_to_return_ = false;
  thread_local_.ignore_step_into_function_ = Smi::zero();
  thread_local_.target_frame_count_ = -1;
  thread_local_.return_value_ = Smi::zero();
  thread_local_.last_breakpoint_id_ = 0;
  clear_restart_frame();
  clear_suspended_generator();
  base::Relaxed_Store(&thread_local_.current_debug_scope_,
                      static_cast<base::AtomicWord>(0));
  thread_local_.break_on_next_function_call_ = false;
  thread_local_.scheduled_break_on_next_function_call_ = false;
  UpdateHookOnFunctionCall();
  thread_local_.muted_function_ = Smi::zero();
  thread_local_.muted_position_ = -1;
}

char* Debug::ArchiveDebug(char* storage) {
  MemCopy(storage, reinterpret_cast<char*>(&thread_local_),
          ArchiveSpacePerThread());
  return storage + ArchiveSpacePerThread();
}

char* Debug::RestoreDebug(char* storage) {
  MemCopy(reinterpret_cast<char*>(&thread_local_), storage,
          ArchiveSpacePerThread());

  // Enter the isolate.
  v8::Isolate::Scope isolate_scope(reinterpret_cast<v8::Isolate*>(isolate_));
  // Enter the debugger.
  DebugScope debug_scope(this);

  // Clear any one-shot breakpoints that may have been set by the other
  // thread, and reapply breakpoints for this thread.
  ClearOneShot();

  if (thread_local_.last_step_action_ != StepNone) {
    int current_frame_count = CurrentFrameCount();
    int target_frame_count = thread_local_.target_frame_count_;
    DCHECK(current_frame_count >= target_frame_count);
    DebuggableStackFrameIterator frames_it(isolate_);
    while (current_frame_count > target_frame_count) {
      current_frame_count -= frames_it.FrameFunctionCount();
      frames_it.Advance();
    }
    DCHECK(current_frame_count == target_frame_count);
    // Set frame to what it was at Step break
    thread_local_.break_frame_id_ = frames_it.frame()->id();

    // Reset the previous step action for this thread.
    PrepareStep(thread_local_.last_step_action_);
  }

  return storage + ArchiveSpacePerThread();
}

int Debug::ArchiveSpacePerThread() { return sizeof(ThreadLocal); }

void Debug::Iterate(RootVisitor* v) { Iterate(v, &thread_local_); }

char* Debug::Iterate(RootVisitor* v, char* thread_storage) {
  ThreadLocal* thread_local_data =
      reinterpret_cast<ThreadLocal*>(thread_storage);
  Iterate(v, thread_local_data);
  return thread_storage + ArchiveSpacePerThread();
}

void Debug::Iterate(RootVisitor* v, ThreadLocal* thread_local_data) {
  v->VisitRootPointer(Root::kDebug, nullptr,
                      FullObjectSlot(&thread_local_data->return_value_));
  v->VisitRootPointer(Root::kDebug, nullptr,
                      FullObjectSlot(&thread_local_data->suspended_generator_));
  v->VisitRootPointer(
      Root::kDebug, nullptr,
      FullObjectSlot(&thread_local_data->ignore_step_into_function_));
  v->VisitRootPointer(Root::kDebug, nullptr,
                      FullObjectSlot(&thread_local_data->muted_function_));
}

void DebugInfoCollection::Insert(Tagged<SharedFunctionInfo> sfi,
                                 Tagged<DebugInfo> debug_info) {
  DisallowGarbageCollection no_gc;
  base::MutexGuard mutex_guard(isolate_->shared_function_info_access());

  DCHECK_EQ(sfi, debug_info->shared());
  DCHECK(!Contains(sfi));
  HandleLocation location =
      isolate_->global_handles()->Create(debug_info).location();
  list_.push_back(location);
  map_.emplace(sfi->unique_id(), location);
  DCHECK(Contains(sfi));
  DCHECK_EQ(list_.size(), map_.size());
}

bool DebugInfoCollection::Contains(Tagged<SharedFunctionInfo> sfi) const {
  auto it = map_.find(sfi->unique_id());
  if (it == map_.end()) return false;
  DCHECK_EQ(Cast<DebugInfo>(Tagged<Object>(*it->second))->shared(), sfi);
  return true;
}

std::optional<Tagged<DebugInfo>> DebugInfoCollection::Find(
    Tagged<SharedFunctionInfo> sfi) const {
  auto it = map_.find(sfi->unique_id());
  if (it == map_.end()) return {};
  Tagged<DebugInfo> di = Cast<DebugInfo>(Tagged<Object>(*it->second));
  DCHECK_EQ(di->shared(), sfi);
  return di;
}

void DebugInfoCollection::DeleteSlow(Tagged<SharedFunctionInfo> sfi) {
  DebugInfoCollection::Iterator it(this);
  for (; it.HasNext(); it.Advance()) {
    Tagged<DebugInfo> debug_info = it.Next();
    if (debug_info->shared() != sfi) continue;
    it.DeleteNext();
    return;
  }
  UNREACHABLE();
}

Tagged<DebugInfo> DebugInfoCollection::EntryAsDebugInfo(size_t index) const {
  DCHECK_LT(index, list_.size());
  return Cast<DebugInfo>(Tagged<Object>(*list_[index]));
}

void DebugInfoCollection::DeleteIndex(size_t index) {
  base::MutexGuard mutex_guard(isolate_->shared_function_info_access());

  Tagged<DebugInfo> debug_info = EntryAsDebugInfo(index);
  Tagged<SharedFunctionInfo> sfi = debug_info->shared();
  DCHECK(Contains(sfi));

  auto it = map_.find(sfi->unique_id());
  HandleLocation location = it->second;
  DCHECK_EQ(location, list_[index]);
  map_.erase(it);

  list_[index] = list_.back();
  list_.pop_back();

  GlobalHandles::Destroy(location);
  DCHECK(!Contains(sfi));
  DCHECK_EQ(list_.size(), map_.size());
}

void Debug::Unload() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  ClearAllBreakPoints();
  ClearStepping();
  RemoveAllCoverageInfos();
  ClearAllDebuggerHints();
  debug_delegate_ = nullptr;
}

debug::DebugDelegate::ActionAfterInstrumentation
Debug::OnInstrumentationBreak() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (!debug_delegate_) {
    return debug::DebugDelegate::ActionAfterInstrumentation::
        kPauseIfBreakpointsHit;
  }
  DCHECK(in_debug_scope());
  HandleScope scope(isolate_);
  DisableBreak no_recursive_break(this);

  return debug_delegate_->BreakOnInstrumentation(
      v8::Utils::ToLocal(isolate_->native_context()), kInstrumentationId);
}

void Debug::Break(JavaScriptFrame* frame,
                  DirectHandle<JSFunction> break_target) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Just continue if breaks are disabled or debugger cannot be loaded.
  if (break_disabled()) return;

  // Enter the debugger.
  DebugScope debug_scope(this);
  DisableBreak no_recursive_break(this);

  // Return if we fail to retrieve debug info.
  Handle<SharedFunctionInfo> shared(break_target->shared(), isolate_);
  if (!EnsureBreakInfo(shared)) return;
  PrepareFunctionForDebugExecution(shared);

  Handle<DebugInfo> debug_info(TryGetDebugInfo(*shared).value(), isolate_);

  // Find the break location where execution has stopped.
  BreakLocation location = BreakLocation::FromFrame(debug_info, frame);
  const bool hitInstrumentationBreak =
      IsBreakOnInstrumentation(debug_info, location);
  bool shouldPauseAfterInstrumentation = false;
  if (hitInstrumentationBreak) {
    debug::DebugDelegate::ActionAfterInstrumentation action =
        OnInstrumentationBreak();
    switch (action) {
      case debug::DebugDelegate::ActionAfterInstrumentation::kPause:
        shouldPauseAfterInstrumentation = true;
        break;
      case debug::DebugDelegate::ActionAfterInstrumentation::
          kPauseIfBreakpointsHit:
        shouldPauseAfterInstrumentation = false;
        break;
      case debug::DebugDelegate::ActionAfterInstrumentation::kContinue:
        return;
    }
  }

  // Find actual break points, if any, and trigger debug break event.
  ClearMutedLocation();
  bool has_break_points;
  bool scheduled_break =
      scheduled_break_on_function_call() || shouldPauseAfterInstrumentation;
  MaybeHandle<FixedArray> break_points_hit =
      CheckBreakPoints(debug_info, &location, &has_break_points);
  if (!break_points_hit.is_null() || break_on_next_function_call() ||
      scheduled_break) {
    StepAction lastStepAction = last_step_action();
    debug::BreakReasons break_reasons;
    if (scheduled_break) {
      break_reasons.Add(debug::BreakReason::kScheduled);
    }
    // If it's a debugger statement, add the reason and then mute the location
    // so we don't stop a second time.
    bool is_debugger_statement = IsBreakOnDebuggerStatement(shared, location);
    if (is_debugger_statement) {
      break_reasons.Add(debug::BreakReason::kDebuggerStatement);
    }

    // Clear all current stepping setup.
    ClearStepping();
    // Notify the debug event listeners.
    OnDebugBreak(!break_points_hit.is_null()
                     ? break_points_hit.ToHandleChecked()
                     : isolate_->factory()->empty_fixed_array(),
                 lastStepAction, break_reasons);

    if (is_debugger_statement) {
      // Don't pause here a second time
      SetMutedLocation(shared, location);
    }
    return;
  }

  // Debug break at function entry, do not worry about stepping.
  if (location.IsDebugBreakAtEntry()) {
    DCHECK(debug_info->BreakAtEntry());
    return;
  }

  DCHECK_NOT_NULL(frame);

  // No break point. Check for stepping.
  StepAction step_action = last_step_action();
  int current_frame_count = CurrentFrameCount();
  int target_frame_count = thread_local_.target_frame_count_;
  int last_frame_count = thread_local_.last_frame_count_;

  // StepOut at not return position was requested and return break locations
  // were flooded with one shots.
  if (thread_local_.fast_forward_to_return_) {
    // We might hit an instrumentation breakpoint before running into a
    // return/suspend location.
    DCHECK(location.IsReturnOrSuspend() || hitInstrumentationBreak);
    // We have to ignore recursive calls to function.
    if (current_frame_count > target_frame_count) return;
    ClearStepping();
    PrepareStep(StepOut);
    return;
  }

  bool step_break = false;
  switch (step_action) {
    case StepNone:
      if (has_break_points) {
        SetMutedLocation(shared, location);
      }
      return;
    case StepOut:
      // StepOut should not break in a deeper frame than target frame.
      if (current_frame_count > target_frame_count) return;
      step_break = true;
      break;
    case StepOver:
      // StepOver should not break in a deeper frame than target frame.
      if (current_frame_count > target_frame_count) return;
      [[fallthrough]];
    case StepInto: {
      // StepInto and StepOver should enter "generator stepping" mode, except
      // for the implicit initial yield in generators, where it should simply
      // step out of the generator function.
      if (location.IsSuspend()) {
        DCHECK(!has_suspended_generator());
        ClearStepping();
        if (!IsGeneratorFunction(shared->kind()) ||
            location.generator_suspend_id() > 0) {
          thread_local_.suspended_generator_ =
              location.GetGeneratorObjectForSuspendedFrame(frame);
        } else {
          PrepareStep(StepOut);
        }
        return;
      }
      FrameSummary summary = FrameSummary::GetTop(frame);
      const bool frame_or_statement_changed =
          current_frame_count != last_frame_count ||
          thread_local_.last_statement_position_ !=
              summary.SourceStatementPosition();
      // If we stayed on the same frame and reached the same bytecode offset
      // since the last step, we are in a loop and should pause. Otherwise
      // we keep "stepping" through the loop without ever actually pausing.
      const bool potential_single_statement_loop =
          current_frame_count == last_frame_count &&
          thread_local_.last_bytecode_offset_ == summary.code_offset();
      step_break = step_break || location.IsReturn() ||
                   potential_single_statement_loop ||
                   frame_or_statement_changed;
      break;
    }
  }

  StepAction lastStepAction = last_step_action();
  // Clear all current stepping setup.
  ClearStepping();

  if (step_break) {
    // If it's a debugger statement, add the reason and then mute the location
    // so we don't stop a second time.
    debug::BreakReasons break_reasons;
    bool is_debugger_statement = IsBreakOnDebuggerStatement(shared, location);
    if (is_debugger_statement) {
      break_reasons.Add(debug::BreakReason::kDebuggerStatement);
    }
    // Notify the debug event listeners.
    OnDebugBreak(isolate_->factory()->empty_fixed_array(), lastStepAction,
                 break_reasons);

    if (is_debugger_statement) {
      // Don't pause here a second time
      SetMutedLocation(shared, location);
    }
  } else {
    // Re-prepare to continue.
    PrepareStep(step_action);
  }
}

bool Debug::IsBreakOnInstrumentation(Handle<DebugInfo> debug_info,
                                     const BreakLocation& location) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  bool has_break_points_to_check =
      break_points_active_ && location.HasBreakPoint(isolate_, debug_info);
  if (!has_break_points_to_check) return {};

  DirectHandle<Object> break_points =
      debug_info->GetBreakPoints(isolate_, location.position());
  DCHECK(!IsUndefined(*break_points, isolate_));
  if (!IsFixedArray(*break_points)) {
    const auto break_point = Cast<BreakPoint>(break_points);
    return break_point->id() == kInstrumentationId;
  }

  DirectHandle<FixedArray> array(Cast<FixedArray>(*break_points), isolate_);
  for (int i = 0; i < array->length(); ++i) {
    const auto break_point =
        Cast<BreakPoint>(direct_handle(array->get(i), isolate_));
    if (break_point->id() == kInstrumentationId) {
      return true;
    }
  }
  return false;
}

bool Debug::IsBreakOnDebuggerStatement(
    DirectHandle<SharedFunctionInfo> function, const BreakLocation& location) {
  if (!function->HasBytecodeArray()) {
    return false;
  }
  Tagged<BytecodeArray> original_bytecode =
      function->GetBytecodeArray(isolate_);
  interpreter::Bytecode bytecode = interpreter::Bytecodes::FromByte(
      original_bytecode->get(location.code_offset()));
  return bytecode == interpreter::Bytecode::kDebugger;
}

// Find break point objects for this location, if any, and evaluate them.
// Return an array of break point objects that evaluated true, or an empty
// handle if none evaluated true.
// has_break_points will be true, if there is any (non-instrumentation)
// breakpoint.
MaybeHandle<FixedArray> Debug::CheckBreakPoints(Handle<DebugInfo> debug_info,
                                                BreakLocation* location,
                                                bool* has_break_points) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  bool has_break_points_to_check =
      break_points_active_ && location->HasBreakPoint(isolate_, debug_info);
  if (!has_break_points_to_check) {
    *has_break_points = false;
    return {};
  }

  return Debug::GetHitBreakPoints(debug_info, location->position(),
                                  has_break_points);
}

bool Debug::IsMutedAtAnyBreakLocation(
    DirectHandle<SharedFunctionInfo> function,
    const std::vector<BreakLocation>& locations) {
  // A break location is considered muted if break locations on the current
  // statement have at least one break point, and all of these break points
  // evaluate to false. Aside from not triggering a debug break event at the
  // break location, we also do not trigger one for debugger statements, nor
  // an exception event on exception at this location.
  // This should have been computed at last break, and we should just
  // check that we are not at that location.

  if (IsSmi(thread_local_.muted_function_) ||
      *function != thread_local_.muted_function_) {
    return false;
  }

  for (const BreakLocation& location : locations) {
    if (location.position() == thread_local_.muted_position_) {
      return true;
    }
  }

  return false;
}

#if V8_ENABLE_WEBASSEMBLY
void Debug::SetMutedWasmLocation(DirectHandle<Script> script, int position) {
  thread_local_.muted_function_ = *script;
  thread_local_.muted_position_ = position;
}

bool Debug::IsMutedAtWasmLocation(Tagged<Script> script, int position) {
  return script == thread_local_.muted_function_ &&
         position == thread_local_.muted_position_;
}
#endif  // V8_ENABLE_WEBASSEMBLY

namespace {

// Convenience helper for easier std::optional translation.
bool ToHandle(Isolate* isolate, std::optional<Tagged<DebugInfo>> debug_info,
              Handle<DebugInfo>* out) {
  if (!debug_info.has_value()) return false;
  *out = handle(debug_info.value(), isolate);
  return true;
}

}  // namespace

// Check whether a single break point object is triggered.
bool Debug::CheckBreakPoint(DirectHandle<BreakPoint> break_point,
                            bool is_break_at_entry) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);

  // Instrumentation breakpoints are handled separately.
  if (break_point->id() == kInstrumentationId) {
    return false;
  }

  if (!break_point->condition()->length()) return true;
  DirectHandle<String> condition(break_point->condition(), isolate_);
  MaybeDirectHandle<Object> maybe_result;
  DirectHandle<Object> result;

  if (is_break_at_entry) {
    maybe_result = DebugEvaluate::WithTopmostArguments(isolate_, condition);
  } else {
    // Since we call CheckBreakpoint only for deoptimized frame on top of stack,
    // we can use 0 as index of inlined frame.
    const int inlined_jsframe_index = 0;
    const bool throw_on_side_effect = false;
    maybe_result =
        DebugEvaluate::Local(isolate_, break_frame_id(), inlined_jsframe_index,
                             condition, throw_on_side_effect);
  }

  DirectHandle<Object> maybe_exception;
  bool exception_thrown = true;
  if (maybe_result.ToHandle(&result)) {
    exception_thrown = false;
  } else if (isolate_->has_exception()) {
    maybe_exception = direct_handle(isolate_->exception(), isolate_);
    isolate_->clear_exception();
  }

  CHECK(in_debug_scope());
  DisableBreak no_recursive_break(this);

  {
    RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebuggerCallback);
    debug_delegate_->BreakpointConditionEvaluated(
        v8::Utils::ToLocal(isolate_->native_context()), break_point->id(),
        exception_thrown, v8::Utils::ToLocal(maybe_exception));
  }

  return !result.is_null() ? Object::BooleanValue(*result, isolate_) : false;
}

bool Debug::SetBreakpoint(Handle<SharedFunctionInfo> shared,
                          DirectHandle<BreakPoint> break_point,
                          int* source_position) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);

  // Make sure the function is compiled and has set up the debug info.
  if (!EnsureBreakInfo(shared)) return false;
  PrepareFunctionForDebugExecution(shared);

  Handle<DebugInfo> debug_info(TryGetDebugInfo(*shared).value(), isolate_);
  // Source positions starts with zero.
  DCHECK_LE(0, *source_position);

  // Find the break point and change it.
  *source_position = FindBreakablePosition(debug_info, *source_position);
  DebugInfo::SetBreakPoint(isolate_, debug_info, *source_position, break_point);
  // At least one active break point now.
  DCHECK_LT(0, debug_info->GetBreakPointCount(isolate_));

  ClearBreakPoints(debug_info);
  ApplyBreakPoints(debug_info);
  return true;
}

bool Debug::SetBreakPointForScript(Handle<Script> script,
                                   DirectHandle<String> condition,
                                   int* source_position, int* id) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  *id = ++thread_local_.last_breakpoint_id_;
  DirectHandle<BreakPoint> break_point =
      isolate_->factory()->NewBreakPoint(*id, condition);
#if V8_ENABLE_WEBASSEMBLY
  if (script->type() == Script::Type::kWasm) {
    RecordWasmScriptWithBreakpoints(script);
    return WasmScript::SetBreakPoint(script, source_position, break_point);
  }
#endif  //  V8_ENABLE_WEBASSEMBLY

  HandleScope scope(isolate_);

  // Obtain shared function info for the innermost function containing this
  // position.
  Handle<Object> result =
      FindInnermostContainingFunctionInfo(script, *source_position);
  if (IsUndefined(*result, isolate_)) return false;

  auto shared = Cast<SharedFunctionInfo>(result);
  if (!EnsureBreakInfo(shared)) return false;
  PrepareFunctionForDebugExecution(shared);

  // Find the nested shared function info that is closest to the position within
  // the containing function.
  shared = FindClosestSharedFunctionInfoFromPosition(*source_position, script,
                                                     shared);

  // Set the breakpoint in the function.
  return SetBreakpoint(shared, break_point, source_position);
}

int Debug::FindBreakablePosition(Handle<DebugInfo> debug_info,
                                 int source_position) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (debug_info->CanBreakAtEntry()) {
    return kBreakAtEntryPosition;
  } else {
    DCHECK(debug_info->HasInstrumentedBytecodeArray());
    BreakIterator it(debug_info);
    it.SkipToPosition(source_position);
    return it.position();
  }
}

void Debug::ApplyBreakPoints(Handle<DebugInfo> debug_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DisallowGarbageCollection no_gc;
  if (debug_info->CanBreakAtEntry()) {
    debug_info->SetBreakAtEntry();
  } else {
    if (!debug_info->HasInstrumentedBytecodeArray()) return;
    Tagged<FixedArray> break_points = debug_info->break_points();
    for (int i = 0; i < break_points->length(); i++) {
      if (IsUndefined(break_points->get(i), isolate_)) continue;
      Tagged<BreakPointInfo> info = Cast<BreakPointInfo>(break_points->get(i));
      if (info->GetBreakPointCount(isolate_) == 0) continue;
      DCHECK(debug_info->HasInstrumentedBytecodeArray());
      BreakIterator it(debug_info);
      it.SkipToPosition(info->source_position());
      it.SetDebugBreak();
    }
  }
  debug_info->SetDebugExecutionMode(DebugInfo::kBreakpoints);
}

void Debug::ClearBreakPoints(Handle<DebugInfo> debug_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (debug_info->CanBreakAtEntry()) {
    debug_info->ClearBreakAtEntry();
  } else {
    // If we attempt to clear breakpoints but none exist, simply return. This
    // can happen e.g. CoverageInfos exist but no breakpoints are set.
    if (!debug_info->HasInstrumentedBytecodeArray() ||
        !debug_info->HasBreakInfo()) {
      return;
    }

    DisallowGarbageCollection no_gc;
    for (BreakIterator it(debug_info); !it.Done(); it.Next()) {
      it.ClearDebugBreak();
    }
  }
}

void Debug::ClearBreakPoint(DirectHandle<BreakPoint> break_point) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);

  DebugInfoCollection::Iterator it(&debug_infos_);
  for (; it.HasNext(); it.Advance()) {
    Handle<DebugInfo> debug_info(it.Next(), isolate_);
    if (!debug_info->HasBreakInfo()) continue;

    DirectHandle<Object> result =
        DebugInfo::FindBreakPointInfo(isolate_, debug_info, break_point);
    if (IsUndefined(*result, isolate_)) continue;

    if (DebugInfo::ClearBreakPoint(isolate_, debug_info, break_point)) {
      ClearBreakPoints(debug_info);
      if (debug_info->GetBreakPointCount(isolate_) == 0) {
        debug_info->ClearBreakInfo(isolate_);
        if (debug_info->IsEmpty()) it.DeleteNext();
      } else {
        ApplyBreakPoints(debug_info);
      }
      return;
    }
  }
}

int Debug::GetFunctionDebuggingId(DirectHandle<JSFunction> function) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DirectHandle<SharedFunctionInfo> shared(function->shared(), isolate_);
  DirectHandle<DebugInfo> debug_info = GetOrCreateDebugInfo(shared);
  int id = debug_info->debugging_id();
  if (id == DebugInfo::kNoDebuggingId) {
    id = isolate_->heap()->NextDebuggingId();
    debug_info->set_debugging_id(id);
  }
  return id;
}

bool Debug::SetBreakpointForFunction(Handle<SharedFunctionInfo> shared,
                                     DirectHandle<String> condition, int* id,
                                     BreakPointKind kind) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (kind == kInstrumentation) {
    *id = kInstrumentationId;
  } else {
    *id = ++thread_local_.last_breakpoint_id_;
  }
  DirectHandle<BreakPoint> breakpoint =
      isolate_->factory()->NewBreakPoint(*id, condition);
  int source_position = 0;
#if V8_ENABLE_WEBASSEMBLY
  if (shared->HasWasmExportedFunctionData(isolate_)) {
    Tagged<WasmExportedFunctionData> function_data =
        shared->wasm_exported_function_data();
    int func_index = function_data->function_index();
    // TODO(42204563): Avoid crashing if the instance object is not available.
    CHECK(function_data->instance_data()->has_instance_object());
    Tagged<WasmModuleObject> module_obj =
        function_data->instance_data()->instance_object()->module_object();
    DirectHandle<Script> script(module_obj->script(), isolate_);
    return WasmScript::SetBreakPointOnFirstBreakableForFunction(
        script, func_index, breakpoint);
  }
#endif  // V8_ENABLE_WEBASSEMBLY
  return SetBreakpoint(shared, breakpoint, &source_position);
}

void Debug::RemoveBreakpoint(int id) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DirectHandle<BreakPoint> breakpoint = isolate_->factory()->NewBreakPoint(
      id, isolate_->factory()->empty_string());
  ClearBreakPoint(breakpoint);
}

#if V8_ENABLE_WEBASSEMBLY
void Debug::SetInstrumentationBreakpointForWasmScript(
    DirectHandle<Script> script, int* id) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(Script::Type::kWasm, script->type());
  *id = kInstrumentationId;

  DirectHandle<BreakPoint> break_point = isolate_->factory()->NewBreakPoint(
      *id, isolate_->factory()->empty_string());
  RecordWasmScriptWithBreakpoints(script);
  WasmScript::SetInstrumentationBreakpoint(script, break_point);
}

void Debug::RemoveBreakpointForWasmScript(DirectHandle<Script> script, int id) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (script->type() == Script::Type::kWasm) {
    WasmScript::ClearBreakPointById(script, id);
  }
}

void Debug::RecordWasmScriptWithBreakpoints(DirectHandle<Script> script) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (wasm_scripts_with_break_points_.is_null()) {
    DirectHandle<WeakArrayList> new_list =
        isolate_->factory()->NewWeakArrayList(4);
    wasm_scripts_with_break_points_ =
        isolate_->global_handles()->Create(*new_list);
  }
  {
    DisallowGarbageCollection no_gc;
    for (int idx = wasm_scripts_with_break_points_->length() - 1; idx >= 0;
         --idx) {
      Tagged<HeapObject> wasm_script;
      if (wasm_scripts_with_break_points_->Get(idx).GetHeapObject(
              &wasm_script) &&
          wasm_script == *script) {
        return;
      }
    }
  }
  DirectHandle<WeakArrayList> new_list =
      WeakArrayList::Append(isolate_, wasm_scripts_with_break_points_,
                            MaybeObjectDirectHandle{script});
  if (*new_list != *wasm_scripts_with_break_points_) {
    isolate_->global_handles()->Destroy(
        wasm_scripts_with_break_points_.location());
    wasm_scripts_with_break_points_ =
        isolate_->global_handles()->Create(*new_list);
  }
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Clear out all the debug break code.
void Debug::ClearAllBreakPoints() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  ClearAllDebugInfos([=, this](Handle<DebugInfo> info) {
    ClearBreakPoints(info);
    info->ClearBreakInfo(isolate_);
  });
#if V8_ENABLE_WEBASSEMBLY
  // Clear all wasm breakpoints.
  if (!wasm_scripts_with_break_points_.is_null()) {
    DisallowGarbageCollection no_gc;
    for (int idx = wasm_scripts_with_break_points_->length() - 1; idx >= 0;
         --idx) {
      Tagged<HeapObject> raw_wasm_script;
      if (wasm_scripts_with_break_points_->Get(idx).GetHeapObject(
              &raw_wasm_script)) {
        Tagged<Script> wasm_script = Cast<Script>(raw_wasm_script);
        WasmScript::ClearAllBreakpoints(wasm_script);
        wasm_script->wasm_native_module()->GetDebugInfo()->RemoveIsolate(
            isolate_);
      }
    }
    wasm_scripts_with_break_points_ = Handle<WeakArrayList>{};
  }
#endif  // V8_ENABLE_WEBASSEMBLY
}

void Debug::FloodWithOneShot(Handle<SharedFunctionInfo> shared,
                             bool returns_only) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (IsBlackboxed(shared)) return;
  // Make sure the function is compiled and has set up the debug info.
  if (!EnsureBreakInfo(shared)) return;
  PrepareFunctionForDebugExecution(shared);

  Handle<DebugInfo> debug_info(TryGetDebugInfo(*shared).value(), isolate_);
  // Flood the function with break points.
  DCHECK(debug_info->HasInstrumentedBytecodeArray());
  for (BreakIterator it(debug_info); !it.Done(); it.Next()) {
    if (returns_only && !it.GetBreakLocation().IsReturnOrSuspend()) continue;
    it.SetDebugBreak();
  }
}

void Debug::ChangeBreakOnException(ExceptionBreakType type, bool enable) {
  if (type == BreakUncaughtException) {
    break_on_uncaught_exception_ = enable;
  } else {
    break_on_caught_exception_ = enable;
  }
}

bool Debug::IsBreakOnException(ExceptionBreakType type) {
  if (type == BreakUncaughtException) {
    return break_on_uncaught_exception_;
  } else {
    return break_on_caught_exception_;
  }
}

MaybeHandle<FixedArray> Debug::GetHitBreakPoints(
    DirectHandle<DebugInfo> debug_info, int position, bool* has_break_points) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DirectHandle<Object> break_points =
      debug_info->GetBreakPoints(isolate_, position);
  bool is_break_at_entry = debug_info->BreakAtEntry();
  DCHECK(!IsUndefined(*break_points, isolate_));
  if (!IsFixedArray(*break_points)) {
    const auto break_point = Cast<BreakPoint>(break_points);
    *has_break_points = break_point->id() != kInstrumentationId;
    if (!CheckBreakPoint(break_point, is_break_at_entry)) {
      return {};
    }
    Handle<FixedArray> break_points_hit = isolate_->factory()->NewFixedArray(1);
    break_points_hit->set(0, *break_points);
    return break_points_hit;
  }

  DirectHandle<FixedArray> array(Cast<FixedArray>(*break_points), isolate_);
  int num_objects = array->length();
  Handle<FixedArray> break_points_hit =
      isolate_->factory()->NewFixedArray(num_objects);
  int break_points_hit_count = 0;
  *has_break_points = false;
  for (int i = 0; i < num_objects; ++i) {
    const auto break_point =
        Cast<BreakPoint>(direct_handle(array->get(i), isolate_));
    *has_break_points |= break_point->id() != kInstrumentationId;
    if (CheckBreakPoint(break_point, is_break_at_entry)) {
      break_points_hit->set(break_points_hit_count++, *break_point);
    }
  }
  if (break_points_hit_count == 0) return {};
  break_points_hit->RightTrim(isolate_, break_points_hit_count);
  return break_points_hit;
}

void Debug::SetBreakOnNextFunctionCall() {
  // This method forces V8 to break on next function call regardless current
  // last_step_action_. If any break happens between SetBreakOnNextFunctionCall
  // and ClearBreakOnNextFunctionCall, we will clear this flag and stepping. If
  // break does not happen, e.g. all called functions are blackboxed or no
  // function is called, then we will clear this flag and let stepping continue
  // its normal business.
  thread_local_.break_on_next_function_call_ = true;
  UpdateHookOnFunctionCall();
}

void Debug::ClearBreakOnNextFunctionCall() {
  thread_local_.break_on_next_function_call_ = false;
  UpdateHookOnFunctionCall();
}

void Debug::PrepareStepIn(DirectHandle<JSFunction> function) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  CHECK(last_step_action() >= StepInto || break_on_next_function_call() ||
        scheduled_break_on_function_call());
  if (ignore_events()) return;
  if (in_debug_scope()) return;
  if (break_disabled()) return;
  Handle<SharedFunctionInfo> shared(function->shared(), isolate_);
  if (IsBlackboxed(shared)) return;
  if (*function == thread_local_.ignore_step_into_function_) return;
  thread_local_.ignore_step_into_function_ = Smi::zero();
  FloodWithOneShot(shared);
}

void Debug::PrepareStepInSuspendedGenerator() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  CHECK(has_suspended_generator());
  if (ignore_events()) return;
  if (in_debug_scope()) return;
  if (break_disabled()) return;
  thread_local_.last_step_action_ = StepInto;
  UpdateHookOnFunctionCall();
  DirectHandle<JSFunction> function(
      Cast<JSGeneratorObject>(thread_local_.suspended_generator_)->function(),
      isolate_);
  FloodWithOneShot(handle(function->shared(), isolate_));
  clear_suspended_generator();
}

void Debug::PrepareStepOnThrow() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (last_step_action() == StepNone) return;
  if (ignore_events()) return;
  if (in_debug_scope()) return;
  if (break_disabled()) return;

  ClearOneShot();

  int current_frame_count = CurrentFrameCount();

  // Iterate through the JavaScript stack looking for handlers.
  JavaScriptStackFrameIterator it(isolate_);
  while (!it.done()) {
    JavaScriptFrame* frame = it.frame();
    if (frame->LookupExceptionHandlerInTable(nullptr, nullptr) > 0) break;
    std::vector<Tagged<SharedFunctionInfo>> infos;
    frame->GetFunctions(&infos);
    current_frame_count -= infos.size();
    it.Advance();
  }

  // No handler found. Nothing to instrument.
  if (it.done()) return;

  bool found_handler = false;
  // Iterate frames, including inlined frames. First, find the handler frame.
  // Then skip to the frame we want to break in, then instrument for stepping.
  for (; !it.done(); it.Advance()) {
    JavaScriptFrame* frame = JavaScriptFrame::cast(it.frame());
    if (last_step_action() == StepInto) {
      // Deoptimize frame to ensure calls are checked for step-in.
      Deoptimizer::DeoptimizeFunction(frame->function(),
                                      LazyDeoptimizeReason::kDebugger);
    }
    FrameSummaries summaries = frame->Summarize();
    for (size_t i = summaries.size(); i != 0; i--, current_frame_count--) {
      const FrameSummary& summary = summaries.frames[i - 1];
      if (!found_handler) {
        // We have yet to find the handler. If the frame inlines multiple
        // functions, we have to check each one for the handler.
        // If it only contains one function, we already found the handler.
        if (summaries.size() > 1) {
          DirectHandle<AbstractCode> code =
              summary.AsJavaScript().abstract_code();
          CHECK_EQ(CodeKind::INTERPRETED_FUNCTION, code->kind(isolate_));
          HandlerTable table(code->GetBytecodeArray());
          int code_offset = summary.code_offset();
          found_handler = table.LookupHandlerIndexForRange(code_offset) !=
                          HandlerTable::kNoHandlerFound;
        } else {
          found_handler = true;
        }
      }

      if (found_handler) {
        // We found the handler. If we are stepping next or out, we need to
        // iterate until we found the suitable target frame to break in.
        if ((last_step_action() == StepOver || last_step_action() == StepOut) &&
            current_frame_count > thread_local_.target_frame_count_) {
          continue;
        }
        Handle<SharedFunctionInfo> info(
            summary.AsJavaScript().function()->shared(), isolate_);
        if (IsBlackboxed(info)) continue;
        FloodWithOneShot(info);
        return;
      }
    }
  }
}

void Debug::PrepareStep(StepAction step_action) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);

  DCHECK(in_debug_scope());

  // Get the frame where the execution has stopped and skip the debug frame if
  // any. The debug frame will only be present if execution was stopped due to
  // hitting a break point. In other situations (e.g. unhandled exception) the
  // debug frame is not present.
  StackFrameId frame_id = break_frame_id();
  // If there is no JavaScript stack don't do anything.
  if (frame_id == StackFrameId::NO_ID) return;

  thread_local_.last_step_action_ = step_action;

  DebuggableStackFrameIterator frames_it(isolate_, frame_id);
  CommonFrame* frame = frames_it.frame();

  BreakLocation location = BreakLocation::Invalid();
  Handle<SharedFunctionInfo> shared;
  int current_frame_count = CurrentFrameCount();

  if (frame->is_javascript()) {
    JavaScriptFrame* js_frame = JavaScriptFrame::cast(frame);
    DCHECK(IsJSFunction(js_frame->function()));

    // Get the debug info (create it if it does not exist).
    auto summary = FrameSummary::GetTop(frame).AsJavaScript();
    DirectHandle<JSFunction> function(summary.function());
    shared = Handle<SharedFunctionInfo>(function->shared(), isolate_);
    if (!EnsureBreakInfo(shared)) return;
    PrepareFunctionForDebugExecution(shared);

    // PrepareFunctionForDebugExecution can invalidate Baseline frames
    js_frame = JavaScriptFrame::cast(frames_it.Reframe());

    Handle<DebugInfo> debug_info(TryGetDebugInfo(*shared).value(), isolate_);
    location = BreakLocation::FromFrame(debug_info, js_frame);

    // Any step at a return is a step-out, and a step-out at a suspend behaves
    // like a return.
    if (location.IsReturn() ||
        (location.IsSuspend() && step_action == StepOut)) {
      // On StepOut we'll ignore our further calls to current function in
      // PrepareStepIn callback.
      if (last_step_action() == StepOut) {
        thread_local_.ignore_step_into_function_ = *function;
      }
      step_action = StepOut;
      thread_local_.last_step_action_ = StepInto;
    }

    // We need to schedule DebugOnFunction call callback
    UpdateHookOnFunctionCall();

    // A step-next in blackboxed function is a step-out.
    if (step_action == StepOver && IsBlackboxed(shared)) step_action = StepOut;

    thread_local_.last_statement_position_ = summary.SourceStatementPosition();
    thread_local_.last_bytecode_offset_ = summary.code_offset();
    thread_local_.last_frame_count_ = current_frame_count;
    // No longer perform the current async step.
    clear_suspended_generator();
#if V8_ENABLE_WEBASSEMBLY
  } else if (frame->is_wasm() && step_action != StepOut) {
#if V8_ENABLE_DRUMBRAKE
    // TODO(paolosev@microsoft.com) - If we are running with the interpreter, we
    // cannot step.
    if (frame->is_wasm_interpreter_entry()) return;
#endif  // V8_ENABLE_DRUMBRAKE
    // Handle stepping in wasm.
    WasmFrame* wasm_frame = WasmFrame::cast(frame);
    auto* debug_info = wasm_frame->native_module()->GetDebugInfo();
    if (debug_info->PrepareStep(wasm_frame)) {
      UpdateHookOnFunctionCall();
      return;
    }
    // If the wasm code is not debuggable or will return after this step
    // (indicated by {PrepareStep} returning false), then step out of that frame
    // instead.
    step_action = StepOut;
    UpdateHookOnFunctionCall();
#endif  // V8_ENABLE_WEBASSEMBLY
  }

  switch (step_action) {
    case StepNone:
      UNREACHABLE();
    case StepOut: {
      // Clear last position info. For stepping out it does not matter.
      thread_local_.last_statement_position_ = kNoSourcePosition;
      thread_local_.last_bytecode_offset_ = kFunctionEntryBytecodeOffset;
      thread_local_.last_frame_count_ = -1;
      if (!shared.is_null()) {
        if (!location.IsReturnOrSuspend() && !IsBlackboxed(shared)) {
          // At not return position we flood return positions with one shots and
          // will repeat StepOut automatically at next break.
          thread_local_.target_frame_count_ = current_frame_count;
          thread_local_.fast_forward_to_return_ = true;
          FloodWithOneShot(shared, true);
          return;
        }
        if (IsAsyncFunction(shared->kind())) {
          // Stepping out of an async function whose implicit promise is awaited
          // by some other async function, should resume the latter. The return
          // value here is either a JSPromise or a JSGeneratorObject (for the
          // initial yield of async generators).
          DirectHandle<JSReceiver> return_value(
              Cast<JSReceiver>(thread_local_.return_value_), isolate_);
          DirectHandle<Object> awaited_by_holder = JSReceiver::GetDataProperty(
              isolate_, return_value,
              isolate_->factory()->promise_awaited_by_symbol());
          if (IsWeakFixedArray(*awaited_by_holder, isolate_)) {
            auto weak_fixed_array = Cast<WeakFixedArray>(awaited_by_holder);
            if (weak_fixed_array->length() == 1 &&
                weak_fixed_array->get(0).IsWeak()) {
              DirectHandle<HeapObject> awaited_by(
                  weak_fixed_array->get(0).GetHeapObjectAssumeWeak(isolate_),
                  isolate_);
              if (IsJSGeneratorObject(*awaited_by)) {
                DCHECK(!has_suspended_generator());
                thread_local_.suspended_generator_ = *awaited_by;
                ClearStepping();
                return;
              }
            }
          }
        }
      }
      // Skip the current frame, find the first frame we want to step out to
      // and deoptimize every frame along the way.
      bool in_current_frame = true;
      for (; !frames_it.done(); frames_it.Advance()) {
#if V8_ENABLE_WEBASSEMBLY
#if V8_ENABLE_DRUMBRAKE
        // TODO(paolosev@microsoft.com): Implement stepping out from JS to wasm
        // interpreter.
        if (frame->is_wasm_interpreter_entry()) continue;
#endif  // V8_ENABLE_DRUMBRAKE
        if (frames_it.frame()->is_wasm()) {
          if (in_current_frame) {
            in_current_frame = false;
            continue;
          }
          // Handle stepping out into Wasm.
          WasmFrame* wasm_frame = WasmFrame::cast(frames_it.frame());
          auto* debug_info = wasm_frame->native_module()->GetDebugInfo();
          if (debug_info->IsFrameBlackboxed(wasm_frame)) continue;
          debug_info->PrepareStepOutTo(wasm_frame);
          return;
        }
#endif  // V8_ENABLE_WEBASSEMBLY
        JavaScriptFrame* js_frame = JavaScriptFrame::cast(frames_it.frame());
        if (last_step_action() == StepInto) {
          // Deoptimize frame to ensure calls are checked for step-in.
          Deoptimizer::DeoptimizeFunction(js_frame->function(),
                                          LazyDeoptimizeReason::kDebugger);
        }
        HandleScope inner_scope(isolate_);
        std::vector<Handle<SharedFunctionInfo>> infos;
        js_frame->GetFunctions(&infos);
        for (; !infos.empty(); current_frame_count--) {
          Handle<SharedFunctionInfo> info = infos.back();
          infos.pop_back();
          if (in_current_frame) {
            // We want to step out, so skip the current frame.
            in_current_frame = false;
            continue;
          }
          if (IsBlackboxed(info)) continue;
          FloodWithOneShot(info);
          thread_local_.target_frame_count_ = current_frame_count;
          return;
        }
      }
      break;
    }
    case StepOver:
      thread_local_.target_frame_count_ = current_frame_count;
      [[fallthrough]];
    case StepInto:
      FloodWithOneShot(shared);
      break;
  }
}

// Simple function for returning the source positions for active break points.
// static
DirectHandle<Object> Debug::GetSourceBreakLocations(
    Isolate* isolate, DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate, RuntimeCallCounterId::kDebugger);
  if (!shared->HasBreakInfo(isolate)) {
    return isolate->factory()->undefined_value();
  }

  DirectHandle<DebugInfo> debug_info(
      isolate->debug()->TryGetDebugInfo(*shared).value(), isolate);
  if (debug_info->GetBreakPointCount(isolate) == 0) {
    return isolate->factory()->undefined_value();
  }
  DirectHandle<FixedArray> locations = isolate->factory()->NewFixedArray(
      debug_info->GetBreakPointCount(isolate));
  int count = 0;
  for (int i = 0; i < debug_info->break_points()->length(); ++i) {
    if (!IsUndefined(debug_info->break_points()->get(i), isolate)) {
      Tagged<BreakPointInfo> break_point_info =
          Cast<BreakPointInfo>(debug_info->break_points()->get(i));
      int break_points = break_point_info->GetBreakPointCount(isolate);
      if (break_points == 0) continue;
      for (int j = 0; j < break_points; ++j) {
        locations->set(count++,
                       Smi::FromInt(break_point_info->source_position()));
      }
    }
  }
  return locations;
}

void Debug::ClearStepping() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Clear the various stepping setup.
  ClearOneShot();
  ClearMutedLocation();

  thread_local_.last_step_action_ = StepNone;
  thread_local_.last_statement_position_ = kNoSourcePosition;
  thread_local_.last_bytecode_offset_ = kFunctionEntryBytecodeOffset;
  thread_local_.ignore_step_into_function_ = Smi::zero();
  thread_local_.fast_forward_to_return_ = false;
  thread_local_.last_frame_count_ = -1;
  thread_local_.target_frame_count_ = -1;
  thread_local_.break_on_next_function_call_ = false;
  thread_local_.scheduled_break_on_next_function_call_ = false;
  clear_restart_frame();
  UpdateHookOnFunctionCall();
}

// Clears all the one-shot break points that are currently set. Normally this
// function is called each time a break point is hit as one shot break points
// are used to support stepping.
void Debug::ClearOneShot() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // The current implementation just runs through all the breakpoints. When the
  // last break point for a function is removed that function is automatically
  // removed from the list.
  HandleScope scope(isolate_);
  DebugInfoCollection::Iterator it(&debug_infos_);
  for (; it.HasNext(); it.Advance()) {
    Handle<DebugInfo> debug_info(it.Next(), isolate_);
    ClearBreakPoints(debug_info);
    ApplyBreakPoints(debug_info);
  }
}

void Debug::ClearMutedLocation() {
  thread_local_.muted_function_ = Smi::zero();
  thread_local_.muted_position_ = -1;
}

void Debug::SetMutedLocation(DirectHandle<SharedFunctionInfo> function,
                             const BreakLocation& location) {
  thread_local_.muted_function_ = *function;
  thread_local_.muted_position_ = location.position();
}

namespace {
class DiscardBaselineCodeVisitor : public ThreadVisitor {
 public:
  explicit DiscardBaselineCodeVisitor(Tagged<SharedFunctionInfo> shared)
      : shared_(shared) {}
  DiscardBaselineCodeVisitor() : shared_(SharedFunctionInfo()) {}

  void VisitThread(Isolate* isolate, ThreadLocalTop* top) override {
    DisallowGarbageCollection diallow_gc;
    bool deopt_all = shared_ == SharedFunctionInfo();
    for (JavaScriptStackFrameIterator it(isolate, top); !it.done();
         it.Advance()) {
      if (!deopt_all && it.frame()->function()->shared() != shared_) continue;
      if (it.frame()->type() != StackFrame::BASELINE &&
          it.frame()->type() != StackFrame::INTERPRETED) {
        continue;
      }

      Tagged<Code> code = it.frame()->LookupCode();
      // We need to check CodeKind rather than StackFrame type here since
      // previous iterations might already patched this baseline code,
      // but we need to update remaining baseline stack frames as well.
      if (code->kind() == CodeKind::BASELINE) {
        UnoptimizedJSFrame* frame = UnoptimizedJSFrame::cast(it.frame());
        if (v8_flags.trace_baseline) {
          PrintF("[Sparkplug] discarding on-stack ");
          ShortPrint(*code);
          PrintF("\n");
        }
        int bytecode_offset = code->GetBytecodeOffsetForBaselinePC(
            frame->pc(), frame->GetBytecodeArray());
        Address* pc_addr = frame->pc_address();
        Address advance;
        if (bytecode_offset == kFunctionEntryBytecodeOffset) {
          advance = BUILTIN_CODE(isolate, BaselineOutOfLinePrologueDeopt)
                        ->instruction_start();
        } else {
          advance = BUILTIN_CODE(isolate, InterpreterEnterAtNextBytecode)
                        ->instruction_start();
        }
        if (v8_flags.cet_compatible) {
          Deoptimizer::PatchToJump(*pc_addr, advance);
          frame->LookupCode()->SetMarkedForDeoptimization(
              isolate, LazyDeoptimizeReason::kDebugger);
        } else {
          PointerAuthentication::ReplacePC(pc_addr, advance, kSystemPointerSize,
                                           it.frame()->iteration_depth());
        }
        InterpretedFrame::cast(it.Reframe())
            ->PatchBytecodeOffset(bytecode_offset);
      }
    }
  }

 private:
  Tagged<SharedFunctionInfo> shared_;
};
}  // namespace

void Debug::DiscardBaselineCode(Tagged<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK(shared->HasBaselineCode());
  if (v8_flags.trace_baseline) {
    PrintF("[Sparkplug] discarding baseline code for ");
    ShortPrint(*shared);
    PrintF("\n");
  }
  // Whether a function has baseline code when this runs (e.g. when a
  // breakpoint is set) can differ between recording and replaying, and the
  // heap walk below enters a safepoint, which reads the clock. Like the GC,
  // the walk runs with events disallowed.
  replayio::AutoDisallowEvents disallow("Debug::DiscardBaselineCode");
  DiscardBaselineCodeVisitor visitor(shared);
  visitor.VisitThread(isolate_, isolate_->thread_local_top());
  isolate_->thread_manager()->IterateArchivedThreads(&visitor);
  // TODO(v8:11429): Avoid this heap walk somehow.
  HeapObjectIterator iterator(isolate_->heap());
  auto trampoline = BUILTIN_CODE(isolate_, InterpreterEntryTrampoline);
  shared->FlushBaselineCode();
  for (Tagged<HeapObject> obj = iterator.Next(); !obj.is_null();
       obj = iterator.Next()) {
    if (IsJSFunction(obj)) {
      Tagged<JSFunction> fun = Cast<JSFunction>(obj);
      if (fun->shared() == shared && fun->ActiveTierIsBaseline(isolate_)) {
        fun->UpdateCode(isolate_, *trampoline);
      }
    }
  }
}

void Debug::DiscardAllBaselineCode() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (v8_flags.trace_baseline) {
    PrintF("[Sparkplug] discarding all baseline code\n");
  }
  DiscardBaselineCodeVisitor visitor;
  visitor.VisitThread(isolate_, isolate_->thread_local_top());
  HeapObjectIterator iterator(isolate_->heap());
  auto trampoline = BUILTIN_CODE(isolate_, InterpreterEntryTrampoline);
  isolate_->thread_manager()->IterateArchivedThreads(&visitor);
  for (Tagged<HeapObject> obj = iterator.Next(); !obj.is_null();
       obj = iterator.Next()) {
    if (IsJSFunction(obj)) {
      Tagged<JSFunction> fun = Cast<JSFunction>(obj);
      if (fun->ActiveTierIsBaseline(isolate_)) {
        fun->UpdateCode(isolate_, *trampoline);
      }
    } else if (IsSharedFunctionInfo(obj)) {
      Tagged<SharedFunctionInfo> shared = Cast<SharedFunctionInfo>(obj);
      if (shared->HasBaselineCode()) {
        shared->FlushBaselineCode();
      }
    }
  }
}

void Debug::DeoptimizeFunction(DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);

  if (shared->HasBaselineCode()) {
    DiscardBaselineCode(*shared);
  }
  Deoptimizer::DeoptimizeAllOptimizedCodeWithFunction(isolate_, shared);
}

void Debug::PrepareFunctionForDebugExecution(
    DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // To prepare bytecode for debugging, we already need to have the debug
  // info (containing the debug copy) upfront, but since we do not recompile,
  // preparing for break points cannot fail.
  DCHECK(shared->is_compiled());
  DirectHandle<DebugInfo> debug_info(TryGetDebugInfo(*shared).value(),
                                     isolate_);
  if (debug_info->flags(kRelaxedLoad) & DebugInfo::kPreparedForDebugExecution) {
    return;
  }

  // Have to discard baseline code before installing debug bytecode, since the
  // bytecode array field on the baseline code object is immutable.
  if (debug_info->CanBreakAtEntry()) {
    // Deopt everything in case the function is inlined anywhere.
    Deoptimizer::DeoptimizeAll(isolate_);
    DiscardAllBaselineCode();
  } else {
    DeoptimizeFunction(shared);
  }

  if (shared->HasBytecodeArray()) {
    DCHECK(!shared->HasBaselineCode());
    SharedFunctionInfo::InstallDebugBytecode(shared, isolate_);
  }

  if (debug_info->CanBreakAtEntry()) {
    InstallDebugBreakTrampoline();
  } else {
    // Update PCs on the stack to point to recompiled code.
    RedirectActiveFunctions redirect_visitor(
        isolate_, *shared, RedirectActiveFunctions::Mode::kUseDebugBytecode);
    redirect_visitor.VisitThread(isolate_, isolate_->thread_local_top());
    isolate_->thread_manager()->IterateArchivedThreads(&redirect_visitor);
  }

  debug_info->set_flags(
      debug_info->flags(kRelaxedLoad) | DebugInfo::kPreparedForDebugExecution,
      kRelaxedStore);
}

namespace {

bool IsJSFunctionAndNeedsTrampoline(Isolate* isolate,
                                    Tagged<Object> maybe_function) {
  if (!IsJSFunction(maybe_function)) return false;
  std::optional<Tagged<DebugInfo>> debug_info =
      isolate->debug()->TryGetDebugInfo(
          Cast<JSFunction>(maybe_function)->shared());
  return debug_info.has_value() && debug_info.value()->CanBreakAtEntry();
}

}  // namespace

void Debug::InstallDebugBreakTrampoline() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Check the list of debug infos whether the debug break trampoline needs to
  // be installed. If that's the case, iterate the heap for functions to rewire
  // to the trampoline.
  // If there is a breakpoint at function entry, we need to install trampoline.
  bool needs_to_use_trampoline = false;
  // If there we break at entry to an api callback, we need to clear ICs.
  bool needs_to_clear_ic = false;

  DebugInfoCollection::Iterator it(&debug_infos_);
  for (; it.HasNext(); it.Advance()) {
    Tagged<DebugInfo> debug_info = it.Next();
    if (debug_info->CanBreakAtEntry()) {
      needs_to_use_trampoline = true;
      if (debug_info->shared()->IsApiFunction()) {
        needs_to_clear_ic = true;
        break;
      }
    }
  }

  if (!needs_to_use_trampoline) return;

  HandleScope scope(isolate_);
  DirectHandle<Code> trampoline = BUILTIN_CODE(isolate_, DebugBreakTrampoline);
  std::vector<Handle<JSFunction>> needs_compile;
  using AccessorPairWithContext =
      std::pair<Handle<AccessorPair>, Handle<NativeContext>>;
  std::vector<AccessorPairWithContext> needs_instantiate;
  {
    // Deduplicate {needs_instantiate} by recording all collected AccessorPairs.
    std::set<Tagged<AccessorPair>> recorded;
    HeapObjectIterator iterator(isolate_->heap());
    DisallowGarbageCollection no_gc;
    for (Tagged<HeapObject> obj = iterator.Next(); !obj.is_null();
         obj = iterator.Next()) {
      if (needs_to_clear_ic && IsFeedbackVector(obj)) {
        Cast<FeedbackVector>(obj)->ClearSlots(isolate_);
        continue;
      } else if (IsJSFunctionAndNeedsTrampoline(isolate_, obj)) {
        Tagged<JSFunction> fun = Cast<JSFunction>(obj);
        if (!fun->is_compiled(isolate_)) {
          needs_compile.push_back(handle(fun, isolate_));
        } else {
          fun->UpdateCode(isolate_, *trampoline);
        }
      } else if (IsJSObject(obj)) {
        Tagged<JSObject> object = Cast<JSObject>(obj);
        Tagged<DescriptorArray> descriptors =
            object->map()->instance_descriptors(kAcquireLoad);

        for (InternalIndex i : object->map()->IterateOwnDescriptors()) {
          if (descriptors->GetDetails(i).kind() == PropertyKind::kAccessor) {
            Tagged<Object> value = descriptors->GetStrongValue(i);
            if (!IsAccessorPair(value)) continue;

            Tagged<AccessorPair> accessor_pair = Cast<AccessorPair>(value);
            if (!IsFunctionTemplateInfo(accessor_pair->getter()) &&
                !IsFunctionTemplateInfo(accessor_pair->setter())) {
              continue;
            }
            if (recorded.find(accessor_pair) != recorded.end()) continue;

            needs_instantiate.emplace_back(
                handle(accessor_pair, isolate_),
                handle(object->GetCreationContext().value(), isolate_));
            recorded.insert(accessor_pair);
          }
        }
      }
    }
  }

  // Forcibly instantiate all lazy accessor pairs to make sure that they
  // properly hit the debug break trampoline.
  for (AccessorPairWithContext tuple : needs_instantiate) {
    DirectHandle<AccessorPair> accessor_pair = tuple.first;
    DirectHandle<NativeContext> native_context = tuple.second;
    DirectHandle<Object> getter = AccessorPair::GetComponent(
        isolate_, native_context, accessor_pair, ACCESSOR_GETTER);
    if (IsJSFunctionAndNeedsTrampoline(isolate_, *getter)) {
      Cast<JSFunction>(getter)->UpdateCode(isolate_, *trampoline);
    }

    DirectHandle<Object> setter = AccessorPair::GetComponent(
        isolate_, native_context, accessor_pair, ACCESSOR_SETTER);
    if (IsJSFunctionAndNeedsTrampoline(isolate_, *setter)) {
      Cast<JSFunction>(setter)->UpdateCode(isolate_, *trampoline);
    }
  }

  // By overwriting the function code with DebugBreakTrampoline, which tailcalls
  // to shared code, we bypass CompileLazy. Perform CompileLazy here instead.
  for (DirectHandle<JSFunction> fun : needs_compile) {
    IsCompiledScope is_compiled_scope;
    Compiler::Compile(isolate_, fun, Compiler::CLEAR_EXCEPTION,
                      &is_compiled_scope);
    DCHECK(is_compiled_scope.is_compiled());
    fun->UpdateCode(isolate_, *trampoline);
  }
}

namespace {
void FindBreakablePositions(Handle<DebugInfo> debug_info, int start_position,
                            int end_position,
                            std::vector<BreakLocation>* locations) {
  DCHECK(debug_info->HasInstrumentedBytecodeArray());
  BreakIterator it(debug_info);
  while (!it.Done()) {
    if (it.GetDebugBreakType() != DEBUG_BREAK_SLOT_AT_SUSPEND &&
        it.position() >= start_position && it.position() < end_position) {
      locations->push_back(it.GetBreakLocation());
    }
    it.Next();
  }
}

bool CompileTopLevel(Isolate* isolate, Handle<Script> script,
                     MaybeHandle<SharedFunctionInfo>* result = nullptr) {
  if (script->compilation_type() == Script::CompilationType::kEval ||
      script->is_wrapped()) {
    return false;
  }
  UnoptimizedCompileState compile_state;
  ReusableUnoptimizedCompileState reusable_state(isolate);
  UnoptimizedCompileFlags flags =
      UnoptimizedCompileFlags::ForScriptCompile(isolate, *script);
  flags.set_is_reparse(true);
  ParseInfo parse_info(isolate, flags, &compile_state, &reusable_state);
  IsCompiledScope is_compiled_scope;
  const MaybeHandle<SharedFunctionInfo> maybe_result =
      Compiler::CompileToplevel(&parse_info, script, isolate,
                                &is_compiled_scope);
  if (maybe_result.is_null()) {
    if (isolate->has_exception()) {
      isolate->clear_exception();
    }
    return false;
  }
  if (result) *result = maybe_result;
  return true;
}
}  // namespace

bool Debug::GetPossibleBreakpoints(Handle<Script> script, int start_position,
                                   int end_position, bool restrict_to_function,
                                   std::vector<BreakLocation>* locations) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (restrict_to_function) {
    Handle<Object> result =
        FindInnermostContainingFunctionInfo(script, start_position);
    if (IsUndefined(*result, isolate_)) return false;

    // Make sure the function has set up the debug info.
    Handle<SharedFunctionInfo> shared = Cast<SharedFunctionInfo>(result);
    if (!EnsureBreakInfo(shared)) return false;
    PrepareFunctionForDebugExecution(shared);

    Handle<DebugInfo> debug_info(TryGetDebugInfo(*shared).value(), isolate_);
    FindBreakablePositions(debug_info, start_position, end_position, locations);
    return true;
  }

  HandleScope scope(isolate_);
  std::vector<Handle<SharedFunctionInfo>> candidates;
  if (!FindSharedFunctionInfosIntersectingRange(script, start_position,
                                                end_position, &candidates)) {
    return false;
  }
  for (const auto& candidate : candidates) {
    CHECK(candidate->HasBreakInfo(isolate_));
    Handle<DebugInfo> debug_info(TryGetDebugInfo(*candidate).value(), isolate_);
    FindBreakablePositions(debug_info, start_position, end_position, locations);
  }
  return true;
}

class SharedFunctionInfoFinder {
 public:
  explicit SharedFunctionInfoFinder(int target_position)
      : current_start_position_(kNoSourcePosition),
        target_position_(target_position) {}

  void NewCandidate(Tagged<SharedFunctionInfo> shared,
                    Tagged<JSFunction> closure = JSFunction()) {
    if (!shared->IsSubjectToDebugging()) return;
    int start_position = shared->function_token_position();
    if (start_position == kNoSourcePosition) {
      start_position = shared->StartPosition();
    }

    if (start_position > target_position_) return;
    if (target_position_ >= shared->EndPosition()) {
      // The SharedFunctionInfo::EndPosition() is generally exclusive, but there
      // are assumptions in various places in the debugger that for script level
      // (toplevel function) there's an end position that is technically outside
      // the script. It might be worth revisiting the overall design here at
      // some point in the future.
      if (!shared->is_toplevel() || target_position_ > shared->EndPosition()) {
        return;
      }
    }

    if (!current_candidate_.is_null()) {
      if (current_start_position_ == start_position &&
          shared->EndPosition() == current_candidate_->EndPosition()) {
        // If we already have a matching closure, do not throw it away.
        if (!current_candidate_closure_.is_null() && closure.is_null()) return;
        // If a top-level function contains only one function
        // declaration the source for the top-level and the function
        // is the same. In that case prefer the non top-level function.
        if (!current_candidate_->is_toplevel() && shared->is_toplevel()) return;
      } else if (start_position < current_start_position_ ||
                 current_candidate_->EndPosition() < shared->EndPosition()) {
        return;
      }
    }

    current_start_position_ = start_position;
    current_candidate_ = shared;
    current_candidate_closure_ = closure;
  }

  Tagged<SharedFunctionInfo> Result() { return current_candidate_; }

  Tagged<JSFunction> ResultClosure() { return current_candidate_closure_; }

 private:
  Tagged<SharedFunctionInfo> current_candidate_;
  Tagged<JSFunction> current_candidate_closure_;
  int current_start_position_;
  int target_position_;
  DISALLOW_GARBAGE_COLLECTION(no_gc_)
};

namespace {
Tagged<SharedFunctionInfo> FindSharedFunctionInfoCandidate(
    int position, DirectHandle<Script> script, Isolate* isolate) {
  SharedFunctionInfoFinder finder(position);
  SharedFunctionInfo::ScriptIterator iterator(isolate, *script);
  for (Tagged<SharedFunctionInfo> info = iterator.Next(); !info.is_null();
       info = iterator.Next()) {
    finder.NewCandidate(info);
  }
  return finder.Result();
}
}  // namespace

Handle<SharedFunctionInfo> Debug::FindClosestSharedFunctionInfoFromPosition(
    int position, Handle<Script> script,
    Handle<SharedFunctionInfo> outer_shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  Handle<DebugInfo> outer_debug_info(TryGetDebugInfo(*outer_shared).value(),
                                     isolate_);
  CHECK(outer_debug_info->HasBreakInfo());
  int closest_position = FindBreakablePosition(outer_debug_info, position);
  Handle<SharedFunctionInfo> closest_candidate = outer_shared;
  if (closest_position == position) return outer_shared;

  const int start_position = outer_shared->StartPosition();
  const int end_position = outer_shared->EndPosition();
  if (start_position == end_position) return outer_shared;

  if (closest_position == 0) closest_position = end_position;
  std::vector<Handle<SharedFunctionInfo>> candidates;
  // Find all shared function infos of functions that are intersecting from
  // the requested position until the end of the enclosing function.
  if (!FindSharedFunctionInfosIntersectingRange(
          script, position, closest_position, &candidates)) {
    return outer_shared;
  }

  for (auto candidate : candidates) {
    Handle<DebugInfo> debug_info(TryGetDebugInfo(*candidate).value(), isolate_);
    CHECK(debug_info->HasBreakInfo());
    const int candidate_position = FindBreakablePosition(debug_info, position);
    if (candidate_position >= position &&
        candidate_position < closest_position) {
      closest_position = candidate_position;
      closest_candidate = candidate;
    }
    if (closest_position == position) break;
  }
  return closest_candidate;
}

bool Debug::FindSharedFunctionInfosIntersectingRange(
    Handle<Script> script, int start_position, int end_position,
    std::vector<Handle<SharedFunctionInfo>>* intersecting_shared) {
  bool candidateSubsumesRange = false;
  bool triedTopLevelCompile = false;

  while (true) {
    std::vector<Handle<SharedFunctionInfo>> candidates;
    std::vector<IsCompiledScope> compiled_scopes;
    {
      DisallowGarbageCollection no_gc;
      SharedFunctionInfo::ScriptIterator iterator(isolate_, *script);
      for (Tagged<SharedFunctionInfo> info = iterator.Next(); !info.is_null();
           info = iterator.Next()) {
        if (info->EndPosition() < start_position ||
            info->StartPosition() >= end_position) {
          continue;
        }
        candidateSubsumesRange |= info->StartPosition() <= start_position &&
                                  info->EndPosition() >= end_position;
        if (!info->IsSubjectToDebugging()) continue;
        if (!info->is_compiled() && !info->allows_lazy_compilation()) continue;
        candidates.push_back(i::handle(info, isolate_));
      }
    }

    if (!triedTopLevelCompile && !candidateSubsumesRange &&
        script->infos()->length() > 0) {
      MaybeDirectHandle<SharedFunctionInfo> shared =
          GetTopLevelWithRecompile(script, &triedTopLevelCompile);
      if (shared.is_null()) return false;
      if (triedTopLevelCompile) continue;
    }

    bool was_compiled = false;
    for (const auto& candidate : candidates) {
      IsCompiledScope is_compiled_scope(candidate->is_compiled_scope(isolate_));
      if (!is_compiled_scope.is_compiled()) {
        // InstructionStream that cannot be compiled lazily are internal and not
        // debuggable.
        DCHECK(candidate->allows_lazy_compilation());
        if (!Compiler::Compile(isolate_, candidate, Compiler::CLEAR_EXCEPTION,
                               &is_compiled_scope)) {
          return false;
        } else {
          was_compiled = true;
        }
      }
      DCHECK(is_compiled_scope.is_compiled());
      compiled_scopes.push_back(is_compiled_scope);
      if (!EnsureBreakInfo(candidate)) return false;
      PrepareFunctionForDebugExecution(candidate);
    }
    if (was_compiled) continue;
    *intersecting_shared = std::move(candidates);
    return true;
  }
  UNREACHABLE();
}

MaybeDirectHandle<SharedFunctionInfo> Debug::GetTopLevelWithRecompile(
    Handle<Script> script, bool* did_compile) {
  DCHECK_LE(kFunctionLiteralIdTopLevel, script->infos()->length());
  Tagged<MaybeObject> maybeToplevel =
      script->infos()->get(kFunctionLiteralIdTopLevel);
  Tagged<HeapObject> heap_object;
  const bool topLevelInfoExists =
      maybeToplevel.GetHeapObject(&heap_object) && !IsUndefined(heap_object);
  if (topLevelInfoExists) {
    if (did_compile) *did_compile = false;
    return direct_handle(Cast<SharedFunctionInfo>(heap_object), isolate_);
  }

  MaybeHandle<SharedFunctionInfo> shared;
  CompileTopLevel(isolate_, script, &shared);
  if (did_compile) *did_compile = true;
  return shared;
}

// We need to find a SFI for a literal that may not yet have been compiled yet,
// and there may not be a JSFunction referencing it. Find the SFI closest to
// the given position, compile it to reveal possible inner SFIs and repeat.
// While we are at this, also ensure code with debug break slots so that we do
// not have to compile a SFI without JSFunction, which is paifu for those that
// cannot be compiled without context (need to find outer compilable SFI etc.)
Handle<Object> Debug::FindInnermostContainingFunctionInfo(Handle<Script> script,
                                                          int position) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  for (int iteration = 0;; iteration++) {
    // Go through all shared function infos associated with this script to
    // find the innermost function containing this position.
    // If there is no shared function info for this script at all, there is
    // no point in looking for it by walking the heap.

    Tagged<SharedFunctionInfo> shared;
    IsCompiledScope is_compiled_scope;
    {
      shared = FindSharedFunctionInfoCandidate(position, script, isolate_);
      if (shared.is_null()) {
        if (iteration > 0) break;
        // It might be that the shared function info is not available as the
        // top level functions are removed due to the GC. Try to recompile
        // the top level functions.
        const bool success = CompileTopLevel(isolate_, script);
        if (!success) break;
        continue;
      }
      // We found it if it's already compiled.
      is_compiled_scope = shared->is_compiled_scope(isolate_);
      if (is_compiled_scope.is_compiled()) {
        Handle<SharedFunctionInfo> shared_handle(shared, isolate_);
        // If the iteration count is larger than 1, we had to compile the outer
        // function in order to create this shared function info. So there can
        // be no JSFunction referencing it. We can anticipate creating a debug
        // info while bypassing PrepareFunctionForDebugExecution.
        if (iteration > 1) {
          CreateBreakInfo(shared_handle);
        }
        return shared_handle;
      }
    }
    // If not, compile to reveal inner functions.
    HandleScope scope(isolate_);
    // InstructionStream that cannot be compiled lazily are internal and not
    // debuggable.
    DCHECK(shared->allows_lazy_compilation());
    if (!Compiler::Compile(isolate_, handle(shared, isolate_),
                           Compiler::CLEAR_EXCEPTION, &is_compiled_scope)) {
      break;
    }
  }
  return isolate_->factory()->undefined_value();
}

// Ensures the debug information is present for shared.
bool Debug::EnsureBreakInfo(Handle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Return if we already have the break info for shared.
  if (shared->HasBreakInfo(isolate_)) {
    DCHECK(shared->is_compiled());
    return true;
  }
  if (!shared->IsSubjectToDebugging() && !CanBreakAtEntry(shared)) {
    return false;
  }
  IsCompiledScope is_compiled_scope = shared->is_compiled_scope(isolate_);
  if (!is_compiled_scope.is_compiled() &&
      !Compiler::Compile(isolate_, shared, Compiler::CLEAR_EXCEPTION,
                         &is_compiled_scope, CreateSourcePositions::kYes)) {
    return false;
  }
  CreateBreakInfo(shared);
  return true;
}

void Debug::CreateBreakInfo(DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);
  DirectHandle<DebugInfo> debug_info = GetOrCreateDebugInfo(shared);

  // Initialize with break information.

  DCHECK(!debug_info->HasBreakInfo());

  Factory* factory = isolate_->factory();
  DirectHandle<FixedArray> break_points(
      factory->NewFixedArray(DebugInfo::kEstimatedNofBreakPointsInFunction));

  int flags = debug_info->flags(kRelaxedLoad);
  flags |= DebugInfo::kHasBreakInfo;
  if (CanBreakAtEntry(shared)) flags |= DebugInfo::kCanBreakAtEntry;
  debug_info->set_flags(flags, kRelaxedStore);
  debug_info->set_break_points(*break_points);

  SharedFunctionInfo::EnsureSourcePositionsAvailable(isolate_, shared);
}

Handle<DebugInfo> Debug::GetOrCreateDebugInfo(
    DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);

  if (std::optional<Tagged<DebugInfo>> di = debug_infos_.Find(*shared)) {
    return handle(di.value(), isolate_);
  }

  Handle<DebugInfo> debug_info = isolate_->factory()->NewDebugInfo(shared);
  debug_infos_.Insert(*shared, *debug_info);
  return debug_info;
}

void Debug::InstallCoverageInfo(DirectHandle<SharedFunctionInfo> shared,
                                DirectHandle<CoverageInfo> coverage_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK(!coverage_info.is_null());

  DirectHandle<DebugInfo> debug_info = GetOrCreateDebugInfo(shared);

  DCHECK(!debug_info->HasCoverageInfo());

  debug_info->set_flags(
      debug_info->flags(kRelaxedLoad) | DebugInfo::kHasCoverageInfo,
      kRelaxedStore);
  debug_info->set_coverage_info(*coverage_info);
}

void Debug::RemoveAllCoverageInfos() {
  ClearAllDebugInfos([=, this](DirectHandle<DebugInfo> info) {
    info->ClearCoverageInfo(isolate_);
  });
}

void Debug::ClearAllDebuggerHints() {
  ClearAllDebugInfos(
      [=](DirectHandle<DebugInfo> info) { info->set_debugger_hints(0); });
}

void Debug::ClearAllDebugInfos(const DebugInfoClearFunction& clear_function) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);

  HandleScope scope(isolate_);
  DebugInfoCollection::Iterator it(&debug_infos_);
  for (; it.HasNext(); it.Advance()) {
    Handle<DebugInfo> debug_info(it.Next(), isolate_);
    clear_function(debug_info);
    if (debug_info->IsEmpty()) it.DeleteNext();
  }
}

void Debug::RemoveBreakInfoAndMaybeFree(DirectHandle<DebugInfo> debug_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  debug_info->ClearBreakInfo(isolate_);
  if (debug_info->IsEmpty()) {
    debug_infos_.DeleteSlow(debug_info->shared());
  }
}

bool Debug::IsBreakAtReturn(JavaScriptFrame* frame) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);

  // Get the executing function in which the debug break occurred.
  DirectHandle<SharedFunctionInfo> shared(frame->function()->shared(),
                                          isolate_);

  // With no debug info there are no break points, so we can't be at a return.
  Handle<DebugInfo> debug_info;
  if (!ToHandle(isolate_, TryGetDebugInfo(*shared), &debug_info) ||
      !debug_info->HasBreakInfo()) {
    return false;
  }

  DCHECK(!frame->is_optimized());
  BreakLocation location = BreakLocation::FromFrame(debug_info, frame);
  return location.IsReturn();
}

DirectHandle<FixedArray> Debug::GetLoadedScripts() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  isolate_->heap()->CollectAllGarbage(GCFlag::kNoFlags,
                                      GarbageCollectionReason::kDebugger);
  Factory* factory = isolate_->factory();
  if (!IsWeakArrayList(*factory->script_list())) {
    return factory->empty_fixed_array();
  }
  auto array = Cast<WeakArrayList>(factory->script_list());
  Handle<FixedArray> results = factory->NewFixedArray(array->length());
  int length = 0;
  {
    Script::Iterator iterator(isolate_);
    for (Tagged<Script> script = iterator.Next(); !script.is_null();
         script = iterator.Next()) {
      if (script->HasValidSource()) results->set(length++, script);
    }
  }
  return FixedArray::RightTrimOrEmpty(isolate_, results, length);
}

std::optional<Tagged<DebugInfo>> Debug::TryGetDebugInfo(
    Tagged<SharedFunctionInfo> sfi) {
  return debug_infos_.Find(sfi);
}

bool Debug::HasDebugInfo(Tagged<SharedFunctionInfo> sfi) {
  return TryGetDebugInfo(sfi).has_value();
}

bool Debug::HasCoverageInfo(Tagged<SharedFunctionInfo> sfi) {
  if (std::optional<Tagged<DebugInfo>> debug_info = TryGetDebugInfo(sfi)) {
    return debug_info.value()->HasCoverageInfo();
  }
  return false;
}

bool Debug::HasBreakInfo(Tagged<SharedFunctionInfo> sfi) {
  if (std::optional<Tagged<DebugInfo>> debug_info = TryGetDebugInfo(sfi)) {
    return debug_info.value()->HasBreakInfo();
  }
  return false;
}

bool Debug::BreakAtEntry(Tagged<SharedFunctionInfo> sfi) {
  if (std::optional<Tagged<DebugInfo>> debug_info = TryGetDebugInfo(sfi)) {
    return debug_info.value()->BreakAtEntry();
  }
  return false;
}

std::optional<Tagged<Object>> Debug::OnThrow(DirectHandle<Object> exception) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (in_debug_scope() || ignore_events()) return {};
  // Temporarily clear any exception to allow evaluating
  // JavaScript from the debug event handler.
  HandleScope scope(isolate_);
  {
    std::optional<Isolate::ExceptionScope> exception_scope;
    if (isolate_->has_exception()) exception_scope.emplace(isolate_);
    Isolate::CatchType catch_type = isolate_->PredictExceptionCatcher();
    OnException(exception, MaybeDirectHandle<JSPromise>(),
                catch_type == Isolate::CAUGHT_BY_ASYNC_AWAIT ||
                        catch_type == Isolate::CAUGHT_BY_PROMISE
                    ? v8::debug::kPromiseRejection
                    : v8::debug::kException);
  }
  PrepareStepOnThrow();
  // If the OnException handler requested termination, then indicated this to
  // our caller Isolate::Throw so it can deal with it immediately instead of
  // throwing the original exception.
  if (isolate_->stack_guard()->CheckTerminateExecution()) {
    isolate_->stack_guard()->ClearTerminateExecution();
    return isolate_->TerminateExecution();
  }
  return {};
}

void Debug::OnPromiseReject(DirectHandle<Object> promise,
                            DirectHandle<Object> value) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (in_debug_scope() || ignore_events()) return;
  MaybeDirectHandle<JSPromise> maybe_promise;
  if (IsJSPromise(*promise)) {
    DirectHandle<JSPromise> js_promise = Cast<JSPromise>(promise);
    if (js_promise->is_silent()) {
      return;
    }
    maybe_promise = js_promise;
  }
  OnException(value, maybe_promise, v8::debug::kPromiseRejection);
}

bool Debug::IsFrameBlackboxed(JavaScriptFrame* frame) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);
  std::vector<Handle<SharedFunctionInfo>> infos;
  frame->GetFunctions(&infos);
  for (const auto& info : infos) {
    if (!IsBlackboxed(info)) return false;
  }
  return true;
}

void Debug::OnException(DirectHandle<Object> exception,
                        MaybeDirectHandle<JSPromise> promise,
                        v8::debug::ExceptionType exception_type) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Do not trigger exception event on stack overflow. We cannot perform
  // anything useful for debugging in that situation.
  StackLimitCheck stack_limit_check(isolate_);
  if (stack_limit_check.JsHasOverflowed()) return;

  // Return if the event has nowhere to go.
  if (!debug_delegate_) return;

  // Return if we are not interested in exception events.
  if (!break_on_caught_exception_ && !break_on_uncaught_exception_) return;

  HandleScope scope(isolate_);

  bool all_frames_ignored = true;
  bool is_debuggable = false;
  bool uncaught = !isolate_->WalkCallStackAndPromiseTree(
      promise, [this, &all_frames_ignored,
                &is_debuggable](Isolate::PromiseHandler handler) {
        if (!handler.async) {
          is_debuggable = true;
        } else if (!is_debuggable) {
          // Don't bother checking ignore listing if there are no debuggable
          // frames on the callstack
          return;
        }
        all_frames_ignored =
            all_frames_ignored &&
            IsBlackboxed(direct_handle(handler.function_info, isolate_));
      });

  if (all_frames_ignored || !is_debuggable) {
    return;
  }

  if (!uncaught) {
    if (!break_on_caught_exception_) {
      return;
    }
  } else {
    if (!break_on_uncaught_exception_) {
      return;
    }
  }

  {
    StackFrameIterator it(isolate_);
    for (; !it.done(); it.Advance()) {
      if (it.frame()->is_javascript()) {
        JavaScriptFrame* frame = JavaScriptFrame::cast(it.frame());
        FrameSummary summary = FrameSummary::GetTop(frame);
        DirectHandle<SharedFunctionInfo> shared{
            summary.AsJavaScript().function()->shared(), isolate_};
        if (shared->IsSubjectToDebugging()) {
          Handle<DebugInfo> debug_info;
          std::vector<BreakLocation> break_locations;
          if (ToHandle(isolate_, TryGetDebugInfo(*shared), &debug_info) &&
              debug_info->HasBreakInfo()) {
            // Enter the debugger.
            DebugScope debug_scope(this);
            BreakLocation::AllAtCurrentStatement(debug_info, frame,
                                                 &break_locations);
          }
          if (IsMutedAtAnyBreakLocation(shared, break_locations)) {
            return;
          }
          break;  // Stop at first debuggable function
        }
#if V8_ENABLE_WEBASSEMBLY
      } else if (it.frame()->is_wasm()) {
        const WasmFrame* frame = WasmFrame::cast(it.frame());
        if (IsMutedAtWasmLocation(frame->script(), frame->position())) {
          return;
        }
        // Wasm is always subject to debugging
        break;
#endif  // V8_ENABLE_WEBASSEMBLY
      }
    }

    if (it.done()) return;  // Do not trigger an event with an empty stack.
  }

  DebugScope debug_scope(this);
  DisableBreak no_recursive_break(this);

  {
    DirectHandle<Object> promise_object;
    if (!promise.ToHandle(&promise_object)) {
      promise_object = isolate_->factory()->undefined_value();
    }
    RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebuggerCallback);
    debug_delegate_->ExceptionThrown(
        v8::Utils::ToLocal(isolate_->native_context()),
        v8::Utils::ToLocal(exception), v8::Utils::ToLocal(promise_object),
        uncaught, exception_type);
  }
}

void Debug::OnDebugBreak(DirectHandle<FixedArray> break_points_hit,
                         StepAction lastStepAction,
                         v8::debug::BreakReasons break_reasons) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK(!break_points_hit.is_null());
  // The caller provided for DebugScope.
  AssertDebugContext();
  // Bail out if there is no listener for this event
  if (ignore_events()) return;

#ifdef DEBUG
  PrintBreakLocation();
#endif  // DEBUG

  if (!debug_delegate_) return;
  DCHECK(in_debug_scope());
  HandleScope scope(isolate_);
  DisableBreak no_recursive_break(this);

  if ((lastStepAction == StepAction::StepOver ||
       lastStepAction == StepAction::StepInto) &&
      ShouldBeSkipped()) {
    PrepareStep(lastStepAction);
    return;
  }

  std::vector<int> inspector_break_points_hit;
  // This array contains breakpoints installed using JS debug API.
  for (int i = 0; i < break_points_hit->length(); ++i) {
    Tagged<BreakPoint> break_point = Cast<BreakPoint>(break_points_hit->get(i));
    inspector_break_points_hit.push_back(break_point->id());
  }
  {
    RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebuggerCallback);
    if (lastStepAction != StepAction::StepNone)
      break_reasons.Add(debug::BreakReason::kStep);
    debug_delegate_->BreakProgramRequested(
        v8::Utils::ToLocal(isolate_->native_context()),
        inspector_break_points_hit, break_reasons);
  }
}

namespace {
debug::Location GetDebugLocation(DirectHandle<Script> script,
                                 int source_position) {
  Script::PositionInfo info;
  Script::GetPositionInfo(script, source_position, &info);
  // V8 provides ScriptCompiler::CompileFunction method which takes
  // expression and compile it as anonymous function like (function() ..
  // expression ..). To produce correct locations for stmts inside of this
  // expression V8 compile this function with negative offset. Instead of stmt
  // position blackboxing use function start position which is negative in
  // described case.
  return debug::Location(std::max(info.line, 0), std::max(info.column, 0));
}
}  // namespace

bool Debug::IsFunctionBlackboxed(DirectHandle<Script> script, const int start,
                                 const int end) {
  debug::Location start_location = GetDebugLocation(script, start);
  debug::Location end_location = GetDebugLocation(script, end);
  return debug_delegate_->IsFunctionBlackboxed(
      ToApiHandle<debug::Script>(script), start_location, end_location);
}

bool Debug::IsBlackboxed(DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  if (!debug_delegate_) return !shared->IsSubjectToDebugging();
  DirectHandle<DebugInfo> debug_info = GetOrCreateDebugInfo(shared);
  if (!debug_info->computed_debug_is_blackboxed()) {
    bool is_blackboxed =
        !shared->IsSubjectToDebugging() || !IsScript(shared->script());
    if (!is_blackboxed) {
      SuppressDebug while_processing(this);
      HandleScope handle_scope(isolate_);
      PostponeInterruptsScope no_interrupts(isolate_);
      DisableBreak no_recursive_break(this);
      DCHECK(IsScript(shared->script()));
      DirectHandle<Script> script(Cast<Script>(shared->script()), isolate_);
      DCHECK(script->IsUserJavaScript());
      {
        RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebuggerCallback);
        is_blackboxed = this->IsFunctionBlackboxed(
            script, shared->StartPosition(), shared->EndPosition());
      }
    }
    debug_info->set_debug_is_blackboxed(is_blackboxed);
    debug_info->set_computed_debug_is_blackboxed(true);
  }
  return debug_info->debug_is_blackboxed();
}

bool Debug::ShouldBeSkipped() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  SuppressDebug while_processing(this);
  PostponeInterruptsScope no_interrupts(isolate_);
  DisableBreak no_recursive_break(this);

  DebuggableStackFrameIterator iterator(isolate_);
  FrameSummary summary = iterator.GetTopValidFrame();
  DirectHandle<Object> script_obj = summary.script();
  if (!IsScript(*script_obj)) return false;

  DirectHandle<Script> script = Cast<Script>(script_obj);
  summary.EnsureSourcePositionsAvailable();
  int source_position = summary.SourcePosition();
  Script::PositionInfo info;
  Script::GetPositionInfo(script, source_position, &info);
  {
    RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebuggerCallback);
    return debug_delegate_->ShouldBeSkipped(ToApiHandle<debug::Script>(script),
                                            info.line, info.column);
  }
}

bool Debug::AllFramesOnStackAreBlackboxed() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);

  HandleScope scope(isolate_);
  for (StackFrameIterator it(isolate_, isolate_->thread_local_top());
       !it.done(); it.Advance()) {
    StackFrame* frame = it.frame();
    if (frame->is_javascript() &&
        !IsFrameBlackboxed(JavaScriptFrame::cast(frame))) {
      return false;
    }
  }
  return true;
}

bool Debug::CanBreakAtEntry(DirectHandle<SharedFunctionInfo> shared) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Allow break at entry for builtin functions.
  if (shared->native() || shared->IsApiFunction()) {
    // Functions that are subject to debugging can have regular breakpoints.
    DCHECK(!shared->IsSubjectToDebugging());
    return true;
  }
  return false;
}

bool Debug::SetScriptSource(Handle<Script> script, Handle<String> source,
                            bool preview, bool allow_top_frame_live_editing,
                            debug::LiveEditResult* result) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DebugScope debug_scope(this);

  if (v8_flags.inspector_live_edit) {
    running_live_edit_ = true;
    LiveEdit::PatchScript(isolate_, script, source, preview,
                          allow_top_frame_live_editing, result);
    running_live_edit_ = false;
  } else {
    result->status = debug::LiveEditResult::FEATURE_DISABLED;
  }

  return result->status == debug::LiveEditResult::OK;
}

void Debug::OnCompileError(DirectHandle<Script> script) {
  ProcessCompileEvent(true, script);
}

void Debug::OnAfterCompile(DirectHandle<Script> script) {
  ProcessCompileEvent(false, script);
}

static void RecordReplayRegisterScript(DirectHandle<Script> script);

void Debug::DoProcessCompileEvent(bool has_compile_error,
                                  DirectHandle<Script> script) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Ignore temporary scripts.
  if (script->id() == Script::kTemporaryScriptId) return;
  // TODO(kozyatinskiy): teach devtools to work with liveedit scripts better
  // first and then remove this fast return.
  if (running_live_edit_) return;
  // Attach the correct debug id to the script. The debug id is used by the
  // inspector to filter scripts by native context.
  script->set_context_data(isolate_->native_context()->debug_context_id());
  if (ignore_events()) return;
  if (!script->IsSubjectToDebugging()) return;
  if (!debug_delegate_) return;
  SuppressDebug while_processing(this);
  DebugScope debug_scope(this);
  HandleScope scope(isolate_);
  DisableBreak no_recursive_break(this);
  AllowJavascriptExecution allow_script(isolate_);
  {
    RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebuggerCallback);
    debug_delegate_->ScriptCompiled(ToApiHandle<debug::Script>(script),
                                    running_live_edit_, has_compile_error);
  }
}

void Debug::ProcessCompileEvent(bool has_compile_error,
                                DirectHandle<Script> script) {
  Debug::DoProcessCompileEvent(has_compile_error, script);
  if (!has_compile_error && recordreplay::IsRecordingOrReplaying() && IsMainThread()) {
    RecordReplayRegisterScript(script);
  }
}

int Debug::CurrentFrameCount() {
  DebuggableStackFrameIterator it(isolate_);
  if (break_frame_id() != StackFrameId::NO_ID) {
    // Skip to break frame.
    DCHECK(in_debug_scope());
    while (!it.done() && it.frame()->id() != break_frame_id()) it.Advance();
  }
  int counter = 0;
  for (; !it.done(); it.Advance()) {
    counter += it.FrameFunctionCount();
  }
  return counter;
}

void Debug::SetDebugDelegate(debug::DebugDelegate* delegate) {
  debug_delegate_ = delegate;
  UpdateState();
}

void Debug::UpdateState() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  bool is_active = debug_delegate_ != nullptr;
  if (is_active == is_active_) return;
  if (is_active) {
    // Note that the debug context could have already been loaded to
    // bootstrap test cases.
    isolate_->compilation_cache()->DisableScriptAndEval();
    isolate_->CollectSourcePositionsForAllBytecodeArrays();
    is_active = true;
  } else {
    isolate_->compilation_cache()->EnableScriptAndEval();
    Unload();
  }
  is_active_ = is_active;
  isolate_->PromiseHookStateUpdated();
}

void Debug::UpdateHookOnFunctionCall() {
  static_assert(LastStepAction == StepInto);
  hook_on_function_call_ =
      thread_local_.last_step_action_ == StepInto ||
      isolate_->debug_execution_mode() == DebugInfo::kSideEffects ||
      thread_local_.break_on_next_function_call_;
}

void Debug::HandleDebugBreak(IgnoreBreakMode ignore_break_mode,
                             v8::debug::BreakReasons break_reasons) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Ignore debug break during bootstrapping.
  if (isolate_->bootstrapper()->IsActive()) return;
  // Just continue if breaks are disabled.
  if (break_disabled()) return;
  // Ignore debug break if debugger is not active.
  if (!is_active()) return;

  StackLimitCheck check(isolate_);
  if (check.HasOverflowed()) return;

  HandleScope scope(isolate_);
  MaybeHandle<FixedArray> break_points;
  {
    DebuggableStackFrameIterator it(isolate_);
    // We can get here when the early steps of processing microtasks find
    // a pending interrupt request for an OOM callback; in that case there
    // is no debuggable frame on the stack.
    JavaScriptFrame* frame = !it.done() && it.frame()->is_javascript()
                                 ? JavaScriptFrame::cast(it.frame())
                                 : nullptr;
    if (frame && IsJSFunction(frame->function())) {
      DirectHandle<JSFunction> function(frame->function(), isolate_);
      DirectHandle<SharedFunctionInfo> shared(function->shared(), isolate_);

      // kScheduled breaks are triggered by the stack check. While we could
      // pause here, the JSFunction didn't have time yet to create and push
      // it's context. Instead, we step into the function and pause at the
      // first official breakable position.
      // This behavior mirrors "BreakOnNextFunctionCall".
      if (break_reasons.contains(v8::debug::BreakReason::kScheduled) &&
          BreakLocation::IsPausedInJsFunctionEntry(frame)) {
        thread_local_.scheduled_break_on_next_function_call_ = true;
        PrepareStepIn(function);
        return;
      }

      // Don't stop in builtin and blackboxed functions.
      bool ignore_break = ignore_break_mode == kIgnoreIfTopFrameBlackboxed
                              ? IsBlackboxed(shared)
                              : AllFramesOnStackAreBlackboxed();
      if (ignore_break) return;
      Handle<DebugInfo> debug_info;
      if (ToHandle(isolate_, TryGetDebugInfo(*shared), &debug_info) &&
          debug_info->HasBreakInfo()) {
        // Enter the debugger.
        DebugScope debug_scope(this);

        std::vector<BreakLocation> break_locations;
        BreakLocation::AllAtCurrentStatement(debug_info, frame,
                                             &break_locations);

        if (IsMutedAtAnyBreakLocation(shared, break_locations)) {
          // If we get to this point, a break was triggered because e.g. of
          // a debugger statement, an assert, .. . However, we do not stop
          // if this position "is muted", which happens if a conditional
          // breakpoint at this point evaluated to false.
          return;
        }
      }
    }
  }

  StepAction lastStepAction = last_step_action();

  // Clear stepping to avoid duplicate breaks.
  ClearStepping();

  DebugScope debug_scope(this);
  OnDebugBreak(break_points.is_null() ? isolate_->factory()->empty_fixed_array()
                                      : break_points.ToHandleChecked(),
               lastStepAction, break_reasons);
}

#ifdef DEBUG
void Debug::PrintBreakLocation() {
  if (!v8_flags.print_break_location) return;
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  HandleScope scope(isolate_);
  DebuggableStackFrameIterator iterator(isolate_);
  if (iterator.done()) return;
  CommonFrame* frame = iterator.frame();
  FrameSummaries summaries = frame->Summarize();
  int inlined_frame_index = static_cast<int>(summaries.size() - 1);
  FrameInspector inspector(frame, inlined_frame_index, isolate_);
  int source_position = inspector.GetSourcePosition();
  DirectHandle<Object> script_obj = inspector.GetScript();
  PrintF("[debug] break in function '");
  inspector.GetFunctionName()->PrintOn(stdout);
  PrintF("'.\n");
  if (IsScript(*script_obj)) {
    DirectHandle<Script> script = Cast<Script>(script_obj);
    DirectHandle<String> source(Cast<String>(script->source()), isolate_);
    Script::InitLineEnds(isolate_, script);
    Script::PositionInfo info;
    Script::GetPositionInfo(script, source_position, &info,
                            Script::OffsetFlag::kNoOffset);
    int line = info.line;
    int column = info.column;
    DirectHandle<FixedArray> line_ends(Cast<FixedArray>(script->line_ends()),
                                       isolate_);
    int line_start = line == 0 ? 0 : Smi::ToInt(line_ends->get(line - 1)) + 1;
    int line_end = Smi::ToInt(line_ends->get(line));
    DisallowGarbageCollection no_gc;
    String::FlatContent content = source->GetFlatContent(no_gc);
    if (content.IsOneByte()) {
      PrintF("[debug] %.*s\n", line_end - line_start,
             content.ToOneByteVector().begin() + line_start);
      PrintF("[debug] ");
      for (int i = 0; i < column; i++) PrintF(" ");
      PrintF("^\n");
    } else {
      PrintF("[debug] at line %d column %d\n", line, column);
    }
  }
}
#endif  // DEBUG

DebugScope::DebugScope(Debug* debug)
    : debug_(debug),
      prev_(reinterpret_cast<DebugScope*>(
          base::Relaxed_Load(&debug->thread_local_.current_debug_scope_))),
      no_interrupts_(debug_->isolate_) {
  // Link recursive debugger entry.
  base::Relaxed_Store(&debug_->thread_local_.current_debug_scope_,
                      reinterpret_cast<base::AtomicWord>(this));
  // Store the previous frame id and return value.
  break_frame_id_ = debug_->break_frame_id();

  // Create the new break info. If there is no proper frames there is no break
  // frame id.
  DebuggableStackFrameIterator it(Isolate::Current());
  bool has_frames = !it.done();
  debug_->thread_local_.break_frame_id_ =
      has_frames ? it.frame()->id() : StackFrameId::NO_ID;

  debug_->UpdateState();
}

void DebugScope::set_terminate_on_resume() { terminate_on_resume_ = true; }

DebugScope::~DebugScope() {
  // Terminate on resume must have been handled by retrieving it, if this is
  // the outer scope.
  if (terminate_on_resume_) {
    if (!prev_) {
      debug_->isolate_->stack_guard()->RequestTerminateExecution();
    } else {
      prev_->set_terminate_on_resume();
    }
  }
  // Leaving this debugger entry.
  base::Relaxed_Store(&debug_->thread_local_.current_debug_scope_,
                      reinterpret_cast<base::AtomicWord>(prev_));

  // Restore to the previous break state.
  debug_->thread_local_.break_frame_id_ = break_frame_id_;

  debug_->UpdateState();
}

ReturnValueScope::ReturnValueScope(Debug* debug) : debug_(debug) {
  return_value_ = debug_->return_value_handle();
}

ReturnValueScope::~ReturnValueScope() {
  debug_->set_return_value(*return_value_);
}

void Debug::UpdateDebugInfosForExecutionMode() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  // Walk all debug infos and update their execution mode if it is different
  // from the isolate execution mode.
  const DebugInfo::ExecutionMode current_debug_execution_mode =
      isolate_->debug_execution_mode();

  HandleScope scope(isolate_);
  DebugInfoCollection::Iterator it(&debug_infos_);
  for (; it.HasNext(); it.Advance()) {
    Handle<DebugInfo> debug_info(it.Next(), isolate_);
    if (debug_info->HasInstrumentedBytecodeArray() &&
        debug_info->DebugExecutionMode() != current_debug_execution_mode) {
      DCHECK(debug_info->shared()->HasBytecodeArray());
      if (current_debug_execution_mode == DebugInfo::kBreakpoints) {
        ClearSideEffectChecks(debug_info);
        ApplyBreakPoints(debug_info);
      } else {
        ClearBreakPoints(debug_info);
        ApplySideEffectChecks(debug_info);
      }
    }
  }
}

void Debug::SetTerminateOnResume() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DebugScope* scope = reinterpret_cast<DebugScope*>(
      base::Acquire_Load(&thread_local_.current_debug_scope_));
  CHECK_NOT_NULL(scope);
  scope->set_terminate_on_resume();
}

void Debug::StartSideEffectCheckMode() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kBreakpoints);
  isolate_->set_debug_execution_mode(DebugInfo::kSideEffects);
  UpdateHookOnFunctionCall();
  side_effect_check_failed_ = false;

  DCHECK(!temporary_objects_);
  temporary_objects_.reset(new TemporaryObjectsTracker());
  isolate_->heap()->AddHeapObjectAllocationTracker(temporary_objects_.get());

  DirectHandle<RegExpMatchInfo> current_match_info(
      isolate_->native_context()->regexp_last_match_info(), isolate_);
  int register_count = current_match_info->number_of_capture_registers();
  regexp_match_info_ = indirect_handle(
      RegExpMatchInfo::New(isolate_,
                           JSRegExp::CaptureCountForRegisters(register_count)),
      isolate_);
  DCHECK_EQ(regexp_match_info_->number_of_capture_registers(),
            current_match_info->number_of_capture_registers());
  regexp_match_info_->set_last_subject(current_match_info->last_subject());
  regexp_match_info_->set_last_input(current_match_info->last_input());
  RegExpMatchInfo::CopyElements(isolate_, *regexp_match_info_, 0,
                                *current_match_info, 0, register_count,
                                SKIP_WRITE_BARRIER);

  // Update debug infos to have correct execution mode.
  UpdateDebugInfosForExecutionMode();
}

void Debug::StopSideEffectCheckMode() {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);
  if (side_effect_check_failed_) {
    DCHECK(isolate_->has_exception());
    // Don't report the exception below to the recording driver, we're not
    // interested in it and trying to enter JS here when paused causes crashes.
    replayio::AutoDisallowEvents disallow;
    DCHECK_IMPLIES(v8_flags.strict_termination_checks,
                   isolate_->is_execution_terminating());
    // Convert the termination exception into a regular exception.
    isolate_->CancelTerminateExecution();
    isolate_->Throw(*isolate_->factory()->NewEvalError(
        MessageTemplate::kNoSideEffectDebugEvaluate));
  }
  isolate_->set_debug_execution_mode(DebugInfo::kBreakpoints);
  UpdateHookOnFunctionCall();
  side_effect_check_failed_ = false;

  DCHECK(temporary_objects_);
  isolate_->heap()->RemoveHeapObjectAllocationTracker(temporary_objects_.get());
  temporary_objects_.reset();
  isolate_->native_context()->set_regexp_last_match_info(*regexp_match_info_);
  regexp_match_info_ = Handle<RegExpMatchInfo>::null();

  // Update debug infos to have correct execution mode.
  UpdateDebugInfosForExecutionMode();
}

RecordReplaySuspendSideEffectCheckScope::
    RecordReplaySuspendSideEffectCheckScope(Isolate* isolate)
    : debug_(isolate->debug()),
      suspended_(isolate->debug_execution_mode() == DebugInfo::kSideEffects) {
  if (!suspended_) {
    return;
  }
  // Stash the state StartSideEffectCheckMode set up: a nested evaluation sets
  // up its own.
  side_effect_check_failed_ = debug_->side_effect_check_failed_;
  debug_->side_effect_check_failed_ = false;
  // The tracker stays registered: it must still follow its objects' GC moves.
  // It only stops recording allocations, as DisableTemporaryObjectTracking.
  temporary_objects_ = std::move(debug_->temporary_objects_);
  temporary_objects_disabled_ = temporary_objects_->disabled;
  temporary_objects_->disabled = true;
  regexp_match_info_ = debug_->regexp_match_info_;
  debug_->regexp_match_info_ = Handle<RegExpMatchInfo>::null();

  isolate->set_debug_execution_mode(DebugInfo::kBreakpoints);
  debug_->UpdateHookOnFunctionCall();
  debug_->UpdateDebugInfosForExecutionMode();
}

RecordReplaySuspendSideEffectCheckScope::
    ~RecordReplaySuspendSideEffectCheckScope() {
  if (!suspended_) {
    return;
  }
  Isolate* isolate = debug_->isolate_;
  CHECK_EQ(isolate->debug_execution_mode(), DebugInfo::kBreakpoints);
  CHECK(!debug_->temporary_objects_);

  debug_->side_effect_check_failed_ = side_effect_check_failed_;
  temporary_objects_->disabled = temporary_objects_disabled_;
  debug_->temporary_objects_ = std::move(temporary_objects_);
  debug_->regexp_match_info_ = regexp_match_info_;

  isolate->set_debug_execution_mode(DebugInfo::kSideEffects);
  debug_->UpdateHookOnFunctionCall();
  debug_->UpdateDebugInfosForExecutionMode();
}

void Debug::ApplySideEffectChecks(DirectHandle<DebugInfo> debug_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK(debug_info->HasInstrumentedBytecodeArray());
  Handle<BytecodeArray> debug_bytecode(debug_info->DebugBytecodeArray(isolate_),
                                       isolate_);
  DebugEvaluate::ApplySideEffectChecks(debug_bytecode);
  debug_info->SetDebugExecutionMode(DebugInfo::kSideEffects);
}

void Debug::ClearSideEffectChecks(DirectHandle<DebugInfo> debug_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK(debug_info->HasInstrumentedBytecodeArray());
  Handle<BytecodeArray> debug_bytecode(debug_info->DebugBytecodeArray(isolate_),
                                       isolate_);
  DirectHandle<BytecodeArray> original(
      debug_info->OriginalBytecodeArray(isolate_), isolate_);
  for (interpreter::BytecodeArrayIterator it(debug_bytecode); !it.done();
       it.Advance()) {
    // Restore from original. This may copy only the scaling prefix, which is
    // correct, since we patch scaling prefixes to debug breaks if exists.
    debug_bytecode->set(it.current_offset(),
                        original->get(it.current_offset()));
  }
}

bool Debug::PerformSideEffectCheck(DirectHandle<JSFunction> function,
                                   DirectHandle<Object> receiver) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);
  DisallowJavascriptExecution no_js(isolate_);
  IsCompiledScope is_compiled_scope(
      function->shared()->is_compiled_scope(isolate_));
  if (!function->is_compiled(isolate_) &&
      !Compiler::Compile(isolate_, function, Compiler::KEEP_EXCEPTION,
                         &is_compiled_scope)) {
    return false;
  }
  DCHECK(is_compiled_scope.is_compiled());
  DirectHandle<SharedFunctionInfo> shared(function->shared(), isolate_);
  DirectHandle<DebugInfo> debug_info = GetOrCreateDebugInfo(shared);
  DebugInfo::SideEffectState side_effect_state =
      debug_info->GetSideEffectState(isolate_);
  if (shared->HasBuiltinId()) {
    PrepareBuiltinForSideEffectCheck(isolate_, shared->builtin_id());
  }
  switch (side_effect_state) {
    case DebugInfo::kHasSideEffects:
      if (v8_flags.trace_side_effect_free_debug_evaluate) {
        PrintF("[debug-evaluate] Function %s failed side effect check.\n",
               function->shared()->DebugNameCStr().get());
      }
      side_effect_check_failed_ = true;
      // Throw an uncatchable termination exception.
      isolate_->TerminateExecution();
      return false;
    case DebugInfo::kRequiresRuntimeChecks: {
      if (!shared->HasBytecodeArray()) {
        return PerformSideEffectCheckForObject(receiver);
      }
      // If function has bytecode array then prepare function for debug
      // execution to perform runtime side effect checks.
      DCHECK(shared->is_compiled());
      PrepareFunctionForDebugExecution(shared);
      ApplySideEffectChecks(debug_info);
      return true;
    }
    case DebugInfo::kHasNoSideEffect:
      return true;
    case DebugInfo::kNotComputed:
    default:
      UNREACHABLE();
  }
}

Handle<Object> Debug::return_value_handle() {
  return handle(thread_local_.return_value_, isolate_);
}

void Debug::PrepareBuiltinForSideEffectCheck(Isolate* isolate, Builtin id) {
  switch (id) {
    case Builtin::kStringPrototypeMatch:
    case Builtin::kStringPrototypeSearch:
    case Builtin::kStringPrototypeSplit:
    case Builtin::kStringPrototypeMatchAll:
    case Builtin::kStringPrototypeReplace:
    case Builtin::kStringPrototypeReplaceAll:
      if (Protectors::IsRegExpSpeciesLookupChainIntact(isolate_)) {
        // Force RegExps to go slow path so that we have a chance to perform
        // side-effect checks for the functions for Symbol.match,
        // Symbol.matchAll, Symbol.search, Symbol.split and Symbol.replace.
        if (v8_flags.trace_side_effect_free_debug_evaluate) {
          PrintF("[debug-evaluate] invalidating protector cell for RegExps\n");
        }
        Protectors::InvalidateRegExpSpeciesLookupChain(isolate_);
      }
      return;
    default:
      return;
  }
}

bool Debug::PerformSideEffectCheckForAccessor(
    DirectHandle<AccessorInfo> accessor_info, DirectHandle<Object> holder,
    AccessorComponent component) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);

  // List of allowlisted internal accessors can be found in accessors.h.
  SideEffectType side_effect_type =
      component == AccessorComponent::ACCESSOR_SETTER
          ? accessor_info->setter_side_effect_type()
          : accessor_info->getter_side_effect_type();

  switch (side_effect_type) {
    case SideEffectType::kHasNoSideEffect:
      // We do not support setter accessors with no side effects, since
      // calling set accessors go through a store bytecode. Store bytecodes
      // are considered to cause side effects (to non-temporary objects).
      DCHECK_NE(AccessorComponent::ACCESSOR_SETTER, component);
      return true;

    case SideEffectType::kHasSideEffectToReceiver:
      // For the setter case receiver is the holder but for the getter case
      // the actual receiver is not available. So, for getters we treat this
      // side effect type as "has side effect to holder".
      DCHECK(!holder.is_null());
      if (PerformSideEffectCheckForObject(holder)) return true;
      return false;

    case SideEffectType::kHasSideEffect:
      break;
  }
  if (v8_flags.trace_side_effect_free_debug_evaluate) {
    PrintF(
        "[debug-evaluate] API Native Accessor Callback (%s) '",
        component == AccessorComponent::ACCESSOR_GETTER ? "getter" : "setter");
    ShortPrint(accessor_info->name());
    PrintF("' may cause side effect.\n");
  }

  side_effect_check_failed_ = true;
  // Throw an uncatchable termination exception.
  isolate_->TerminateExecution();
  return false;
}

void Debug::IgnoreSideEffectsOnNextCallTo(
    Handle<FunctionTemplateInfo> function) {
  DCHECK(function->has_side_effects());
  // There must be only one such call handler info.
  CHECK(ignore_side_effects_for_function_template_info_.is_null());
  ignore_side_effects_for_function_template_info_ = function;
}

bool Debug::PerformSideEffectCheckForCallback(
    Handle<FunctionTemplateInfo> function) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);

  // If an empty |function| handle is passed here then it means that
  // the callback IS side-effectful (see CallApiCallbackWithSideEffects
  // builtin).
  if (!function.is_null() && !function->has_side_effects()) {
    return true;
  }
  if (!ignore_side_effects_for_function_template_info_.is_null()) {
    // If the |ignore_side_effects_for_function_template_info_| is set then
    // the next API callback call must be made to this function.
    CHECK(ignore_side_effects_for_function_template_info_.is_identical_to(
        function));
    ignore_side_effects_for_function_template_info_ = {};
    return true;
  }

  if (v8_flags.trace_side_effect_free_debug_evaluate) {
    PrintF("[debug-evaluate] FunctionTemplateInfo may cause side effect.\n");
  }

  side_effect_check_failed_ = true;
  // Throw an uncatchable termination exception.
  isolate_->TerminateExecution();
  return false;
}

bool Debug::PerformSideEffectCheckForInterceptor(
    DirectHandle<InterceptorInfo> interceptor_info) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);

  // Empty InterceptorInfo represents operations that do produce side effects.
  if (!interceptor_info.is_null()) {
    if (interceptor_info->has_no_side_effect()) return true;
  }
  if (v8_flags.trace_side_effect_free_debug_evaluate) {
    PrintF("[debug-evaluate] API Interceptor may cause side effect.\n");
  }

  side_effect_check_failed_ = true;
  // Throw an uncatchable termination exception.
  isolate_->TerminateExecution();
  return false;
}

bool Debug::PerformSideEffectCheckAtBytecode(InterpretedFrame* frame) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  using interpreter::Bytecode;

  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);
  Tagged<SharedFunctionInfo> shared = frame->function()->shared();
  Tagged<BytecodeArray> bytecode_array = shared->GetBytecodeArray(isolate_);
  int offset = frame->GetBytecodeOffset();
  interpreter::BytecodeArrayIterator bytecode_iterator(
      handle(bytecode_array, isolate_), offset);

  Bytecode bytecode = bytecode_iterator.current_bytecode();
  if (interpreter::Bytecodes::IsCallRuntime(bytecode)) {
    auto id = (bytecode == Bytecode::kInvokeIntrinsic)
                  ? bytecode_iterator.GetIntrinsicIdOperand(0)
                  : bytecode_iterator.GetRuntimeIdOperand(0);
    if (DebugEvaluate::IsSideEffectFreeIntrinsic(id)) {
      return true;
    }
    side_effect_check_failed_ = true;
    // Throw an uncatchable termination exception.
    isolate_->TerminateExecution();
    return false;
  }
  interpreter::Register reg;
  switch (bytecode) {
    case Bytecode::kStaCurrentContextSlotNoCell:
      reg = interpreter::Register::current_context();
      break;
    default:
      reg = bytecode_iterator.GetRegisterOperand(0);
      break;
  }
  DirectHandle<Object> object(frame->ReadInterpreterRegister(reg.index()),
                              isolate_);
  return PerformSideEffectCheckForObject(object);
}

bool Debug::PerformSideEffectCheckForObject(DirectHandle<Object> object) {
  RCS_SCOPE(isolate_, RuntimeCallCounterId::kDebugger);
  DCHECK_EQ(isolate_->debug_execution_mode(), DebugInfo::kSideEffects);

  // We expect no side-effects for primitives.
  if (IsNumber(*object)) return true;
  if (IsName(*object)) return true;

  if (temporary_objects_->HasObject(Cast<HeapObject>(object))) {
    return true;
  }

  if (v8_flags.trace_side_effect_free_debug_evaluate) {
    PrintF("[debug-evaluate] failed runtime side effect check.\n");
  }
  side_effect_check_failed_ = true;
  // Throw an uncatchable termination exception.
  isolate_->TerminateExecution();
  return false;
}

// Record Replay handlers and associated helpers. These ought to be in their
// own file, but it's easier to put them here.

////////////////////////////////////////////////////////////////////////////////
// Helpers
////////////////////////////////////////////////////////////////////////////////

extern void RecordReplayOnNewSource(Isolate* isolate, const char* id,
                                    const char* kind, const char* url);

static Handle<String> CStringToHandle(Isolate* isolate, const char* str) {
  base::Vector<const char> nstr(str, strlen(str));
  return isolate->factory()->NewStringFromUtf8(nstr).ToHandleChecked();
}

static Handle<Object> GetProperty(Isolate* isolate,
                                  Handle<Object> obj, const char* property) {
  return Object::GetProperty(isolate, Cast<JSAny>(obj),
                             CStringToHandle(isolate, property))
      .ToHandleChecked();
}

static void SetProperty(Isolate* isolate,
                        Handle<Object> obj, const char* property,
                        Handle<Object> value) {
  Object::SetProperty(isolate, Cast<JSAny>(obj),
                      CStringToHandle(isolate, property), value)
      .ToHandleChecked();
}

static void SetProperty(Isolate* isolate,
                        Handle<Object> obj, const char* property,
                        const char* value) {
  SetProperty(isolate, obj, property, CStringToHandle(isolate, value));
}

static void SetProperty(Isolate* isolate,
                        Handle<Object> obj, const char* property,
                        double value) {
  SetProperty(isolate, obj, property, isolate->factory()->NewNumber(value));
}

static Handle<JSObject> NewPlainObject(Isolate* isolate) {
  return isolate->factory()->NewJSObject(isolate->object_function());
}

////////////////////////////////////////////////////////////////////////////////
// Script State
////////////////////////////////////////////////////////////////////////////////

// Map ScriptId => Script. We keep all scripts around forever when recording/replaying.
typedef std::unordered_map<int, Eternal<Value>> ScriptIdMap;
static ScriptIdMap* gRecordReplayScripts;

static int GetSourceIdProperty(Isolate* isolate, Handle<Object> obj) {
  Handle<Object> sourceIdStr = GetProperty(isolate, obj, "sourceId");
  std::unique_ptr<char[]> sourceIdText = Cast<String>(*sourceIdStr)->ToCString();
  return atoi(sourceIdText.get());
}

// Get the script from an ID.
MaybeHandle<Script> MaybeGetScript(Isolate* isolate, int script_id) {
  CHECK(gRecordReplayScripts);
  auto iter = gRecordReplayScripts->find(script_id);
  if (iter == gRecordReplayScripts->end()) {
    return MaybeHandle<Script>();
  }

  Local<v8::Value> scriptValue = iter->second.Get((v8::Isolate*)isolate);
  Handle<Object> scriptObj = Utils::OpenHandle(*scriptValue);
  Handle<Script> script(Cast<Script>(*scriptObj), isolate);
  CHECK(script->id() == script_id);
  return script;
}

// Get the script from an ID.
Handle<Script> GetScript(Isolate* isolate, int script_id) {
  return MaybeGetScript(isolate, script_id).ToHandleChecked();
}

#if V8_ENABLE_WEBASSEMBLY
// Replay: a wasm script's source is the module's WAT disassembly, the text
// DevTools shows for it. The disassembler reads the module's wire bytes, so the
// text is the same whichever tiers the module's code is in.
//
// The text of a large module is far too long to send at once (esbuild's is
// over a GB), so Debugger.getSourceContents only says how many lines it
// has, and Debugger.getWasmSourceLines sends a range of them, like CDP's
// Debugger.nextWasmDisassemblyChunk. A script keeps the module byte offset each
// line shows and the line each defined function starts on, and never its text.
// The text of a range of lines comes from disassembling the sections outside
// the code together with only the functions those lines show
// (gRecordReplayWasmFunctionsBegin/End), so a range costs the size of those
// functions and of the module outside its code, never the whole module. Text
// past the range is kept for the next one (RecordReplayWasmLines::TextCache).

// The line table is built with the functions this many bytes of code at a
// time, which bounds the text the disassembler holds while building it.
constexpr size_t kRecordReplayWasmLineTableBatchBytes = 4 * MB;

// A range of lines is disassembled together with the functions after it up to
// this many bytes of code, and the text of up to this many bytes of the lines
// from the range on is kept for the ranges asked for next.
constexpr size_t kRecordReplayWasmReadAheadBytes = 256 * KB;
constexpr size_t kRecordReplayWasmTextCacheBytes = 16 * MB;

// Disassembles a wasm script with the bodies of only its functions
// [functions_begin, functions_end). Calls {on_line} with each line and its
// index in this disassembly, and returns the number of lines.
//
// The text keeps upstream's full indentation on purpose, so it matches what
// DevTools shows, even though deeply nested modules get very long. Such
// modules are handled by loading only the lines devtools has in view.
using RecordReplayWasmLineCallback = std::function<void(
    size_t index, const char* src, size_t length, uint32_t offset)>;
static size_t RecordReplayDisassembleWasm(
    DirectHandle<Script> script, uint32_t functions_begin,
    uint32_t functions_end, const RecordReplayWasmLineCallback& on_line) {
  class Collector : public debug::DisassemblyCollector {
   public:
    explicit Collector(const RecordReplayWasmLineCallback& on_line)
        : on_line_(on_line) {}
    void ReserveLineCount(size_t count) override {}
    void AddLine(const char* src, size_t length,
                 uint32_t bytecode_offset) override {
      on_line_(count_++, src, length, bytecode_offset);
    }
    size_t count() const { return count_; }

   private:
    const RecordReplayWasmLineCallback& on_line_;
    size_t count_ = 0;
  } collector(on_line);

  wasm::gRecordReplayWasmFunctionsBegin = functions_begin;
  wasm::gRecordReplayWasmFunctionsEnd = functions_end;
  debug::WasmScript::Cast(*ToApiHandle<debug::Script>(script))
      ->Disassemble(&collector, nullptr);
  wasm::gRecordReplayWasmFunctionsBegin = 0;
  wasm::gRecordReplayWasmFunctionsEnd = std::numeric_limits<uint32_t>::max();
  return collector.count();
}

// Appends a line of the disassembly to {out}. DevTools keeps the lines of
// Debugger.disassembleWasmModule as an array, but Replay's source is one text,
// so a line must not break. The disassembler prints names from the name section
// raw, and they may hold line terminators. Those are escaped the way the
// disassembler escapes the bytes of strings it prints, e.g. "\0a".
static void AppendWasmLineText(std::string* out, const char* src,
                               size_t length) {
  for (size_t i = 0; i < length; i++) {
    // U+2028 and U+2029 are E2 80 A8 and E2 80 A9 in UTF-8.
    size_t escaped = 0;
    if (src[i] == '\n' || src[i] == '\r') {
      escaped = 1;
    } else if (i + 2 < length && src[i] == '\xE2' && src[i + 1] == '\x80' &&
               (src[i + 2] == '\xA8' || src[i + 2] == '\xA9')) {
      escaped = 3;
    }
    if (!escaped) {
      *out += src[i];
      continue;
    }
    for (size_t j = 0; j < escaped; j++) {
      uint8_t byte = static_cast<uint8_t>(src[i + j]);
      *out += '\\';
      *out += "0123456789abcdef"[byte >> 4];
      *out += "0123456789abcdef"[byte & 0xF];
    }
    i += escaped - 1;
  }
}

// Replay locates wasm by line of the WAT text. An instruction is on its own
// line, and a function's entry is on its "(func ..." header line, whose byte
// offset is the function body's start (the offset in its function id), where
// no instruction is. A function's exit is its final "end", which the text shows
// as the function's closing ")".
//
// The column of every wasm location Replay reports is the module byte offset
// of its line's instruction or header, which is CDP's own coordinate for wasm
// (a location's columnNumber), so that wasm locations can be labeled by offset
// the way DevTools labels wasm frames ("0x1a2b"). A location Replay is given is
// resolved by its line alone, whatever its column. LocationOf is where module
// offsets become locations.
class RecordReplayWasmLines {
 public:
  struct Location {
    int line;
    uint32_t column;
  };

  explicit RecordReplayWasmLines(DirectHandle<Script> script) {
    const wasm::WasmModule* module = script->wasm_native_module()->module();
    first_function_ = module->num_imported_functions;
    uint32_t end = static_cast<uint32_t>(module->functions.size());

    // The lines outside the code: the sections before it, then the ones after.
    std::vector<uint32_t> outside;
    RecordReplayDisassembleWasm(
        script, end, end,
        [&](size_t, const char*, size_t, uint32_t offset) {
          outside.push_back(offset);
        });
    preamble_lines_ = outside.size();

    std::vector<uint32_t> code_offsets;
    std::vector<uint32_t> batch;
    for (uint32_t begin = first_function_; begin < end;) {
      uint32_t batch_end = begin;
      size_t bytes = 0;
      do {
        bytes += module->functions[batch_end++].code.length();
      } while (batch_end < end && bytes < kRecordReplayWasmLineTableBatchBytes);

      batch.clear();
      RecordReplayDisassembleWasm(
          script, begin, batch_end,
          [&](size_t, const char*, size_t, uint32_t offset) {
            batch.push_back(offset);
          });
      if (begin == first_function_) {
        // The first function's header is the first line at its body's
        // offset, which no line outside the code shows.
        preamble_lines_ = std::find(batch.begin(), batch.end(),
                                    module->functions[begin].code.offset()) -
                          batch.begin();
        CHECK_LE(preamble_lines_, outside.size());
      }
      CHECK_GE(batch.size(), outside.size());
      size_t code_lines = batch.size() - outside.size();
      CHECK(std::equal(outside.begin(), outside.begin() + preamble_lines_,
                       batch.begin()));
      CHECK(std::equal(outside.begin() + preamble_lines_, outside.end(),
                       batch.begin() + preamble_lines_ + code_lines));

      // Each function's lines start with its header, the first of them at its
      // body's offset.
      size_t line = preamble_lines_;
      for (uint32_t i = begin; i < batch_end; i++) {
        uint32_t offset = module->functions[i].code.offset();
        while (batch[line] != offset) {
          line++;
          CHECK_LT(line, preamble_lines_ + code_lines);
        }
        function_lines_.push_back(static_cast<uint32_t>(
            code_offsets.size() + line));
        line++;
      }
      code_offsets.insert(code_offsets.end(),
                           batch.begin() + preamble_lines_,
                           batch.begin() + preamble_lines_ + code_lines);
      begin = batch_end;
    }

    line_offsets_.reserve(outside.size() + code_offsets.size());
    line_offsets_.insert(line_offsets_.end(), outside.begin(),
                         outside.begin() + preamble_lines_);
    line_offsets_.insert(line_offsets_.end(), code_offsets.begin(),
                         code_offsets.end());
    line_offsets_.insert(line_offsets_.end(),
                         outside.begin() + preamble_lines_, outside.end());
    function_lines_.push_back(
        static_cast<uint32_t>(preamble_lines_ + code_offsets.size()));
  }

  size_t LineCount() const { return line_offsets_.size(); }

  // The 1-based line showing a module byte offset: the line of the instruction
  // or function header at or before it, as DevTools finds it
  // (WasmDisassembly.bytecodeOffsetToLineNumber), and of all the lines at the
  // offset the first, which is a function's header rather than the local
  // declarations after it. Lines outside the code show offsets before and
  // after it, so this is exact for offsets in the code.
  int LineOf(uint32_t offset) const {
    auto upper =
        std::upper_bound(line_offsets_.begin(), line_offsets_.end(), offset);
    if (upper == line_offsets_.begin()) return 1;
    auto first =
        std::lower_bound(line_offsets_.begin(), upper, *std::prev(upper));
    return static_cast<int>(first - line_offsets_.begin()) + 1;
  }

  Location LocationOf(uint32_t offset) const {
    int line = LineOf(offset);
    return {line, line_offsets_[line - 1]};
  }

  // The module byte offset of the instruction or function header shown at a
  // 1-based line.
  std::optional<uint32_t> OffsetAt(int line) const {
    if (line < 1 || static_cast<size_t>(line) > line_offsets_.size()) {
      return {};
    }
    uint32_t offset = line_offsets_[line - 1];
    if (LineOf(offset) != line) return {};
    return offset;
  }

  // Calls {on_line} with the text and module byte offset of each of {count}
  // lines from the 0-based line {start}, up to the last line.
  void GetLines(DirectHandle<Script> script, size_t start, size_t count,
                const std::function<void(const std::string& text,
                                         uint32_t offset)>& on_line) const {
    size_t end = std::min(LineCount(), start + std::min(count, LineCount()));
    if (start >= end) return;
    TextCache& cache = GetTextCache();
    if (cache.script_id != script->id() || start < cache.first_line ||
        end > cache.first_line + cache.lines.size()) {
      FillTextCache(script, start, end, &cache);
    }
    for (size_t line = start; line < end; line++) {
      on_line(cache.lines[line - cache.first_line],
              line_offsets_[line]);
    }
  }

 private:
  // The text of the lines of a script that the most recent range of lines
  // asked for started at, and of the lines after it that disassembling the
  // range printed, up to kRecordReplayWasmTextCacheBytes. Consecutive ranges
  // inside one large function are then served without disassembling it again.
  struct TextCache {
    int script_id = -1;
    size_t first_line = 0;
    std::vector<std::string> lines;
  };
  static TextCache& GetTextCache() {
    static TextCache* cache = new TextCache;
    return *cache;
  }

  void FillTextCache(DirectHandle<Script> script, size_t start, size_t end,
                     TextCache* cache) const {
    const wasm::WasmModule* module = script->wasm_native_module()->module();

    // The functions whose lines overlap [start, end), and the ones after them
    // up to kRecordReplayWasmReadAheadBytes of code.
    auto functions_begin = function_lines_.begin();
    auto functions_end = std::prev(function_lines_.end());
    size_t function_count = functions_end - functions_begin;
    size_t first = std::upper_bound(functions_begin + 1, function_lines_.end(),
                                    start) -
                   (functions_begin + 1);
    size_t last = std::lower_bound(functions_begin, functions_end, end) -
                  functions_begin;
    last = std::max(first, last);
    for (size_t bytes = 0;
         last < function_count && bytes < kRecordReplayWasmReadAheadBytes;
         last++) {
      bytes += module->functions[first_function_ + last].code.length();
    }
    size_t function_lines = function_lines_[last] - function_lines_[first];
    size_t code_end = function_lines_.back();

    cache->script_id = -1;
    cache->first_line = start;
    cache->lines.clear();
    size_t bytes = 0;
    size_t total = RecordReplayDisassembleWasm(
        script, first_function_ + static_cast<uint32_t>(first),
        first_function_ + static_cast<uint32_t>(last),
        [&](size_t index, const char* src, size_t length, uint32_t offset) {
          // The lines come in the order of the whole text.
          size_t line;
          if (index < preamble_lines_) {
            line = index;
          } else if (index < preamble_lines_ + function_lines) {
            line = function_lines_[first] + index - preamble_lines_;
          } else {
            line = code_end + index - preamble_lines_ - function_lines;
          }
          if (line != start + cache->lines.size() ||
              (line >= end && bytes >= kRecordReplayWasmTextCacheBytes)) {
            return;
          }
          CHECK_EQ(offset, line_offsets_[line]);
          cache->lines.emplace_back();
          AppendWasmLineText(&cache->lines.back(), src, length);
          bytes += cache->lines.back().size();
        });
    CHECK_EQ(total, LineCount() - (code_end - preamble_lines_) + function_lines);
    CHECK_GE(cache->lines.size(), end - start);
    cache->script_id = script->id();
  }

  // The module byte offset of each line.
  std::vector<uint32_t> line_offsets_;
  // The 0-based line of each defined function's header, and then the line
  // after the last function's.
  std::vector<uint32_t> function_lines_;
  size_t preamble_lines_ = 0;
  uint32_t first_function_ = 0;
};

// Disassembling is linear in the module's size, so each script's lines are
// kept. Scripts are kept alive as well (gRecordReplayScripts).
static std::unordered_map<int, std::unique_ptr<RecordReplayWasmLines>>*
    gRecordReplayWasmLines;

static const RecordReplayWasmLines& GetWasmLines(DirectHandle<Script> script) {
  if (!gRecordReplayWasmLines) {
    gRecordReplayWasmLines =
        new std::unordered_map<int, std::unique_ptr<RecordReplayWasmLines>>;
  }
  std::unique_ptr<RecordReplayWasmLines>& lines =
      (*gRecordReplayWasmLines)[script->id()];
  if (!lines) {
    lines = std::make_unique<RecordReplayWasmLines>(script);
  }
  return *lines;
}

static std::string WasmFunctionId(DirectHandle<Script> script,
                                  const wasm::WasmFunction& function) {
  return std::to_string(script->id()) + ":" +
         std::to_string(function.code.offset());
}

// Calls {callback} with every breakable position in a wasm script, which are
// upstream's (WasmScript::GetPossibleBreakpoints): every instruction except
// block, loop, try, catch and else.
static void ForEachWasmBreakpoint(
    DirectHandle<Script> script,
    const std::function<void(const std::string& function_id, int offset,
                             RecordReplayWasmLines::Location location)>&
        callback) {
  wasm::NativeModule* native_module = script->wasm_native_module();
  std::vector<debug::BreakLocation> locations;
  WasmScript::GetPossibleBreakpoints(native_module, debug::Location(0, 0),
                                     debug::Location(), &locations);
  const RecordReplayWasmLines& lines = GetWasmLines(script);
  const wasm::WasmModule* module = native_module->module();
  for (const debug::BreakLocation& location : locations) {
    uint32_t offset = location.GetColumnNumber();
    const wasm::WasmFunction& function =
        module->functions[wasm::GetContainingWasmFunction(module, offset)];
    callback(WasmFunctionId(script, function),
             offset - function.code.offset(), lines.LocationOf(offset));
  }
}

// The function id and offset at a line of a wasm script: a breakable
// instruction, or a function's entry (offset 0) on its header line.
static bool WasmLineToFunctionOffset(DirectHandle<Script> script, int line,
                                     std::string* function_id, int* offset) {
  std::optional<uint32_t> module_offset = GetWasmLines(script).OffsetAt(line);
  if (!module_offset) return false;
  const wasm::WasmModule* module = script->wasm_native_module()->module();
  int index = wasm::GetContainingWasmFunction(module, *module_offset);
  if (index < 0) return false;
  const wasm::WasmFunction& function = module->functions[index];
  if (*module_offset != function.code.offset()) {
    // Each structural opcode IsBreakable rejects is a single byte.
    wasm::WasmOpcode opcode = static_cast<wasm::WasmOpcode>(
        script->wasm_native_module()->wire_bytes()[*module_offset]);
    if (!wasm::WasmOpcodes::IsBreakable(opcode)) return false;
  }
  *function_id = WasmFunctionId(script, function);
  *offset = *module_offset - function.code.offset();
  return true;
}

// A wasm script's contents don't include its text, which
// Debugger.getWasmSourceLines sends a range of lines at a time. The hash is the
// SHA-256 of the module's wire bytes, in hex, which identifies the text as long
// as the runtime disassembling it is the same.
static Handle<Object> RecordReplayGetWasmSourceContents(
    Isolate* isolate, DirectHandle<Script> script) {
  base::Vector<const uint8_t> wire_bytes =
      script->wasm_native_module()->wire_bytes();
  uint8_t digest[kSizeOfSha256Digest];
  SHA256_hash(wire_bytes.begin(), wire_bytes.size(), digest);
  std::string hash;
  for (uint8_t byte : digest) {
    hash += "0123456789abcdef"[byte >> 4];
    hash += "0123456789abcdef"[byte & 0xF];
  }

  Handle<JSObject> obj = NewPlainObject(isolate);
  SetProperty(isolate, obj, "contentType", "text/wasm");
  SetProperty(isolate, obj, "contentHash", hash.c_str());
  SetProperty(isolate, obj, "lineCount",
              static_cast<double>(GetWasmLines(script).LineCount()));
  return obj;
}

// Debugger.getWasmSourceLines: the text of {lineCount} lines of a wasm script
// from the 1-based {startLine}, up to its last line, with the module byte
// offset each line shows (its locations' column).
static Handle<Object> RecordReplayGetWasmSourceLines(Isolate* isolate,
                                                     Handle<Object> params) {
  int script_id = GetSourceIdProperty(isolate, params);
  Handle<Script> script = GetScript(isolate, script_id);
  double start_line =
      Object::NumberValue(*GetProperty(isolate, params, "startLine"));
  double line_count =
      Object::NumberValue(*GetProperty(isolate, params, "lineCount"));

  std::vector<Handle<Object>> texts;
  std::vector<Handle<Object>> offsets;
  if (script->type() == Script::Type::kWasm && start_line >= 1 &&
      line_count >= 1) {
    const RecordReplayWasmLines& lines = GetWasmLines(script);
    size_t start = static_cast<size_t>(
        std::min(start_line - 1, static_cast<double>(lines.LineCount())));
    size_t count = static_cast<size_t>(
        std::min(line_count, static_cast<double>(lines.LineCount())));
    lines.GetLines(script, start, count,
                   [&](const std::string& text, uint32_t offset) {
                     texts.push_back(
                         isolate->factory()
                             ->NewStringFromUtf8(base::Vector<const char>(
                                 text.data(), text.size()))
                             .ToHandleChecked());
                     offsets.push_back(
                         isolate->factory()->NewNumberFromUint(offset));
                   });
  }

  auto to_array = [&](const std::vector<Handle<Object>>& elements) {
    Handle<FixedArray> array =
        isolate->factory()->NewFixedArray(static_cast<int>(elements.size()));
    for (size_t i = 0; i < elements.size(); i++) {
      array->set(static_cast<int>(i), *elements[i]);
    }
    return isolate->factory()->NewJSArrayWithElements(array);
  };
  Handle<JSObject> obj = NewPlainObject(isolate);
  SetProperty(isolate, obj, "lines", to_array(texts));
  SetProperty(isolate, obj, "lineOffsets", to_array(offsets));
  return obj;
}
#endif  // V8_ENABLE_WEBASSEMBLY

Handle<Object> RecordReplayGetSourceContents(Isolate* isolate, Handle<Object> params) {
  int script_id = GetSourceIdProperty(isolate, params);
  Handle<Script> script = GetScript(isolate, script_id);

#if V8_ENABLE_WEBASSEMBLY
  if (script->type() == Script::Type::kWasm) {
    return RecordReplayGetWasmSourceContents(isolate, script);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  Script::PositionInfo info;
  Script::GetPositionInfo(script, 0, &info, Script::OffsetFlag::kWithOffset);

  // Pad the start of the source with lines to adjust for its starting position.
  // Note that we don't pad the starting line with blank spaces so that columns
  // match up, in order to match the spidermonkey implementation.
  std::string padded_source;
  for (int i = 0; i < info.line; i++) {
    padded_source += "\n";
  }

  Handle<String> source(Cast<String>(script->source()), isolate);
  padded_source += source->ToCString().get();

  Handle<JSObject> obj = NewPlainObject(isolate);
  SetProperty(isolate, obj, "contents", padded_source.c_str());
  SetProperty(isolate, obj, "contentType", "text/javascript");
  return obj;
}

static void DecodeLocationProperty(Isolate* isolate, Handle<Object> params,
                                   const char* property, int* line, int* column) {
  Handle<Object> location = GetProperty(isolate, params, property);
  if (IsUndefined(*location)) {
    return;
  }

  Handle<Object> lineProperty = GetProperty(isolate, location, "line");
  *line = Object::NumberValue(*lineProperty);

  Handle<Object> columnProperty = GetProperty(isolate, location, "column");
  *column = Object::NumberValue(*columnProperty);
}

// What a script from eval, the Function constructor or
// ScriptCompiler::CompileFunction was compiled with, which the Script doesn't
// keep.
struct RecordReplayScriptCompileDetails {
  LanguageMode language_mode = LanguageMode::kSloppy;
  // Only known for the Function constructor. Tells the parser not to declare
  // the name in the source the constructor puts together.
  int parameters_end_pos = kNoSourcePosition;
  // Null for the native context.
  IndirectHandle<ScopeInfo> outer_scope_info;
};

// By script id, for the scripts which have any of it.
static std::unordered_map<int, RecordReplayScriptCompileDetails>*
    gRecordReplayScriptCompileDetails;

void RecordReplaySetScriptCompileDetails(
    Isolate* isolate, int script_id, LanguageMode language_mode,
    int parameters_end_pos,
    MaybeDirectHandle<ScopeInfo> maybe_outer_scope_info) {
  if (!recordreplay::IsReplaying() || !IsMainThread()) {
    return;
  }
  DirectHandle<ScopeInfo> outer_scope_info;
  if (!maybe_outer_scope_info.ToHandle(&outer_scope_info) &&
      is_sloppy(language_mode) && parameters_end_pos == kNoSourcePosition) {
    return;
  }
  if (!gRecordReplayScriptCompileDetails) {
    gRecordReplayScriptCompileDetails =
        new std::unordered_map<int, RecordReplayScriptCompileDetails>();
  }
  RecordReplayScriptCompileDetails& details =
      (*gRecordReplayScriptCompileDetails)[script_id];
  details.language_mode = language_mode;
  details.parameters_end_pos = parameters_end_pos;
  if (!outer_scope_info.is_null()) {
    // Never released, like the scripts in gRecordReplayScripts.
    details.outer_scope_info =
        isolate->global_handles()->Create(*outer_scope_info);
  }
}

// Like CompileTopLevel, but also for scripts from eval, the Function
// constructor and ScriptCompiler::CompileFunction, which compiles CommonJS
// modules. Those have to be compiled as they first were, for the source to
// parse and to get the same breakpoints.
static bool RecordReplayRecompileTopLevel(Isolate* isolate,
                                          Handle<Script> script) {
  UnoptimizedCompileState compile_state;
  ReusableUnoptimizedCompileState reusable_state(isolate);
  UnoptimizedCompileFlags flags =
      UnoptimizedCompileFlags::ForScriptCompile(isolate, *script);
  flags.set_is_reparse(true);
  if (script->is_wrapped()) {
    // As in Compiler::GetWrappedFunction.
    flags.set_is_eval(true);
  }

  int parameters_end_pos = kNoSourcePosition;
  MaybeDirectHandle<ScopeInfo> maybe_outer_scope_info;
  if (gRecordReplayScriptCompileDetails) {
    auto iter = gRecordReplayScriptCompileDetails->find(script->id());
    if (iter != gRecordReplayScriptCompileDetails->end()) {
      flags.set_outer_language_mode(iter->second.language_mode);
      parameters_end_pos = iter->second.parameters_end_pos;
      if (!iter->second.outer_scope_info.is_null()) {
        maybe_outer_scope_info = iter->second.outer_scope_info;
      }
    }
  }

  ParseInfo parse_info(isolate, flags, &compile_state, &reusable_state);
  parse_info.set_parameters_end_pos(parameters_end_pos);
  IsCompiledScope is_compiled_scope;
  if (Compiler::RecordReplayCompileToplevel(&parse_info, script,
                                            maybe_outer_scope_info, isolate,
                                            &is_compiled_scope)
          .is_null()) {
    if (isolate->has_exception()) {
      isolate->clear_exception();
    }
    return false;
  }
  return true;
}

static void ForEachInstrumentationOp(Isolate* isolate, Handle<Script> script,
                                     std::function<void(Handle<SharedFunctionInfo>,
                                                        int, bool)> aCallback) {
  // Based on Debug::GetPossibleBreakpoints.
  bool tried_top_level_compile = false;
  while (true) {
    HandleScope scope(isolate);
    std::vector<Handle<SharedFunctionInfo>> candidates;
    std::vector<IsCompiledScope> compiled_scopes;
    SharedFunctionInfo::ScriptIterator iterator(isolate, *script);
    for (Tagged<SharedFunctionInfo> info = iterator.Next(); !info.is_null();
         info = iterator.Next()) {
      if (!info->IsSubjectToDebugging()) continue;
      if (!info->is_compiled() && !info->allows_lazy_compilation()) continue;
      candidates.push_back(i::handle(info, isolate));
    }

    // The GC collects the top-level function once nothing references it, and
    // with it the functions only its bytecode referenced. Recompiling it
    // recreates them, as Debug::FindSharedFunctionInfosIntersectingRange does
    // for host scripts.
    if (!tried_top_level_compile && script->infos()->length() > 0) {
      Tagged<MaybeObject> top_level =
          script->infos()->get(kFunctionLiteralIdTopLevel);
      Tagged<HeapObject> heap_object;
      if (!top_level.GetHeapObject(&heap_object) ||
          IsUndefined(heap_object)) {
        tried_top_level_compile = true;
        if (RecordReplayRecompileTopLevel(isolate, script)) continue;
        recordreplay::Warning("PossibleBreakpointsTopLevelCompileFailed",
                              {{"scriptId", script->id()}});
      }
    }

    // Compile any uncompiled functions found in the script.
    bool was_compiled = false;
    for (const auto& candidate : candidates) {
      IsCompiledScope is_compiled_scope(candidate->is_compiled_scope(isolate));
      if (!is_compiled_scope.is_compiled()) {
        if (!Compiler::Compile(isolate, candidate, Compiler::CLEAR_EXCEPTION,
                               &is_compiled_scope)) {
          recordreplay::Print("Compiler::Compile failed, crashing.");
          CHECK(0);
        } else {
          was_compiled = true;
        }
      }
      DCHECK(is_compiled_scope.is_compiled());
      compiled_scopes.push_back(is_compiled_scope);
    }

    // If we did any compilation, restart and look for any new functions
    // that need to be compiled.
    if (was_compiled) continue;

    // Now we have a complete list of the functions in the script.
    // Build the final locations.
    for (const auto& candidate : candidates) {
      if (!candidate->HasBytecodeArray()) {
        continue;
      }
      // The top level of a script from ScriptCompiler::CompileFunction never
      // runs, as only the function it wraps the source in is called. Its
      // breakpoint would have the function id and offset of that function's
      // first one.
      if (script->is_wrapped() && candidate->is_toplevel()) {
        continue;
      }
      Handle<BytecodeArray> bytecode(candidate->GetBytecodeArray(isolate), isolate);

      bool first = true;
      for (interpreter::BytecodeArrayIterator it(bytecode); !it.done();
           it.Advance()) {
        interpreter::Bytecode bytecode = it.current_bytecode();
        if (bytecode == interpreter::Bytecode::kRecordReplayInstrumentation) {
          int index = it.GetConstantPoolIndexOperand(0);
          aCallback(candidate, index, first);
          first = false;
        }
      }
    }
    return;
  }
}

// Information about breakpoints that have been sent to the record replay driver.
struct BreakpointInfo {
  std::string function_id_;
  int bytecode_offset_;
  BreakpointInfo(const std::string& function_id, int bytecode_offset)
    : function_id_(function_id), bytecode_offset_(bytecode_offset) {}
};
typedef std::unordered_map<std::string, BreakpointInfo> BreakpointInfoMap;
static BreakpointInfoMap* gBreakpoints;

static std::string BreakpointKey(int script_id, int line, int column) {
  std::ostringstream os;
  os << script_id << ":" << line << ":" << column;
  return os.str();
}

// Inverse of gBreakpoints mapping.
struct BreakpointPosition {
  int line_;
  int column_;
  BreakpointPosition(int line, int column)
    : line_(line), column_(column) {}
};
typedef std::unordered_map<std::string, BreakpointPosition> BreakpointPositionMap;
static BreakpointPositionMap* gBreakpointPositions;

static std::string BreakpointPositionKey(std::string function_id,
                                         int bytecode_offset) {
  std::ostringstream os;
  os << function_id << ":" << bytecode_offset;
  return os.str();
}

extern const char* InstrumentationSiteKind(int index);
extern int InstrumentationSiteSourcePosition(int index);
extern int InstrumentationSiteFunctionIndex(int index);
extern std::string GetRecordReplayFunctionId(Handle<SharedFunctionInfo> shared);

static void GetInstrumentationSiteLocation(Handle<Script> script, int instrumentation_index,
                                           int* pline, int* pcolumn) {
  int source_position = InstrumentationSiteSourcePosition(instrumentation_index);
  Script::PositionInfo info;
  Script::GetPositionInfo(script, source_position, &info, Script::OffsetFlag::kWithOffset);

  // Use 1-indexed lines instead of 0-indexed.
  *pline = info.line + 1;
  *pcolumn = info.column;
}

static void ForEachInstrumentationOpInRange(
  Isolate* isolate, Handle<Object> params,
  const std::function<void(Handle<Script> script, int bytecode_offset,
                           const std::string& function_id, int line, int column)> callback) {
  int script_id = GetSourceIdProperty(isolate, params);
  MaybeHandle<Script> maybe_script = MaybeGetScript(isolate, script_id);

  if (maybe_script.is_null()) {
    return;
  }

  Handle<Script> script = maybe_script.ToHandleChecked();

  int beginLine = 1, beginColumn = 0;
  DecodeLocationProperty(isolate, params, "begin", &beginLine, &beginColumn);

  int endLine = INT32_MAX, endColumn = INT32_MAX;
  DecodeLocationProperty(isolate, params, "end", &endLine, &endColumn);

#if V8_ENABLE_WEBASSEMBLY
  if (script->type() == Script::Type::kWasm) {
    // A wasm location's column is its line's module byte offset, which the
    // range compares like any other column.
    ForEachWasmBreakpoint(script, [&](const std::string& function_id,
                                      int offset,
                                      RecordReplayWasmLines::Location location) {
      int line = location.line;
      int column = static_cast<int>(location.column);
      if (line < beginLine || (line == beginLine && column < beginColumn) ||
          line > endLine || (line == endLine && column > endColumn)) {
        return;
      }
      callback(script, offset, function_id, line, column);
    });
    return;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  ForEachInstrumentationOp(isolate, script, [&](Handle<SharedFunctionInfo> shared,
                                                int instrumentation_index, bool first) {
    if (strcmp(InstrumentationSiteKind(instrumentation_index), "breakpoint")) {
      return;
    }

    int line, column;
    GetInstrumentationSiteLocation(script, instrumentation_index, &line, &column);

    if (line < beginLine ||
        (line == beginLine && column < beginColumn) ||
        line > endLine ||
        (line == endLine && column > endColumn)) {
      return;
    }

    int bytecode_offset = InstrumentationSiteFunctionIndex(instrumentation_index);

    std::string function_id = GetRecordReplayFunctionId(shared);
    callback(script, bytecode_offset, function_id, line, column);
  });
}

static void GenerateBreakpointInfo(Isolate* isolate, Handle<Script> script) {
  if (!gBreakpoints) {
    gBreakpoints = new BreakpointInfoMap();
  }
  if (!gBreakpointPositions) {
    gBreakpointPositions = new BreakpointPositionMap();
  }

  ForEachInstrumentationOp(isolate, script, [&](Handle<SharedFunctionInfo> shared,
                                                int instrumentation_index, bool first) {
    int line, column;
    GetInstrumentationSiteLocation(script, instrumentation_index, &line, &column);

    std::string function_id = GetRecordReplayFunctionId(shared);
    int bytecode_offset = InstrumentationSiteFunctionIndex(instrumentation_index);

    std::string key = BreakpointKey(script->id(), line, column);
    BreakpointInfo value(function_id, bytecode_offset);
    gBreakpoints->insert(std::pair<std::string, BreakpointInfo>
                         (key, value));

    std::string positionKey = BreakpointPositionKey(function_id, bytecode_offset);
    BreakpointPosition position(line, column);
    gBreakpointPositions->insert(std::pair<std::string, BreakpointPosition>
                                 (positionKey, position));
  });
}

static Handle<Object> RecordReplayGetPossibleBreakpoints(Isolate* isolate,
                                                         Handle<Object> params) {
  std::vector<std::vector<int>> lineColumns;
  size_t numLines = 0;

  ForEachInstrumentationOpInRange(isolate, params,
     [&](Handle<Script> script, int bytecode_offset,
         const std::string& function_id, int line, int column) {
    while ((size_t)line >= lineColumns.size()) {
      lineColumns.emplace_back();
    }
    if (!lineColumns[line].size()) {
      numLines++;
    }
    lineColumns[line].push_back(column);
  });

  Handle<FixedArray> lineLocations = isolate->factory()->NewFixedArray(numLines);
  size_t lineLocationsIndex = 0;
  for (size_t line = 0; line < lineColumns.size(); line++) {
    const std::vector<int>& baseColumns = lineColumns[line];
    if (!baseColumns.size()) {
      continue;
    }

    Handle<FixedArray> columns = isolate->factory()->NewFixedArray(baseColumns.size());
    for (size_t i = 0; i < baseColumns.size(); i++) {
      columns->set(i, Smi::FromInt(baseColumns[i]));
    }
    Handle<JSArray> columnsArray = isolate->factory()->NewJSArrayWithElements(columns);

    Handle<JSObject> lineObj = NewPlainObject(isolate);
    SetProperty(isolate, lineObj, "line", line);
    SetProperty(isolate, lineObj, "columns", columnsArray);
    lineLocations->set(lineLocationsIndex++, *lineObj);
  }
  DCHECK(lineLocationsIndex == numLines);

  Handle<JSArray> lineLocationsArray =
    isolate->factory()->NewJSArrayWithElements(lineLocations);

  Handle<JSObject> rv = NewPlainObject(isolate);
  SetProperty(isolate, rv, "lineLocations", lineLocationsArray);
  return rv;
}

// Make sure that the isolate has a context by switching to the default
// context if necessary.
static void EnsureIsolateContext(Isolate* isolate, std::optional<SaveAndSwitchContext>& ssc) {
  CHECK(!isolate->context().is_null());
}

extern void RecordReplayAddPossibleBreakpoint(int line, int column, const char* function, int function_index);

void PossibleBreakpointsCallback(const char* source_id) {
  CHECK(IsMainThread());
  replayio::AutoDisallowEvents disallow;

  Isolate* isolate = Isolate::Current();

  std::optional<SaveAndSwitchContext> ssc;
  EnsureIsolateContext(isolate, ssc);

  HandleScope scope(isolate);

  MaybeHandle<Script> maybe_script = MaybeGetScript(isolate, atoi(source_id));

  if (maybe_script.is_null()) {
    return;
  }

  Handle<Script> script = maybe_script.ToHandleChecked();

#if V8_ENABLE_WEBASSEMBLY
  if (script->type() == Script::Type::kWasm) {
    ForEachWasmBreakpoint(script, [](const std::string& function_id,
                                     int offset,
                                     RecordReplayWasmLines::Location location) {
      RecordReplayAddPossibleBreakpoint(location.line, location.column,
                                        function_id.c_str(), offset);
    });
    return;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  std::string currentFunctionId;

  ForEachInstrumentationOp(isolate, script, [&](Handle<SharedFunctionInfo> shared,
                                                int instrumentation_index, bool first) {
    if (first) {
      currentFunctionId = GetRecordReplayFunctionId(shared);
    }

    if (strcmp(InstrumentationSiteKind(instrumentation_index), "breakpoint")) {
      return;
    }

    int line, column;
    GetInstrumentationSiteLocation(script, instrumentation_index, &line, &column);

    int function_index = InstrumentationSiteFunctionIndex(instrumentation_index);
    RecordReplayAddPossibleBreakpoint(line, column, currentFunctionId.c_str(), function_index);
  });
}

Handle<Object> RecordReplayConvertLocationToFunctionOffset(Isolate* isolate,
                                                           Handle<Object> params) {
  Handle<Object> location = GetProperty(isolate, params, "location");
  int sourceId = GetSourceIdProperty(isolate, location);
  int line = Object::NumberValue(*GetProperty(isolate, location, "line"));
  int column = Object::NumberValue(*GetProperty(isolate, location, "column"));

#if V8_ENABLE_WEBASSEMBLY
  {
    Handle<Script> script = GetScript(isolate, sourceId);
    if (script->type() == Script::Type::kWasm) {
      std::string function_id;
      int offset;
      Handle<JSObject> rv = NewPlainObject(isolate);
      // Resolved by line, whatever the column (see RecordReplayWasmLines).
      if (WasmLineToFunctionOffset(script, line, &function_id, &offset)) {
        SetProperty(isolate, rv, "functionId", function_id.c_str());
        SetProperty(isolate, rv, "offset", offset);
      }
      return rv;
    }
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  std::string key = BreakpointKey(sourceId, line, column);
  if (!gBreakpoints) {
    Handle<Script> script = GetScript(isolate, sourceId);
    GenerateBreakpointInfo(isolate, script);
  }
  auto iter = gBreakpoints->find(key);
  if (iter == gBreakpoints->end()) {
    Handle<Script> script = GetScript(isolate, sourceId);
    GenerateBreakpointInfo(isolate, script);

    iter = gBreakpoints->find(key);
    if (iter == gBreakpoints->end()) {
      return NewPlainObject(isolate);
    }
  }

  Handle<JSObject> rv = NewPlainObject(isolate);
  SetProperty(isolate, rv, "functionId", iter->second.function_id_.c_str());
  SetProperty(isolate, rv, "offset", iter->second.bytecode_offset_);
  return rv;
}

static Handle<String> GetProtocolSourceId(Isolate* isolate,
                                          DirectHandle<Script> script) {
  std::ostringstream os;
  os << script->id();
  return CStringToHandle(isolate, os.str().c_str());
}

extern void ParseRecordReplayFunctionId(const std::string& function_id,
                                        int* script_id, int* source_position);

static Handle<Object> RecordReplayConvertFunctionOffsetToLocation(Isolate* isolate,
                                                                  Handle<Object> params) {
  Handle<Object> function_id_raw = GetProperty(isolate, params, "functionId");

  std::unique_ptr<char[]> function_id_chars = Cast<String>(*function_id_raw)->ToCString();
  std::string function_id(function_id_chars.get());
  int script_id;
  int function_source_position;
  ParseRecordReplayFunctionId(function_id,
                              &script_id, &function_source_position);

  Handle<Object> offset_raw = GetProperty(isolate, params, "offset");

  Handle<Script> script = GetScript(isolate, script_id);

  // The offset may or may not be present. If the offset is present, use it as the
  // instrumentation site to get the source position.
  int line = 0, column = 0;
#if V8_ENABLE_WEBASSEMBLY
  if (script->type() == Script::Type::kWasm) {
    // Without an offset, the function's header line.
    uint32_t offset = IsNumber(*offset_raw)
                          ? static_cast<uint32_t>(Object::NumberValue(*offset_raw))
                          : 0;
    RecordReplayWasmLines::Location location =
        GetWasmLines(script).LocationOf(function_source_position + offset);
    line = location.line;
    column = static_cast<int>(location.column);
  } else
#endif  // V8_ENABLE_WEBASSEMBLY
  if (IsNumber(*offset_raw)) {
    int bytecode_offset = Object::NumberValue(*offset_raw);

    std::string key = BreakpointPositionKey(function_id, bytecode_offset);
    if (!gBreakpointPositions) {
      GenerateBreakpointInfo(isolate, script);
    }
    auto iter = gBreakpointPositions->find(key);
    if (iter == gBreakpointPositions->end()) {
      GenerateBreakpointInfo(isolate, script);
      iter = gBreakpointPositions->find(key);
    }

    if (iter != gBreakpointPositions->end()) {
      line = iter->second.line_;
      column = iter->second.column_;
    } else {
      recordreplay::Diagnostic("Unknown offset %s %d for RecordReplayConvertFunctionOffsetToLocation",
                                function_id.c_str(), bytecode_offset);
    }
  }

  // If there wasn't an offset or an unexpected unknown offset was encountered,
  // fallback to the position of the function itself. Note that if we successfully
  // looked up a breakpoint position the line will not be zero because it is 1-indexed,
  // see GetInstrumentationSiteLocation.
  if (!line) {
    Script::PositionInfo info;
    Script::GetPositionInfo(script, function_source_position, &info, Script::OffsetFlag::kWithOffset);

    // Use 1-indexed lines instead of 0-indexed.
    line = info.line + 1;
    column = info.column;
  }

  Handle<JSObject> location = NewPlainObject(isolate);
  SetProperty(isolate, location, "sourceId", GetProtocolSourceId(isolate, script));
  SetProperty(isolate, location, "line", line);
  SetProperty(isolate, location, "column", column);

  Handle<JSObject> rv = NewPlainObject(isolate);
  SetProperty(isolate, rv, "location", location);
  return rv;
}

bool RecordReplayIgnoreScript(Tagged<Script> script);

// Replay: wasm frames are on the instrumentation's stack too (see
// src/replay/wasm-progress.h).
#if !V8_ENABLE_WEBASSEMBLY
static bool RecordReplayIsInstrumentedWasmFrame(StackFrame*) { return false; }
static size_t RecordReplayHiddenWasmFrames() { return 0; }
static std::string RecordReplayWasmFunctionId(StackFrame*) { UNREACHABLE(); }
#endif

// Whether a JS frame's function is on the instrumentation's stack. A JS frame
// can summarize to a function of a wasm script, the export a JS-to-wasm
// wrapper calls, which isn't: the wasm frame it calls is counted on its own.
static bool RecordReplayCountsJavaScriptFrame(Tagged<Script> script) {
  return script->id() && script->type() != Script::Type::kWasm &&
         !RecordReplayIgnoreScript(script);
}

// The driver calls this directly, instead of sending a Target.countStackFrames
// command, because scans count the frames at every generator resume and
// exception unwind.
size_t RecordReplayCountStackFramesCallback() {
  CHECK(IsMainThread());
  replayio::AutoDisallowEvents disallow;

  Isolate* isolate = Isolate::Current();
  std::optional<SaveAndSwitchContext> ssc;
  EnsureIsolateContext(isolate, ssc);

  HandleScope scope(isolate);

  size_t count = 0;
  size_t hidden_wasm_frames = RecordReplayHiddenWasmFrames();
  for (StackFrameIterator it(isolate); !it.done(); it.Advance()) {
    if (RecordReplayIsInstrumentedWasmFrame(it.frame())) {
      if (hidden_wasm_frames) {
        hidden_wasm_frames--;
      } else {
        count++;
      }
      continue;
    }
    if (!it.frame()->is_javascript()) continue;
    JavaScriptFrame* frame = JavaScriptFrame::cast(it.frame());
    // Summarize() returns the summaries in this V8; passing a vector to fill
    // would silently convert the pointer to its allow_invalid argument.
    FrameSummaries summaries = frame->Summarize();
    const std::vector<FrameSummary>& frames = summaries.frames;

    // We don't strictly need to iterate the frames in reverse order, but it
    // helps when logging the stack contents for debugging.
    for (int i = (int)frames.size() - 1; i >= 0; i--) {
      const auto& summary = frames[i];
      CHECK(summary.IsJavaScript());
      const auto& js = summary.AsJavaScript();

      Handle<SharedFunctionInfo> shared(js.function()->shared(), isolate);

      // See GetStackLocation.
      if (!shared->StartPosition() && !shared->EndPosition()) {
        continue;
      }

      Handle<Script> script(Cast<Script>(shared->script()), isolate);
      if (RecordReplayCountsJavaScriptFrame(*script)) {
        count++;
      }
    }
  }

  return count;
}

static Handle<Object> RecordReplayGetFunctionsInRange(Isolate* isolate,
                                                      Handle<Object> params) {
  std::set<std::string> functions;
  ForEachInstrumentationOpInRange(isolate, params,
     [&](Handle<Script> script, int bytecode_offset,
         const std::string& function_id, int line, int column) {
    functions.insert(function_id);
  });

  Handle<FixedArray> functionsArray = isolate->factory()->NewFixedArray(functions.size());

  size_t index = 0;
  for (const std::string& function_id : functions) {
    Handle<String> str = CStringToHandle(isolate, function_id.c_str());
    functionsArray->set(index++, *str);
  }
  CHECK(index == functions.size());

  Handle<JSArray> functionsJSArray =
    isolate->factory()->NewJSArrayWithElements(functionsArray);

  Handle<JSObject> rv = NewPlainObject(isolate);
  SetProperty(isolate, rv, "functions", functionsJSArray);
  return rv;
}

static Handle<Object> RecordReplayGetStackFunctionIds(Isolate* isolate, Handle<Object> params) {
  std::vector<std::string> functions;
  size_t hidden_wasm_frames = RecordReplayHiddenWasmFrames();
  for (StackFrameIterator it(isolate); !it.done(); it.Advance()) {
    if (RecordReplayIsInstrumentedWasmFrame(it.frame())) {
      if (hidden_wasm_frames) {
        hidden_wasm_frames--;
      } else {
        functions.push_back(RecordReplayWasmFunctionId(it.frame()));
      }
      continue;
    }
    if (!it.frame()->is_javascript()) continue;
    JavaScriptFrame* frame = JavaScriptFrame::cast(it.frame());
    // Summarize() returns the summaries in this V8; passing a vector to fill
    // would silently convert the pointer to its allow_invalid argument.
    FrameSummaries summaries = frame->Summarize();
    const std::vector<FrameSummary>& frames = summaries.frames;

    for (int i = (int)frames.size() - 1; i >= 0; i--) {
      const auto& summary = frames[i];
      CHECK(summary.IsJavaScript());
      const auto& js = summary.AsJavaScript();

      Handle<SharedFunctionInfo> shared(js.function()->shared(), isolate);

      // See GetStackLocation.
      if (!shared->StartPosition() && !shared->EndPosition()) {
        continue;
      }

      Handle<Script> script(Cast<Script>(shared->script()), isolate);
      if (RecordReplayCountsJavaScriptFrame(*script)) {
        functions.push_back(GetRecordReplayFunctionId(shared));
      }
    }
  }

  Handle<FixedArray> functionsArray = isolate->factory()->NewFixedArray(functions.size());

  size_t index = 0;
  for (const std::string& function_id : functions) {
    Handle<String> str = CStringToHandle(isolate, function_id.c_str());
    functionsArray->set(index++, *str);
  }
  CHECK(index == functions.size());

  Handle<JSArray> functionsJSArray =
    isolate->factory()->NewJSArrayWithElements(functionsArray);

  Handle<JSObject> rv = NewPlainObject(isolate);
  SetProperty(isolate, rv, "frameFunctions", functionsJSArray);
  return rv;
}

extern bool RecordReplayInstrumentNodeInternals();

bool RecordReplayIgnoreScriptByURL(const char* url) {
  // Always ignore V8 internal JS.
  if (!strcmp(url, "v8/externalize") ||
      !strcmp(url, "v8/gc")) {
    return true;
  }

  if (RecordReplayInstrumentNodeInternals()) {
    // When exposing node internals, we still ignore the record/replay specific
    // scripts, as these will have on stack frames when processing commands.
    if (strstr(url, "node:internal/recordreplay")) {
      return true;
    }

    // This causes problems with stack size mismatches where the main module
    // has been entered but the frame does not appear on stack. The underlying
    // cause is unknown.
    if (strstr(url, "node:internal/main/run_main_module")) {
      return true;
    }

    // Ignore node code that can run before the first checkpoint is created.
    if (!strcmp(url, "node:events")) {
      return true;
    }

    return false;
  }

  // Normally we ignore node internal scripts entirely.
  return !strncmp(url, "node:", 5);
}

typedef std::unordered_set<int> ScriptIdSet;
static ScriptIdSet* gRegisteredScripts;

// Whether a compile emits record/replay instrumentation: its flags say so,
// which compiles take from the script they compile into, as decided once when
// the script was created (ParseInfo::CreateScript). Bytecode generated off the
// main thread is never instrumented; scripts created there aren't either.
bool RecordReplayShouldEmitOpcodes(bool record_replay_ignore) {
  return recordreplay::IsRecordingOrReplaying() && IsMainThread() &&
         !record_replay_ignore;
}

bool RecordReplayHasRegisteredScript(Tagged<Script> script) {
  return IsMainThread() && gRegisteredScripts &&
         gRegisteredScripts->find(script->id()) != gRegisteredScripts->end();
}

bool RecordReplayIsDivergentUserJSWithoutPause(
    Tagged<SharedFunctionInfo> shared) {
  return replayio::MustNotRunUserJS() && IsScript(shared->script()) &&
         RecordReplayHasRegisteredScript(Cast<Script>(shared->script()));
}

static v8::replayio::ScriptNameToURL gRecordReplayScriptNameToURL;

// The URL the replay knows a script by, which is the one Debugger.scriptParsed
// reports: its sourceURL comment, or else its name as the embedder's inspector
// turns it into a URL.
static std::string RecordReplayScriptURL(Tagged<Script> script) {
  if (IsString(script->source_url()) &&
      Cast<String>(script->source_url())->length() > 0) {
    return Cast<String>(script->source_url())->ToCString().get();
  }
  if (IsUndefined(script->name())) {
    return "";
  }
  std::unique_ptr<char[]> name = Cast<String>(script->name())->ToCString();
  return gRecordReplayScriptNameToURL ? gRecordReplayScriptNameToURL(name.get())
                                      : name.get();
}

// Tells the recorder about a registered script.
static void RecordReplayAnnounceScript(Isolate* isolate,
                                       DirectHandle<Script> script) {
  std::string url = RecordReplayScriptURL(*script);
  // Scripts are registered where they are compiled or instantiated, which only
  // happens for announced scripts with events allowed; announcing would
  // record an event. A script skipped here stays registered but its source
  // stays unknown.
  if (recordreplay::AreEventsDisallowed()) {
    recordreplay::Warning("AnnounceScriptWithEventsDisallowed",
                          {{"scriptId", script->id()}, {"url", url}});
    return;
  }

  Handle<String> idStr = GetProtocolSourceId(isolate, script);
  std::unique_ptr<char[]> id = Cast<String>(*idStr)->ToCString();

  // A replay asks for the source's map URL here, which runs Replay's own JS
  // (Target.getSourceMapURL). A wasm module read from a message is announced
  // inside ValueDeserializer::ReadObject, which disallows JS. Upstream allows JS
  // at the same point for the debugger's handlers of this compile
  // (DoProcessCompileEvent), where an in-process inspector session runs the
  // program's own scriptParsed listener. This doesn't lift an embedder's
  // throw-on-failure scope, under which the command would crash.
  AllowJavascriptExecution allow_js(isolate);
  RecordReplayOnNewSource(isolate, id.get(), "scriptSource", url.length() ? url.c_str() : nullptr);
}

extern bool gRecordReplayHasCheckpoint;

// Ids of the scripts registered before the first checkpoint, in order. The
// recorder only takes sources from the first checkpoint on.
static std::vector<int>* gRecordReplayScriptsBeforeFirstCheckpoint;

// Ids of the registered scripts that name a source map (see
// replayio::GetSourceMappedScripts).
static std::set<int>* gRecordReplaySourceMappedScripts;

static void RecordReplayRegisterScript(DirectHandle<Script> script) {
  CHECK(IsMainThread());

  if (!gRecordReplayScripts) {
    gRecordReplayScripts = new ScriptIdMap();
  }
  auto iter = gRecordReplayScripts->find(script->id());
  if (iter != gRecordReplayScripts->end()) {
    // Ignore duplicate registers.
    return;
  }

  Isolate* isolate = Isolate::Current();

  (*gRecordReplayScripts)[script->id()] =
    Eternal<Value>((v8::Isolate*)isolate, v8::Utils::ToLocal(script));

  // The scripts the inspector would report a source map URL for in
  // Debugger.scriptParsed. The URL comes from the parse, which is done by now.
  if (script->IsSubjectToDebugging() && IsString(script->source_mapping_url()) &&
      Cast<String>(script->source_mapping_url())->length() > 0) {
    if (!gRecordReplaySourceMappedScripts) {
      gRecordReplaySourceMappedScripts = new std::set<int>;
    }
    gRecordReplaySourceMappedScripts->insert(script->id());
  }

  // Registered scripts (Pause / CountStackFrames) are exactly the instrumented
  // ones, so that every frame instrumentation pushes is counted and none other.
  // Wasm, node's internals and Replay's own scripts aren't instrumented.
  if (script->record_replay_instrumented()) {
    if (!gRegisteredScripts) {
      gRegisteredScripts = new ScriptIdSet;
    }
    gRegisteredScripts->insert(script->id());
  }

  // When debugging wasm, wasm scripts are announced as sources too, with their
  // disassembly as the text, except node's internal ones
  // (src/replay/wasm-progress.h). Like every main-thread script registered
  // here, a wasm script is kept alive by gRecordReplayScripts, so compiling the
  // same bytes again finds it and never creates (and announces) another at a
  // point that depends on GC.
  bool announce = script->record_replay_instrumented();
#if V8_ENABLE_WEBASSEMBLY
  announce = announce || (RecordReplayWasmDebugging() &&
                          script->type() == Script::Type::kWasm &&
                          !RecordReplayIsNodeInternalWasm(
                              script->wasm_native_module()));
#endif  // V8_ENABLE_WEBASSEMBLY
  if (announce) {
    if (!gRecordReplayHasCheckpoint) {
      if (!gRecordReplayScriptsBeforeFirstCheckpoint) {
        gRecordReplayScriptsBeforeFirstCheckpoint = new std::vector<int>;
      }
      gRecordReplayScriptsBeforeFirstCheckpoint->push_back(script->id());
    } else {
      RecordReplayAnnounceScript(isolate, script);
    }
  }

  // If this is the first script we were notified about, look for other scripts
  // that were already added without a notification. It would be nice to figure
  // out how to get notified about the other scripts and remove this...
  static bool first = true;
  if (first) {
    first = false;
    std::vector<Handle<Script>> scriptHandles;
    {
      Script::Iterator iterator(isolate);
      for (Tagged<Script> script = iterator.Next(); !script.is_null();
           script = iterator.Next()) {
        if (script->HasValidSource()) {
          Handle<Script> handle(script, isolate);
          scriptHandles.push_back(handle);
        }
      }
    }
    for (Handle<Script> handle : scriptHandles) {
      RecordReplayRegisterScript(handle);
    }
  }
}

void RecordReplayRegisterScriptsBeforeFirstCheckpoint() {
  if (!gRecordReplayScriptsBeforeFirstCheckpoint) {
    return;
  }
  std::unique_ptr<std::vector<int>> script_ids(
      gRecordReplayScriptsBeforeFirstCheckpoint);
  gRecordReplayScriptsBeforeFirstCheckpoint = nullptr;

  Isolate* isolate = Isolate::Current();
  HandleScope scope(isolate);
  for (int script_id : *script_ids) {
    RecordReplayAnnounceScript(isolate, GetScript(isolate, script_id));
  }
}

// Registers a top-level script as soon as its main-thread compile finishes.
// ProcessCompileEvent only sees it once its function is instantiated, which
// for a module waits for its whole import graph and never happens when that
// graph fails to load.
void RecordReplayRegisterCompiledScript(
    Isolate* isolate,
    MaybeDirectHandle<SharedFunctionInfo> maybe_function_info) {
  DirectHandle<SharedFunctionInfo> function_info;
  if (maybe_function_info.ToHandle(&function_info) &&
      recordreplay::IsRecordingOrReplaying() && IsMainThread()) {
    RecordReplayRegisterScript(
        direct_handle(Cast<Script>(function_info->script()), isolate));
  }
}

extern void RecordReplayOnConsoleMessage(size_t bookmark);

// Entered where C++ calls Replay's own JS (a command, a bookmark's
// ClearPauseData). That JS is not part of the program: it leaves the V8 state
// the program sees as it was.
class V8_NODISCARD RecordReplayEnterOwnJSScope {
 public:
  explicit RecordReplayEnterOwnJSScope(Isolate* isolate)
      : suspend_side_effect_checks_(isolate), preserve_coverage_(isolate) {}

 private:
  RecordReplaySuspendSideEffectCheckScope suspend_side_effect_checks_;
  RecordReplayPreserveCoverageScope preserve_coverage_;
};

// Command callbacks which we handle directly.
struct InternalCommandCallback {
  const char* mCommand;
  Handle<Object> (*mCallback)(Isolate* isolate, Handle<Object> params);
};
static InternalCommandCallback gInternalCommandCallbacks[] = {
  { "Debugger.getSourceContents", RecordReplayGetSourceContents },
  { "Debugger.getPossibleBreakpoints", RecordReplayGetPossibleBreakpoints },
#if V8_ENABLE_WEBASSEMBLY
  { "Debugger.getWasmSourceLines", RecordReplayGetWasmSourceLines },
#endif  // V8_ENABLE_WEBASSEMBLY
  { "Target.convertLocationToFunctionOffset", RecordReplayConvertLocationToFunctionOffset },
  { "Target.convertFunctionOffsetToLocation", RecordReplayConvertFunctionOffsetToLocation },
  { "Target.getFunctionsInRange", RecordReplayGetFunctionsInRange },
  { "Target.getStackFunctionIDs", RecordReplayGetStackFunctionIds },
};

// Function to invoke on command callbacks which we don't have a C++ implementation for.
static Eternal<Value>* gCommandCallback;

char* CommandCallback(const char* command, const char* params) {
  CHECK(IsMainThread());
  replayio::AutoDisallowEvents disallow;

  Isolate* isolate = Isolate::Current();
  std::optional<SaveAndSwitchContext> ssc;
  EnsureIsolateContext(isolate, ssc);
  RecordReplayEnterOwnJSScope enter_own_js(isolate);

  HandleScope scope(isolate);

  Handle<Object> undefined = isolate->factory()->undefined_value();
  Handle<String> paramsStr = CStringToHandle(isolate, params);

  MaybeHandle<Object> maybeParams = JsonParser<uint8_t>::Parse(isolate, paramsStr, undefined, std::nullopt);
  if (maybeParams.is_null()) {
    recordreplay::Diagnostic("Error: CommandCallbackWrapper Parse %s failed", params);
    CHECK(0);
  }
  Handle<Object> paramsObj = maybeParams.ToHandleChecked();

  MaybeHandle<Object> rv;
  for (const InternalCommandCallback& cb : gInternalCommandCallbacks) {
    if (!strcmp(cb.mCommand, command)) {
      rv = cb.mCallback(isolate, paramsObj);
      CHECK(!rv.is_null());
    }
  }
  if (rv.is_null()) {
    if (!gCommandCallback) {
      // Handle commands sent at the start of the recording.
      return strdup("{ \"error\": \"Command callback not installed\" }");
    }
    Local<v8::Value> callbackValue = gCommandCallback->Get((v8::Isolate*)isolate);
    Handle<Object> callback = Utils::OpenHandle(*callbackValue);

    DirectHandle<Object> callArgs[2];
    callArgs[0] = CStringToHandle(isolate, command);
    callArgs[1] = paramsObj;
    rv = Execution::Call(isolate, callback, undefined,
                         base::VectorOf(callArgs));
    CHECK(!rv.is_null());
  }

  DirectHandle<Object> rvStr =
    JsonStringify(isolate, Cast<JSAny>(rv.ToHandleChecked()),
                  Cast<JSAny>(undefined), undefined)
        .ToHandleChecked();
  std::unique_ptr<char[]> rvCStr = Cast<String>(*rvStr)->ToCString();
  return strdup(rvCStr.get());
}

static Eternal<Value>* gClearPauseDataCallback;

void ClearPauseDataCallback() {
  CHECK(IsMainThread());
  replayio::AutoDisallowEvents disallow;

  if (!gClearPauseDataCallback) {
    return;
  }

  Isolate* isolate = Isolate::Current();
  std::optional<SaveAndSwitchContext> ssc;
  EnsureIsolateContext(isolate, ssc);
  RecordReplayEnterOwnJSScope enter_own_js(isolate);

  HandleScope scope(isolate);

  Local<v8::Value> callbackValue = gClearPauseDataCallback->Get((v8::Isolate*)isolate);
  Handle<Object> callback = Utils::OpenHandle(*callbackValue);

  Handle<Object> undefined = isolate->factory()->undefined_value();
  MaybeHandle<Object> rv = Execution::Call(isolate, callback, undefined, {});
  CHECK(!rv.is_null());
}

typedef std::unordered_map<int, bool> ScriptIdIgnoreMap;
static ScriptIdIgnoreMap* gShouldIgnoreScripts;

static bool RecordReplayIgnoreScriptRaw(Tagged<Script> script) {
#if V8_ENABLE_WEBASSEMBLY
  if (script->type() == Script::Type::kWasm) {
    return !RecordReplayWasmDebugging() ||
           RecordReplayIsNodeInternalWasm(script->wasm_native_module());
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  if (IsUndefined(script->name())) {
    return false;
  }

  std::unique_ptr<char[]> name = Cast<String>(script->name())->ToCString();
  return RecordReplayIgnoreScriptByURL(name.get());
}

bool RecordReplayIgnoreScript(Tagged<Script> script) {
  if (!IsMainThread()) {
    return true;
  }

  if (!gShouldIgnoreScripts) {
    gShouldIgnoreScripts = new ScriptIdIgnoreMap();
  }
  auto iter = gShouldIgnoreScripts->find(script->id());
  if (iter != gShouldIgnoreScripts->end()) {
    return iter->second;
  }

  bool rv = RecordReplayIgnoreScriptRaw(script);
  (*gShouldIgnoreScripts)[script->id()] = rv;
  return rv;
}

bool RecordReplayIgnoreScriptById(Isolate* isolate, int script_id) {
  Handle<Script> script = GetScript(isolate, script_id);
  return RecordReplayIgnoreScript(*script);
}

static std::string StringPrintf(const char* format, ...) {
  char buf[4096];
  buf[sizeof(buf) - 1] = 0;
  va_list ap;
  va_start(ap, format);
  vsnprintf(buf, sizeof(buf) - 1, format, ap);
  va_end(ap);
  return std::string(buf);
}

// When assertions are used we assign an ID to each object that is ever
// encountered in one, so that we can determine whether consistent objects
// are used when replaying.
struct ContextObjectIdMap {
  v8::Global<v8::Context> context_;
  v8::Global<v8::debug::EphemeronTable> object_ids_;
};
typedef std::vector<ContextObjectIdMap> ContextObjectIdMapVector;
static ContextObjectIdMapVector* gRecordReplayObjectIds;

// Returns an index into gRecordReplayObjectIds rather than the table itself:
// EphemeronTable::Set() may rehash and return a different table, which the
// caller has to store back into the entry.
static size_t GetObjectIdMapIndexForContext(v8::Isolate* isolate,
                                            Local<v8::Context> cx) {
  if (!gRecordReplayObjectIds) {
    gRecordReplayObjectIds = new ContextObjectIdMapVector();
  }

  for (size_t i = 0; i < gRecordReplayObjectIds->size(); i++) {
    if ((*gRecordReplayObjectIds)[i].context_ == cx) {
      return i;
    }
  }

  ContextObjectIdMap new_entry;
  new_entry.context_.Reset(isolate, cx);
  new_entry.object_ids_.Reset(isolate,
                              v8::debug::EphemeronTable::New(isolate));
  gRecordReplayObjectIds->push_back(std::move(new_entry));
  return gRecordReplayObjectIds->size() - 1;
}

static int gNextObjectId = 1;

int RecordReplayObjectId(Handle<Object> internal_object) {
  CHECK(IsMainThread());

  // Ids are weakly keyed by the object. A primitive can't be looked up or
  // collected as a key, so every one would add an entry nothing ever removes.
  if (!IsJSReceiver(*internal_object)) {
    return 0;
  }
  v8::Isolate* isolate = v8::Isolate::GetCurrent();

  v8::Local<v8::Value> object = v8::Utils::ToLocal(internal_object);

  // Look through the tables of all contexts: the object might have been given
  // its id in another context than the current one.
  if (gRecordReplayObjectIds) {
    for (const ContextObjectIdMap& entry : *gRecordReplayObjectIds) {
      v8::Local<v8::Value> idValue;
      if (entry.object_ids_.Get(isolate)
              ->Get(isolate, object)
              .ToLocal(&idValue) &&
          idValue->IsInt32()) {
        return idValue.As<v8::Int32>()->Value();
      }
    }
  }

  Local<v8::Context> cx = isolate->GetCurrentContext();
  size_t index = GetObjectIdMapIndexForContext(isolate, cx);
  ContextObjectIdMap& entry = (*gRecordReplayObjectIds)[index];
  Local<v8::debug::EphemeronTable> object_ids = entry.object_ids_.Get(isolate);

  int id = gNextObjectId++;
  Local<Value> id_value = v8::Integer::New(isolate, id);
  // Set() may rehash, returning a different table, so keep the one it gives
  // back rather than the one the id was looked up in.
  entry.object_ids_.Reset(isolate, object_ids->Set(isolate, object, id_value));
  return id;
}

// Information in the dependency graph for a JS promise.
struct PromiseDependencyGraphData {
  // RecordReplayObjectId of the promise.
  int persistent_id = 0;

  // Graph node ID for the point the promise was created.
  int new_node_id = 0;

  // Graph node ID for the point the promise was settled.
  int settled_node_id = 0;

  // For a promise that adopts another one without the temporary promise of
  // calling its then(), the persistent ID reported for that promise, and
  // whether the reaction settling this promise is running on its behalf.
  int skipped_then_promise_id = 0;
  bool running_skipped_then = false;
};

using PromiseDependencyGraphDataMap =
    std::unordered_map<int, PromiseDependencyGraphData>;
static PromiseDependencyGraphDataMap* gPromiseDependencyGraphDataMap;

static PromiseDependencyGraphData& GetOrCreatePromiseDependencyGraphData(
    Isolate* isolate, DirectHandle<Object> promise) {
  int persistent_id = RecordReplayObjectId(indirect_handle(promise, isolate));
  if (!gPromiseDependencyGraphDataMap) {
    gPromiseDependencyGraphDataMap = new PromiseDependencyGraphDataMap();
  }
  return gPromiseDependencyGraphDataMap
      ->try_emplace(persistent_id, PromiseDependencyGraphData{persistent_id})
      .first->second;
}

// static
void RecordReplayDependencyGraph::OnPromiseAdoption(
    Isolate* isolate, DirectHandle<JSPromise> promise,
    DirectHandle<JSReceiver> adopted) {
  DCHECK(ReportsPromises());
  PromiseDependencyGraphData& data =
      GetOrCreatePromiseDependencyGraphData(isolate, promise);
  PromiseDependencyGraphData& adopted_data =
      GetOrCreatePromiseDependencyGraphData(isolate, adopted);

  if (adopted_data.new_node_id) {
    recordreplay::AddDependencyGraphEdge(data.settled_node_id,
                                         adopted_data.new_node_id,
                                         "{\"kind\":\"adoptedPromise\"}");
  }
}

// A promise without an object, see NewThrowawayCapability() and
// OnThenableJobShortcut().
static PromiseDependencyGraphData& NewSkippedPromiseDependencyGraphData() {
  int persistent_id = gNextObjectId++;
  return gPromiseDependencyGraphDataMap
      ->try_emplace(persistent_id, PromiseDependencyGraphData{persistent_id})
      .first->second;
}

static void ReportNewPromise(PromiseDependencyGraphData& data,
                             const PromiseDependencyGraphData* parent_data) {
  CHECK(!data.new_node_id);
  std::string new_node_str = StringPrintf(
      "{\"kind\":\"newPromise\",\"persistentId\":%d}", data.persistent_id);
  data.new_node_id = recordreplay::NewDependencyGraphNode(new_node_str.c_str());
  if (parent_data && parent_data->new_node_id) {
    recordreplay::AddDependencyGraphEdge(parent_data->new_node_id,
                                         data.new_node_id,
                                         "{\"kind\":\"parentPromise\"}");
  }
}

static void ReportPromiseSettled(PromiseDependencyGraphData& data) {
  if (!data.new_node_id || data.settled_node_id) {
    return;
  }
  data.settled_node_id =
      recordreplay::NewDependencyGraphNode("{\"kind\":\"promiseSettled\"}");
  recordreplay::AddDependencyGraphEdge(data.new_node_id, data.settled_node_id,
                                       "{\"kind\":\"basePromise\"}");
}

// static
void RecordReplayDependencyGraph::OnPromiseHook(Isolate* isolate,
                                                PromiseHookType type,
                                                DirectHandle<JSPromise> promise,
                                                DirectHandle<Object> parent) {
  DCHECK(ReportsPromises());
  PromiseDependencyGraphData& data =
      GetOrCreatePromiseDependencyGraphData(isolate, promise);

  switch (type) {
    case PromiseHookType::kInit: {
      ReportNewPromise(
          data, IsUndefined(*parent)
                    ? nullptr
                    : &GetOrCreatePromiseDependencyGraphData(isolate, parent));
      break;
    }
    case PromiseHookType::kResolve: {
      ReportPromiseSettled(data);
      break;
    }
    case PromiseHookType::kBefore: {
      // The job that adopts a promise has ended by the time this is set, so
      // this is the reaction that settles {promise}.
      if (data.skipped_then_promise_id) {
        data.running_skipped_then = true;
        recordreplay::BeginDependencyExecution(
            gPromiseDependencyGraphDataMap->at(data.skipped_then_promise_id)
                .new_node_id);
        break;
      }
      int node_id =
          data.settled_node_id ? data.settled_node_id : data.new_node_id;
      recordreplay::BeginDependencyExecution(node_id);
      break;
    }
    case PromiseHookType::kAfter: {
      if (data.running_skipped_then) {
        ReportPromiseSettled(
            gPromiseDependencyGraphDataMap->at(data.skipped_then_promise_id));
        data.skipped_then_promise_id = 0;
        data.running_skipped_then = false;
      }
      recordreplay::EndDependencyExecution();
      break;
    }
  }
}

// static
DirectHandle<PromiseCapability>
RecordReplayDependencyGraph::NewThrowawayCapability(
    Isolate* isolate, DirectHandle<Object> value,
    DirectHandle<Object> outer_promise) {
  DCHECK(ReportsPromises());
  DirectHandle<JSObject> throwaway = isolate->factory()->NewExternal(
      &gPromiseDependencyGraphDataMap, kFirstExternalTypeTag);

  // Awaiting a primitive also skips its wrapper promise.
  PromiseDependencyGraphData* wrapper_data = nullptr;
  if (!IsJSPromise(*value)) {
    wrapper_data = &NewSkippedPromiseDependencyGraphData();
    ReportNewPromise(*wrapper_data, &GetOrCreatePromiseDependencyGraphData(
                                        isolate, outer_promise));
    ReportPromiseSettled(*wrapper_data);
  }
  PromiseDependencyGraphData& data =
      GetOrCreatePromiseDependencyGraphData(isolate, throwaway);
  ReportNewPromise(data, wrapper_data ? wrapper_data
                                      : &GetOrCreatePromiseDependencyGraphData(
                                            isolate, value));

  DirectHandle<PromiseCapability> capability = Cast<PromiseCapability>(
      isolate->factory()->NewStruct(PROMISE_CAPABILITY_TYPE,
                                    AllocationType::kYoung));
  // Function.prototype, which does nothing when called.
  Tagged<JSFunction> no_op = isolate->native_context()->empty_function();
  capability->set_promise(*throwaway);
  capability->set_resolve(no_op);
  capability->set_reject(no_op);
  return capability;
}

// static
bool RecordReplayDependencyGraph::IsThrowaway(Isolate* isolate,
                                              Tagged<JSReceiver> object) {
  return IsJSExternalObject(object) &&
         Cast<JSExternalObject>(object)->value(
             isolate, {kFirstExternalTypeTag, kLastExternalTypeTag}) ==
             &gPromiseDependencyGraphDataMap;
}

// static
void RecordReplayDependencyGraph::OnThrowawayHook(
    Isolate* isolate, PromiseHookType type,
    DirectHandle<JSReceiver> throwaway) {
  DCHECK(ReportsPromises());
  PromiseDependencyGraphData& data =
      GetOrCreatePromiseDependencyGraphData(isolate, throwaway);
  if (type == PromiseHookType::kBefore) {
    recordreplay::BeginDependencyExecution(data.new_node_id);
  } else {
    DCHECK_EQ(type, PromiseHookType::kAfter);
    // A reaction settles its promise once the handler has returned.
    ReportPromiseSettled(data);
    recordreplay::EndDependencyExecution();
  }
}

// static
void RecordReplayDependencyGraph::OnThenableJobShortcut(
    Isolate* isolate, DirectHandle<JSPromise> promise,
    DirectHandle<JSReceiver> thenable) {
  DCHECK(ReportsPromises());
  PromiseDependencyGraphData& skipped = NewSkippedPromiseDependencyGraphData();
  ReportNewPromise(skipped,
                   &GetOrCreatePromiseDependencyGraphData(isolate, thenable));
  GetOrCreatePromiseDependencyGraphData(isolate, promise)
      .skipped_then_promise_id = skipped.persistent_id;
}

inline int HashBytes(const void* aPtr, size_t aSize) {
  int hash = 0;
  uint8_t* ptr = (uint8_t*)aPtr;
  for (size_t i = 0; i < aSize; i++) {
    hash = (((hash << 5) - hash) + ptr[i]) | 0;
  }
  return hash;
}

// Get a string describing a value which can be used in assertions.
// Only basic information about the value is obtained, to keep things fast.
std::string RecordReplayBasicValueContents(Handle<Object> value) {
  if (IsNumber(*value)) {
    double num = Object::NumberValue(*value);
    if (std::isnan(num)) {
      return "NaN";
    }
    return StringPrintf("Number %d %llu", (int)num, *(uint64_t*)&num);
  }

  if (IsBoolean(*value)) {
    return StringPrintf("Boolean %d", IsTrue(*value));
  }

  if (IsUndefined(*value)) {
    return "Undefined";
  }

  if (IsNull(*value)) {
    return "Null";
  }

  if (IsString(*value)) {
    Tagged<String> str = Cast<String>(*value);
    if (str->length() <= 200) {
      std::unique_ptr<char[]> name = str->ToCString();
      return StringPrintf("String %s", name.get());
    }
    return StringPrintf("LongString %d", str->length());
  }

  if (IsJSObject(*value)) {
    int object_id = RecordReplayObjectId(value);

    InstanceType type = Cast<JSObject>(*value)->map()->instance_type();
    const char* typeStr;
    switch (type) {
#define STRINGIFY_TYPE(TYPE) case TYPE: typeStr = #TYPE; break;
    INSTANCE_TYPE_LIST(STRINGIFY_TYPE)
#undef STRINGIFY_TYPE
    default:
      typeStr = "<unknown>";
    }
    if (!strcmp(typeStr, "JS_DATE_TYPE")) {
      Tagged<JSDate> date = Cast<JSDate>(*value);
      double time = date->value();
      return StringPrintf("Date %d %.2f", object_id, time);
    }
    if (!strcmp(typeStr, "JS_TYPED_ARRAY_TYPE")) {
      v8::Local<v8::Value> obj = v8::Utils::ToLocal(value);
      v8::Local<v8::TypedArray> tarr = obj.As<v8::TypedArray>();
      char buf[50];
      size_t written = tarr->CopyContents(buf, sizeof(buf));
      int hash = HashBytes(buf, written);
      return StringPrintf("TypedArray %d %lu %d", object_id, tarr->ByteLength(), hash);
    }
    return StringPrintf("Object %d %s", object_id, typeStr);
  }

  if (IsJSProxy(*value)) {
    return "Proxy";
  }

  return "Unknown";
}

void Debug::SetTemporaryObjectTrackingDisabled(bool disabled) {
  if (temporary_objects_) {
    temporary_objects_->disabled = disabled;
  }
}

bool Debug::GetTemporaryObjectTrackingDisabled() const {
  if (temporary_objects_) {
    return temporary_objects_->disabled;
  }
  return false;
}

void Debug::PrepareRestartFrame(JavaScriptFrame* frame,
                                int inlined_frame_index) {
  if (frame->is_optimized())
    Deoptimizer::DeoptimizeFunction(frame->function(),
                                    LazyDeoptimizeReason::kDebugger);

  thread_local_.restart_frame_id_ = frame->id();
  thread_local_.restart_inline_frame_index_ = inlined_frame_index;

  // TODO(crbug.com/1303521): A full "StepInto" is probably not needed. Get the
  // necessary bits out of PrepareSTep into a separate method or fold them
  // into Debug::PrepareRestartFrame.
  PrepareStep(StepInto);
}

}  // namespace internal

namespace i = internal;

void FunctionCallbackIsRecordingOrReplaying(const FunctionCallbackInfo<Value>& callArgs) {
  Local<Boolean> rv = Boolean::New(callArgs.GetIsolate(), recordreplay::IsRecordingOrReplaying());
  callArgs.GetReturnValue().Set(rv);
}

void FunctionCallbackRecordReplayOnConsoleAPI(const FunctionCallbackInfo<Value>& callArgs) {
  CHECK(recordreplay::IsRecordingOrReplaying());
  if (IsMainThread()) {
    i::RecordReplayOnConsoleMessage(0);
  }
}

void FunctionCallbackRecordReplaySetCommandCallback(const FunctionCallbackInfo<Value>& callArgs) {
  CHECK(recordreplay::IsRecordingOrReplaying());
  CHECK(IsMainThread());
  CHECK(!i::gCommandCallback);

  Isolate* v8isolate = callArgs.GetIsolate();
  i::gCommandCallback = new Eternal<Value>(v8isolate, callArgs[0]);
}

void FunctionCallbackRecordReplaySetClearPauseDataCallback(const FunctionCallbackInfo<Value>& callArgs) {
  CHECK(recordreplay::IsRecordingOrReplaying());
  CHECK(IsMainThread());
  CHECK(!i::gClearPauseDataCallback);

  Isolate* v8isolate = callArgs.GetIsolate();
  i::gClearPauseDataCallback = new Eternal<Value>(v8isolate, callArgs[0]);
}

#if V8_ENABLE_WEBASSEMBLY
static i::MaybeHandle<i::Script> MaybeGetDebuggedWasmScript(
    i::Isolate* isolate, Local<Value> script_id) {
  std::unique_ptr<char[]> id =
      i::Cast<i::String>(*Utils::OpenHandle(*script_id))->ToCString();
  i::Handle<i::Script> script;
  if (i::RecordReplayWasmDebugging() &&
      i::MaybeGetScript(isolate, atoi(id.get())).ToHandle(&script) &&
      script->type() == i::Script::Type::kWasm) {
    return script;
  }
  return {};
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Returns the location ({ line, column }) of a module byte offset in a wasm
// script (see RecordReplayWasmLines), or undefined for other and unknown
// scripts and when wasm isn't debugged.
void FunctionCallbackRecordReplayGetWasmLocation(
    const FunctionCallbackInfo<Value>& callArgs) {
  CHECK(recordreplay::IsRecordingOrReplaying());
  CHECK(IsMainThread());

#if V8_ENABLE_WEBASSEMBLY
  i::Isolate* isolate = reinterpret_cast<i::Isolate*>(callArgs.GetIsolate());
  i::Handle<i::Script> script;
  if (MaybeGetDebuggedWasmScript(isolate, callArgs[0]).ToHandle(&script)) {
    uint32_t offset = static_cast<uint32_t>(
        i::Object::NumberValue(*Utils::OpenHandle(*callArgs[1])));
    i::RecordReplayWasmLines::Location location =
        i::GetWasmLines(script).LocationOf(offset);
    i::Handle<i::JSObject> obj = i::NewPlainObject(isolate);
    i::SetProperty(isolate, obj, "line", location.line);
    i::SetProperty(isolate, obj, "column", location.column);
    callArgs.GetReturnValue().Set(Utils::ToLocal(obj));
  }
#endif  // V8_ENABLE_WEBASSEMBLY
}

void FunctionCallbackRecordReplayIsWasmScript(
    const FunctionCallbackInfo<Value>& callArgs) {
  CHECK(recordreplay::IsRecordingOrReplaying());
  CHECK(IsMainThread());

  bool is_wasm = false;
#if V8_ENABLE_WEBASSEMBLY
  i::Isolate* isolate = reinterpret_cast<i::Isolate*>(callArgs.GetIsolate());
  is_wasm = !MaybeGetDebuggedWasmScript(isolate, callArgs[0]).is_null();
#endif  // V8_ENABLE_WEBASSEMBLY
  callArgs.GetReturnValue().Set(is_wasm);
}

void FunctionCallbackRecordReplayIgnoreScript(const FunctionCallbackInfo<Value>& callArgs) {
  CHECK(recordreplay::IsRecordingOrReplaying());
  CHECK(IsMainThread());

  Isolate* isolate = callArgs.GetIsolate();

  i::Handle<i::Object> base = Utils::OpenHandle(*callArgs[0]);
  std::unique_ptr<char[]> name = i::Cast<i::String>(*base)->ToCString();
  int script_id = atoi(name.get());

  bool ignore = i::RecordReplayIgnoreScriptById((i::Isolate*)isolate, script_id);

  Local<Boolean> rv = Boolean::New(isolate, ignore);
  callArgs.GetReturnValue().Set(rv);
}

namespace replayio {

void SetScriptNameToURL(ScriptNameToURL callback) {
  i::gRecordReplayScriptNameToURL = callback;
}

std::vector<SourceMappedScript> GetSourceMappedScripts(Isolate* v8isolate,
                                                       int only_id) {
  CHECK(IsMainThread());
  std::vector<SourceMappedScript> scripts;
  if (!i::gRecordReplaySourceMappedScripts) {
    return scripts;
  }
  i::Isolate* isolate = reinterpret_cast<i::Isolate*>(v8isolate);
  auto string_or_empty = [&](i::Tagged<i::Object> value) {
    return Utils::ToLocal(i::direct_handle(
        IsString(value) ? i::Cast<i::String>(value)
                        : i::ReadOnlyRoots(isolate).empty_string(),
        isolate));
  };
  auto add = [&](int id) {
    i::DirectHandle<i::Script> script = i::GetScript(isolate, id);
    scripts.push_back({id, string_or_empty(script->name()),
                       string_or_empty(script->source_url()),
                       string_or_empty(script->source_mapping_url())});
  };
  if (only_id >= 0) {
    if (i::gRecordReplaySourceMappedScripts->count(only_id)) {
      add(only_id);
    }
    return scripts;
  }
  for (int id : *i::gRecordReplaySourceMappedScripts) {
    add(id);
  }
  return scripts;
}

}  // namespace replayio

void FunctionCallbackRecordReplayAssert(const FunctionCallbackInfo<Value>& callArgs) {
  if (!recordreplay::IsRecordingOrReplaying()) {
    return;
  }

  i::Handle<i::Object> value = Utils::OpenHandle(*callArgs[0]);

  // This is used when a script explicitly asserts the contents of a value, so we can do
  // more thorough checking.
  if (IsString(*value)) {
    std::unique_ptr<char[]> contents = i::Cast<i::String>(*value)->ToCString();
    size_t len = strlen(contents.get());
    if (len < 2000) {
      recordreplay::Assert("AssertValue.StringContents %s", contents.get());
    } else {
      recordreplay::AssertBytes("AssertValue.StringBytes", contents.get(), len);
    }
  } else {
    // The object IDs in these contents only match the replay's under JS value
    // asserts. Otherwise replaying processes also give IDs to generator objects
    // and promises, which recordings don't.
    std::string contents = i::RecordReplayBasicValueContents(value);
    recordreplay::Assert("AssertValue %s", contents.c_str());
  }
}

static i::Handle<i::JSMessageObject>* gCurrentErrorEvent;

extern "C" void V8RecordReplayOnErrorEvent(v8::Local<v8::Message> message) {
  if (!recordreplay::IsRecordingOrReplaying()) {
    return;
  }

  auto self = Utils::OpenHandle(*message);

  gCurrentErrorEvent = &self;
  i::RecordReplayOnConsoleMessage(self->record_replay_bookmark());
  gCurrentErrorEvent = nullptr;
}

void FunctionCallbackRecordReplayGetCurrentError(const FunctionCallbackInfo<Value>& args) {
  if (!gCurrentErrorEvent) {
    return;
  }

  i::Isolate* isolate = (i::Isolate*) args.GetIsolate();
  i::Handle<i::Object> rv = i::NewPlainObject(isolate);

  auto msg = *gCurrentErrorEvent;
  i::Handle<i::String> message =
      i::indirect_handle(i::MessageHandler::GetMessage(isolate, msg), isolate);
  i::Handle<i::Script> script(msg->script(), isolate);

  std::string url = i::RecordReplayScriptURL(*script);

  i::JSMessageObject::EnsureSourcePositionsAvailable(isolate, msg);

  i::SetProperty(isolate, rv, "message", message);
  i::SetProperty(isolate, rv, "filename", url.c_str());
  i::SetProperty(isolate, rv, "line", msg->GetLineNumber());
  i::SetProperty(isolate, rv, "column", msg->GetColumnNumber());
  i::SetProperty(isolate, rv, "scriptId", GetProtocolSourceId(isolate, script));

  args.GetReturnValue().Set(Utils::ToLocal(rv));
}

extern std::string RecordReplayGetRecordingId();

void FunctionCallbackRecordReplayGetRecordingId(const FunctionCallbackInfo<Value>& args) {
  if (!recordreplay::IsRecordingOrReplaying()) {
    return;
  }

  i::Isolate* isolate = (i::Isolate*) args.GetIsolate();

  std::string recordingId = RecordReplayGetRecordingId();
  i::Handle<i::String> rv = CStringToHandle(isolate, recordingId.c_str());
  args.GetReturnValue().Set(Utils::ToLocal(rv));
}

extern std::string RecordReplayGetCurrentExecutionPoint();
extern void RecordReplayNewCheckpointFlushed();

// When CurrentExecutionPoint has been used there isn't a guarantee that the point
// can be visited until we call NewCheckpointFlushed(). Ensure there is a timer
// running that makes sure this will be called soon if this API has been used.
static bool gHasNewCheckpointFlushedTask = false;

// How long to wait before ensuring the recording is flushed after getting the
// current execution point.
static double NewCheckpointFlushedDelaySeconds = 5.0;

void FunctionCallbackRecordReplayCurrentExecutionPoint(const FunctionCallbackInfo<Value>& args) {
  if (!recordreplay::IsRecordingOrReplaying() || !IsMainThread()) {
    return;
  }

  i::Isolate* isolate = (i::Isolate*) args.GetIsolate();

  std::string point = RecordReplayGetCurrentExecutionPoint();
  i::Handle<i::String> rv = CStringToHandle(isolate, point.c_str());
  args.GetReturnValue().Set(Utils::ToLocal(rv));

  if (!gHasNewCheckpointFlushedTask) {
    gHasNewCheckpointFlushedTask = true;

    auto task_runner = i::V8::GetCurrentPlatform()->GetForegroundTaskRunner(args.GetIsolate());
    auto task = i::MakeCancelableTask(isolate, []() {
      RecordReplayNewCheckpointFlushed();
      gHasNewCheckpointFlushedTask = false;
    });
    task_runner->PostDelayedTask(std::move(task), NewCheckpointFlushedDelaySeconds);
  }
}

// Starts a checkpoint where the program asks for one. Tests use it to put a
// known point before the execution they measure, which the execution points
// after it are then relative to. The checkpoint is flushed because the
// time-based throttle would otherwise drop one this close to the last.
void FunctionCallbackRecordReplayForceCheckpoint(const FunctionCallbackInfo<Value>& args) {
  if (!recordreplay::IsRecordingOrReplaying() || !IsMainThread()) {
    return;
  }

  // A replay evaluating this must not add a checkpoint of its own.
  if (recordreplay::IsInReplayCode("forceCheckpoint")) {
    return;
  }

  RecordReplayNewCheckpointFlushed();
}

extern size_t RecordReplayElapsedTimeMs();

void FunctionCallbackRecordReplayElapsedTimeMs(const FunctionCallbackInfo<Value>& args) {
  if (!recordreplay::IsRecordingOrReplaying()) {
    return;
  }

  Isolate* isolate = args.GetIsolate();

  size_t elapsed = RecordReplayElapsedTimeMs();
  Local<Value> elapsed_value = v8::Integer::New(isolate, elapsed);
  args.GetReturnValue().Set(elapsed_value);
}

}  // namespace v8
