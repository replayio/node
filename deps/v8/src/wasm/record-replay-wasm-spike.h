// M0 spike only (not for landing): replay-only wasm debugging experiments,
// configured by WASM_M0_REPLAY when replaying (or when not recording at all, for
// local measurements, with WASM_M0_LOCAL=1). Space separated options:
//   tierdown          debug Liftoff for all wasm (EnterDebuggingForIsolate)
//   probes            R1b: a per-function flag check before every breakable
//                     opcode of debug Liftoff code
//   arm=F:OFF[:P]     at the first wasm progress target reached at or after
//                     progress P, arm function F at module offset OFF: a
//                     breakpoint (R1a, recompile + frame patching) or, with
//                     probes, the function's probe flag (R1b)
//   log=N             print locals/operand stack/globals for the first N hits
#ifndef V8_WASM_RECORD_REPLAY_WASM_SPIKE_H_
#define V8_WASM_RECORD_REPLAY_WASM_SPIKE_H_

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "include/v8.h"

namespace v8::internal::wasm {

struct RecordReplayWasmSpike {
  bool parsed = false;
  bool active = false;
  bool tierdown = false;
  bool probes = false;
  int arm_func = -1;
  int arm_offset = 0;
  uint64_t arm_progress = 0;
  bool armed = false;
  int log = 0;
  bool tiered_down = false;
  uint64_t hits = 0;
  uint64_t probe_calls = 0;
};

inline RecordReplayWasmSpike gRecordReplayWasmSpike;
inline uint8_t gRecordReplayWasmProbeFlags[1 << 16];

uint64_t* GetRecordReplayWasmSpikeTarget();

inline RecordReplayWasmSpike& GetRecordReplayWasmSpike() {
  RecordReplayWasmSpike& s = gRecordReplayWasmSpike;
  if (s.parsed) return s;
  s.parsed = true;
  const char* env = getenv("WASM_M0_REPLAY");
  if (!env) return s;
  bool local = !recordreplay::IsRecordingOrReplaying() && getenv("WASM_M0_LOCAL");
  if (!recordreplay::IsReplaying() && !local) return s;
  s.active = true;
  s.tierdown = strstr(env, "tierdown") != nullptr;
  s.probes = strstr(env, "probes") != nullptr;
  if (s.probes) s.tierdown = true;
  if (const char* a = strstr(env, "arm=")) {
    unsigned long long p = 0;
    int n = sscanf(a, "arm=%d:%d:%llu", &s.arm_func, &s.arm_offset, &p);
    if (n < 2) s.arm_func = -1;
    s.arm_progress = p;
  }
  if (const char* l = strstr(env, "log=")) s.log = atoi(l + 4);
  // Locally (not recording), the arming progress is the target progress.
  if (local && s.arm_progress) *GetRecordReplayWasmSpikeTarget() = s.arm_progress;
  return s;
}

#define RR_SPIKE_PRINT(...)                              \
  do {                                                   \
    if (recordreplay::IsRecordingOrReplaying()) {        \
      recordreplay::Print(__VA_ARGS__);                  \
    } else {                                             \
      fprintf(stderr, __VA_ARGS__);                      \
      fprintf(stderr, "\n");                             \
    }                                                    \
  } while (0)

}  // namespace v8::internal::wasm

#endif  // V8_WASM_RECORD_REPLAY_WASM_SPIKE_H_
