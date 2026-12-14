#include "include/replayio.h"
#include "src/replay/replayio.h"

namespace v8 {
namespace replayio {

bool AreEventsAvailable() {
  return !recordreplay::AreEventsDisallowed() &&
         !recordreplay::AreEventsPassedThrough() &&
         !recordreplay::HasDivergedFromRecording();
}

static const char* gBuildId = "";

void SetBuildId(const char* build_id) { gBuildId = build_id; }

const char* BuildId() { return gBuildId; }

}  // namespace replayio
}  // namespace v8
