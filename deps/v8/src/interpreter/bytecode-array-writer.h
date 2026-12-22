// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_INTERPRETER_BYTECODE_ARRAY_WRITER_H_
#define V8_INTERPRETER_BYTECODE_ARRAY_WRITER_H_

#include <cstring>
#include <vector>

#include "src/codegen/source-position-table.h"
#include "src/common/globals.h"
#include "src/interpreter/bytecodes.h"

namespace v8 {
namespace internal {

class BytecodeArray;
class TrustedByteArray;
class SourcePositionTableBuilder;

namespace interpreter {

class BytecodeLabel;
class BytecodeLoopHeader;
class BytecodeNode;
class BytecodeJumpTable;
class ConstantArrayBuilder;
class HandlerTableBuilder;

namespace bytecode_array_writer_unittest {
class BytecodeArrayWriterUnittest;
}  // namespace bytecode_array_writer_unittest

// Replay: what a function's bytecode was written from. A replay's bytecode
// has instrumentation sites where its recording's has none, and the writer
// leaves out a bytecode whose only effect the next one undoes unless a site is
// between the two. So offsets and indexes into the two don't compare, and the
// bytecodes the writer was given do.
struct RecordReplayBytecodeLog {
  // Each bytecode the writer was given outside of dead code, apart from the
  // instrumentation sites.
  std::vector<Bytecode> operations;
  struct Site {
    // How many of the operations were given ahead of the site.
    int operations_before;
    int index;
  };
  std::vector<Site> sites;
  // For each bytecode which was written and not left out afterwards, which of
  // the operations it is, or -1 for a site.
  std::vector<int> written;
  // While the bytecode is being generated, |written| has the bytecodes which
  // were left out as well, and this has the offset each one started at.
  std::vector<size_t> starts;
};

// Class for emitting bytecode as the final stage of the bytecode
// generation pipeline.
class V8_EXPORT_PRIVATE BytecodeArrayWriter final {
 public:
  BytecodeArrayWriter(
      Zone* zone, ConstantArrayBuilder* constant_array_builder,
      SourcePositionTableBuilder::RecordingMode source_position_mode);
  BytecodeArrayWriter(const BytecodeArrayWriter&) = delete;
  BytecodeArrayWriter& operator=(const BytecodeArrayWriter&) = delete;

  void Write(BytecodeNode* node);
  void WriteJump(BytecodeNode* node, BytecodeLabel* label);
  void WriteJumpLoop(BytecodeNode* node, BytecodeLoopHeader* loop_header);
  void WriteSwitch(BytecodeNode* node, BytecodeJumpTable* jump_table);
  void BindLabel(BytecodeLabel* label);
  void BindLoopHeader(BytecodeLoopHeader* loop_header);
  void BindJumpTableEntry(BytecodeJumpTable* jump_table, int case_value);
  void BindHandlerTarget(HandlerTableBuilder* handler_table_builder,
                         int handler_id);
  void BindTryRegionStart(HandlerTableBuilder* handler_table_builder,
                          int handler_id);
  void BindTryRegionEnd(HandlerTableBuilder* handler_table_builder,
                        int handler_id);

  void PatchJumpTableSize(BytecodeJumpTable* jump_table, int new_size);

  void SetFunctionEntrySourcePosition(int position);

  template <typename IsolateT>
  EXPORT_TEMPLATE_DECLARE(V8_EXPORT_PRIVATE)
  Handle<BytecodeArray> ToBytecodeArray(
      IsolateT* isolate, int register_count, uint16_t parameter_count,
      uint16_t max_arguments, DirectHandle<TrustedByteArray> handler_table);

  template <typename IsolateT>
  EXPORT_TEMPLATE_DECLARE(V8_EXPORT_PRIVATE)
  DirectHandle<TrustedByteArray> ToSourcePositionTable(IsolateT* isolate);

  const ZoneVector<uint8_t>& RecordReplayBytecodes() const {
    return bytecodes_;
  }
  void RecordReplaySetBytecodeLog(RecordReplayBytecodeLog* log);
  // Call this once the bytecode is generated, before reading the log.
  void RecordReplayFinishBytecodeLog();

#ifdef DEBUG
  // Returns -1 if they match or the offset of the first mismatching byte.
  int CheckBytecodeMatches(Handle<BytecodeArray> bytecode);
#endif

  bool RemainderOfBlockIsDead() const { return block_.exit_seen; }

  size_t current_bytecode_size() const { return bytecodes_.size(); }
  int size() const { return bytecodes_.size(); }
 private:
  // Maximum sized packed bytecode is comprised of a prefix bytecode,
  // plus the actual bytecode, plus the maximum number of operands times
  // the maximum operand size.
  static const size_t kMaxSizeOfPackedBytecode =
      2 * sizeof(Bytecode) +
      Bytecodes::kMaxOperands * static_cast<size_t>(OperandSize::kLast);

  // Constants that act as placeholders for jump operands to be
  // patched. These have operand sizes that match the sizes of
  // reserved constant pool entries.
  const uint32_t k8BitJumpPlaceholder = 0x7f;
  const uint32_t k16BitJumpPlaceholder =
      k8BitJumpPlaceholder | (k8BitJumpPlaceholder << 8);
  const uint32_t k32BitJumpPlaceholder =
      k16BitJumpPlaceholder | (k16BitJumpPlaceholder << 16);

  void PatchJump(size_t jump_target, size_t jump_location);
  void PatchJumpWith8BitOperand(size_t jump_location, int delta);
  void PatchJumpWith16BitOperand(size_t jump_location, int delta);
  void PatchJumpWith32BitOperand(size_t jump_location, int delta);

  void EmitBytecode(const BytecodeNode* const node);
  void EmitJump(BytecodeNode* node, BytecodeLabel* label);
  void EmitJumpLoop(BytecodeNode* node, BytecodeLoopHeader* loop_header);
  void EmitSwitch(BytecodeNode* node, BytecodeJumpTable* jump_table);
  void UpdateSourcePositionTable(const BytecodeNode* const node);

  void UpdateExitSeenInBlock(Bytecode bytecode);

  void MaybeElideLastBytecode(Bytecode next_bytecode, bool has_source_info);
  void InvalidateLastBytecode();

  void StartBasicBlock();

  ZoneVector<uint8_t>* bytecodes() { return &bytecodes_; }
  SourcePositionTableBuilder* source_position_table_builder() {
    return &source_position_table_builder_;
  }
  ConstantArrayBuilder* constant_array_builder() {
    return constant_array_builder_;
  }
  Zone* zone() { return bytecodes_.zone(); }

  ZoneVector<uint8_t> bytecodes_;
  int unbound_jumps_;
  SourcePositionTableBuilder source_position_table_builder_;
  ConstantArrayBuilder* constant_array_builder_;

  Bytecode last_bytecode_;
  size_t last_bytecode_offset_;
  bool last_bytecode_had_source_info_;
  bool elide_noneffectful_bytecodes_;

  // Replay: whether the rest of the block is dead sits next to whether the
  // bytecodes are logged, so that writing a bytecode tests both with the one
  // read it tested the first with.
  struct {
    bool exit_seen;
    bool record_replay_logging;
  } block_;
  bool ExitSeenInBlockOrRecordReplayLogging() const {
    static_assert(sizeof(block_) == sizeof(uint16_t));
    uint16_t both;
    memcpy(&both, &block_, sizeof(both));
    return both != 0;
  }

  RecordReplayBytecodeLog* record_replay_log_ = nullptr;
  void RecordReplayLogBytecode(const BytecodeNode* node);

  friend class bytecode_array_writer_unittest::BytecodeArrayWriterUnittest;
};

}  // namespace interpreter
}  // namespace internal
}  // namespace v8

#endif  // V8_INTERPRETER_BYTECODE_ARRAY_WRITER_H_
