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
class JavaScriptFrame;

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

// A replay can end at the progress increment which enters a function or
// resumes a generator, with that function's frame on the stack. The recording
// ran out of memory before it got there, in a builtin about to call the
// function or in the arguments of the call. The frame has no point in the
// recording, so it is left out of the frames the driver unwinds at the end and
// of the frames a pause there shows. Says whether the innermost function of
// the stack's innermost JavaScript frame is such a function.
//
// A replay which ends the moment it reaches its recording's last progress
// value (see kRecordReplayAbortFramesUnknown) isn't watching, and keeps the
// frame whose increment it ended at: the recording was in that function.
//
// The frame's own position doesn't say whether its increment is the one which
// reached that value or one which would pass it. A recording which ran out of
// memory in an interrupt its function's entry increment ran, such as a
// callback near the heap limit which allocates, was in the function, and the
// replay leaves it out all the same.
//
// A pause asks this for every frame, because its own commands' frames are
// above the program's. A frame further down which is at its entry increment
// with JavaScript above it, which an interrupt ran there, is then left out of
// the pause's frames while the driver, which only asks for the innermost
// frame, counted it.
bool RecordReplayAbortWatchLeavesOutInnermostFunction(Isolate* isolate,
                                                      JavaScriptFrame* frame);

// The sites a replay which is past its recording's abort point can end at.
bool RecordReplayIsStopSite(const char* kind);

// A replay which ends at a site its recording didn't get to leaves that site's
// frame at a position the recording was never at. Gives the position the
// recording left the frame at instead, if the frame is that frame: the step
// the recording ended in where that is known, and else where the frame was
// when the replay reached its recording's last progress value.
bool RecordReplayAbortFrameSourcePosition(Isolate* isolate,
                                          JavaScriptFrame* frame,
                                          int* position);
// For a replay which RecordReplayIsPastAbortPoint said is past its abort point
// and which the driver didn't end there, because events are disallowed. The
// frame which was at the site can be gone by the time it does end.
void RecordReplayAbortPointNotReached();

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
