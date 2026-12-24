# Chromium 原生移植：前置条件和验收

目标是在 CeruliaOS 内运行 Chromium 的渲染器、JavaScript 和网络路径；由 Windows、代理或远程浏览器渲染不算。保留现有 Browser 作为轻量阅读入口；不把它的阅读模式通过视为现代网站可用。

## 持续修复与结束条件

- **一轮编译出了结果不是结束条件。** 构建失败时直接读最新日志、按根因成批修复，再运行完整 `chrome` 目标。错误减少只是进展，不要每轮停下来汇报或等待用户确认。
- 完整链接成功后，继续打包并在 CeruliaOS 内验证：从桌面打开 Chromium 本体、操作窗口、加载网页。链接成功、生成 ELF 或启动探针都不能代替这项验收；验收失败则继续修复和复测。
- 只有完成验收，或遇到确实无法自行恢复、需要用户介入的阻塞，才停下来汇报；暂停时必须说清尚未验证的项目，不把未完成写成完成。

## 桌面快捷方式与 CI

- 默认 `build_and_test.bat`、`build_and_test_ninja.bat`（含 build-only 和 VMware），以及 `build_and_test.sh`，都会先检查原生 Chromium GN 构建入口，再调用与 CI 相同的 `tools/build_chromium_port.py` 编译现有组件。未配置原生 GN 时脚本明确提示未构建浏览器，普通系统构建仍可继续。若明确只想构建系统，可设置 `EZOS_SKIP_CHROMIUM=1`。
- 默认构建使用 Zig 0.15.1 自带的 C/C++ 声明及其 libc++ shared/weak pointer 实现，不链接宿主 CRT、运行库或动态加载器。下面单独调试旧工具入口的命令仍使用 libc++ 18。
- 在 CeruliaOS 桌面双击 **Chromium**：管理员从挂载数据卷的 `/CHROMIUM.ELF` 启动；普通用户从自己的主目录启动同名文件，不会回退到管理员文件。须由用户安装可信的 Cerulia/i386 静态 ELF。目前系统镜像不包含 Chromium 可执行文件；未安装或装载失败时会显示提示，不会启动内置 Browser 作为替代。
- CI 的 `chromium` job 复用主构建已校验的 BIOS/USB 镜像，单独构建 Skia skcms 和 V8 两个适配探针，并测试桌面快捷方式。产物 `chromium-port-components` 不是完整 Chromium，也不能重命名为 `CHROMIUM.ELF` 当浏览器用。系统发布只依赖主构建。

### 完整 Chromium 构建与 CI

- **Linux / WSL**：`CHROMIUM_SRC=/绝对路径/到/chromium/src EZOS_CHROMIUM_JOBS=8 bash build_and_test.sh chromium-build`。已有构建图会续编；没有则准备固定版本源码和 SDK 后再编译。Root-only WSL 同前，加 `CERULIA_ALLOW_ROOT=1`。此模式只编译完整 `chrome` 并打包，不启动 QEMU。原有 `chromium` 模式在此基础上构建系统并尝试启动。普通模式也会使用配置好的 Chromium 源码；需要强制要求浏览器时用 `EZOS_REQUIRE_CHROMIUM=1`。
- **Windows**：`EZOS_CHROMIUM_OUT` 指向 Windows 宿主的原生 GN 输出时，脚本会增量编译并打包。对于已编译的 WSL 输出，可设置 `EZOS_CHROMIUM_WSL_OUT=/绝对路径/到/out/Cerulia` 和可选的 `EZOS_CHROMIUM_WSL_DISTRO`（例如 `Ubuntu-24.04`），再运行 `build_and_test.bat`：脚本在 WSL 内打包，随后由 Windows 启动 QEMU，不用 Windows Ninja 打开 WSL 构建图。若没有配置输出但已有 `dist/chromium` 中的测试盘和清单，默认入口会校验并挂载该盘。两种路径都不会覆盖普通 `disk.vhd`；`chromium-build` 只准备/校验测试盘，不启动 QEMU。
- **GitHub Actions**：`Full native Chromium` 在 main 推送或手动触发时单独运行，默认未启用，不替代轻量组件 CI。[标准托管 runner](https://docs.github.com/en/actions/reference/runners/github-hosted-runners) 的磁盘小于 [Chromium 的建议](https://chromium.googlesource.com/chromium/src/+/main/docs/linux/build_instructions.md)。如要启用，在 Actions Variables 设 `CERULIA_CHROMIUM_RUNNER` 为专用大容量 Linux runner 标签，`CERULIA_CHROMIUM_SRC` 为已同步固定版本与依赖的专用源码绝对路径，`CERULIA_CHROMIUM_SDK` 为独立 SDK 绝对路径。`CERULIA_CHROMIUM_JOBS` 可选，默认 8。CI 会重建 SDK、重新生成 GN 图并跑完整 `chrome`，而不是接受旧产物；仅在成功链接并通过原生 ELF 打包检查后上传测试盘与清单。当前 job 不做客体浏览器启动验收。
- 不要把日常电脑或携带个人凭据的机器注册为公共仓库的自托管 runner。使用隔离且仅信任该工作流的构建环境；GitHub 有[自托管 runner 安全说明](https://docs.github.com/en/actions/reference/security/secure-use#hardening-for-self-hosted-runners)。

### 单独验证 Chromium 事件循环

在 Linux 上准备好系统镜像、Zig 0.15.1 和 QEMU 后，可以独立验证 `poll`、`epoll` 和 `eventfd`。该测试直接链接移植层和 Cerulia C 运行库，无需下载 Chromium 源码。

```sh
mkdir -p temp/chromium/stdlib
python3 tools/build_guest_libc.py --out temp/chromium/stdlib/libcerulia_c.a
python3 tools/build_chromium_port.py --guest-libc temp/chromium/stdlib/libcerulia_c.a
python3 tests/test_libcxx_threads.py --poll --elf temp/chromium/bin/POLL.ELF --image os-image.bin --logs temp/chromium/poll
```

设置 `EZOS_OVMF_X64` 指向 x64 OVMF 固件，给最后一条命令加上 `--usb-image usb-image.bin` 可同时测试 UEFI。每条启动路径运行三次，核对超时、工作线程唤醒、重复查询、一次性事件重新启用、关闭后清理和物理页回收。当前仅支持进程内事件描述符，套接字与管道仍缺少内核就绪通知。

### build_and_test 的原生 Chromium 入口

正式构建产物是 `dist/chromium/chromium.vhd` 与同目录的 `native-build.json`，不放在 `temp`。要把它和系统 BIOS/UEFI 镜像放入同一个发布 ZIP，在系统镜像准备好后运行 `python ci/package_release.py v版本号 --with-chromium`（例如 `v0.0.0-local-chromium`）；打包前会校验 Chromium 盘的 SHA-256。解压后运行 `setup_and_run.bat chromium` 或 `bash setup_and_run.sh chromium` 挂载 Chromium 数据盘；不加参数仍用普通数据盘。Chromium 数据盘不是单独可启动的系统镜像，也不会覆盖普通数据盘。

将 **Cerulia 原生 GN 输出目录**设为 `EZOS_CHROMIUM_OUT`。它须含 `build.ninja`，并在 `args.gn` 明确设置 `target_os = "cerulia"`、`target_cpu = "x86"`、`is_component_build = false`。固定版本的 `//chrome:chrome` 已能为这一目标生成构建图；这不代表浏览器已经完成链接或能启动。

WSL 上可用同一个入口先检查、再从现有输出续编译。以下命令均从 **CeruliaOS 仓库**运行；第二个参数是独立的 Chromium 源码目录，不是 CeruliaOS 仓库。

```sh
export CHROMIUM_SRC="$HOME/cerulia-modern/source-160"
# 本机已备好的工具和离线缓存，其他机器按实际安装位置配置。
export PATH="$HOME/cerulia-modern/pinned-tools:$HOME/cerulia-modern/python/bin:$PATH"
export EZOS_ZIG="$HOME/cerulia-modern/zig-x86_64-linux-0.15.1/zig"
export GOPROXY=off GOTOOLCHAIN=local
bash tools/build_chromium_wsl.sh check "$CHROMIUM_SRC"
bash tools/build_chromium_wsl.sh build "$CHROMIUM_SRC"
```

WSL 原生入口默认 `-j10`，可用 `EZOS_CHROMIUM_JOBS=8` 降低负载。Cerulia 目标 C/C++ 与 Rust GN 常规优化配置用 `-O1` / `-Copt-level=1`，不改变宿主工具链。SDK 在 PATH 找到 ccache 时缓存目标 C/C++ 编译（不含 Rust 和链接），优先使用显式设置的 `CCACHE_DIR`，否则共享可写的 `/aosp/.ccache`；没有该目录时使用 ccache 自身的配置。SDK 不调整共享缓存配额；可用 `CERULIA_USE_CCACHE=0` 关闭。首次切换优化等级需要重编目标对象。已有 SDK 若没有新包装器，使用 `prepare-build` 更新。


如果检查确认固定版本源码已备齐，但没有 Cerulia 构建图或 SDK 已删除，改用 `prepare-build`。它仅允许已匹配补丁或原始固定版本，拒绝覆盖不同的 `args.gn`，不替你拉取 Chromium。优先用拥有源码目录的普通用户。若 WSL 只使用 root，可在确认源码和构建工具可信的前提下，为单次编译命令加前缀 `CERULIA_ALLOW_ROOT=1`；脚本不会改用户、权限或 SSH 配置。

清空 CeruliaOS 仓库的 `temp` 后，保留独立 Chromium 源码树的 `out/Cerulia`。WSL 入口会从构建图识别原 SDK、核对编译器及静态库，再增量编译。若旧的 `CERULIA_SDK` 与图中路径不符，先 `unset CERULIA_SDK`。新建 SDK 和日志默认分别在 `out/Cerulia/cerulia-sdk/` 和 `out/Cerulia/cerulia-logs/`。测试盘仍可重新打包，成功打包后仍须在 QEMU 的 CeruliaOS 客体中验证 Blink、V8 和窗口。

在 Linux / WSL 使用独立的 Chromium `82bd795da61f0e080e53c38503a3a74e0857fc86` 工作副本（LF），按其 DEPS 备好源码、CPython、Node、Clang、Rust 及 Linux 主机工具的 x86/x64 sysroot。需要 GN、Ninja、pkg-config、NASM、GCC multilib 和 Zig 0.15.1。Dawn 生成器还需要主机 Go（本地验证使用 Go 1.26，可执行文件在 `tools/golang/linux-amd64/bin/go`）。离线构建可设置 `GOPROXY=off GOTOOLCHAIN=local`，需提前备好依赖。

不要把工作副本里的 Rust 工具链、V8、ANGLE、Dawn、Perfetto、FFmpeg、WebRTC 链接到其他项目共用的可写目录，补丁会改这些依赖的源码。V8 使用该版本 DEPS 固定的 `9172040972f8859c52faca4cad2c0eb54fb673c9`，不使用独立壳的对象。`third_party/skia` 应使用真正的子目录，否则上游相对路径可能找不到 `skia/config/SkUserConfig.h`。以下命令从 CeruliaOS 仓库根目录运行，不自动下载依赖。

```sh
export CHROMIUM_SRC=/absolute/path/to/chromium/src
export CERULIA_SDK="$HOME/cerulia-sdk"
export EZOS_CHROMIUM_OUT="$CHROMIUM_SRC/out/Cerulia"
python3 tools/configure_chromium_native.py apply "$CHROMIUM_SRC"
nice -n 15 ionice -c 3 taskset -c 0 python3 tools/build_guest_libc.py --out "$CERULIA_SDK/guest-c.a"
nice -n 15 ionice -c 3 taskset -c 0 bash tools/build_chromium_sdk.sh \
    "$CERULIA_SDK" "$CERULIA_SDK/guest-c.a" "$CHROMIUM_SRC"
taskset -c 0 python3 tools/configure_chromium_native.py gen "$CHROMIUM_SRC"
taskset -c 0 python3 tools/build_chromium_native.py --require
```

如果接手已有的远程 GN 输出目录，先运行 `python3 tools/build_chromium_native.py --dry-run --build-dir "$EZOS_CHROMIUM_OUT"`。它只检查配置并运行 Ninja 预演，不编译、打包或启动客体；不能替代真实构建。

只在首次准备源码时执行 `apply`。它校验版本和补丁原文件，生成并保留 Ozone 补丁。要撤销，先停下构建，保留 `out/Cerulia/cerulia-ozone.patch`，执行 `python3 tools/configure_chromium_native.py restore "$CHROMIUM_SRC"`。该命令不删除 SDK 或构建缓存。Linux GN 输出应使用 Linux Ninja，不能直接交给 Windows Ninja。三参数 SDK 模式使用 Chromium 配套 Clang 和 `std::__Cr`，不混用独立组件测试的 Zig libc++ 二进制。目标使用静态 CRT，Linux 只运行构建工具；Rust 的随机数后端暂需 RDRAND，不支持时会失败，不使用时间戳替代熵。

设置后，默认脚本运行低优先级 `ninja -j1 chrome`。目标必须是用 Cerulia 启动代码链接的静态 i386 ELF，并将 `user/chromium_abi_note.S` 编译为目标对象，直接交给最终链接。仓库的 `user/user.ld` 保留该 note 并输出 `PT_NOTE`；打包器不会给宿主浏览器补标记。默认查找 `chrome`，可用 `EZOS_CHROMIUM_ELF` 指定 GN 目录内的相对文件名。ABI 标记和 ELF 检查是打包门槛，不等于运行或安全认证。

- 仅当固定版原生 Chromium **已完成构建**，且只清掉了 `temp` 时，可在同一环境运行 `python3 tools/build_chromium_native.py --build-dir "$CHROMIUM_SRC/out/Cerulia" --package-only`。此命令从现有 ELF 和资源重建测试盘，不调用 Ninja、不检查源码是否有更新、不启动虚拟机。没有 ELF 或缺少启动资源时应先续编。打包和 `--run` 使用相同的构建目录和路径格式。
- `build_and_test.bat chromium` 或 `./build_and_test.sh chromium`：没有原生配置也没有已打包数据盘时直接报错；有构建产物时将其放到独立 `dist/chromium/chromium.vhd` 的 `/CHROMIUM.ELF`，并附带根目录的 `.pak`、ICU、快照和 `locales/*.pak` 语言包（保留目录层级）。在 QEMU 用临时写入层启动这份数据盘，登录 root 后点桌面图标。不会改写普通 `disk.vhd` 或 VMware 的用户盘。资源清单记录每个文件的 SHA256；输入被替换后旧测试盘不会通过复用检查。不递归拷贝任意 GN 构建目录。
- 默认运行在成功构建原生目标后也会启动挂载测试盘的 QEMU；没有配置时仍用普通系统/用户盘。build-only 和 Windows VMware 模式生成测试盘但不改变原来的系统/用户盘。物理 USB 镜像不会自动混入未验收的浏览器。
- Windows 系统 Ninja 构建默认两项并行；可用 `EZOS_BUILD_JOBS=1` 进一步降速。原生 Chromium Ninja 默认单路。允许更多并行时可将上面最后一行改成 `EZOS_CHROMIUM_JOBS=8 taskset -c 0-7 python3 tools/build_chromium_native.py --require`（需要可用的 CPU 0–7）。仍只启动一个低优先级 Ninja，不能同时在同一个输出目录启动其他构建。

### 原生软件窗口

桌面为由该快捷方式直接启动的进程提供 `SYS_DESKTOP_SURFACE`（头文件 `user/desktop_surface.h`）：查询当前桌面可用尺寸，打开窗口，提交完整的 XRGB8888 帧，并等待聚焦窗口的键盘字符、指针移动、点击和滚轮。程序可以请求缩放；内核收到新尺寸的完整帧后才同时切换画面和几何。申请失败时原窗口保持不变。程序不能直接读写显存或其他窗口。关闭窗口会释放缓冲；桌面退出或换账号会同时清除权限。由命令行直接执行同一文件不会获得此权限。

#### Chromium 的 Ozone 软件输出实验

`user/ozone_port/` 提供固定修订版 Chromium 的软件输出补丁。它保留默认 headless 行为；显式启用后，使用 Cerulia 桌面实际工作区代替 [headless 的 1×1 默认屏幕](https://github.com/chromium/chromium/blob/82bd795da61f0e080e53c38503a3a74e0857fc86/ui/ozone/platform/headless/headless_screen.cc)，由 [软件画布工厂](https://github.com/chromium/chromium/blob/82bd795da61f0e080e53c38503a3a74e0857fc86/ui/ozone/platform/headless/headless_surface_factory.cc) 创建 Skia BGRA 光栅画布，去掉行尾填充，并将尺寸变化和完整帧交给 UI 线程提交。只有同进程的软件 Viz 路径可使用该实验，现有 ABI 不允许另一个进程直接提交帧。仍只有一个窗口，不能从桌面拖动边框调整大小。

候选输入代码在第一帧开窗后，由 UI 线程以非阻塞的方式读取一个有限批次并经 Chromium 的窗口委托派发：ASCII 字符和常用特殊键、鼠标移动、左键点击和竖直滚轮。原生窗口关闭时请求 Chromium 关闭相应的窗口。现有 Cerulia ABI 不提供完整的键位、修饰键状态、独立按键抬起、拖拽和 IME；这里也没有剪贴板、GPU 加速或真正的多窗口。客体夹具测试共享的键码转换，尚未运行 Chromium 目标验证输入派发。

在 CeruliaOS 仓库中生成补丁，再在对应的 **Chromium** 源码根目录检查并应用。生成器检查输入文件的 SHA256，不修改原 checkout。恢复时在同一 Chromium checkout 运行 `git apply --reverse <patch>`。

```sh
python3 tools/make_ozone_cerulia_overlay.py \
  --headless-src "$CHROMIUM_SRC/ui/ozone/platform/headless" --out "$PATCH"
git -C "$CHROMIUM_SRC" apply --check "$PATCH"
git -C "$CHROMIUM_SRC" apply "$PATCH"
```

`user/chromium_port/browser.gn.patch` 为固定 Chromium 源码增加 Cerulia 的 x86 工具链、Aura 和 Ozone 默认配置。软件输出仅在 Cerulia 工具链上默认启用；同一次构建的宿主工具不使用桌面系统调用。补丁应用通过不等于 Chromium 窗口已经运行。

独立端到端测试可用以下命令重复；传入包含此 ABI 的 BIOS 系统镜像。UEFI 重复时加 `--uefi` 并换成 USB 镜像，配置 `EZOS_OVMF_X64`。

```sh
export EZOS_NASM=nasm EZOS_LD=ld EZOS_QEMU=qemu-system-x86_64
python3 tools/build_native_cxx.py --clang clang -o OZTEST.ELF tests/ozone_frame_probe.cpp
python3 tests/test_desktop_surface.py --resize --elf OZTEST.ELF --image os-image.bin --logs temp/ozone-bios
```

该测试在客体里构造带填充的 BGRA 帧，用同一打包代码提交到真实窗口；核对颜色、输入响应、放大缩小、拒绝非法尺寸、缩放前保留上一帧、关闭时回收尚未提交的缓冲以及命令行未授权时的拒绝。测试只在一次性数据盘中把夹具命名为 `CHROMIUM.ELF`，不把它发布或安装为 Chromium。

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

最后一个参数也可取 `srgb` 或 `linear`；输入是紧密排列的 RGBA8，PPM 输出不含 alpha，不覆盖已有文件。RGBA 输入和 PPM 输出仍受普通文件句柄容量约束；ICC 配置文件优先映射为只读快照，直到转换完成。回归测试把色彩标签放在 64 KiB 之后，要求转换能正确使用这些数据。QEMU 分别从无 SSE 的 BIOS 和 x64 UEFI xHCI U 盘启动；校验客体写出的实际文件，而不是只检查程序回显。CI 的这一项可独立于整套 Chromium 构建运行。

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
| `SYS_VM_ALLOC` | 在 1 GiB 虚拟地址窗内分配匿名内存，与预留区共用地址空间；实际页帧不必连续且初始清零。传入 `RUNTIME_VM_SHARED` 可由 `fork` 后的父子进程共享。主线程和工作线程都可以添加新映射。 |
| `SYS_VM_EDIT` | 支持线程组内按页提交或改权限、丢弃内容、重置或解除部分私有映射；文件快照和共享视图只允许整段解除。不能改线程栈或 ELF 段。与尚在使用该范围的阻塞系统调用冲突时返回 -2。 |
| `SYS_VM_ALIAS` | 在进程内为共享映射的页对齐子区间建立独立视图。不能由只读源生成可写视图。原映射和别名独立解除，最后一个引用释放物理页。 |
| `SYS_VM_RESERVE` / `SYS_VM_COMMIT` | 支持按对齐预留虚拟地址，不分配数据页或页表；可要求精确地址，但不替换任何现有映射。在预留区内按页提交指定子区间，初始清零，已提交页不会被覆盖。 |
| `SYS_VM_PROTECT_RANGE` / `SYS_VM_DECOMMIT` | 修改预留区中已经提交的子区间的读写属性，或释放子区间的物理内存但保留虚拟地址。释放后不可访问，重新提交时清零。仅主线程且无活跃工作线程时可以执行。 |
| `SYS_VM_PROTECT` / `SYS_VM_RELEASE` | 改整段的只读/可写属性，或释放整段；不接受中间地址。保护与释放后刷新 TLB。 |
| `SYS_VM_MAP_FILE_RO` | 主线程或工作线程按路径映射文件的只读快照。起点须按 4 KiB 对齐，长度可不对齐；末页剩余字节清零。不受普通文件描述符 64 KiB 缓冲限制。支持 FAT/exFAT 和内置系统卷，遵守用户路径权限。不是共享页缓存，不支持回写。 |
| `SYS_TLS_SET` | 无 ELF TLS 的程序可显式配置最多 1 MiB 的 GS 数据窗口；`(0,0)` 清除。它不是 Linux 的 `set_thread_area`，有自动 ELF TLS 的任务不能用它覆盖 GS 基址。 |
| `SYS_WAIT_WORD` / `SYS_WAKE_WORD` | 对匿名映射中的一个对齐 32 位字做比较后等待、按同一物理字唤醒。在同进程内可使用私人映射，跨进程仍需共享映射。超时以毫秒计，0 不设超时；等待结果分别为 0 唤醒、1 值已不同、2 超时、-1 无效。唤醒全部当前等待者，不修改字值，成功返回 0；调用者应自行更新并重查条件。 |
| `SYS_THREAD_CREATE` / `SYS_THREAD_JOIN` / `SYS_THREAD_EXIT` / `SYS_GETTID` | 同进程可嵌套创建和汇合 Ring 3 工作线程，支持非阻塞 join。每个线程有独立栈、GS TLS、调度上下文和 TID；`GETPID` 相同。主任务退出先等待在途文件读取完成，再取消工作线程、回收地址空间。 |
| `SYS_THREAD_YIELD` | 主线程和工作线程均可让出当前时间片，不占用用户缓冲区。 |
| `SYS_THREAD_STACK_BYTES` | 主任务查询工作栈最少需分配的字节数，包含本 ELF 的 TLS 保留区。无 TLS 时为 16 KiB。 |
| `SYS_ATOMIC_WAIT32` / `SYS_ATOMIC_WAKE32` | 普通 ELF 全局变量、栈和匿名映射可用作等待字。限量唤醒返回实际唤醒的数量，已超时的等待者不计入。键来自物理页；两进程的相同私有虚拟地址不会串线。 |
| `SYS_MONOTONIC_MS` | 返回自启动以来的 64 位 PIT 毫秒计数，低位回绕时仍连续；用于等待截止时间，不是 UTC 或经过校准的真实时钟。 |
| `SYS_REALTIME_MS` | 用启动 RTC 读数加 64 位单调时间估算 Unix 毫秒，与单调时钟分开。默认 CMOS 保存 UTC；保存本地时间的机器用 `RTC_CMOS_UTC_OFFSET_MINUTES` 指定实际偏移。RTC 无效则返回失败，不假报时间。 |

`fork` 独立复制私人映射。共享映射的权限按进程分别管理；释放当前映射或退出不会使其他进程的映射失效，最后一个持有者关闭后才回收。它没有可向无亲缘进程传递的文件描述符或命名对象。

完整的 BIOS E820 或 UEFI 内存图可以开放 64–1024 MiB 范围内已确认、已映射的 RAM；不完整的固件交接不开放扩展区。显存、ACPI/固件保留区、48–64 MiB 的内核窗口不加入扩展池。256 MiB 以上的物理页仅供分散页分配（包括 ELF、匿名页和文件快照），内核经仅限特权态的 `0x90000000–0xbfffffff` 别名访问，避免与宽 ELF 的虚拟地址冲突。页表、DMA 和连续分配仍在低区。匿名虚拟地址窗 `[0x40000000, 0x80000000)` 的 1 GiB 不是内存保证。

工作线程可调用 `SYS_STAT` 和 `SYS_VM_MAP_FILE_RO` 读取启动资源，但不直接共享主线程的可变内核文件描述符或套接字。存在工作线程时不允许 `fork`。原生 SDK 在这些任务槽上提供部分 pthread 接口，不是完整的 POSIX 环境。

使用 `user/user.ld` 链接静态 i386 `ET_EXEC`、按 local-exec 模型编译的 C `__thread` 和 C++ `thread_local` 可自动使用 ELF TLS。内核读取 [gABI 定义的 PT_TLS 模板](https://gabi.xinuos.com/v42/elf/07-pheader.html#thread-local-storage)，按 [i386 local-exec 布局](https://www.akkadia.org/drepper/tls.pdf) 在 GS 线程指针之前复制 `.tdata`、清零 `.tbss`。首线程和新工作线程从原模板初始化；`fork` 复制调用线程当前的 TLS 值。只支持单模块模板（最多 64 KiB、对齐至多 4 KiB），没有动态 TLS、共享库加载或完整 libc TCB。

较大的程序可在 `ld -m elf_i386 -T user/user.ld` 前加入 `--defsym=__cerulia_image_base=0x10000000`（例如 `ld -m elf_i386 --defsym=__cerulia_image_base=0x10000000 -T user/user.ld -o app.elf app.o`）。不传该参数就保留旧的链接地址。freestanding 编译和静态链接仅是起点，还需确保没有未定义外部符号、`PT_INTERP` 或 `PT_DYNAMIC`。

### Chromium 固定版本的 V8 页分配器接口

`user/v8_platform/page_allocator.cpp` 实现 [Chromium 固定的 V8 PageAllocator](../third_party/v8_page_api/README.md) 公共 C++ 接口，不是同名替身。QEMU 可通过上游类的虚函数调用 Cerulia 的预留、跨区间权限变更、撤销提交和尾部释放。设为不可访问保留已有数据；撤销提交释放物理页，恢复后清零。内存不足不部分覆盖已有页面，工作线程提交失败也能撤销空预留。

它只支持私有数据页。不支持 JIT 执行权限、共享内存句柄或原地扩容；确定性的地址提示不提供 ASLR。文件快照走独立 ABI；仍无通用 mmap、按缺页惰性提交或 NX，有活跃工作线程时不允许破坏已有映射。这个探针只编译上游公共 API，**没有链接 V8 引擎、Ignition 或 Blink**。

Ubuntu 24.04 的 Clang + libc++ 18 构建机可执行：

```sh
mkdir -p temp/v8-page-allocator
EZOS_NASM=nasm EZOS_LD=ld python3 tools/build_v8_page_probe.py -o temp/v8-page-allocator/V8PAGES.ELF
python3 tests/test_runtime_pages.py --v8 --elf temp/v8-page-allocator/V8PAGES.ELF \
  --log-dir temp/v8-page-allocator
```

libc++ 和系统 C 头在此只用于声明及模板，不链接宿主运行库。基础 VM 可另用 `python tests/test_runtime_pages.py --clang clang --log-dir temp/runtime-pages` 测试。

### 同一修订版的内部 libbase 分配器

另有一个不依赖完整 GN 工程的验证入口：把固定修订版的上游 `src/base/page-allocator.cc` 原样编译为 Cerulia/i686，链接到 `user/v8_platform/base_os_memory.cpp`。上游的 `v8::base::PageAllocator::ReleasePages` 只把后缀起点和长度传给 `OS::Release`；内核通过 `SYS_VM_RELEASE_TAIL` 在一次调用内查找并缩短单个匿名预留，不靠 C++ 地址表。它拒绝跨映射、非尾部和非对齐请求；工作线程及有活跃工作线程时仍只允许释放未提交的页。

```sh
pin=9172040972f8859c52faca4cad2c0eb54fb673c9
mkdir -p temp/v8-base-memory
curl -fL "https://codeload.github.com/v8/v8/tar.gz/$pin" -o temp/v8-base-memory/v8-source.tar.gz
EZOS_NASM=nasm EZOS_LD=ld python3 tools/build_v8_base_memory.py \
  --v8-source temp/v8-base-memory/v8-source.tar.gz \
  --libcxx-include /usr/lib/llvm-18/include/c++/v1 -o temp/v8-base-memory/V8BASE.ELF
EZOS_QEMU=qemu-system-x86_64 python3 tests/test_runtime_pages.py --libbase \
  --image os-image.bin --elf temp/v8-base-memory/V8BASE.ELF --log-dir temp/v8-base-memory/guest
```

这个 ELF 只验证 libbase 页面路径，不包含 JavaScript 执行引擎。后端不承诺 JIT、可传递的共享内存句柄、页密封或系统后台回收；不作为默认浏览器构建目标。

### 构建机端的 IA32 生成阶段

固定版本的 Torque 和字节码表生成器可用 32 位构建机工具链生成不含 ICU、Wasm 的源码。这些生成器在构建机运行，不能作为客体程序、引擎或启动快照使用。跨阶段须匹配生成器与后续 C++ 的配置，尤其是 `V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA`。只检查生成器退出码不够：输出目录错误也可能漏掉逐文件源文件。

```sh
python3 tools/check_v8_codegen.py --v8-source v8-source.tar.gz \
  --generated v8-generated-ia32.tar.gz --continuation on
python3 tests/test_v8_codegen.py
```

该检查覆盖这个固定修订版和这组配置：确认每个 Torque 输入的三个输出文件都存在且非空，并检查上述特性开关。它不验证启动快照，也不表示 Cerulia/i686 引擎已完成链接。

### V8 最小壳的平台入口

`CooperativeV8Platform` 实现同一个上游版本的 `Platform`、`TaskRunner` 与 `JobHandle` 公共接口；接入 Cerulia 的单调时钟、RTC 推算时间、定时休眠与页分配。它只供离线单 isolate 的 `--jitless --single-threaded` 最小壳使用：任务、延迟回调、可取消作业在所属线程推进，不提供后台线程、跨线程投递或并行 Chromium 渲染。原样链接 libc++ 18.1.3 的 shared/weak pointer 支持子集，不链接宿主 libc/libc++。

```sh
mkdir -p temp/v8-platform
EZOS_NASM=nasm EZOS_LD=ld python3 tools/build_v8_page_probe.py --platform -o temp/v8-platform/V8PLAT.ELF
python3 tests/test_v8_platform.py --elf temp/v8-platform/V8PLAT.ELF --log-dir temp/v8-platform
```

固定 Chromium 使用的 V8（`9172040972f8859c52faca4cad2c0eb54fb673c9`）已经在 CeruliaOS 内实际运行 JavaScript。链接的是原生静态 `V8SHELL.ELF`，不是桌面浏览器。QEMU 的 BIOS/IDE 和 UEFI/xHCI 各启动该 ELF 三次：每次新建 isolate，执行 Array.reduce 和 Map，输出 `{"sum":15,"map":42}`，退出码为 0，物理页使用量回到启动前。复验时使用匹配快照和当前内核：

```sh
python3 tests/test_libcxx_threads.py --v8-shell --elf "$V8_SHELL" \
  --snapshot "$SNAPSHOT" --image "$BIOS_IMAGE" --usb-image "$USB_IMAGE" --logs temp/v8-shell
```

旧内核给普通程序的 16 KiB 栈容不下 V8 编译器的局部变量。现在宽地址 ELF 的主线程使用 1 MiB 栈（TLS 另计），不改变小程序的默认栈。GC 的可选 profiler 文件名不再触发 abort；Cerulia 没有外部采样器，不会因此创建文件。

外部快照默认为拒绝。只在有同一原生引擎构建的可信启动数据时，给上述构建器传 `--trusted-snapshot <snapshot_blob.bin>`。构建机检查固定版 IA32 非 zlib 快照的外层格式、偏移和校验和，并将整个文件的长度和 SHA-256 固定在客体程序里；客体从只读映射中匹配后才调用 V8 的版本检查。摘要不是引擎兼容性的证明，`snapshot_blob.bin` 和嵌入内建代码仍须来自相配的原生构建。**宿主 Linux 快照即使格式检查通过，也不等同于 Cerulia 原生快照。**

可用 `python3 tools/v8_startup_asset.py <snapshot_blob.bin> --embedded-src <embedded.S>` 检查宿主产物和记录两者摘要；此命令不反序列化或执行快照。客体 SHA-256/文件映射回归运行 `python3 tests/test_v8_startup_asset.py --image os-image.bin --usb-image usb-image.bin --logs temp/v8-asset`。默认使用合成外层结构，不把数据传给 V8。新的 `--zig <path>` 使用和原生线程后端一致的 Zig 0.15.1 libc++ 声明；`--shell-object` 只验证入口可编译，不产生可运行引擎。

最小壳入口也可显式接收同一可信引擎构建生成的 snapshot 路径：映射整份文件，检查最短头长度与 V8 版本，再交给 `CreateParams::snapshot_blob`，保留到 isolate 销毁。此路径已用固定快照在客体执行；不得把网站或不可信文件当启动快照。客体的文件映射可独立运行 `python3 tests/test_runtime_filemap.py --image os-image.bin --log temp/runtime-filemap/qemu.serial.log` 回归。

原生 `user/runtime_sync.h` 提供非递归互斥、条件变量和绝对截止时间。除了模板探针，`user/libcxx_port/` 还实现了 Zig 0.15.1 自带 libc++ 使用的 [外部线程接口](https://libcxx.llvm.org/DesignDocs/ThreadingSupportAPI.html)。真正的上游标准库翻译单元和 Cerulia 的 CRT、同步、时钟共同构建；不链接宿主 pthread、libc、libc++ 二进制或动态加载器。

```sh
python3 tools/build_libcxx_threads.py --zig /path/to/zig \
  --out temp/libcxx-native/STDTHRD.ELF --archive temp/libcxx-native/libcerulia_cxx_threads.a
python3 tests/test_libcxx_threads.py --elf temp/libcxx-native/STDTHRD.ELF \
  --image os-image.bin --usb-image usb-image.bin --logs temp/libcxx-native/guest
```

生成器用归档重新链接探针，客体测试覆盖 `std::thread` 启动/汇合、互斥和递归互斥、条件变量通知/超时、`std::call_once`、休眠和 TLS 析构。新内核通过 `RUNTIME_CAP_THREAD_GROUP` 支持在工作线程中创建、汇合同一进程的其他线程。分离线程在下一次创建、汇合或分离时以非阻塞方式收集，确认已离开用户栈后才复用；进程退出时由内核统一回收。工作线程仍受文件和网络调用限制。

本地双向流支持工作线程非阻塞收发，端点创建、关闭和传给子进程仍由进程主线程负责。原生事件层支持本地流的水平触发与 `EPOLLONESHOT`，通过内核端点身份避免 fd 数字复用时把旧监听套用到新端点；目前用短周期复查就绪状态，不是内核事件通知。

运行中的 `SCM_RIGHTS` 目前只允许主线程在本地流上传递单向管道端点和显式导出的共享内存描述符，每个方向最多缓冲一组、每组最多四个描述符。接收方必须有空闲槽位；空间不足时保留关联字节及其描述符供重试。只读共享内存描述符不能被映射为可写。收到的共享内存目前只支持整段共享映射；本地流和普通文件尚不能作为附件传递。这些测试不等于 Chromium 完整 Mojo IPC、渲染器启动或沙箱已可用。

三参数 GN SDK 还实现 Chromium 使用的进程内 pthread、条件变量和无名信号量子集，和 libc++ 共享线程及 TLS 键。以下回归需先完成上面的 GN 配置；单独运行，不与 `chrome` 同时构建。它链接固定版本的 PartitionAlloc 页分配器、Skia 信号量对象、libc++ 和 libc++abi，不是浏览器程序。

```sh
repo=$PWD
(
  set -e
  cd "$EZOS_CHROMIUM_OUT"
  sk=obj/skia/skia_core_and_effects/SkSemaphore.o
  cxx=obj/buildtools/third_party/libc++/libc++.a
  abi=obj/buildtools/third_party/libc++abi/libc++abi.a
  pa=base/allocator/partition_allocator/src
  core=obj/$pa/partition_alloc/liballocator_core.a
  support=obj/$pa/partition_alloc/liballocator_base.a
  nice -n 15 ionice -c 3 ninja -j1 "$sk" "$core" "$support" "$cxx" "$abi"
  "$CERULIA_SDK/bin/c++" -std=c++23 -nostdinc++ -DCERULIA_USE_STDLIB_DECLS \
    -DCERULIA_TEST_PA -I../../$pa -Igen/$pa -Igen -DDCHECK_ALWAYS_ON=1 -DNDEBUG -DNVALGRIND \
    -DCERULIA_TEST_SKIA -DSK_BUILD_FOR_UNIX -I../../third_party/skia -I../.. \
    -msse2 -mfpmath=sse -fno-exceptions -fno-rtti -O2 \
    -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE \
    -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCPP_INSTRUMENTED_WITH_ASAN=0 \
    -I../../buildtools/third_party/libc++ -isystem ../../third_party/libc++/src/include \
    -isystem ../../third_party/libc++abi/src/include -c "$repo/tests/chromium_events.cpp" -o events.o
  "$CERULIA_SDK/bin/link" events.o "$sk" "$core" "$support" "$cxx" "$abi" -o EVENTS.ELF
)
python3 tests/test_libcxx_threads.py --events --elf "$EZOS_CHROMIUM_OUT/EVENTS.ELF" \
  --icu-data "$EZOS_CHROMIUM_OUT/icudtl.dat" --image os-image.bin --usb-image usb-image.bin --logs temp/chromium/events
```

### 固定版 V8 libbase 同步和时间

使用 `tools/build_v8_native_sync.py` 从固定提交生成独立的 Cerulia 源码副本。编译的是该版本 V8 的 `Mutex`、`RecursiveMutex`、`ConditionVariable`、`CallOnceImpl` 和时间类，链接以上原生 libc++ 归档。条件变量的相对期限走原生单调时间；`Time::Now()` 读取内核 UTC，在没有可靠 RTC 时返回空时间。当前没有线程 CPU 时间计量，不宣称计时器达到高精度。生成器验证相关上游文件的 SHA256，不改原版源码，也不改仍在运行的宿主快照构建。

```sh
python3 tools/build_v8_native_sync.py --v8-dir "$V8_DIR" --zig /path/to/zig \
  --libcxx-archive temp/libcxx-native/libcerulia_cxx_threads.a \
  --overlay temp/v8-sync-overlay --out temp/V8SYNC.ELF
python3 tests/test_libcxx_threads.py --v8 --elf temp/V8SYNC.ELF \
  --image os-image.bin --usb-image usb-image.bin --logs temp/v8-sync-guest
```

使用未经修改的固定版源码压缩包时，也可用 `--v8-source /path/to/v8.tar.gz` 替代 `--v8-dir`。这些改动只构建基础库子集，不包含 V8 isolate、JavaScript 执行或 Chromium。

同一构建器可加 `--thread-platform` 并将输出命名为 `V8THRD.ELF`，接入 V8 自身的 `Thread::StartSynchronously`、`Semaphore`、动态 TLS 键与 `Stack`。新版内核的 `SYS_STACK_BOUNDS` 只报告调用线程自己的可用范围，从栈顶排除随 ELF 布置的 TLS；主线程和工作线程共用这套 ABI，不使用宿主的栈查询函数。测试使用 `tests/test_libcxx_threads.py --v8-thread`；在不带此 ABI 的旧镜像上再加 `--baseline`，应干净地退出 77。

这是 V8 的原生**计算线程**后端，仍只允许主线程启动、汇合工作线程。任务名保存在 V8 对象中，优先级尚未映射到 Cerulia 调度器；不提供 worker 的通用文件/网络 I/O，也不等于完整平台。此步骤不安装 Chromium 桌面二进制。

### 现代 V8：原生启动 API 和静态链接

固定修订版 `9172040972f8859c52faca4cad2c0eb54fb673c9` 的启动探针直接调用上游 `V8::GetVersion()` 和 `StartupData::IsValid()`。后者只检查版本，不校验整个快照；探针另行验证 SHA256，并拒绝版本不匹配的负例。没有反序列化快照、创建 isolate 或执行网页。探针还通过上游 `VirtualAddressSpace` 测试嵌套数据区、只读权限、decommit 后重新提交清零及释放复用；不提供可执行映射、共享映射或保护键。运行库使用 Cerulia 的文件描述符、时钟和页分配，不加载 Linux CRT。

Linux/WSL 构建示例（变量分别指向上述 V8 源码、与目标配置匹配的 IA32 Torque 生成目录、Abseil 20250814.1、固定版 simdutf 单文件源码和 Zig 0.15.1）：

```sh
W="$PWD/temp/v8-guest"; mkdir -p "$W"
python3 tools/build_guest_libc.py --out "$W/libcerulia_c.a"
python3 tools/build_v8_guest_support.py --zig "$ZIG" --simdutf-dir "$SIMDUTF" --abseil-dir "$ABSL" --out "$W/support.a"
python3 tools/build_v8_guest_startup.py --configure-core --v8-dir "$V8_DIR" --work "$W" \
  --zig "$ZIG" --generated-dir "$GEN" --abseil-dir "$ABSL" --simdutf-dir "$SIMDUTF"
nice -n 15 ninja -j1 -C "$W" -f guest.ninja libv8-startup-api.a
python3 tools/build_v8_guest_startup.py --v8-dir "$V8_DIR" --work "$W" --zig "$ZIG" \
  --probe "$W/V8UTF.ELF" --api-archive "$W/libv8-startup-api.a" --libc-archive "$W/libcerulia_c.a" \
  --libcxx-archive "$THREADS_A" --simdutf-dir "$SIMDUTF" --abseil-dir "$ABSL" --support-archive "$W/support.a" --snapshot-check "$BLOB"
EZOS_QEMU=qemu-system-x86_64 python3 tests/test_libcxx_threads.py --v8-startup \
  --snapshot "$BLOB" --elf "$W/V8UTF.ELF" --image "$BIOS_IMG" --usb-image "$USB_IMG" --logs "$W/guest"
nice -n 15 ninja -j1 -C "$W" -f guest.ninja libv8-guest-core.a
```

`THREADS_A` 由 `tools/build_libcxx_threads.py` 产生；UEFI 测试需要 OVMF。带 `--support-archive` 的测试实际执行 simdutf 的中英文、代理对和无效 UTF-16 检查，并让 libc++ 字符串、哈希表和固定版 Abseil 哈希表在客体堆上分配。它验证字符编码，不代表网页字体或渲染正确。采样器只支持创建线程主动采样，不提供异步中断或跨线程寄存器读取。

i686 探针、引擎、支持库和最终壳必须使用相同的 SSE2 设置。Abseil SwissTable 的内联查找代码在标量和 SSE2 下分别使用 8、16 字节的控制组；混编时可以成功链接，却会在插入时循环。回归会插入 256 项、删除偶数键、重新散列，再逐项核对结果。

构建图从固定版 V8 源码列表和 Torque 的输出生成；不会导入构建机的 V8 对象。归档完成也不等于可运行。`tools/link_v8_guest_shell.py` 单独检查快照和内置汇编与指定清单是否匹配，并尝试静态链接壳与原生归档；只有静态 ELF、没有未定义符号才发布候选文件。更换引擎、内建代码或快照后，仍须重新验证 isolate 初始化和真实脚本结果。该工具不安装或执行候选文件。

### 离线执行实验：V8 3.28

`V8BOOT.ELF` 是独立的原生 i686 实验。它从 Node.js 0.12.18 源码构建 V8 3.28.71.20，在 CeruliaOS 内初始化 isolate、编译并执行预置 JavaScript，计算数组总和、Map 中的平方和正则匹配结果。不运行宿主进程，不链接 Linux libc 或动态加载器。它只接受数字参数，不接收外部脚本或网页。

这是**旧版引擎**，不是 Chromium 固定版本的移植。旧 V8 即使禁用优化编译仍生成机器码，实验只在无 NX 的 32 位页表上运行固定脚本；不要加载不可信内容，也不要把它接进默认镜像、浏览器或发布流程。不支持线程、国际化、DOM 或网络。需要 SSE2。

在 Ubuntu 24.04 的 GCC 13 multilib、NASM、Python 3、make 和 binutils 环境中构建（仅构建机使用 Ubuntu；客体不依赖它）：

```sh
mkdir -p temp/v8-bootstrap
curl -fL https://nodejs.org/dist/v0.12.18/node-v0.12.18.tar.gz -o temp/v8-bootstrap/node.tar.gz
python3 tools/build_v8_bootstrap.py --node-source temp/v8-bootstrap/node.tar.gz \
  --out-dir temp/v8-bootstrap/out
EZOS_QEMU=qemu-system-x86_64 EZOS_OVMF_X64=/usr/share/OVMF/OVMF_CODE_4M.fd \
  python3 tests/test_v8_bootstrap.py --elf temp/v8-bootstrap/out/V8BOOT.ELF \
  --image os-image.bin --usb-image usb-image.bin --log-dir temp/v8-bootstrap/guest \
  --demo-disk temp/v8-bootstrap/out/v8-data.vhd
```

构建器使用仓库已有的 musl 源码归档，只编译选定的数学和字符串函数，并核对输入归档及生成的 V8 内置库源文件的 SHA256。VHD 是独立 exFAT **数据盘**，不是启动盘；随 CeruliaOS 启动镜像作为第二块盘挂载，进入 shell 后运行 `exec /V8BOOT.ELF 137`，预期得到 `{"sum":9453,"square":18769,"match":true}`。回归也检查进程退出后的 PMM 页数及无 SSE2 时的正常拒绝。

### 原生 C++ 启动库

`python tools/build_native_cxx.py --clang clang -o NATIVECX.ELF tests/runtime_cxx_probe.cpp` 使用 Clang 的 `i686-unknown-none-elf` freestanding 目标；不传 `--clang` 则用现有 GCC 工具链。只链接 Cerulia 启动对象和运行时，`readelf -l -d` 不应有宿主解释器或动态段。程序使用 `user/runtime_crt.h` 提供的 C 链接 `main`，可用 `exec /NATIVECX.ELF q` 在客体测试。启动顺序为 preinit、按优先级执行全局构造、调用 main；支持 [Itanium C++ ABI 的一次性初始化和析构注册](https://itanium-cxx-abi.github.io/cxx-abi/abi.html#declarations) 的静态子集，兼容新式数组节和裸机 GCC 的 `.ctors/.dtors`。不替换旧程序的 `umain` 或 QuickJS CRT。

进程共享的堆按需申请匿名 VM，支持合并空闲块、对齐分配与普通/过对齐 `new/delete`。空闲块供进程重用，映射保留到退出。新建工作线程时用 `cerulia_cxx_thread_start` 才会在正常返回时执行该线程的 TLS 析构。主线程应在退出前 join 工作者；故障、强制取消或 `_Exit` 不运行析构。目前无 RTTI、异常、动态链接、`std::nothrow` 或完整 libc/libc++。

运行 `python tests/test_runtime_fpu.py --log-dir temp/runtime-fpu` 做完整 QEMU 运行时回归。分项开关为 `--ipc-only`、`--thread-only`、`--elf-tls-only`、`--sync-only`、`--exec-size-only` 和 `--wide-elf-only`。宽 ELF 回归在 128 MiB 虚拟机覆盖 64 MiB 映像、32 MiB 私有段 fork、TLS、工作线程、只读代码故障和内存不足回滚；磁盘回归覆盖 5 MiB NoFatChain ELF、读取未初始化文件尾和失败后释放 PMM 页。Linux 上需有 GCC 的 C/C++ 前端，并可设置 `EZOS_CC=gcc EZOS_LD=ld EZOS_NASM=nasm EZOS_QEMU=qemu-system-x86_64`。运行 `python tests/test_memory_boot.py --usb-image usb-image.bin` 检查低内存 BIOS、上界限制和两类 UEFI 交接。

`--cxx-only` 验证程序入口、参数、构造/析构顺序、并发静态对象初始化、TLS 析构、工作线程扩展堆、过对齐分配和退出后 PMM 回收。

## 继续按顺序验收

1. **构建 Chromium 本体：** 固定版本 V8 的单 isolate 离线脚本已有验证。接下来须用原生 GN 目标编译并链接真实的 `ChromeMain`、Content、Blink、Skia 和 Ozone；已有入口对象和能运行的 V8 均不能当成浏览器。
2. **最小渲染：** 先尝试用户态 `content_shell`，软件渲染一个本地 HTML/CSS/JS 页面，通过 Ozone 平台接入现有窗口和键鼠。这一阶段不以启动完整 Chrome 界面为标准。
3. **联网与隔离：** 区分浏览器和不受信任的渲染进程；验证后者不能直接读用户文件或越权联网后，才跑真实网站。不能用关闭沙箱作为日用发布方案。
4. **网站验收：** 在普通模式对照实际首页的布局、链接、图片和输入框。洛谷先验证首页的题号跳转，再验证用户主动登录、提交和查看评测；`df.qq.com` 验证导航、活动页与媒体播放。加载题库或首页标题都不是通过条件。

实体机器单独验收：将同一个混合 USB 镜像启动到桌面，核对物理键鼠、显卡输出、内存图和网卡，然后在 CeruliaOS 内运行渲染与联网测试。QEMU、VMware 或宿主端编译成功不能替代这一步。测试过程中无需宿主 OS 提供渲染或用户态服务。

现有浏览器的在线探针可运行 `python tests/test_browser_network.py --luogu --artifacts-dir temp/luogu-check`，保留阅读模式与普通模式的同页截图和浏览器资源计数。这个探针不登录、不提交评测，也不是 Chromium 回归。
