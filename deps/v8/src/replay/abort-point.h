// Copyright 2026 Record Replay Inc. All rights reserved.

#ifndef V8_REPLAY_ABORT_POINT_H_
#define V8_REPLAY_ABORT_POINT_H_

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "include/v8.h"
#include "src/base/macros.h"
#include "src/common/globals.h"
#include "src/handles/handles.h"

namespace v8 {
namespace internal {

class Isolate;

// What a recording which runs out of heap says about where its main thread
// is, and how a replay ends there. See abort-point.cc.

void RecordReplayGetAbortFrame(Isolate* isolate, int* depth,
                               uint64_t* location);

// Whether bytecode is generated with a replay's variables in contexts, and
// whether it is generated with a replay's instrumentation sites. These are
// inline so that compiling costs what it did when nothing is replaying.
bool RecordReplayBytecodeFormMovesVariables();
bool RecordReplayBytecodeFormHasSites();
inline bool RecordReplayMovesVariablesForReplay() {
  return recordreplay::IsReplaying() &&
         RecordReplayBytecodeFormMovesVariables();
}
inline bool RecordReplayInstrumentsBytecodeForReplay() {
  return recordreplay::IsReplaying() && RecordReplayBytecodeFormHasSites();
}

extern std::atomic<bool> gRecordReplayAbortWatch;
void RecordReplayAbortWatchCallback(size_t frame_depth,
                                    uint64_t frame_location);
bool RecordReplayIsPastAbortPoint(Isolate* isolate);

// A replay which ends at a site its recording didn't get to leaves that site's
// frame at a position the recording was never at. Gives the position of the
// step the recording ended in instead, if the frame at the frame pointer is
// that frame.
bool RecordReplayAbortFrameSourcePosition(Address frame_pointer, int* position);

// A replay can end with an exception set and on its way to its handler, at an
// event the recording didn't get to between a throw and its handler: the
// assertion Isolate::set_exception makes, or one in a region with events
// disallowed, which ends the replay once they are allowed again. A pause at
// the final checkpoint then has
// the frames as the throw found them. Its commands run without the exception
// and its message, which are put back afterwards and aren't reported to them:
// the recording never threw it.
//
// Commands only run in a replay, and only one which ended at its abort point
// has an exception set when one runs. The message is kept apart from it: a
// throw sets its message first, and the replay can end in between.
class V8_NODISCARD RecordReplayAbortPointExceptionScope {
 public:
  explicit RecordReplayAbortPointExceptionScope(Isolate* isolate);
  ~RecordReplayAbortPointExceptionScope();

 private:
  Isolate* isolate_;
  Handle<Object> exception_;
  Handle<Object> message_;
};

}  // namespace internal
}  // namespace v8

#endif  // V8_REPLAY_ABORT_POINT_H_
