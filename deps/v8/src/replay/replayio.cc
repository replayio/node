#include "include/replayio.h"
#include "src/replay/replayio.h"

namespace v8 {
namespace replayio {

bool AreEventsAvailable() {
  return !recordreplay::AreEventsDisallowed() &&
         !recordreplay::AreEventsPassedThrough() &&
         !recordreplay::HasDivergedFromRecording();
}

static thread_local bool gConsumingBuiltinCodeCache = false;

AutoConsumeBuiltinCodeCache::AutoConsumeBuiltinCodeCache()
    : previous_(gConsumingBuiltinCodeCache) {
  gConsumingBuiltinCodeCache = recordreplay::IsRecordingOrReplaying();
}

AutoConsumeBuiltinCodeCache::~AutoConsumeBuiltinCodeCache() {
  gConsumingBuiltinCodeCache = previous_;
}

bool IsConsumingBuiltinCodeCache() { return gConsumingBuiltinCodeCache; }

}  // namespace replayio
}  // namespace v8
