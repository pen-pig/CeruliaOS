#include "runtime_pages.h"
#include <stdlib.h>
#include <string.h>
#include <v8-platform.h>
#include <v8.h>

static void line(const char *s) {
  cerulia_call3(1, 1, (uintptr_t)s, strlen(s));
  cerulia_call3(1, 1, (uintptr_t) "\n", 1);
}
struct Platform : v8::Platform {
  void CallOnBackgroundThread(v8::Task *, ExpectedRuntime) override { abort(); }
  void CallOnForegroundThread(v8::Isolate *, v8::Task *) override { abort(); }
};
struct Allocator : v8::ArrayBuffer::Allocator {
  void *Allocate(size_t n) override { return calloc(1, n); }
  void *AllocateUninitialized(size_t n) override { return malloc(n); }
  void Free(void *p, size_t) override { free(p); }
};
static int evaluate(v8::Isolate *i, int n) {
  v8::Isolate::Scope isolate(i);
  v8::HandleScope handles(i);
  auto ctx = v8::Context::New(i);
  if (ctx.IsEmpty())
    return 4;
  v8::Context::Scope context(ctx);
  ctx->Global()->Set(v8::String::NewFromUtf8(i, "n"), v8::Integer::New(i, n));
  const char source[] = "var m=new Map();m.set('c',n*n);"
                        "var a=[];for(var j=1;j<=n;j++)a.push(j);"
                        "JSON.stringify({sum:a.reduce(function(x,y){return "
                        "x+y},0),square:m.get('c'),"
                        "match:/^Cer/.test('Cerulia')})";
  v8::TryCatch caught;
  auto prog = v8::Script::Compile(v8::String::NewFromUtf8(i, source));
  if (prog.IsEmpty())
    return 5;
  auto result = prog->Run();
  if (result.IsEmpty()) {
    v8::String::Utf8Value error(caught.Exception());
    if (*error)
      line(*error);
    return 6;
  }
  v8::String::Utf8Value text(result);
  if (!*text)
    return 7;
  line(*text);
  return 0;
}
extern "C" int engine(int n) {
  line(v8::V8::GetVersion());
  Platform platform;
  Allocator allocator;
  const char flags[] =
      "--predictable --no-opt --max-semi-space-size=1 --max-old-space-size=24";
  v8::V8::SetFlagsFromString(flags, sizeof(flags) - 1);
  v8::V8::SetArrayBufferAllocator(&allocator);
  v8::V8::InitializePlatform(&platform);
  if (!v8::V8::Initialize())
    return 2;
  auto i = v8::Isolate::New();
  if (!i)
    return 3;
  int result = evaluate(i, n);
  i->Dispose();
  v8::V8::Dispose();
  v8::V8::ShutdownPlatform();
  return result;
}
// Run V8 on a private 2 MiB stack above a guard page.
extern "C" int on_stack(void *end, int n);
asm(".text\n.globl on_stack\non_stack:\n"
    "push %ebp; mov %esp,%ebp; mov 8(%ebp),%esp; sub $12,%esp;"
    "push 12(%ebp); call engine; mov %ebp,%esp; pop %ebp; ret");
extern "C" int main(int argc, char **argv, char **) {
  int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
  if (caps < 0 || !(caps & RUNTIME_CAP_SSE2) || !(caps & RUNTIME_CAP_VM_PAGE_ALLOCATOR))
    return 77;
  int n = 0;
  if (argc != 2 || !*argv[1])
    return 1;
  for (const char *p = argv[1]; *p; p++) {
    if (*p < '0' || *p > '9' || n >= 1000) // 0..9999; never accept source text
      return 1;
    n = n * 10 + (*p - '0');
  }
  const unsigned bytes = 2 * 1024 * 1024;
  char *base = (char *)cerulia_pages_reserve(bytes + 4096, 4096, nullptr);
  if (!base)
    return 8;
  if (cerulia_pages_commit(base + 4096, bytes, 0)) {
    cerulia_pages_release(base);
    return 8;
  }
  int result = on_stack(base + 4096 + bytes, n);
  cerulia_pages_release(base);
  return result;
}
