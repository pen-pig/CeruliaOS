# V8 public page allocator API

`include/` contains unmodified public V8 headers from
[V8 9172040972f8859c52faca4cad2c0eb54fb673c9](https://chromium.googlesource.com/v8/v8/+/9172040972f8859c52faca4cad2c0eb54fb673c9/include/),
the V8 revision specified by
[Chromium 82bd795da61f0e080e53c38503a3a74e0857fc86 DEPS](https://chromium.googlesource.com/chromium/src/+/82bd795da61f0e080e53c38503a3a74e0857fc86/DEPS).
`LICENSE` is the original V8 license. `SHA256SUMS` identifies each input.
Only the public API is vendored. The engine, compiler, builtins and snapshots
are not built by the Cerulia guest adapter.
