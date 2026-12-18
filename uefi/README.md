# UEFI 启动链路（IA32 与 x64，共用 i686 内核）

## 构建与验证

Windows 下用 Git Bash 执行 `bash uefi/build.sh`，同时生成 `BOOTIA32.EFI` 和
`BOOTX64.EFI`。脚本需要 i686 交叉 GCC、带 PE/PE32+ 支持的 MinGW-w64 GCC/ld/objcopy
以及 NASM。可用 `EZOS_TOOLS`、`EZOS_EFI_MINGW_BIN` 指向本机工具；单个工具也可通过
相应的 `EZOS_CC`、`EZOS_EFI_X64_CC`、`EZOS_EFI_LD`、`EZOS_EFI_OBJCOPY`、`EZOS_NASM` 覆盖。
Linux/WSL 可用 `bash uefi/build-llvm.sh` 构建通常的未签名 IA32/x64 EFI 应用，依赖
Clang、lld-link 和 NASM。可传一个输出目录。它只生成独立加载器，不内嵌内核。

构建内核后执行 `python tools/make_usb_image.py --require-x64` 打包。检查器会分别校验
EFI 文件的 PE 架构和子系统，不能用改名的 IA32 文件替代 x64 文件。用
`python tests/test_boot_compat.py --usb-image usb-image.bin` 验证 BIOS、IA32 OVMF 和 x64 OVMF。

x64 EFI 应用使用微软 x64 调用约定。退出固件服务后，从低于 4 GiB 的转换代码进入
32 位兼容段，退出长模式，安装内核和启动参数，然后跳至既有 i686 入口。两种加载器都先检查
内核固定工作区是否可回收，内存映射交接优先保留低地址描述符。不需要单独构建第二份内核。
普通 EFI 应用未签名。加载器在 ExitBootServices 前从 UEFI 配置表校验并复制 ACPI
RSDP；内核独立解析 FADT/DSDT，支持 ACPI S5 和 FADT RESET_REG，不需要调用宿主电源服务。
旧加载器与传统 BIOS 仍可用传统 RSDP 扫描。硬件缩减型 S5 仅实现常见字节 IO/MMIO 寄存器；
尚无通用 AML 解释器，也不解析位于 4 GiB 以上的 ACPI 描述符表。
启动后的键鼠与 USB 大容量存储由内核接管，范围与限制见 [USB 启动说明](../docs/USB_BOOT.md)。

## Secure Boot 镜像

普通 EFI 加载器会在 Secure Boot 启用时拒绝从 FAT32 单独读取未认证的 `KERNEL.BIN`。
需要 Secure Boot 时，在 Git Bash 中先把内核嵌入两个 EFI 应用：

```sh
bash uefi/build.sh --embed-kernel kernel.bin --output-dir temp/signed-efi
```

用 Windows SDK 的 SignTool（`sign /fd SHA256 /f <签名证书PFX>`）或 `sbsign` 分别签署
两个生成的 EFI 文件，将签名版保留为 `BOOTIA32.EFI`、`BOOTX64.EFI`。不要把生产私钥放进仓库，
也不要使用测试脚本的临时证书。固件的信任数据库必须已经信任该签名证书；
本项目不安装密钥、不修改真机固件设置，也不提供微软/OEM 预信任的签名。

```sh
python tools/make_usb_image.py --require-signed --efi temp/signed-efi/BOOTIA32.EFI \
  --efi-x64 temp/signed-efi/BOOTX64.EFI -o usb-image-secure.bin
```

签名模式只执行 EFI 应用内部的内核，所以单独替换 ESP 上的 `KERNEL.BIN` 不会
替换由 Secure Boot 启动的内核。内核升级后必须重新嵌入并签名。
打包器的 `--require-signed` 只检查签名表，真正的验证由固件负责；
传统 BIOS 路径不受 Secure Boot 保护。

`python tests/test_secure_boot.py` 使用 Git Bash、OpenSSL 和 Windows SDK SignTool，
在独立的 OVMF 虚拟机变量盘中使用一次性测试证书验证签名接受与篡改拒绝。

下面保留 IA32 启动链最初开发时的记录；以本节命令为准。

## U2a：最小 EFI 应用（历史第一节，下文"目标/产出/踩坑"均属这一步）

目标：验证本机工具链能产出可在 OVMF 下启动的 32 位 EFI 应用（BOOTIA32.EFI），
并成功打印标记 `EZEFI: hello`。不改内核、不改 boot.asm。

## 产出

- `uefi/main.c`、`uefi/efi.h`：最小 EFI 应用源码。
- `uefi/build.sh`：一条命令重建 `BOOTIA32.EFI`。
- `uefi/esp/EFI/BOOT/BOOTIA32.EFI`：构建产物（可被 OVMF 当作可移动介质自动加载）。
- `uefi/serial.log`：QEMU 串口抓取日志，含标记行。

## 一键重建

```bash
bash uefi/build.sh
```

## 工具链（本机已确认存在，未下载任何东西）

- 编译器：`/d/MyOS/tools/i686-elf-tools-windows/bin/i686-elf-gcc`
  （i686-elf 交叉编译器，**不在 PATH**，需绝对路径调用）。产出 ELF32 目标文件。
- 链接器：`/c/Program Files (x86)/Dev-Cpp/MinGW64/bin/ld.exe`
  （配 `-mi386pe -subsystem 10` 把 ELF32 目标文件链接成 PE32 EFI 应用）。
- 后处理：`.../MinGW64/bin/objcopy.exe`（`--remove-section .comment`）。
- OVMF：`/d/MyOS/tools/qemu-portable-20241220/share/edk2-i386-code.fd`
- QEMU：`/d/MyOS/tools/qemu-portable-20241220/qemu-system-i386.exe`

注意：i686-elf-gcc / ld / qemu **都是原生 Windows 程序**，只认 Windows 路径。
`build.sh` 内部用 `cygpath -w` 把仓库路径转成 `D:\...` 形态再传给它们。

## 启动验证（QEMU 虚拟 FAT 当 ESP，无需 mkfs/mtools）

```bash
QEMU=/d/MyOS/tools/qemu-portable-20241220/qemu-system-i386.exe
FD=$(cygpath -w /d/MyOS/tools/qemu-portable-20241220/share/edk2-i386-code.fd)
ESP=$(cygpath -w /d/MyOS/src/uefi/esp)
LOG=$(cygpath -w /d/MyOS/src/uefi/serial.log)
"$QEMU" -machine pc -m 256 \
  -drive if=pflash,format=raw,readonly=on,file="$FD" \
  -drive if=none,format=raw,file=fat:rw:"$ESP",id=esp \
  -usb -device usb-storage,drive=esp \
  -serial file:"$LOG" -net none -nographic
```

关键：FAT 必须挂成**可移动介质**（USB 大容量存储），否则 OVMF 不会从
`\EFI\BOOT\BOOTIA32.EFI` 自动加载，只会掉进 EFI Shell。

## 踩过的坑

1. **路径形态**：上述 Windows 工具不认 `/d/...`（MSYS）路径，必须 `cygpath -w`。
2. **字符集**：i686-elf-gcc 的 `wchar_t` 是 4 字节，禁用 `L"..."` 字面量。
   屏幕用的 UTF-16 字符串一律用 `uint16_t` 数组手工构造（`'E','Z',...`）。
3. **`.comment: section below image base`**：i686-elf-gcc 产出的 `.comment` 段
   VMA 低于 PE image base，导致 OVMF 镜像加载器直接拒绝（报 `Load Error`）。
   解决：编译加 `-fno-ident`，并 objcopy `--remove-section .comment` 兜底。
4. **重定位**：用 `-fno-pic` 避免 GOT；数据引用走 PE 基址重定位（`.reloc`），
   OVMF 可正常重定位加载。当前最小程序无外部符号，链接干净。
5. **串口与 ConOut 重复**：标记在串口出现两次——一次是我们直接 `out 0x3F8`，
   一次是 OVMF 把 ConOut 也镜像到同一串口。两路都生效，属预期。

## U2b：GOP 帧缓冲（写入内核约定地址 0x5000）

`main.c` 在 `EfiMain` 里用 `BootServices->LocateProtocol` 取
`EFI_GRAPHICS_OUTPUT_PROTOCOL`（GUID `9042a9de-23dc-4a38-96fb-7aded080516a`），
从 `Mode->Info` / `Mode->FrameBufferBase` 取分辨率、像素格式、帧缓冲物理地址、扫描行跨度。

**内核约定布局（kernel/gfx.c:139-142 核对）**：物理地址 0x5000 处
- `0x5000` uint32  LFB 物理地址（0=无 LFB，回退 VGA 0x13）
- `0x5004` uint16  XRES
- `0x5006` uint16  YRES
- `0x5008` uint8   BPP（每像素字节数；当前 GOP 32bpp 写 32。注意 gfx.c 现仅接受 16=RGB565，
  故 U3 改 gfx.c 前仍会走 VGA 0x13 回退——属预期，非本步 bug）
- `0x5009` uint8   GOP PixelFormat 枚举值（0=RGBA 1=BGR 2=BitMask 3=BltOnly）
- `0x500A` uint16  保留
- `0x500C` uint32  PixelsPerScanLine（stride，单位像素）

UEFI IA32 启动阶段为 1:1 映射，按物理地址直接写入即可。PixelFormat>=3 视为不可用，不写。

串口输出两行（外加保留的 `EZEFI: hello`）：
- `EZEFI:gop <w>x<h> fmt=<N> fb=0x<HEX> stride=<N>`
- `EZEFI:gop write@0x5000 ok`

实测（OVMF i386，默认 VGA）：`EZEFI:gop 1280x800 fmt=1 fb=0x80000000 stride=1280`
（fmt=1=BGRA 32bpp，fb 落在 32 位空间）。

### U2b 新增踩坑
6. **EFI_BOOT_SERVICES 布局**：`LocateProtocol` 是第 38 个成员（Hdr 之后偏移 `0xac`/172 字节），
   不是第 37 个。介于 `HandleProtocol` 与 `RegisterProtocolNotify` 之间还有一个 UEFI 2.0 兼容的
   `Reserved` 槽（void*）——漏掉它偏移错位，会把别的 BS 函数当成 LocateProtocol，
   表现为 `EFI_NOT_FOUND` 或返回 0 但接口指针为 NULL。已用探针在多个偏移实测确认 0xac 正确。
7. 取不到 GOP（PixelFormat>=3 或 LocateProtocol 失败）时如实打 `FAIL`，不伪造数据。

## U2b-ext：枚举 GOP 全部模式，判断 RGB565 可用性

`main.c` 遍历 `Mode->MaxMode`，对每个模式调 `QueryMode` 打印
`EZEFI:mode <i> <w>x<h> fmt=<N> stride=<N>`（`fmt==2` 追加
`mask=R=0x.../G=0x.../B=0x...`）。判断 RGB565：`fmt==2 && RedMask==0xF800 && GreenMask==0x07E0 && BlueMask==0x001F`；
存在则 `SetMode` 切过去并写 BPP=16，否则保持默认 32bpp、写 BPP=32。

**实测结论（OVMF i386，edk2-i386-code.fd）**：共 30 个模式（0–29），**全部 `fmt=1`（PixelBlueGreenRedReserved8BitPerColor，32bpp）**，
没有任何 `fmt==2`（BitMask）模式，更无 RGB565。GOP 的 PixelFormat 枚举里根本没有 RGB565 这一项
（0/1=32bpp，2=BitMask 自定义掩码，3=BltOnly）。
→ **OVMF 不提供 RGB565 模式，U3 必须改 `kernel/gfx.c` 支持 32bpp（读 0x5008 的 BPP 并走 32bpp 渲染/调色板路径）**，
而不是指望 UEFI 切到 16bpp。本步不伪造模式，如实保持 32bpp 写入。

### U3 前置风险（仅记录，本步不动内核）

实测帧缓冲物理地址 `fb=0x80000000`，位于 **2GB 处**，远超内核当前 identity 映射范围（0–32MB）。
U3 加载并跳转内核后，要让内核能访问该 LFB，必须：
- 用分页把区间 `[fb, fb + stride * height * bpp]` 映射进内核地址空间，
- 且映射页表项带**不可缓存**属性（`PTE_PCD` / `PTE_PWT`），否则 CPU 缓存与显卡写入不一致会花屏/卡死。
（或在 UEFI 侧把帧缓冲 memcpy 到内核可见的低端内存，但会牺牲性能且需额外约定缓冲区。）
此问题 U3 解决，这里只建档。

## U2c：ExitBootServices + 加载内核并跳转（提交 ba3dc5e）

`main.c` 走完 GOP 之后：用 LoadedImage 取自身所在 ESP 的 `SimpleFileSystem`，
从 ESP 根目录读 `KERNEL.BIN` 到 EFI 分配的内存，然后 `ExitBootServices()`，
最后以物理地址 `0x10000` 为目标跳进内核入口。

串口标记链（顺序即依赖顺序）：

- `EZEFI:kernel size=<N>`      读到内核镜像（N 字节）
- `EZEFI:uefi magic@0x5010 ok` 在 0x5010 写下 `'UEFI'`（0x55454649）供内核识别启动路径
- `EZEFI:map n=<N>`            ExitBootServices 前取到内存映射描述符
- `EZEFI:ebs ok`               ExitBootServices 成功
- `EZEFI:mmap handoff size=<N>` 把与页池有关的描述符交接给内核（头 @0x5020，表 @0x5100）。只有 0x5030 的完整性标记存在，内核才允许使用经固件确认的 64–1024 MiB 扩展页；其中 256 MiB 以上的页仅供分散分配。旧加载器仍走低页池。

## U3：内核接收 UEFI 启动参数 + legacy/UEFI 双路径（提交 9bd0c3a）

内核侧按 0x5010 的 magic 分两条路，legacy（SeaBIOS/INT 13h）行为完全不变：

- **gfx**：新增 32bpp BGRA 直色路径（`gw_px` / `gfx_init` / 调色板），因为
  U2b-ext 实测 OVMF 只有 32bpp、无 RGB565。GOP 帧缓冲实测在 **2GB 处**，
  identity 映射（0-32MB）够不着，改由 paging 显式映射并带 `PTE_PCD`/`PTE_PWT`
  （不可缓存，否则缓存一致性问题会花屏/卡死）。
- **pmm**：UEFI 分支直接消费 loader 交接的 `GetMemoryMap`，不再依赖 CMOS 溢出探测。
  **坑**：OVMF 有 14.5MB DXE 堆落在 0x900000 且类型是 `EfiConventionalMemory` 之外的
  type 4（boot services data）——EBS 之后它们已可回收，只认 type 7 会让 10-16MB 的
  物理内存池直接耗尽。
- **一致性断言**：`pmm_selftest` 的泄漏断言改成以"进入时的基线"为准（UEFI 启动
  自带一批 loader 保留页，用 0 作基线必然误报）；`boot_selftest` 的名字表补了
  lock 项（顺带修掉全表错位一格的既有 bug）。
- **FS**：UEFI 下引导介质是 USB esp，所以 FS 指向 ATA drive 0；legacy 保持
  drive 0 为引导盘保留。

E2E：`tests/test_uefi3.py`（QMP 4464 + serial file），17 项断言覆盖
EZEFI 标记链 → GOP 1280x800 → selftest 全 PASS（OCR）→ 32bpp GUI 像素断言
（任务栏深灰 / 壁纸蓝渐变）→ 开始菜单『返回终端』回切 720x400 文本 shell →
回切后 `ver` 仍可用，全程无 kernel panic。

## 结论

32 位 UEFI 路径已完整打通：BOOTIA32.EFI 在 OVMF 下自动加载、取 GOP、加载内核、
ExitBootServices、把帧缓冲与内存映射交接给内核并跳转；内核按 0x5010 magic 走
UEFI 分支（32bpp + 高地址 fb 映射 + EBS 后内存映射），legacy 路径不受影响。
USB 侧（H2-2c 枚举 / H2-2d 键盘 / H2-2e 鼠标 / H1c 大容量存储）也已全部完成。
