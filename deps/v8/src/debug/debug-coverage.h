// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_DEBUG_DEBUG_COVERAGE_H_
#define V8_DEBUG_DEBUG_COVERAGE_H_

#include <memory>
#include <optional>
#include <vector>

#include "src/debug/debug-interface.h"
#include "src/handles/handles.h"

namespace v8 {
namespace internal {

// Forward declaration.
class CoverageInfo;
class Isolate;

struct CoverageBlock {
  CoverageBlock(int s, int e, uint32_t c) : start(s), end(e), count(c) {}
  CoverageBlock() : CoverageBlock(kNoSourcePosition, kNoSourcePosition, 0) {}

  int start;
  int end;
  uint32_t count;
};

struct CoverageFunction {
  CoverageFunction(int s, int e, uint32_t c, Handle<String> n)
      : start(s), end(e), count(c), name(n), has_block_coverage(false) {}

  bool HasNonEmptySourceRange() const { return start < end && start >= 0; }
  bool HasBlocks() const { return !blocks.empty(); }

  int start;
  int end;
  uint32_t count;
  Handle<String> name;
  // Blocks are sorted by start position, from outer to inner blocks.
  std::vector<CoverageBlock> blocks;
  bool has_block_coverage;
};

struct CoverageScript {
  // Initialize top-level function in case it has been garbage-collected.
  explicit CoverageScript(Handle<Script> s) : script(s) {}
  Handle<Script> script;
  // Functions are sorted by start position, from outer to inner function.
  std::vector<CoverageFunction> functions;
};

class Coverage : public std::vector<CoverageScript> {
 public:
  // Collecting precise coverage only works if the modes kPreciseCount or
  // kPreciseBinary is selected. The invocation count is reset on collection.
  // In case of kPreciseCount, an updated count since last collection is
  // returned. In case of kPreciseBinary, a count of 1 is returned if a
  // function has been executed for the first time since last collection.
  static std::unique_ptr<Coverage> CollectPrecise(Isolate* isolate);
  // Collecting best effort coverage always works, but may be imprecise
  // depending on selected mode. The invocation count is not reset.
  static std::unique_ptr<Coverage> CollectBestEffort(Isolate* isolate);

#if V8_ENABLE_WEBASSEMBLY
  static std::unique_ptr<Coverage> CollectWasmData(Isolate* isolate);
#endif  // V8_ENABLE_WEBASSEMBLY

  // Select code coverage mode.
  V8_EXPORT_PRIVATE static void SelectMode(Isolate* isolate,
                                           debug::CoverageMode mode);

 private:
  static std::unique_ptr<Coverage> Collect(
      Isolate* isolate, v8::debug::CoverageMode collectionMode);

  Coverage() = default;
};

// Replay's own JS, entered from C++ (a command, a bookmark's ClearPauseData),
// is not part of the program, and runs when replaying only. The invocation and
// block counts it adds would show in the coverage the program takes later.
// Puts back the counts of the precise and block coverage modes on exit.
// Best-effort coverage keeps no counts to put back.
//
// Cost while precise or block coverage is on: per entry, one int32 copy each
// way per feedback vector and per block slot, into flat buffers that grow with
// them. Coverage::Collect walks the same vectors plus every function of every
// script for each report. Without coverage: one mode check.
class V8_NODISCARD RecordReplayPreserveCoverageScope {
 public:
  explicit RecordReplayPreserveCoverageScope(Isolate* isolate);
  ~RecordReplayPreserveCoverageScope();
  RecordReplayPreserveCoverageScope(const RecordReplayPreserveCoverageScope&) =
      delete;
  RecordReplayPreserveCoverageScope& operator=(
      const RecordReplayPreserveCoverageScope&) = delete;

 private:
  Isolate* isolate_;
  debug::CoverageMode mode_;
  // Holds the CoverageInfo handles below until the scope exits.
  std::optional<HandleScope> handle_scope_;
  // Of the feedback vectors in feedback_vectors_for_profiling_tools(), which
  // only grows while the mode stays. Ones added later start at zero.
  std::vector<int32_t> invocation_counts_;
  // In block modes: every CoverageInfo, and their slots' block counts back to
  // back in the same order. Ones added later start at zero.
  std::vector<IndirectHandle<CoverageInfo>> coverage_infos_;
  std::vector<int32_t> block_counts_;
};

}  // namespace internal
}  // namespace v8

#endif  // V8_DEBUG_DEBUG_COVERAGE_H_
