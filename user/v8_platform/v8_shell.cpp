/* Compile-check against the pinned engine headers. Linking this entry
 * requires a Cerulia-target V8 library with embedded startup data. */
#include <v8.h>
#include "runtime_crt.h"
#include "cooperative_platform.h"

namespace {
constexpr char script[] =
    "JSON.stringify({sum:[1,2,3,4,5].reduce((a,b)=>a+b,0),"
    "map:new Map([['Cerulia',42]]).get('Cerulia')})";

void output(const char *s, unsigned n) {
    cerulia_call3(1, 1, reinterpret_cast<uintptr_t>(s), n);
}

int run_script(v8::Isolate *isolate, cerulia::CooperativeV8Platform &platform) {
    v8::Isolate::Scope entered(isolate);
    v8::HandleScope handles(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope active(context);
    v8::TryCatch caught(isolate);
    auto source = v8::String::NewFromUtf8Literal(isolate, script);
    v8::Local<v8::Script> program;
    v8::Local<v8::Value> value;
    if (!v8::Script::Compile(context, source).ToLocal(&program) ||
        !program->Run(context).ToLocal(&value)) return 3;
    isolate->PerformMicrotaskCheckpoint();
    while (platform.PumpOne()) isolate->PerformMicrotaskCheckpoint();
    v8::String::Utf8Value text(isolate, value);
    if (!*text) return 4;
    output(*text, text.length());
    output("\n", 1);
    return 0;
}
}  // namespace

extern "C" int main(int, char **, char **) {
    if (!cerulia::CooperativeV8Platform::Available()) return 77;
    cerulia::CooperativeV8Platform platform;
    v8::V8::SetFlagsFromString("--jitless --single-threaded");
    v8::V8::InitializePlatform(&platform);
    if (!v8::V8::Initialize()) {
        v8::V8::DisposePlatform();
        return 2;
    }
    auto alloc = std::unique_ptr<v8::ArrayBuffer::Allocator>(
        v8::ArrayBuffer::Allocator::NewDefaultAllocator());
    v8::Isolate::CreateParams options;
    options.array_buffer_allocator = alloc.get();
    auto *isolate = v8::Isolate::New(options);
    int result = isolate ? run_script(isolate, platform) : 2;
    if (isolate) isolate->Dispose();
    v8::V8::Dispose();
    v8::V8::DisposePlatform();
    return result;
}
