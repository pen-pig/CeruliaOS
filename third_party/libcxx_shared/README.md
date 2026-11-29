# libc++ shared pointer support

Unmodified files from [LLVM libc++ 18.1.3](https://github.com/llvm/llvm-project/tree/llvmorg-18.1.3/libcxx), Apache-2.0 WITH LLVM-exception. Only the selected source is statically linked for the cooperative platform's shared/weak pointer API. It must be built with ABI-compatible libc++ 18.1.3 headers and `_LIBCPP_HAS_NO_THREADS`. This does not provide a full libc++ runtime.
