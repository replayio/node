#include "node_binding.h"
#include "node_external_reference.h"
#include "node_internals.h"
#include "util-inl.h"
#include "v8-profiler.h"
#include "v8.h"

using v8::Array;
using v8::Context;
using v8::FunctionCallbackInfo;
using v8::Global;
using v8::Isolate;
using v8::Local;
using v8::LocalVector;
using v8::Object;
using v8::Value;

namespace node {
namespace internal_only_v8 {

class PrototypeChainHas : public v8::QueryObjectPredicate {
 public:
  PrototypeChainHas(Local<Context> context, Local<Object> search)
      : context_(context), search_(search) {}

  // What we can do in the filter can be quite limited, but looking up
  // the prototype chain is something that the inspector console API
  // queryObject() does so it is supported.
  bool Filter(Local<Object> object) override {
    Local<Context> creation_context;
    if (!object->GetCreationContext().ToLocal(&creation_context)) {
      return false;
    }
    if (creation_context != context_) {
      return false;
    }
    for (Local<Value> proto = object->GetPrototypeV2(); proto->IsObject();
         proto = proto.As<Object>()->GetPrototypeV2()) {
      if (search_ == proto) return true;
    }
    return false;
  }

 private:
  Local<Context> context_;
  Local<Object> search_;
};

// The objects with args[0] on their prototype chain that are reachable after
// a full GC. Which ones are reachable depends on when the GC ran, which a
// replay does not reproduce.
static std::vector<Global<Object>> FindObjects(
    const FunctionCallbackInfo<Value>& args) {
  std::vector<Global<Object>> out;
  if (!args[0]->IsObject()) {
    return out;
  }
  Isolate* isolate = args.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();
  PrototypeChainHas prototype_chain_has(context, args[0].As<Object>());
  isolate->GetHeapProfiler()->QueryObjects(context, &prototype_chain_has, &out);
  return out;
}

void QueryObjects(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 1);
  Isolate* isolate = args.GetIsolate();
  std::vector<Global<Object>> out = FindObjects(args);
  // The objects themselves are not replayed: a replay that finds a different
  // number of them diverges here.
  v8::recordreplay::Assert("v8.queryObjects count=%zu", out.size());
  LocalVector<Value> result(isolate);
  result.reserve(out.size());
  for (size_t i = 0; i < out.size(); ++i) {
    result.push_back(out[i].Get(isolate));
  }

  args.GetReturnValue().Set(Array::New(isolate, result.data(), result.size()));
}

// The number of objects QueryObjects() returns, as the recording has it.
void CountObjects(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 1);
  if (recordreplay::ThrowIfEventsUnavailable(args, "v8.queryObjects")) {
    return;
  }
  size_t count = v8::recordreplay::RecordReplayValue(
      "v8.queryObjects.count", FindObjects(args).size());
  args.GetReturnValue().Set(static_cast<double>(count));
}

void Initialize(Local<Object> target,
                Local<Value> unused,
                Local<Context> context,
                void* priv) {
  SetMethod(context, target, "queryObjects", QueryObjects);
  SetMethod(context, target, "countObjects", CountObjects);
}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(QueryObjects);
  registry->Register(CountObjects);
}

}  // namespace internal_only_v8
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(internal_only_v8,
                                    node::internal_only_v8::Initialize)
NODE_BINDING_EXTERNAL_REFERENCE(
    internal_only_v8, node::internal_only_v8::RegisterExternalReferences)
