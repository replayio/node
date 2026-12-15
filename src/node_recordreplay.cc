// Replay's node integration: loading the record/replay driver at startup and
// the process binding's record/replay methods.

#include "env-inl.h"
#include "inspector_agent.h"
#include "node.h"
#include "node_buffer.h"
#include "node_external_reference.h"
#include "node_file_utils.h"
#include "node_internals.h"
#include "node_url.h"
#include "path.h"
#include "replayio.h"
#include "simdjson.h"
#include "util-inl.h"
#include "v8-inspector.h"
#include "v8.h"
#include "v8-wasm-trap-handler-posix.h"

#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

static const char* AnnotationHookJSName = "recordreplay.annotationHook";

namespace v8 {

extern void FunctionCallbackIsRecordingOrReplaying(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayOnConsoleAPI(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplaySetCommandCallback(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplaySetClearPauseDataCallback(const FunctionCallbackInfo<Value>& callArgs);
extern void FunctionCallbackRecordReplayIgnoreScript(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayAssert(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayGetCurrentError(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayGetRecordingId(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayCurrentExecutionPoint(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayElapsedTimeMs(const FunctionCallbackInfo<Value>& args);
extern void FunctionCallbackRecordReplayForceCheckpoint(const FunctionCallbackInfo<Value>& args);

}

namespace node {

using v8::Context;
using v8::FunctionCallbackInfo;
using v8::Isolate;
using v8::Local;
using v8::NewStringType;
using v8::Object;
using v8::V8;
using v8::Value;

static void (*gRecordReplayAttach)(const char* buildId);
static void (*gRecordReplayRecordCommandLineArguments)(int*, char***);
static size_t (*gRecordReplayMaxOldSpaceMb)();
static void (*gRecordReplaySaveRecording)(const char* dir);
static void (*gRecordReplayRememberRecording)();
static void (*gRecordReplayAddMetadata)(const char* metadata);
static void (*gRecordReplayFinishRecording)();
static void (*gBeginCallbackRegion)();
static void (*gEndCallbackRegion)();
static void (*gMarkNextDlopenAsAddon)(const char* name);
static bool (*gIsInsideInterceptedCallback)();
static const char* (*gRecordReplayGetRecordingId)();
static char* (*gGetUnusableRecordingReason)();
static void* (*gJSONCreateString)(const char*);
static void* (*gJSONCreateArray)(size_t, void**);
static void* (*gJSONCreateObject)(size_t, const char**, void**);
static char* (*gJSONToString)(void*);
static void (*gJSONFree)(void*);
static bool (*gSetSignalFaultCallback)(bool (*)(int, void*, void*));

namespace recordreplay {

static bool gRecordingFinished;

bool IsRecordingFinished() {
  return gRecordingFinished;
}

void BeginCallbackRegion() {
  if (v8::recordreplay::IsRecordingOrReplaying()) {
    gBeginCallbackRegion();
  }
}

void EndCallbackRegion() {
  if (v8::recordreplay::IsRecordingOrReplaying()) {
    gEndCallbackRegion();
  }
}

void MarkNextDlopenAsAddon(const char* name) {
  if (v8::recordreplay::IsRecordingOrReplaying()) {
    gMarkNextDlopenAsAddon(name);
  }
}

bool IsInsideInterceptedCallback() {
  return v8::recordreplay::IsRecordingOrReplaying() &&
         gIsInsideInterceptedCallback();
}

bool AreEventsAvailable() {
  return v8::recordreplay::IsRecordingOrReplaying() &&
         !v8::recordreplay::AreEventsDisallowed() &&
         !v8::recordreplay::HasDivergedFromRecording();
}

bool AreEventsRecorded() {
  return AreEventsAvailable() && !v8::recordreplay::AreEventsPassedThrough();
}

bool AreEventsUnavailable() {
  return v8::recordreplay::IsRecordingOrReplaying() && !AreEventsAvailable();
}

namespace {

struct ReplayedCodeCache;

struct CodeCacheBufferRef {
  ReplayedCodeCache* cache;
  v8::Global<v8::ArrayBuffer> buffer;
  std::list<CodeCacheBufferRef>::iterator position;
};

struct ReplayedCodeCache {
  std::string recorded;
  std::string replayed;
  // The JS buffers that got the recorded bytes, held weakly.
  std::list<CodeCacheBufferRef> buffers;
  bool unreferenced = false;
  std::list<ReplayedCodeCache*>::iterator unreferenced_position;

  size_t size() const { return recorded.size() + replayed.size(); }
};

// The code caches this thread serialized while replaying, by the recorded
// bytes JS got in their place. One is kept while JS holds a buffer it got
// with those bytes. JS can also pass a copy of the bytes back, so once no such
// buffer is left the cache is kept further, up to a budget of bytes, past which
// the oldest go. All are dropped when the thread's environment is torn down,
// as the replay linker runs no destructors of thread-locals. Buffers are
// collected at different times in different replaying processes, so past the
// budget, whether a copy still finds the replay's cache can differ between
// them. A buffer whose contents were transferred to another ArrayBuffer counts
// as dropped.
struct ReplayedCodeCaches {
  static constexpr size_t kMaxUnreferencedBytes = 64 * 1024 * 1024;
  std::unordered_map<std::string_view, std::unique_ptr<ReplayedCodeCache>>
      by_recorded_bytes;
  // Caches serialized until RecordReplayKeepCodeCacheFor gets the buffer JS is
  // handed with their recorded bytes, newest last. They stay out of the budget
  // meanwhile, so that nothing evicts them first. JS a site runs in between,
  // such as a setter, can serialize more, and those are done with once the
  // site gets its buffer. A site that fails leaves its cache here, so only a
  // few of the newest are kept.
  static constexpr size_t kMaxPending = 16;
  std::vector<std::unique_ptr<ReplayedCodeCache>> pending;
  std::list<ReplayedCodeCache*> unreferenced;
  size_t unreferenced_bytes = 0;
};
thread_local ReplayedCodeCaches* gReplayedCodeCaches = nullptr;

ReplayedCodeCaches* ReplayedCodeCachesOfThisThread() {
  if (gReplayedCodeCaches == nullptr) {
    v8::Isolate* isolate = v8::Isolate::GetCurrent();
    Environment* env = isolate && isolate->InContext()
                           ? Environment::GetCurrent(isolate)
                           : nullptr;
    if (env == nullptr) {
      return nullptr;
    }
    gReplayedCodeCaches = new ReplayedCodeCaches();
    env->AddCleanupHook(
        [](void*) {
          delete gReplayedCodeCaches;
          gReplayedCodeCaches = nullptr;
        },
        nullptr);
  }
  return gReplayedCodeCaches;
}

void MarkUnreferenced(ReplayedCodeCaches* caches, ReplayedCodeCache* cache) {
  cache->unreferenced = true;
  cache->unreferenced_position =
      caches->unreferenced.insert(caches->unreferenced.end(), cache);
  caches->unreferenced_bytes += cache->size();
  while (caches->unreferenced_bytes >
             ReplayedCodeCaches::kMaxUnreferencedBytes &&
         caches->unreferenced.size() > 1) {
    ReplayedCodeCache* oldest = caches->unreferenced.front();
    caches->unreferenced.pop_front();
    caches->unreferenced_bytes -= oldest->size();
    caches->by_recorded_bytes.erase(
        caches->by_recorded_bytes.find(oldest->recorded));
  }
}

void RememberReplayedCodeCache(const uint8_t* recorded,
                               size_t recorded_length,
                               const uint8_t* replayed,
                               size_t replayed_length) {
  ReplayedCodeCaches* caches = ReplayedCodeCachesOfThisThread();
  if (caches == nullptr) {
    return;
  }
  if (caches->pending.size() == ReplayedCodeCaches::kMaxPending) {
    caches->pending.erase(caches->pending.begin());
  }
  auto cache = std::make_unique<ReplayedCodeCache>();
  cache->recorded.assign(reinterpret_cast<const char*>(recorded),
                         recorded_length);
  cache->replayed.assign(reinterpret_cast<const char*>(replayed),
                         replayed_length);
  caches->pending.push_back(std::move(cache));
}

}  // namespace

std::unique_ptr<v8::ScriptCompiler::CachedData> RecordReplayCodeCache(
    std::unique_ptr<v8::ScriptCompiler::CachedData> cached_data,
    bool may_be_passed_back) {
  if (!AreEventsRecorded()) {
    return cached_data;
  }
  if (!v8::recordreplay::RecordReplayValue("RecordReplayCodeCache.produced",
                                           cached_data != nullptr)) {
    return nullptr;
  }
  int length = static_cast<int>(v8::recordreplay::RecordReplayValue(
      "RecordReplayCodeCache.length", cached_data ? cached_data->length : 0));
  if (!v8::recordreplay::IsReplaying()) {
    v8::recordreplay::RecordReplayBytes(
        "RecordReplayCodeCache.data",
        const_cast<uint8_t*>(cached_data->data),
        length);
    return cached_data;
  }
  uint8_t* data = new uint8_t[length];
  v8::recordreplay::RecordReplayBytes("RecordReplayCodeCache.data", data,
                                      length);
  // Another thread can make the replay diverge meanwhile, and the read then
  // leaves the buffer as it was.
  if (v8::recordreplay::HasDivergedFromRecording()) {
    delete[] data;
    return cached_data;
  }
  if (cached_data && may_be_passed_back) {
    RememberReplayedCodeCache(
        data, length, cached_data->data, cached_data->length);
  }
  return std::make_unique<v8::ScriptCompiler::CachedData>(
      data, length, v8::ScriptCompiler::CachedData::BufferOwned);
}

void RecordReplayKeepCodeCacheFor(Environment* env,
                                  v8::Local<v8::Object> buffer) {
  if (gReplayedCodeCaches == nullptr || !v8::recordreplay::IsReplaying()) {
    return;
  }
  std::string_view bytes(Buffer::Data(buffer), Buffer::Length(buffer));
  std::unique_ptr<ReplayedCodeCache> pending;
  auto& pending_caches = gReplayedCodeCaches->pending;
  for (size_t i = pending_caches.size(); i-- > 0;) {
    if (pending_caches[i]->recorded == bytes) {
      pending = std::move(pending_caches[i]);
      pending_caches.resize(i);
      break;
    }
  }
  auto it = gReplayedCodeCaches->by_recorded_bytes.find(bytes);
  if (it == gReplayedCodeCaches->by_recorded_bytes.end()) {
    if (!pending) {
      return;
    }
    it = gReplayedCodeCaches->by_recorded_bytes
             .emplace(pending->recorded, std::move(pending))
             .first;
  }
  ReplayedCodeCache* cache = it->second.get();
  if (cache->unreferenced) {
    gReplayedCodeCaches->unreferenced.erase(cache->unreferenced_position);
    gReplayedCodeCaches->unreferenced_bytes -= cache->size();
    cache->unreferenced = false;
  }
  CodeCacheBufferRef& ref = cache->buffers.emplace_back();
  ref.cache = cache;
  ref.position = std::prev(cache->buffers.end());
  ref.buffer.Reset(env->isolate(), buffer.As<v8::Uint8Array>()->Buffer());
  ref.buffer.SetWeak(
      &ref,
      [](const v8::WeakCallbackInfo<CodeCacheBufferRef>& info) {
        CodeCacheBufferRef* ref = info.GetParameter();
        ReplayedCodeCache* cache = ref->cache;
        ref->buffer.Reset();
        cache->buffers.erase(ref->position);
        if (cache->buffers.empty()) {
          MarkUnreferenced(gReplayedCodeCaches, cache);
        }
      },
      v8::WeakCallbackType::kParameter);
}

v8::ScriptCompiler::CachedData* RecordReplayConsumedCodeCache(
    v8::ScriptCompiler::CachedData* cached_data) {
  // A buffer past INT_MAX bytes narrows to a negative length, which goes to V8
  // unchanged, as it does while recording.
  if (!cached_data || cached_data->length <= 0 ||
      gReplayedCodeCaches == nullptr || !v8::recordreplay::IsReplaying()) {
    return cached_data;
  }
  const auto& caches = gReplayedCodeCaches->by_recorded_bytes;
  auto it = caches.find(
      std::string_view(reinterpret_cast<const char*>(cached_data->data),
                       cached_data->length));
  if (it == caches.end()) {
    return cached_data;
  }
  const std::string& replayed = it->second->replayed;
  delete cached_data;
  uint8_t* data = new uint8_t[replayed.size()];
  memcpy(data, replayed.data(), replayed.size());
  return new v8::ScriptCompiler::CachedData(
      data,
      static_cast<int>(replayed.size()),
      v8::ScriptCompiler::CachedData::BufferOwned);
}

bool ThrowIfEventsUnavailable(v8::Isolate* isolate,
                              const char* operation_name) {
  if (!AreEventsUnavailable()) {
    return false;
  }
  std::string message = std::string("Cannot replay operation ") +
                         operation_name + " because it was not recorded.";
  v8::HandleScope handle_scope(isolate);
  isolate->ThrowException(
      v8::Exception::TypeError(OneByteString(isolate, message.c_str())));
  return true;
}

bool ThrowIfEventsUnavailable(Environment* env, const char* operation_name) {
  return ThrowIfEventsUnavailable(env->isolate(), operation_name);
}

bool ThrowIfEventsUnavailable(const v8::FunctionCallbackInfo<v8::Value>& args,
                              const char* operation_name) {
  return ThrowIfEventsUnavailable(Environment::GetCurrent(args),
                                  operation_name);
}

} // namespace recordreplay

void RecordReplayFinishRecording() {
  // Once per process: a failed execve has finished it before exit does.
  if (gRecordReplayFinishRecording && !recordreplay::gRecordingFinished) {
    gRecordReplayFinishRecording();
    recordreplay::gRecordingFinished = true;

    // If specified via the environment, append the recording ID to a file.
    const char* env = getenv("RECORD_REPLAY_RECORDING_ID_FILE");
    if (env) {
      // Don't add the recording ID when the recording is unusable.
      char* reason = gGetUnusableRecordingReason();
      if (reason) {
        free(reason);
        return;
      }

      FILE* file = fopen(env, "a");
      if (file) {
        const char* recordingId = gRecordReplayGetRecordingId();
        fprintf(file, "%s\n", recordingId);
        fclose(file);
      } else {
        fprintf(stderr, "Error: Could not open %s for adding recording ID", env);
      }
    }
  }
}

template <typename Src, typename Dst>
static inline void CastPointer(const Src src, Dst* dst) {
  static_assert(sizeof(Src) == sizeof(uintptr_t), "bad size");
  static_assert(sizeof(Dst) == sizeof(uintptr_t), "bad size");
  memcpy((void*)dst, (const void*)&src, sizeof(uintptr_t));
}

template <typename T>
static void RecordReplayLoadSymbol(void* handle, const char* name, T& function) {
  void* sym = dlsym(handle, name);
  if (!sym) {
    fprintf(stderr, "Could not find %s in Record Replay driver.\n", name);
    return;
  }

  CastPointer(sym, &function);
}

extern char gBuildId[];
extern char gRecordReplayDriver[];
extern int gRecordReplayDriverSize;

// Adds the metadata {property: value} and frees value.
static void AddMetadata(const char* property, void* value) {
  void* object = gJSONCreateObject(1, &property, &value);
  char* objectStr = gJSONToString(object);
  gRecordReplayAddMetadata(objectStr);

  free(objectStr);
  gJSONFree(object);
  gJSONFree(value);
}

static void AddArgvMetadata(int argc, char** argv) {
  std::vector<void*> handles;
  for (int i = 1; i < argc; i++) {
    handles.push_back(gJSONCreateString(argv[i]));
  }
  AddMetadata("argv", gJSONCreateArray(handles.size(), handles.data()));
  for (void* handle : handles) {
    gJSONFree(handle);
  }
}

// The first positional argument, the script, names the recording. A relative
// path is kept as given, an absolute one is reduced to its last component.
static std::string RecordingTitle(const std::vector<std::string>& args) {
  if (args.size() < 2) {
    return "node";
  }
  if (!IsAbsoluteFilePath(args[1])) {
    return args[1];
  }
  std::filesystem::path path(args[1]);
  if (!path.has_filename()) {
    path = path.parent_path();
  }
  return path.filename().string();
}

// Upload tools prefer the title over one derived from the argv metadata,
// which has node's own options in it.
void AddRecordReplayTitle(const std::vector<std::string>& args) {
  if (!v8::recordreplay::IsRecordingOrReplaying() ||
      !gRecordReplayAddMetadata) {
    return;
  }
  AddMetadata("title", gJSONCreateString(RecordingTitle(args).c_str()));
}

static void* OpenDriverHandle() {
  const char* driver = getenv("RECORD_REPLAY_DRIVER");
  bool temporaryDriver = false;

  if (!driver) {
    const char* tmpdir = getenv("TMPDIR");
    if (!tmpdir) {
      tmpdir = "/tmp";
    }

    char filename[1024];
    snprintf(filename, sizeof(filename), "%s/recordreplay.so-XXXXXX", tmpdir);
    int fd = mkstemp(filename);
    if (fd < 0) {
      fprintf(stderr, "mkstemp failed, can't create driver.\n");
      return nullptr;
    }

    int nbytes = write(fd, gRecordReplayDriver, gRecordReplayDriverSize);
    if (nbytes != gRecordReplayDriverSize) {
      fprintf(stderr, "write to driver temporary file failed, can't create driver.\n");
      return nullptr;
    }

    temporaryDriver = true;
    driver = strdup(filename);
    close(fd);
  }

  void* handle = dlopen(driver, RTLD_LAZY);

  if (temporaryDriver) {
    unlink(driver);
  }

  return handle;
}

static bool TryHandleWebAssemblyTrap(int signo, void* info, void* context) {
  return v8::TryHandleWebAssemblyTrapPosix(
      signo, static_cast<siginfo_t*>(info), context);
}

// Whether V8 may rely on its WebAssembly trap handler, instead of bounds checks,
// while recording or replaying. The driver offers faults to it before treating
// them as crashes, and a replay follows the recording's decision.
//
// Each WebAssembly memory then reserves 8 GiB, or 16 GiB if it is 64 bit, of
// address space. Under an address space limit a recording could fail a
// reservation which its replay doesn't, because those mappings aren't
// recorded, so a limited recording keeps the bounds checks.
bool RecordReplayEnableWasmTrapHandler() {
  // getrlimit is recorded, so it is called whatever the driver returned, which
  // isn't.
  struct rlimit lim;
  bool unlimited =
      getrlimit(RLIMIT_AS, &lim) == 0 && lim.rlim_cur == RLIM_INFINITY;
  bool enable =
      gSetSignalFaultCallback(TryHandleWebAssemblyTrap) && unlimited;
  return v8::recordreplay::RecordReplayValue("RecordReplayEnableWasmTrapHandler",
                                             enable);
}

// The driver can give the JS heap a different old space limit when recording
// and when replaying, e.g. to make the replay's GC run at other points. It is
// applied as a V8 flag after the command line's, which it overrides, so that
// the arguments (and process.execArgv) stay the same when replaying.
void ApplyRecordReplayMaxOldSpace() {
  if (!v8::recordreplay::IsRecordingOrReplaying()) {
    return;
  }
  size_t mb = gRecordReplayMaxOldSpaceMb();
  if (!mb) {
    return;
  }
  std::string flag = "--max-old-space-size=" + std::to_string(mb);
  V8::SetFlagsFromString(flag.c_str(), flag.size());
}

// x64 codegen selects on two CPUID leaf 7 sub-leaf 1 features, AVX-VNNI and
// AVX-VNNI-INT8, which it reads from whichever CPU the process is running on.
// Left alone they make a replay generate different code than the recording
// did, and the wasm relaxed dot products are where that shows: with either
// feature the op becomes one vpdpbssd or vpdpbusd, and without them a
// saturating vpmaddubsw and pmaddwd pair. The three disagree once the i7
// operand's high bit is set, and they differ in length, which moves when
// Liftoff asks to tier up even when the results agree.
//
// Recording the leaf would not fix this. It would make both sides agree about
// what the CPU had, but these features gate whether an instruction may be
// emitted at all, so a recording from a machine with AVX-VNNI would have the
// replay emit vpdpbusd or vpdpbssd on a host that need not implement it,
// trading a divergence for an illegal instruction. A replay runs wherever
// there is capacity and cannot be promised to be as new as every recording's
// machine. Turning both features off for recording and replaying alike is what
// makes the generated code the same, whatever either CPU can do: the only ops
// affected are those dot products, and the operands that tell the lowerings
// apart are the ones the opcodes leave implementation-defined, so no
// conforming program can see which one it got.
//
// This runs before V8::Initialize(), which is what probes the CPU, and like
// the old space limit above it is applied as a V8 flag after the command
// line's so that the arguments stay the same when replaying.
void ApplyRecordReplayCpuFeatures() {
  if (!v8::recordreplay::IsRecordingOrReplaying()) {
    return;
  }
  static const char kFlags[] = "--no-enable-avx-vnni --no-enable-avx-vnni-int8";
  V8::SetFlagsFromString(kFlags, sizeof(kFlags) - 1);
}

// The options that build a single executable application from the config they
// name. A config with "useSnapshot" builds a V8 startup snapshot in this
// process (sea::GenerateSnapshotForSEA).
static const char* const kSeaConfigOptions[] = {"--build-sea",
                                                "--experimental-sea-config"};

// Whether the SEA config at `path` sets "useSnapshot", as
// sea::ParseSingleExecutableConfig reads it. Errors are left to that parse to
// report: a config it rejects builds nothing. Only a regular file is read: a
// pipe (/dev/stdin, <(...)) read here would be empty for that parse.
static bool SeaConfigUsesSnapshot(const char* path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error)) {
    return false;
  }
  std::string config;
  if (ReadFileSync(path, &config) != 0) {
    return false;
  }
  simdjson::ondemand::parser parser;
  simdjson::ondemand::document document;
  simdjson::ondemand::object object;
  if (parser.iterate(simdjson::pad(config)).get(document) ||
      document.get_object().get(object)) {
    return false;
  }
  bool use_snapshot = false;
  for (auto field : object) {
    std::string_view key;
    if (field.unescaped_key().get(key)) {
      return false;
    }
    if (key == "useSnapshot") {
      bool value;
      if (field.value().get_bool().get(value)) {
        return false;
      }
      use_snapshot |= value;
    }
  }
  return use_snapshot;
}

// Whether `arg` starts with `option`, read as node's option parser reads option
// names: after the leading "--", `_` is `-` (OptionsParser::Parse,
// node_options-inl.h).
static bool OptionNameStartsWith(const char* arg, const char* option) {
  for (size_t i = 0; option[i]; i++) {
    char c = i >= 2 && arg[i] == '_' ? '-' : arg[i];
    if (c != option[i]) {
      return false;
    }
  }
  return true;
}

// The config path an argument names when it is `option`, in its --opt=value or
// --opt value form, else nullptr.
static const char* OptionValue(int argc, char** argv, int i,
                               const char* option) {
  if (!OptionNameStartsWith(argv[i], option)) {
    return nullptr;
  }
  size_t length = strlen(option);
  if (argv[i][length] == '=') {
    return argv[i] + length + 1;
  }
  if (argv[i][length] == '\0' && i + 1 < argc) {
    return argv[i + 1];
  }
  return nullptr;
}

// Whether the command line asks node to build a V8 startup snapshot, which is
// not recorded (see InitializeRecordReplay). --build-snapshot,
// --build-snapshot-config and the SEA options are not allowed in NODE_OPTIONS,
// so the command line is their only source, and node only parses it later:
// this runs before the driver rewrites the arguments for a replay. Every
// argument is looked at, so a program whose own arguments contain them is not
// recorded either.
static bool BuildingStartupSnapshot(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    // Covers --build-snapshot-config, which implies --build-snapshot, in both
    // its --opt=value and --opt value forms.
    if (OptionNameStartsWith(argv[i], "--build-snapshot")) {
      return true;
    }
    for (const char* option : kSeaConfigOptions) {
      const char* config = OptionValue(argc, argv, i, option);
      if (config && SeaConfigUsesSnapshot(config)) {
        return true;
      }
    }
  }
  return false;
}

void InitializeRecordReplay(int* pargc, char*** pargv) {
  if (getenv("RECORD_REPLAY_DONT_RECORD")) {
    return;
  }

  // Building a startup snapshot cannot be recorded. While recording, every
  // script that compiles is kept in an eternal handle so the debugger can find
  // it again, and V8's snapshot serializer requires every eternal, global and
  // traced handle alive at serialization to have been registered for
  // serialization, so the build dies in CheckGlobalAndEternalHandles. Eternal
  // handles cannot be released, and the registry they belong to is process
  // state that no snapshot carries, so there is nothing to register them as.
  //
  // An invalidated recording is not enough: invalidating discards a recording
  // but leaves the instrumentation that creates those handles running, so the
  // build still dies. The driver is not loaded at all instead, which also means
  // nothing can report the reason, so it is said here. Processes started from
  // the snapshot record as usual.
  if (BuildingStartupSnapshot(*pargc, *pargv)) {
    fprintf(stderr,
            "Building a V8 startup snapshot is not recorded.\n");
    return;
  }

  void* handle = OpenDriverHandle();

  if (!handle) {
    fprintf(stderr, "Loading Record Replay driver failed (%s).\n", dlerror());
    return;
  }

  RecordReplayLoadSymbol(handle, "RecordReplayAttach", gRecordReplayAttach);
  RecordReplayLoadSymbol(handle, "RecordReplayRecordCommandLineArguments",
                         gRecordReplayRecordCommandLineArguments);
  RecordReplayLoadSymbol(handle, "RecordReplayMaxOldSpaceMb",
                         gRecordReplayMaxOldSpaceMb);
  RecordReplayLoadSymbol(handle, "RecordReplaySaveRecording", gRecordReplaySaveRecording);
  RecordReplayLoadSymbol(handle, "RecordReplayRememberRecording", gRecordReplayRememberRecording);
  RecordReplayLoadSymbol(handle, "RecordReplayAddMetadata", gRecordReplayAddMetadata);
  RecordReplayLoadSymbol(handle, "RecordReplayFinishRecording", gRecordReplayFinishRecording);
  RecordReplayLoadSymbol(handle, "RecordReplayGetRecordingId", gRecordReplayGetRecordingId);
  RecordReplayLoadSymbol(handle, "RecordReplayGetUnusableRecordingReason", gGetUnusableRecordingReason);
  RecordReplayLoadSymbol(handle, "RecordReplayBeginCallbackRegion", gBeginCallbackRegion);
  RecordReplayLoadSymbol(handle, "RecordReplayEndCallbackRegion", gEndCallbackRegion);
  RecordReplayLoadSymbol(handle, "RecordReplayMarkNextDlopenAsAddon", gMarkNextDlopenAsAddon);
  RecordReplayLoadSymbol(handle, "RecordReplayIsInsideInterceptedCallback",
                         gIsInsideInterceptedCallback);
  RecordReplayLoadSymbol(handle, "RecordReplayJSONCreateString", gJSONCreateString);
  RecordReplayLoadSymbol(handle, "RecordReplayJSONCreateArray", gJSONCreateArray);
  RecordReplayLoadSymbol(handle, "RecordReplayJSONCreateObject", gJSONCreateObject);
  RecordReplayLoadSymbol(handle, "RecordReplayJSONToString", gJSONToString);
  RecordReplayLoadSymbol(handle, "RecordReplayJSONFree", gJSONFree);
  RecordReplayLoadSymbol(handle, "RecordReplaySetSignalFaultCallback",
                         gSetSignalFaultCallback);

  if (gRecordReplayAttach && gRecordReplayFinishRecording) {
    gRecordReplayAttach(gBuildId);
    gRecordReplayRecordCommandLineArguments(pargc, pargv);
    v8::recordreplay::SetRecordingOrReplaying(handle);
    v8::replayio::SetScriptNameToURL(inspector::RecordReplayScriptNameToURL);

    if (gRecordReplaySaveRecording) {
      gRecordReplaySaveRecording(nullptr);
    }

    gRecordReplayRememberRecording();

    if (gRecordReplayAddMetadata) {
      AddArgvMetadata(*pargc, *pargv);
    }
  }
}

namespace process {

static void RecordReplayLog(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.Length() == 1 && args[0]->IsString() &&
        "must be called with a single string");
  Utf8Value text(args.GetIsolate(), args[0]);
  v8::recordreplay::Print("%s", text.ToString().c_str());
}

static void RecordReplayAreEventsUnavailable(
    const FunctionCallbackInfo<Value>& args) {
  args.GetReturnValue().Set(recordreplay::AreEventsUnavailable());
}

// Function to invoke on CDP responses and events.
static v8::Eternal<v8::Function>* gCDPMessageCallback;

// Never destroyed: process.exit() skips Environment destruction, so a
// process-owned session would be destroyed during static destruction, after
// V8's platform has been disposed. Disconnecting it earlier, at exit, would run
// node's own inspector teardown (e.g. turning network tracking off), which the
// recording, where the session normally never connects, doesn't do. node's exit
// callbacks also run when the program signals itself (process.kill), after
// which the program may carry on and the replay keep using the session.
static inspector::InspectorSession* gRecordReplayInspectorSession = nullptr;

static void RecordReplaySetCDPMessageCallback(const FunctionCallbackInfo<Value>& args) {
  CHECK(!gCDPMessageCallback);
  Isolate* isolate = args.GetIsolate();
  CHECK(args[0]->IsFunction());
  Local<v8::Function> callback = args[0].As<v8::Function>();
  gCDPMessageCallback = new v8::Eternal<v8::Function>(isolate, callback);

  // Replay's session connects only when a command needs it (see
  // RecordReplaySendCDPMessage), which normally happens only when replaying,
  // as in Chromium.
  // What has to happen at the same point on both sides happens here.
  Environment* env = Environment::GetCurrent(args);
  env->inspector_agent()->RecordReplayCreateClient();
}

class RecordReplaySessionDelegate : public inspector::InspectorSessionDelegate {
 public:
  void SendMessageToFrontend(const v8_inspector::StringView& message) override {
    v8::replayio::AutoMarkReplayCode mark;
    v8::replayio::AutoDisallowEvents disallow(
        "RecordReplay_SendMessageToFrontend");
    CHECK(v8::IsMainThread());

    if (recordreplay::IsRecordingFinished()) {
      return;
    }

    CHECK(gCDPMessageCallback);

    Isolate* isolate = v8::Isolate::GetCurrent();
    v8::HandleScope scope(isolate);

    Local<Context> context = isolate->GetCurrentContext();

    // The inspector hands protocol messages over as Latin-1 as well as UTF-16,
    // so let node's own conversion pick the factory that matches each one.
    Local<Value> arg = ToV8Value(context, message, isolate).ToLocalChecked();
    Local<v8::Function> callback = gCDPMessageCallback->Get(isolate);
    v8::MaybeLocal<Value> rv = callback->Call(context, v8::Undefined(isolate), 1, &arg);
    CHECK(!rv.IsEmpty());
  }
};

static void RecordReplaySendCDPMessage(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.Length() == 1 && args[0]->IsString() &&
        "must be called with a single string");
  Utf8Value message(args.GetIsolate(), args[0]);

  if (!gRecordReplayInspectorSession) {
    Environment* env = Environment::GetCurrent(args);
    gRecordReplayInspectorSession =
        env->inspector_agent()
            ->RecordReplayConnect(
                std::make_unique<RecordReplaySessionDelegate>())
            .release();
  }

  std::string nmessage(message.ToString());
  v8_inspector::StringView messageView((const uint8_t*)nmessage.c_str(), nmessage.length());
  {
    v8::replayio::AutoMarkReplayCode mark;
    v8::replayio::AutoDisallowEvents disallow("RecordReplaySendCDPMessage");
    gRecordReplayInspectorSession->Dispatch(messageView);
  }
}

// Called from javascript.
// `recordreplay.annotationHook(kind, contents)`
// Since this function is called from userland JS, we avoid assertions.
// We don't want flawed uses of the API to crash the recording.
static void RecordReplayAnnotationHook(
    const FunctionCallbackInfo<Value>& args) {
  if (!(args.Length() >= 2 && args[0]->IsString())) {
    v8::recordreplay::Print("[RuntimeError] %s called with incorrect arguments",
                            AnnotationHookJSName);
    return;
  }

  v8::Isolate* isolate = args.GetIsolate();
  v8::Local<v8::Object> payload = v8::Object::New(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  payload->Set(context, v8::String::NewFromUtf8(isolate, "message").ToLocalChecked(), args[1]).Check();

  v8::Local<v8::String> json;
  if (!v8::JSON::Stringify(context, payload).ToLocal(&json)) {
    v8::recordreplay::Print(
        "[RuntimeError] %s contents failed to json stringify",
        AnnotationHookJSName);
    return;
  }

  v8::String::Utf8Value kind(args.GetIsolate(), args[0]);
  v8::String::Utf8Value contents(args.GetIsolate(), json);
  v8::recordreplay::OnAnnotation(*kind, *contents);
}

// Network capture for the recording's Network panel
// (lib/internal/recordreplay/network.js). It runs on the main thread only, as
// in Chromium: worker threads aren't debuggable in Replay, so their requests
// aren't reported.
static void RecordReplayNetworkKeys(const FunctionCallbackInfo<Value>& args) {
  if (!v8::recordreplay::IsRecordingOrReplaying("notify-network") ||
      !v8::IsMainThread()) {
    return;
  }
  Isolate* isolate = args.GetIsolate();
  auto keys = v8::ObjectTemplate::New(isolate);
  for (const char* name : {"http", "undici", "fetch"}) {
    keys->Set(isolate, name, v8::Private::New(isolate));
  }
  args.GetReturnValue().Set(
      keys->NewInstance(isolate->GetCurrentContext()).ToLocalChecked());
}

// Registers a request at the current execution point, which becomes the point
// the request was made at.
static void RecordReplayNetworkRequest(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString());
  Utf8Value id(args.GetIsolate(), args[0]);
  uint64_t bookmark = v8::recordreplay::NewBookmark();
  v8::recordreplay::OnNetworkRequest(*id, "http", bookmark);
}

// While replaying, the driver asks for the event's contents from inside this
// call, with Target.getCurrentNetworkRequestEvent.
static void RecordReplayNetworkRequestEvent(
    const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString());
  Utf8Value id(args.GetIsolate(), args[0]);
  v8::recordreplay::OnNetworkRequestEvent(*id);
}

static void RecordReplayNetworkStreamStart(
    const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString() && args[1]->IsString() && args[2]->IsString());
  Isolate* isolate = args.GetIsolate();
  Utf8Value id(isolate, args[0]);
  Utf8Value kind(isolate, args[1]);
  Utf8Value parent_id(isolate, args[2]);
  v8::recordreplay::OnNetworkStreamStart(*id, *kind, *parent_id);
}

// While replaying, the driver asks for the chunk's bytes from inside this
// call, with Target.getCurrentNetworkStreamData.
static void RecordReplayNetworkStreamData(
    const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString() && args[1]->IsNumber() && args[2]->IsNumber());
  Utf8Value id(args.GetIsolate(), args[0]);
  size_t offset = args[1].As<v8::Number>()->Value();
  size_t length = args[2].As<v8::Number>()->Value();
  v8::recordreplay::OnNetworkStreamData(*id, offset, length, 0);
}

// The innermost frame of the program's own code on the current stack, as a
// protocol RequestInitiator ({ url, line, column }), or undefined. Node's
// scripts ("node:..." URLs) are skipped, so the frame is the call that made
// the request. It walks V8's stack itself, so the program's
// Error.prepareStackTrace and Error.stackTraceLimit aren't involved.
static void RecordReplayNetworkInitiator(
    const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();
  // Enough for the frames of Replay's command handling, undici's dispatch and
  // node's own wrappers above the program's.
  constexpr int kMaxFrames = 200;
  Local<v8::StackTrace> trace = v8::StackTrace::CurrentStackTrace(
      isolate, kMaxFrames, v8::StackTrace::kDetailed);
  for (int i = 0; i < trace->GetFrameCount(); i++) {
    Local<v8::StackFrame> frame = trace->GetFrame(isolate, i);
    Local<v8::String> name = frame->GetScriptNameOrSourceURL();
    if (name.IsEmpty() || name->Length() == 0) {
      continue;
    }
    Utf8Value url(isolate, name);
    if (strncmp(*url, "node:", 5) == 0) {
      continue;
    }
    Local<Object> initiator = Object::New(isolate);
    initiator->Set(context, FIXED_ONE_BYTE_STRING(isolate, "url"), name).Check();
    // The protocol's line is 1-based and its column 0-based.
    initiator
        ->Set(context, FIXED_ONE_BYTE_STRING(isolate, "line"),
              v8::Integer::New(isolate, frame->GetLineNumber()))
        .Check();
    initiator
        ->Set(context, FIXED_ONE_BYTE_STRING(isolate, "column"),
              v8::Integer::New(isolate, frame->GetColumn() - 1))
        .Check();
    args.GetReturnValue().Set(initiator);
    return;
  }
}

// The scripts Replay collects source maps for (see
// lib/internal/recordreplay/sourcemap.js), each with the URL that
// Debugger.scriptParsed reports, which Replay knows the script by too: its
// sourceURL comment, or else its name as a URL (see
// inspector::RecordReplayScriptNameToURL).
static void RecordReplayGetSourceMappedScripts(
    const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();
  // Given a script id, only that script, if it has a source map.
  int only_id = args[0]->IsInt32() ? args[0].As<v8::Int32>()->Value() : -1;
  std::vector<v8::replayio::SourceMappedScript> scripts =
      v8::replayio::GetSourceMappedScripts(isolate, only_id);
  v8::LocalVector<Value> result(isolate);
  for (const v8::replayio::SourceMappedScript& script : scripts) {
    Local<Value> url = script.source_url;
    if (script.source_url->Length() == 0) {
      Utf8Value name(isolate, script.name);
      url = ToV8Value(context,
                      inspector::RecordReplayScriptNameToURL(*name))
                .ToLocalChecked();
    }
    Local<v8::Name> names[] = {
        FIXED_ONE_BYTE_STRING(isolate, "scriptId"),
        FIXED_ONE_BYTE_STRING(isolate, "url"),
        FIXED_ONE_BYTE_STRING(isolate, "sourceMapURL"),
    };
    Local<Value> values[] = {
        ToV8Value(context, std::to_string(script.id)).ToLocalChecked(),
        url,
        script.source_mapping_url,
    };
    result.push_back(
        Object::New(isolate, v8::Null(isolate), names, values, 3));
  }
  args.GetReturnValue().Set(
      v8::Array::New(isolate, result.data(), result.size()));
}

void InitializeRecordReplayMethods(Environment* env, Local<Object> target) {
  Local<Context> context = env->context();
  SetMethod(context, target, "isRecordingOrReplaying",
            v8::FunctionCallbackIsRecordingOrReplaying);
  SetMethod(context, target, "recordReplayLog", RecordReplayLog);
  SetMethod(context, target, "recordReplayAreEventsUnavailable",
            RecordReplayAreEventsUnavailable);
  SetMethod(context, target, "recordReplayOnConsoleAPI",
            v8::FunctionCallbackRecordReplayOnConsoleAPI);
  SetMethod(context, target, "recordReplaySetCommandCallback",
            v8::FunctionCallbackRecordReplaySetCommandCallback);
  SetMethod(context, target, "recordReplaySetClearPauseDataCallback",
            v8::FunctionCallbackRecordReplaySetClearPauseDataCallback);
  SetMethod(context, target, "recordReplayIgnoreScript",
            v8::FunctionCallbackRecordReplayIgnoreScript);
  SetMethod(context, target, "recordReplayAssert",
            v8::FunctionCallbackRecordReplayAssert);
  SetMethod(context, target, "recordReplayGetCurrentError",
            v8::FunctionCallbackRecordReplayGetCurrentError);
  SetMethod(context, target, "recordReplayGetSourceMappedScripts",
            RecordReplayGetSourceMappedScripts);
  SetMethod(context, target, "recordReplaySetCDPMessageCallback",
            RecordReplaySetCDPMessageCallback);
  SetMethod(context, target, "recordReplaySendCDPMessage",
            RecordReplaySendCDPMessage);
  SetMethod(context, target, "recordReplayRecordingId",
            v8::FunctionCallbackRecordReplayGetRecordingId);
  SetMethod(context, target, "recordReplayCurrentExecutionPoint",
            v8::FunctionCallbackRecordReplayCurrentExecutionPoint);
  SetMethod(context, target, "recordReplayElapsedTimeMs",
            v8::FunctionCallbackRecordReplayElapsedTimeMs);
  SetMethod(context, target, "recordReplayForceCheckpoint",
            v8::FunctionCallbackRecordReplayForceCheckpoint);
  SetMethod(context, target, "recordReplayAnnotationHook",
            RecordReplayAnnotationHook);
  SetMethod(context, target, "recordReplayNetworkKeys",
            RecordReplayNetworkKeys);
  SetMethod(context, target, "recordReplayNetworkRequest",
            RecordReplayNetworkRequest);
  SetMethod(context, target, "recordReplayNetworkRequestEvent",
            RecordReplayNetworkRequestEvent);
  SetMethod(context, target, "recordReplayNetworkStreamStart",
            RecordReplayNetworkStreamStart);
  SetMethod(context, target, "recordReplayNetworkStreamData",
            RecordReplayNetworkStreamData);
  SetMethod(context, target, "recordReplayNetworkInitiator",
            RecordReplayNetworkInitiator);
}

void RegisterRecordReplayExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(v8::FunctionCallbackIsRecordingOrReplaying);
  registry->Register(RecordReplayLog);
  registry->Register(RecordReplayAreEventsUnavailable);
  registry->Register(v8::FunctionCallbackRecordReplayOnConsoleAPI);
  registry->Register(v8::FunctionCallbackRecordReplaySetCommandCallback);
  registry->Register(v8::FunctionCallbackRecordReplaySetClearPauseDataCallback);
  registry->Register(v8::FunctionCallbackRecordReplayIgnoreScript);
  registry->Register(v8::FunctionCallbackRecordReplayAssert);
  registry->Register(v8::FunctionCallbackRecordReplayGetCurrentError);
  registry->Register(RecordReplayGetSourceMappedScripts);
  registry->Register(RecordReplaySetCDPMessageCallback);
  registry->Register(RecordReplaySendCDPMessage);
  registry->Register(v8::FunctionCallbackRecordReplayGetRecordingId);
  registry->Register(v8::FunctionCallbackRecordReplayCurrentExecutionPoint);
  registry->Register(v8::FunctionCallbackRecordReplayElapsedTimeMs);
  registry->Register(v8::FunctionCallbackRecordReplayForceCheckpoint);
  registry->Register(RecordReplayAnnotationHook);
  registry->Register(RecordReplayNetworkKeys);
  registry->Register(RecordReplayNetworkRequest);
  registry->Register(RecordReplayNetworkRequestEvent);
  registry->Register(RecordReplayNetworkStreamStart);
  registry->Register(RecordReplayNetworkStreamData);
  registry->Register(RecordReplayNetworkInitiator);
}

}  // namespace process
}  // namespace node
