# Chromium 原生移植：前置条件和验收

目标是在 CeruliaOS 内运行 Chromium 的渲染器、JavaScript 和网络路径；由 Windows、代理或远程浏览器渲染不算。保留现有 Browser 作为轻量阅读入口；不把它的阅读模式通过视为现代网站可用。

## 桌面快捷方式与 CI

- 默认 `build_and_test.bat`、`build_and_test_ninja.bat`（含 build-only 和 VMware），以及 `build_and_test.sh`，都会调用与 CI 相同的 `tools/build_chromium_port.py`，使用 Zig 0.15.1、NASM 和 i386 ELF 链接器构建 `temp/chromium/bin` 下的三个原生组件。Windows 不需要额外安装 WSL 或 Visual C++ 来编译这些 ELF；系统的 Rust 宿主工具链要求不变。若明确只想构建系统，可设置 `EZOS_SKIP_CHROMIUM=1`。
- 默认构建使用 Zig 0.15.1 自带的 C/C++ 声明及其 libc++ shared/weak pointer 实现，不链接宿主 CRT、运行库或动态加载器。下面单独调试旧工具入口的命令仍使用 libc++ 18。
- 在 CeruliaOS 桌面双击 **Chromium**：管理员从挂载数据卷的 `/CHROMIUM.ELF` 启动；普通用户从自己的主目录启动同名文件，不会回退到管理员文件。须由用户安装可信的 Cerulia/i386 静态 ELF。目前系统镜像不包含 Chromium 可执行文件；未安装或装载失败时会显示提示，不会启动内置 Browser 作为替代。
- CI 的 `chromium` job 复用主构建已校验的 BIOS/USB 镜像，单独构建 Skia skcms 和 V8 两个适配探针，并测试桌面快捷方式。产物 `chromium-port-components` 不是完整 Chromium，也不能重命名为 `CHROMIUM.ELF` 当浏览器用。系统发布只依赖主构建。

## 已运行的 Chromium 组件：Skia skcms

已把 Chromium `DEPS` 固定版本所用的 [Skia skcms](../third_party/skcms/README.md) 编译成 Cerulia/i686 的 Ring 3 应用。它解析 RGB ICC、做颜色空间转换并把像素写成 PPM；未引入外部浏览器、宿主渲染或 Linux 运行库。正式的 Chromium 启动门槛仍是 `content_shell` 能执行 Blink、V8 并渲染本地 HTML/CSS/JS；本组件不是该门槛。

在有 Clang、NASM、支持 ELF i386 的链接器的构建机上：

```sh
mkdir -p temp/chromium-skcms
EZOS_NASM=nasm EZOS_LD=ld python3 tools/build_chromium_skcms.py -o temp/chromium-skcms/SKCMS.ELF
python3 tests/test_chromium_skcms.py --elf temp/chromium-skcms/SKCMS.ELF \
  --image os-image.bin --usb-image usb-image.bin --artifacts temp/chromium-skcms/qemu
```

程序和输入放到客体可读取的数据卷上，在 CeruliaOS shell 中运行：

```text
exec /SKCMS.ELF /IN.RGBA /NEW.PPM 64 64 /P2.ICC
```

最后一个参数也可取 `srgb` 或 `linear`；输入是紧密排列的 RGBA8，PPM 输出不含 alpha，不覆盖已有文件。可接受的输入大小受现有 Cerulia 单文件句柄容量约束。QEMU 分别从无 SSE 的 BIOS 和 x64 UEFI xHCI U 盘启动；校验客体写出的实际文件，而不是只检查程序回显。CI 的这一项可独立于整套 Chromium 构建运行。

## 为什么不能把 Linux 版拷进来

- `kernel/elf.c` 加载 i386 静态 ELF32 `ET_EXEC`，没有动态加载器，也不是 Linux 系统调用 ABI。旧程序仍可用 4–8 MiB 窗口；更大程序可链接到 `0x10000000–0x3fffffff` 的独立映像窗（768 MiB 虚拟地址），初始栈仍用旧地址。映像页表在未发布的进程目录里按需创建，装载不再改写内核的 PD[1]。
- FAT/exFAT 按簇读取 ELF 到分散的物理页，不再需要连续的文件缓冲；ELF 的 `PT_LOAD` 和 `fork` 的私有段副本也可跨不连续的物理页区间。exFAT 支持读取 [NoFatChain 连续文件和 ValidDataLength 之后的零填充](https://learn.microsoft.com/en-us/windows/win32/fileio/exfat-specification)，不等于支持修改这类连续扩展区。加载仍需完整文件快照，完成后释放；其他文件系统保留连续缓冲回退。高地址窗不代表有 768 MiB 可用内存；加载器会拒绝与固件、显存和设备映射冲突的段。
- 已支持按 CPU 能力开放 x87、SSE、SSE2，并在任务切换时隔离 XMM/MXCSR；旧 CPU 仍用 x87。应用通过 `SYS_RUNTIME_CAPS` 读取系统实际开放的能力。Rust、Zig 和内置 WebJS 仍走无 SSE 基线，未开启 AVX/XSAVE。
- 用户态需要经过验证的 Clang/libc++ 目标、虚拟内存映射、线程及线程局部存储、时间和事件等待、共享内存及进程间通信。现有 `fork`、管道和套接字是起点，不等于完整 POSIX 或 Chromium 平台。
- Chromium 的 [Ozone](https://chromium.googlesource.com/chromium/src/+/main/docs/ozone_overview.md) 可以接软件帧缓冲、键鼠和剪贴板，但不是 libc、系统调用或浏览器进程隔离的替代品。[官方 Linux 构建说明](https://chromium.googlesource.com/chromium/src/+/main/docs/linux/build_instructions.md) 也只指导构建 Linux 目标，不会生成 CeruliaOS 应用。

## 已落地的原生 ABI

`user/runtime_abi.h` 定义的是 Cerulia i686 的 `int 0x80` ABI，不是 Linux ABI：

| 调用 | 能力 |
| --- | --- |
| `SYS_RUNTIME_CAPS` | 返回 x87/SSE/SSE2、匿名 VM、共享映射、手动 GS 和静态 ELF TLS、工作线程、原子字等待、宽 ELF 窗和 ELF 分散页装载能力位。新任务获得清空的浮点上下文；`fork` 继承当前上下文，之后父子各自保存。 |
| `SYS_VM_ALLOC` | 在 128 MiB 虚拟地址窗内分配匿名内存，与预留区共用地址空间；实际页帧不必连续且初始清零。传入 `RUNTIME_VM_SHARED` 可由 `fork` 后的父子进程共享。主线程和工作线程都可以添加新映射。 |
| `SYS_VM_RESERVE` / `SYS_VM_COMMIT` | 支持按对齐预留虚拟地址，不分配数据页或页表；可要求精确地址，但不替换任何现有映射。在预留区内按页提交指定子区间，初始清零，已提交页不会被覆盖。 |
| `SYS_VM_PROTECT_RANGE` / `SYS_VM_DECOMMIT` | 修改预留区中已经提交的子区间的读写属性，或释放子区间的物理内存但保留虚拟地址。释放后不可访问，重新提交时清零。仅主线程且无活跃工作线程时可以执行。 |
| `SYS_VM_PROTECT` / `SYS_VM_RELEASE` | 改整段的只读/可写属性，或释放整段；不接受中间地址。保护与释放后刷新 TLB。 |
| `SYS_TLS_SET` | 无 ELF TLS 的程序可显式配置最多 1 MiB 的 GS 数据窗口；`(0,0)` 清除。它不是 Linux 的 `set_thread_area`，有自动 ELF TLS 的任务不能用它覆盖 GS 基址。 |
| `SYS_WAIT_WORD` / `SYS_WAKE_WORD` | 对匿名映射中的一个对齐 32 位字做比较后等待、按同一物理字唤醒。在同进程内可使用私人映射，跨进程仍需共享映射。超时以毫秒计，0 不设超时；等待结果分别为 0 唤醒、1 值已不同、2 超时、-1 无效。唤醒全部当前等待者，不修改字值，成功返回 0；调用者应自行更新并重查条件。 |
| `SYS_THREAD_CREATE` / `SYS_THREAD_JOIN` / `SYS_THREAD_EXIT` / `SYS_GETTID` | 进程主任务可在相同页目录创建 Ring 3 工作线程。每个线程有独立栈、GS TLS、调度上下文和 TID；`GETPID` 相同。只能由所属主任务 join；主任务退出会取消其阻塞或正在执行的工作线程，再回收地址空间。 |
| `SYS_THREAD_STACK_BYTES` | 主任务查询工作栈最少需分配的字节数，包含本 ELF 的 TLS 保留区。无 TLS 时为 16 KiB。 |
| `SYS_ATOMIC_WAIT32` / `SYS_ATOMIC_WAKE32` | 普通 ELF 全局变量、栈和匿名映射可用作等待字。限量唤醒返回实际唤醒的数量，已超时的等待者不计入。键来自物理页；两进程的相同私有虚拟地址不会串线。 |
| `SYS_MONOTONIC_MS` | 返回自启动以来的 64 位 PIT 毫秒计数，低位回绕时仍连续；用于等待截止时间，不是 UTC 或经过校准的真实时钟。 |
| `SYS_REALTIME_MS` | 用启动 RTC 读数加 64 位单调时间估算 Unix 毫秒，与单调时钟分开。默认 CMOS 保存 UTC；保存本地时间的机器用 `RTC_CMOS_UTC_OFFSET_MINUTES` 指定实际偏移。RTC 无效则返回失败，不假报时间。 |

`fork` 独立复制私人映射。共享映射的权限按进程分别管理；释放当前映射或退出不会使其他进程的映射失效，最后一个持有者关闭后才回收。它没有可向无亲缘进程传递的文件描述符或命名对象。

完整的 BIOS E820 或 UEFI 内存图可以开放 64–256 MiB 范围内已确认、已映射的 RAM；不完整的固件交接不开放扩展区。显存、ACPI/固件保留区、48–64 MiB 的内核窗口不加入扩展池。匿名映射和 ELF 加载可组合多个已准入的物理区间。128 MiB 是匿名虚拟地址窗而非内存保证；映入其中的固件设备区间不提供给用户。初始栈和静态 TLS 模板仍为连续的小块分配。

当前工作线程可以添加匿名映射，仍不开放 fd 或套接字；只有主线程能创建或 join 工作线程。有工作线程存活时不允许释放匿名映射、更改其权限或 `fork`，避免用户栈和阻塞等待地址失效。线程使用系统现有的任务槽，不是 POSIX 线程。

使用 `user/user.ld` 链接静态 i386 `ET_EXEC`、按 local-exec 模型编译的 C `__thread` 和 C++ `thread_local` 可自动使用 ELF TLS。内核读取 [gABI 定义的 PT_TLS 模板](https://gabi.xinuos.com/v42/elf/07-pheader.html#thread-local-storage)，按 [i386 local-exec 布局](https://www.akkadia.org/drepper/tls.pdf) 在 GS 线程指针之前复制 `.tdata`、清零 `.tbss`。首线程和新工作线程从原模板初始化；`fork` 复制调用线程当前的 TLS 值。只支持单模块模板（最多 64 KiB、对齐至多 4 KiB），没有动态 TLS、共享库加载或完整 libc TCB。

较大的程序可在 `ld -m elf_i386 -T user/user.ld` 前加入 `--defsym=__cerulia_image_base=0x10000000`（例如 `ld -m elf_i386 --defsym=__cerulia_image_base=0x10000000 -T user/user.ld -o app.elf app.o`）。不传该参数就保留旧的链接地址。freestanding 编译和静态链接仅是起点，还需确保没有未定义外部符号、`PT_INTERP` 或 `PT_DYNAMIC`。

### Chromium 固定版本的 V8 页分配器接口

`user/v8_platform/page_allocator.cpp` 实现 [Chromium 固定的 V8 PageAllocator](../third_party/v8_page_api/README.md) 公共 C++ 接口，不是同名替身。QEMU 可通过上游类的虚函数调用 Cerulia 的预留、跨区间权限变更、撤销提交和尾部释放。设为不可访问保留已有数据；撤销提交释放物理页，恢复后清零。内存不足不部分覆盖已有页面，工作线程提交失败也能撤销空预留。

它只支持私有数据页。不支持 JIT 执行权限、共享内存句柄或原地扩容；确定性的地址提示不提供 ASLR。仍无文件映射、按缺页惰性提交或 NX，有活跃工作线程时不允许破坏已有映射。这个探针只编译上游公共 API，**没有链接 V8 引擎、Ignition 或 Blink**。

Ubuntu 24.04 的 Clang + libc++ 18 构建机可执行：

```sh
mkdir -p temp/v8-page-allocator
EZOS_NASM=nasm EZOS_LD=ld python3 tools/build_v8_page_probe.py -o temp/v8-page-allocator/V8PAGES.ELF
python3 tests/test_runtime_pages.py --v8 --elf temp/v8-page-allocator/V8PAGES.ELF \
  --log-dir temp/v8-page-allocator
```

libc++ 和系统 C 头在此只用于声明及模板，不链接宿主运行库。基础 VM 可另用 `python tests/test_runtime_pages.py --clang clang --log-dir temp/runtime-pages` 测试。

### V8 最小壳的平台入口

`CooperativeV8Platform` 实现同一个上游版本的 `Platform`、`TaskRunner` 与 `JobHandle` 公共接口；接入 Cerulia 的单调时钟、RTC 推算时间、定时休眠与页分配。它只供离线单 isolate 的 `--jitless --single-threaded` 最小壳使用：任务、延迟回调、可取消作业在所属线程推进，不提供后台线程、跨线程投递或并行 Chromium 渲染。原样链接 libc++ 18.1.3 的 shared/weak pointer 支持子集，不链接宿主 libc/libc++。

```sh
mkdir -p temp/v8-platform
EZOS_NASM=nasm EZOS_LD=ld python3 tools/build_v8_page_probe.py --platform -o temp/v8-platform/V8PLAT.ELF
python3 tests/test_v8_platform.py --elf temp/v8-platform/V8PLAT.ELF --log-dir temp/v8-platform
```

`v8_shell.cpp` 已用匹配的 V8 源码头静态编译检查，包括初始化 isolate、编译及运行 JavaScript 的入口。用 `--shell-object <V8/include>` 复现该对象编译；`--shell <V8/include> --engine-archive <native-v8.a>` 是将来真实链接的入口，仍缺 Cerulia/i686 目标的引擎静态库及嵌入式启动数据，**还没有可运行的 V8 Shell 或 d8**。GN/C++ 目标、核心线程与系统层、完整 libc/libc++ 仍需适配，不能用 Linux 的 V8 库替代。

原生 `user/runtime_sync.h` 提供非递归互斥、条件变量和绝对截止时间。可供 [libc++ 外部线程接口](https://libcxx.llvm.org/DesignDocs/ThreadingSupportAPI.html) 对接；目前不是该接口的完整实现。可选的 freestanding C++ 探针用 libc++ 的 `lock_guard`、`atomic` 和 `chrono` 头文件，但互斥仍来自 Cerulia。它没有链接宿主 pthread、动态加载器或 libc++ 二进制库，因此只能证明这些模板和原生执行路径，不代表 `std::thread` 或 `std::mutex` 已移植。

### 原生 C++ 启动库

`python tools/build_native_cxx.py --clang clang -o NATIVECX.ELF tests/runtime_cxx_probe.cpp` 使用 Clang 的 `i686-unknown-none-elf` freestanding 目标；不传 `--clang` 则用现有 GCC 工具链。只链接 Cerulia 启动对象和运行时，`readelf -l -d` 不应有宿主解释器或动态段。程序使用 `user/runtime_crt.h` 提供的 C 链接 `main`，可用 `exec /NATIVECX.ELF q` 在客体测试。启动顺序为 preinit、按优先级执行全局构造、调用 main；支持 [Itanium C++ ABI 的一次性初始化和析构注册](https://itanium-cxx-abi.github.io/cxx-abi/abi.html#declarations) 的静态子集，兼容新式数组节和裸机 GCC 的 `.ctors/.dtors`。不替换旧程序的 `umain` 或 QuickJS CRT。

进程共享的堆按需申请匿名 VM，支持合并空闲块、对齐分配与普通/过对齐 `new/delete`。空闲块供进程重用，映射保留到退出。新建工作线程时用 `cerulia_cxx_thread_start` 才会在正常返回时执行该线程的 TLS 析构。主线程应在退出前 join 工作者；故障、强制取消或 `_Exit` 不运行析构。目前无 RTTI、异常、动态链接、`std::nothrow` 或完整 libc/libc++。

运行 `python tests/test_runtime_fpu.py --log-dir temp/runtime-fpu` 做完整 QEMU 运行时回归。分项开关为 `--ipc-only`、`--thread-only`、`--elf-tls-only`、`--sync-only`、`--exec-size-only` 和 `--wide-elf-only`。宽 ELF 回归在 128 MiB 虚拟机覆盖 64 MiB 映像、32 MiB 私有段 fork、TLS、工作线程、只读代码故障和内存不足回滚；磁盘回归覆盖 5 MiB NoFatChain ELF、读取未初始化文件尾和失败后释放 PMM 页。Linux 上需有 GCC 的 C/C++ 前端，并可设置 `EZOS_CC=gcc EZOS_LD=ld EZOS_NASM=nasm EZOS_QEMU=qemu-system-x86_64`。运行 `python tests/test_memory_boot.py --usb-image usb-image.bin` 检查低内存 BIOS、上界限制和两类 UEFI 交接。

`--cxx-only` 验证程序入口、参数、构造/析构顺序、并发静态对象初始化、TLS 析构、工作线程扩展堆、过对齐分配和退出后 PMM 回收。

## 继续按顺序验收

1. **先让 V8 执行：** 已验页分配、单线程调度、时钟及引擎入口的编译。优先产出匹配的 V8 i686 静态引擎库（GN 工具链、系统层、libc/libc++ 与启动数据），让最小原生壳在客体运行 JavaScript。以脚本结果而非构建成功验收；完整浏览器继续需要多线程、文件映射、并发 VM 生命周期和 NX。
2. **最小渲染：** 先尝试用户态 `content_shell`，软件渲染一个本地 HTML/CSS/JS 页面，通过 Ozone 平台接入现有窗口和键鼠。这一阶段不以启动完整 Chrome 界面为标准。
3. **联网与隔离：** 区分浏览器和不受信任的渲染进程；验证后者不能直接读用户文件或越权联网后，才跑真实网站。不能用关闭沙箱作为日用发布方案。
4. **网站验收：** 在普通模式对照实际首页的布局、链接、图片和输入框。洛谷先验证首页的题号跳转，再验证用户主动登录、提交和查看评测；`df.qq.com` 验证导航、活动页与媒体播放。加载题库或首页标题都不是通过条件。

实体机器单独验收：将同一个混合 USB 镜像启动到桌面，核对物理键鼠、显卡输出、内存图和网卡，然后在 CeruliaOS 内运行渲染与联网测试。QEMU、VMware 或宿主端编译成功不能替代这一步。测试过程中无需宿主 OS 提供渲染或用户态服务。

现有浏览器的在线探针可运行 `python tests/test_browser_network.py --luogu --artifacts-dir temp/luogu-check`，保留阅读模式与普通模式的同页截图和浏览器资源计数。这个探针不登录、不提交评测，也不是 Chromium 回归。
