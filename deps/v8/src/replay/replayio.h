#ifndef V8_REPLAY_REPLAYIO_H_
#define V8_REPLAY_REPLAYIO_H_

namespace v8 {
namespace replayio {

// Whether the current point replays, so that values can be recorded/replayed
// and ids handed out consistently.
bool AreEventsAvailable();

// The embedder's build, or empty (see SetBuildId).
const char* BuildId();

// Whether this thread is in an AutoConsumeBuiltinCodeCache scope while
// recording or replaying.
bool IsConsumingBuiltinCodeCache();

}  // namespace replayio
}  // namespace v8

#endif  // V8_REPLAY_REPLAYIO_H_
