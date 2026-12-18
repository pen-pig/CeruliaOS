# 真机点亮：把 Cerulia 做成可启动 U 盘（BIOS、IA32 UEFI、x64 UEFI）

> 适用对象：一个要在**真实 PC** 上点亮 Cerulia 内核的人。
> 场景：**没有屏幕、只有一根 USB-TTL/串口线**也能判断卡在哪一步。
>
> `usb-image.bin` 同时提供 legacy BIOS 引导和 ESP 里的
> `\EFI\BOOT\BOOTIA32.EFI`、`\EFI\BOOT\BOOTX64.EFI`。三条启动路径共用
> 同一个 32 位 i686 内核。QEMU 回归入口是 `tests/test_boot_compat.py --usb-image usb-image.bin`；
> 下面保留 legacy 路径的真机排障说明。

### 首次真机验收：能启动，不等于能保存

1. 用备用机器或断开日用系统盘。只接启动介质，以及一块**已备份、预先准备好的 exFAT 测试盘**。两根 U 盘可同时直插 xHCI 端口；数据盘须支持 BOT 与 512 字节逻辑扇区。内核不会把自己的混合启动盘或其 ESP 当作个人数据盘。下述验证不需要执行 `format`。
2. 记录机型、BIOS/UEFI 模式、存储接口，以及启动时 `FS: filesystem ready` 后的卷类型。以 `user` 登录，确认提示符是 `[user:/home/user] >`。如果停在 `/system` 或提示没有数据卷，先只验证 `ver` 能工作，不要在不确定盘号时尝试格式化。
3. 在用户目录挑一个**不存在**的文件名，例如 `write trial01.txt first`，再用 `write trial01.txt second` 覆盖。两次都应报告写入成功。`cat trial01.txt` 应只读出 `second`。
4. 执行 `sync`（应提示 `Storage sync complete.`），再用 `shutdown`，重新开机后用同一账户登录并读回。读到 `second` 才算该机型的保存验收通过。若报告某盘同步失败，先保留现场并排查供电、连接或磁盘支持，不要直接拔盘。开机没识别出数据卷时，系统不会替你格式化。

在开发机可先运行 `python tests/test_autofmt.py`（空盘和未知盘不被改写、手动初始化后冷启动读回）以及 `python tests/test_save_exfat.py`（空间不足时覆盖失败，旧文件仍在）。两项使用临时虚拟数据盘，不能替代上述真机验证。

`python tests/test_xhci_storage.py --image usb-image.bin --logs temp/xhci-storage` 从 xHCI U 盘启动，再用第二块 xHCI exFAT 测试盘创建、覆盖并冷启动读回；还检查 FAT16、4Kn（拒绝识别）、拔盘后 I/O 失败且 shell 可用、启动盘格式化保护。回归走 [xHCI](https://cdrdv2-public.intel.com/625472/625472_xHCI_Rev1_2b.pdf) 与 [USB BOT](https://www.usb.org/sites/default/files/usbmassbulk_10.pdf) 协议，不借用宿主盘或文件服务。

关机和重启前会同步本次开机写过、尚未确认清空缓存的盘。若设备拒绝同步或已拔出，会取消电源操作并提示盘号；`sync` 可以单独重试。它只保障已交给块层的写入，不会代替编辑器保存，也不是文件系统日志或突然断电保护。QEMU 的电源和缓存回归入口：`python tests/test_storage_power.py --bios-image os-image.bin --usb-image usb-image.bin --logs temp/storage-power`。

### NVMe：检查固件分配的地址

- 内核使用固件分配的 NVMe BAR0，不重写 PCI 地址。低于 4 GiB 的 BAR 仍可在无 PAE 的 CPU 上使用；更高的 BAR 通过临时 PAE 窗口访问，要求 CPU 支持 PAE 且其物理地址宽度覆盖该地址。
- 从 U 盘启动后查 `dmesg`：`NVME: … bar=0x… via PAE` 表示选用了高位窗口，随后还要看到 `NVME: ns0 … ready` 才算识别成功。`BAR0 aperture unavailable` 表示寄存器不可映射，驱动会跳过该设备。
- 支持一个 NVMe 控制器下无额外元数据的 512 字节或 4096 字节逻辑扇区命名空间；`lbads=12` 表示原生 4Kn。4Kn 可使用预先准备的 MBR 或整盘 exFAT/FAT 数据卷，卷的扇区大小也必须是 4096 字节；exFAT 仍要求簇不大于 8 KiB。暂不挂载 4Kn GPT，也不在系统内格式化 4Kn 盘。请用有备份的专用测试盘验收，不要写入日用系统盘。
- QEMU 用例 `--profile nvme-high` 用 QMP 核对固件实际分配了 4 GiB 以上的 BAR，再验证读写、同步故障与重试；另有无 PAE 的 BIOS 用例。`nvme-4kn` 和 `nvme-4kn-fat` 验证真 4096 字节逻辑块的读写、重启及离线镜像读回；`nvme-4kn-invalid` 检查异常分区和格式化请求不会改盘。实体机仍需单独验收。

日常保存另有三组可独立运行的 QEMU 回归：

- `python tests/test_redirect_save.py`：整盘读回核对大文件追加、满盘覆盖和不同逻辑扇区大小的 FAT 卷。
- `python tests/test_vi_big.py`：编辑 200 行文档后，在宿主机逐字节核对完整文件。
- `python tests/test_notepad_save.py`：用鼠标点击保存，验证冷启动读回、Windows 换行及不支持的文件不会被覆盖。

当前限制：Shell 单次捕获最多 4095 字节，`>>` 合并后最多 128 KiB；`vi` 最多 512 行，每行 127 字节。桌面记事本是 24 行 × 40 字节的小编辑器，可保留 LF 或 CRLF，不支持混合换行。这些限制不是硬盘或内存故障。

---

## 0. 一句话结论

用 `tools/make_usb_boot.py` 把 **`usb-image.bin`** 整盘写进 U 盘（从 LBA0
开始），**不要**把它当文件拷进某个分区。Windows 里显示成"未格式化"是正常的
——**千万别点"格式化"**，那会覆盖引导记录。

```bat
python tools\make_usb_boot.py                      :: 只读：列出磁盘 + 校验镜像
python tools\make_usb_boot.py --write --disk 2     :: 真的写盘（要手打盘号二次确认）
```

> 早年的文档让你写 `os-image.bin`（裸镜像，只支持 legacy）。那份镜像还在，
> 但请优先用 `usb-image.bin`：它多一个 FAT32 ESP，UEFI 机器才认得。

### 先确认固件和输入设备

- UEFI 固件会选择对应架构的加载器，x64 UEFI 不需要开 CSM。常规镜像未签名；启用 Secure Boot 的机器需要使用单独构建的签名镜像，见 [EFI 构建说明](../uefi/README.md)。
- x64 加载器不会把内核变成 64 位。固定内核工作区与固件保留内存冲突时，加载器会报告并退出。没有 VGA 文本模式时，内核优先用固件已配置的 GOP 帧缓冲显示 shell；不兼容的 GOP 模式仍需 COM1。
- 现在建议至少 64 MiB RAM。内核放在 28 MiB 以避开 SMM 的低地址保留区；BIOS 引导会在检测到少于 48 MiB 时提示并停止。
- PS/2 控制器缺失或无响应时，内核会跳过 PS/2 初始化。有识别到的 USB HID 键盘就用 USB；若也没有 USB 键盘，而 COM1 可用，会显示 `Keyboard: COM1 rescue input active`。用 115200、8N1、无流控的串口终端发送 `ver` 回车即可确认已进 shell；只接启用了对应串口且电平匹配的设备。
- UHCI、OHCI、xHCI 支持最多四颗控制器，EHCI 支持两颗，每颗有独立的调度与 DMA 状态。QEMU 验证了键鼠跨控制器工作、第二颗控制器的键盘登录与重插；xHCI 覆盖传统 BIOS 和 x64 UEFI 的高位 MMIO。EHCI 低速/全速直连设备仍转交给配套 UHCI/OHCI；Hub 的事务转换器路径尚待实机验证。
- UHCI/OHCI 保留一层 USB 2.0 Hub 键鼠；xHCI 支持级联 Hub，已实测两层 USB 2.0 Hub 下的键鼠和拔插内层 Hub。SuperSpeed Hub 已覆盖合成设备的描述符、深度和端口控制，尚未验证其下游真实键鼠数据。仅处理扩展坞的 USB 输入，不包含其网卡、音频、视频或 Thunderbolt 功能。
- 多把 USB 键盘、多只 USB 鼠标可以同时输入。USB 键盘共享锁定键和修饰键状态，每把独立处理按下、释放和连发。鼠标按键按设备合并，拔掉一只不会放开另一只仍按住的按钮。Boot 键盘支持 Caps Lock / Num Lock 指示灯。报告模式支持八字节键盘、单键盘用法范围的 NKRO 位图、带 Report ID 的 16 位相对鼠标、滚轮和绝对定位 USB tablet。非 Boot 键盘不猜测 LED 布局，不支持任意厂商私有报文、I²C 触控板。
- 在真机上，优先用普通有线 USB 键鼠或有标准 Boot HID 的无线接收器。启动排查时优先直插主板 USB 口；如果直插能用而扩展坞不能用，先绕开扩展坞。若键盘在 BIOS 能用但进系统不能用，请保留 COM1 的控制器探测与固件交接日志，不要把 BIOS 的响应当作内核驱动已工作。
- EHCI Hub 使用默认单转换器配置，只服务键鼠，不登记 Hub 下的存储；每个转换器每帧只安排两个小型中断端点传输。没有配套控制器或转换器时，EHCI 不能直接访问低速/全速设备。xHCI 支持开机时直插的 USB 存储，OHCI、Hub 下存储、UAS、4Kn 与拔出后重新认领数据盘暂不支持。拔出的 xHCI 存储盘号本次开机不复用。QEMU 运行验证不等同于实体机验证。
- 用 `python tests/test_usb_composite.py` 验证合成的三接口无线接收器（键盘、鼠标、多媒体）和换插；xHCI 与 `--ehci` 使用大配置描述符，`--uhci` 使用紧凑配置，`--ohci` 使用低速设备。用 `python tests/test_usb_input_platforms.py` 验证传统 BIOS / IA32 UEFI，不使用 PS/2 代替 USB 输入。
- 用 `python tests/test_usb_ohci.py` 验证 x64 UEFI 下 OHCI 键鼠，`--split-controllers` 验证两颗控制器，`--cold` 验证在空控制器上首次热插，`--companion` 验证 EHCI 转交及热插拔。Hub 和键盘灯分别跑 `python tests/test_usb_hub_hid.py --ohci` 与 `python tests/test_usb_keyboard_leds.py --ohci`。
- 用 `python tests/test_usb_ehci_hid.py` 验证 x64 UEFI 下无配套控制器、无 PS/2 的直连高速 EHCI 键鼠；`--cold` 验证系统启动后首次插入，`--storage` 验证键盘重插前后同控制器上的存储可读，`python tests/test_usb_keyboard_leds.py --ehci` 验证键盘灯。
- 用 `python tests/test_usb_ehci_hub.py` 验证模拟高速 Hub 的端口供电、复位、失败清理和 Hub 重插；原版 QEMU 的内置 Hub 仅支持全速，此用例不能验证转换器下实际收到键鼠报告。调度与描述符字段检查可用宿主 C 编译器运行 `tests/test_ehci_periodic.c`。
- 新增回归：`python tests/test_usb_multi_controller.py`（UHCI/EHCI 双控制器），`python tests/test_usb_hub_hid.py --nested`（两级 Hub 与内层换插），`python tests/test_usb_superspeed_hub.py`（SuperSpeed Hub 控制），`python tests/test_usb_nkro.py`（位图键盘和 16 位鼠标）。
- `python tests/test_usb_xhci_multi.py` 验证两颗 xHCI（可追加 `--bios`），`python tests/test_usb_multi_input.py` 验证两个复合接收器同时工作（可追加 `--split` 改为跨控制器）。两项都不依赖物理 USB 设备。
- 其他回归：`python tests/test_usb_hotplug.py`（多次重插），`python tests/test_usb_tablet.py`（非 Boot 指点设备）。

---

## 1. 镜像到底是怎么被引导的（先看懂，才不会写错）

`os-image.bin` 是两段拼起来的裸镜像：

```
os-image.bin = boot/boot.bin   (512 字节，引导扇区)
             + boot/stage2.bin (2KB，二级加载器，见下)
             + kernel.bin      (动态大小，kernel_raw.bin 向上取整到扇区并凑偶数)
```

- 内核扇区数**不再写死**：`tools/make_image.py` 按 `kernel_raw.bin` 的真实
  大小算出扇区数，写进引导扇区偏移 `0x1FC` 的保留字段，`boot/stage2.asm`
  运行时从内存读它（`KERNEL_MAX_SECTORS` 只在读到 0 或超限时兜底）。
- 内核链接在 28 MiB（`boot/layout.inc` 的 `KERNEL_DST`），由 `boot/stage2.asm` 分批搬上去。BIOS 的 `INT 13h` 先写低地址缓冲，再由 stage2 搬到 3 MiB 镜像窗口（28–31 MiB）。
- 引导扇区以 `0x55 0xAA` 结尾（BIOS 据此判定"这是可引导设备"）。
- `tools/make_usb_boot.py` 写盘时自动补零到 1024 扇区，无需手工处理。

引导流程（`boot/boot.asm` → `boot/stage2.asm`）：

1. BIOS 把 LBA0 的一个扇区（512B）加载到 `0x7C00` 并执行。
2. 引导扇区用 BIOS `INT 13h AH=42h`（扩展读）把 **stage2**（固定 4 扇区）读到 `0x10000` 并跳过去 —— 引导扇区只有 512 字节，塞不下搬内核的代码。
3. Stage2 每批用 `INT 13h` 读到低地址缓冲，再进保护模式搬到内核镜像窗口，退回实模式后读下一批。
4. 搬完进保护模式、设栈、`jmp KERNEL_DST` 进内核；A20 由引导扇区开启。

### 为什么"不能把 os-image.bin 拷进一个 FAT32 分区当文件"

引导阶段**完全不认识任何文件系统**。BIOS 只负责从 LBA0 找引导扇区并跳进去；
后面的 stage2 与内核，是引导代码用 `INT 13h` 按**绝对扇区号（LBA）**整块读上来的，
不是从某个分区里的文件读出来的。

- 如果你把 `os-image.bin` 当普通文件丢进一个格式化的 U 盘，BIOS 看到的 LBA0
  是**分区表 / 文件系统引导记录**，不是我们的引导代码 → 要么报"无可引导设备"，
  要么去执行文件系统里不相干的东西，内核根本不会被加载。
- 必须让 `os-image.bin` 的第 0 字节落在 U 盘的 LBA0，也就是**整盘写入**。

### 为什么"写完像未格式化，别去格式化"

镜像里**没有 MBR 分区表**（`boot.bin` 本身就是引导扇区，不是分区引导记录）。
所以 dd 到 U 盘后，U 盘的第一个扇区就是引导扇区，整盘在操作系统眼里是
"没有分区表的超级软盘"。Windows 弹出"需要格式化"是预期行为——**点取消**，
格式化会覆盖引导扇区，U 盘就再也起不来了。

### UEFI 现在也能启动了

`usb-image.bin` 的布局由构建器确定；当前 FAT32 ESP 从 LBA16384 开始，
里面有 `EFI/BOOT/BOOTIA32.EFI`（PE32）、`EFI/BOOT/BOOTX64.EFI`（PE32+）与
`EFI/KERNEL.BIN`。固件按标准流程走：分区表 -> 认到 EFI 系统分区 ->
与固件架构匹配的 EFI 加载器 -> 读 `KERNEL.BIN` 进内存 -> 跳转。

所以：

- **UEFI 模式（关 CSM）**：固件加载与自身架构相符的 IA32 或 x64 EFI 程序；两者启动同一个 i686 内核。
- **Secure Boot 必须关**：我们的引导器没有签名，Secure Boot 会拦下未签名的 PE。
- **legacy 模式（开 CSM）**：走 LBA0 的 MBR 链式引导，同样通。

> 踩过的坑：ESP 是 FAT32，FAT 表的表项下标是**簇号**而不是"簇号-2"
> （前两项保留）。写错会导致根目录看着正常、子目录却是空的、文件读一半
> IO Error——而所有 BPB 字段断言都是绿的。`tests/test_usbboot.py` 现在
> 会真的走 OVMF 启动来守这条线。

### U 盘以什么方式被枚举

BIOS 把 U 盘当成 **USB-HDD** 或 **USB-ZIP** 来枚举，取决于主板和 U 盘。
- 首选 **USB-HDD（硬盘仿真）**：我们的镜像无分区表，按超级软盘方式也能被
  大多数 BIOS 的 USB-HDD 仿真认出来启动。
- 部分老机器/部分 U 盘，需要在 BIOS 启动菜单里选 **USB-ZIP** 或
  **Removable / FDD 模式**；反过来，有些机器选了 USB-ZIP 反而起不来。
  **如果 USB-HDD 起不来，第一件事就是换一个启动项（ZIP/FDD/HDD）试试**，
  而不是怀疑镜像。

### 关键坑：镜像扇区数必须是偶数（现在默认 pad 到 1024 扇区）

实测（QEMU SeaBIOS 1.16.3）：993 扇区（奇数）的镜像会被 BIOS 认出
（`USB MSC ... sectors=993`）、排进启动顺序，但 `Booting from Hard Disk`
后**读盘失败**（"could not read the boot disk"）；pad 到 **1024 扇区
（512KB 整）** 立即成功。真机 BIOS 的 USB 启动实现各有各的怪癖，
对齐到整 KB 是零成本的保险。

`tools/make_usb_boot.py` 现在**写盘前自动 pad 到 1024 扇区**（只多写
15KB 零，kernel.bin/UEFI 契约不受影响）；`tests/test_usbmsc.py` 用动态
pad 的镜像做 E2E。

### 引导之后：内核自己就是 U 盘的主人（H1c 已完成）

BIOS 的 INT 13h 仿真只活在实模式——内核一进保护模式那条通路就没了。
Cerulia 内核自带 **USB Mass Storage 驱动（BOT + SCSI 子集）**：
- 启动时自动认领 U 盘：`USB-MSC: unit0 ... sectors=... blksize=512 ready`
- U 盘注册为 **drive 12 起**，但盘号取决于枚举顺序。单独的数据 U 盘可用 `ls`、`cat`、`write`；例如第一根为启动盘时，第二根通常是 `setdrive 13`。
- **混合启动 U 盘与数据盘分开**：前者不会作为数据卷挂载，格式化也会被拒绝。关闭虚拟机的冷读回已验证，未验证非正常断电后的真实介质落盘。

USB HID 键盘同样已支持（H2-2d），真机上 U 口键盘可以直接用；老机器
进不了内核前仍靠 BIOS 的 USB Legacy 模拟（见排查表第 10 行）。

---

## 2. 三平台制作步骤

> 通用铁律（适用于所有平台）：
> 1. 先确认你要写的盘**确实是那块 U 盘**，方法是看容量（U 盘容量和别的盘对得上吗）
>    和型号（U 盘外壳/标签上的字）。
> 2. **写错盘 = 那块盘上的数据全部清空且难以恢复。** 操作前先拔掉不相关的
>    移动硬盘，避免手滑选错。
> 3. 写完别在 Windows 里点"格式化"。直接弹出 U 盘去真机试。

### 2.1 Windows

Windows 没有自带 `dd`，有三条可行路线，**任选其一**。最稳妥的是前两条
（图形化，确认盘符时更不容易错）。

#### 路线 A：Win32 Disk Imager（图形化，最不容易写错盘）

1. 去官网下载并安装 Win32 Disk Imager（开源）。
2. 插上目标 U 盘。
3. 打开程序：
   - **Image File**：浏览选到 `usb-image.bin`。
   - **Device**：下拉框选**目标 U 盘的盘符**（例如 `F:`）。
     **风险提示**：下拉框只显示盘符，务必对照"计算机"里看到的 U 盘盘符，
     不要凭记忆选。如果你有两块盘盘符相近，先拔掉无关盘再开程序。
   - 如果镜像不在列表里，把右下角文件类型改成 `*.*` 再选。
4. 点 **Write**。程序会弹窗再次确认"将写入 X:，数据会被覆盖"，确认无误点 Yes。
5. 进度条走完显示 `Write Successful`，点 **Exit**，在系统托盘里"安全弹出"U 盘。

```
# 没有命令行可复制——这是 GUI 操作。
# 唯一要你手动确认的就是 Device 下拉框里的盘符，选错盘就毁数据。
```

#### 路线 B：Rufus（必须用"DD 镜像模式"，不是 ISO 模式）

> 如果写盘软件提供 **ISO 镜像模式**，不要选。它会解构镜像再
> 按自己的引导方式写，**那会丢失我们的引导扇区，起不来**。必须选 **DD 镜像模式**。

1. 插上目标 U 盘，打开 Rufus。
2. **设备**下拉框选目标 U 盘（同样按盘符/容量确认）。
3. 点 **选择**，挑 `usb-image.bin`。
4. 选完之后 Rufus 会弹一个对话框：
   _"How do you want to write this image?"_（你要以哪种模式写入？）
   - 选 **`DD Image`**（DD 镜像模式），**不要选 `ISO Image`**。
5. 点**开始**，再确认一次覆盖警告。
6. 完成后直接拔出 U 盘（Rufus 写完已安全卸载）。

```
# Rufus 是 GUI，同样没有命令行。致命点只有一句：弹窗里必须选 DD Image。
```

#### 路线 C：dd for Windows（命令行，适合脚本化/无 GUI 环境）

1. 下载 `dd for Windows`（chrysocome 的 `dd.exe`），放到 PATH 或当前目录。
2. **确认物理磁盘号**（见下）。
3. 以**管理员**身份打开 cmd / PowerShell 执行：

```cmd
REM 先确认磁盘号（见 2.1 的"磁盘号确认方法"）。下面假设目标盘是 PhysicalDrive2。
REM of 后面必须是 \\.\PhysicalDriveN，N 是物理磁盘号，不是盘符！
dd if=usb-image.bin of=\\.\PhysicalDrive2 bs=1M --progress
```

> 风险提示：`\\.\PhysicalDrive2` 是整个物理盘。N 写错，那块盘（可能是你的系统盘！）
> 直接被覆盖。执行前务必用下面的方法核对 N。

#### Windows 磁盘号确认方法（路线 C 必看，路线 A/B 也建议核对）

用 PowerShell 看每块磁盘的**编号、型号、容量**：

```powershell
Get-Disk | Select-Object Number, FriendlyName, Size, TotalSize, BusType | Format-Table -AutoSize
```

只看 U 盘的 BusType（`USB`）和容量（比如 15,932,346,624 字节 ≈ 16GB）来认盘。
如果想进一步确认某块盘的盘符，避免认错：

```powershell
Get-Disk -Number 2 | Get-Partition | Get-Volume | Select-Object DriveLetter, FriendlyName, Size
```

（把 `2` 换成你怀疑的盘号，看 DriveLetter 是不是你那个 U 盘的盘符。）

更底层、能看到序列号的方法（cmd 即可）：

```cmd
wmic diskdrive list brief
```

> 一句话原则：在 Windows 上，**容量对得上 + 总线类型是 USB** 才是你的 U 盘；
> 系统盘通常是 `Number 0` 且 BusType 是 `SATA`/`NVMe`，**绝对不要碰 Number 0**。

---

### 2.2 Linux

```bash
# 1) 插上 U 盘，确认设备名。看容量和型号，别凭 sda/sdb 猜。
lsblk -b -d -o NAME,SIZE,MODEL,TRAN | grep -i usb
# 或者是想看全部盘再肉眼挑：
lsblk -b -d -o NAME,SIZE,MODEL,TRAN

# 2) 确认 U 盘当前没被挂载（写裸设备前必须卸载，否则数据损坏/写入不一致）
lsblk /dev/sdX          # 看下面有没有挂载点
sudo umount /dev/sdX*   # 把该盘所有分区都卸掉（U 盘通常是 sdX1 等）

# 3) 把镜像整盘写入。of 必须是整块设备 /dev/sdX，不能是某个分区 /dev/sdX1。
#    写错盘同样毁数据——再核对一次 SIZE 对不对。
sudo dd if=usb-image.bin of=/dev/sdX bs=1M status=progress conv=fsync

# 4) 等命令返回、缓冲落盘（conv=fsync 已保证），再拔出：
sync
```

> 风险提示：`/dev/sdX` 写错就是整盘清零。Linux 上最常见的事故是系统盘恰好是
> `sda` 而 U 盘是 `sdb`，但你手滑写成 `sda`。**写之前用 `lsblk` 的容量确认两遍。**

---

### 2.3 macOS

```bash
# 1) 插上 U 盘，列出所有磁盘，按容量认 U 盘（通常是 /dev/diskN，N 是数字）
diskutil list

# 2) 卸载（不是弹出）U 盘的所有卷，让原始设备可写。
#    假设 U 盘是 /dev/disk4
diskutil unmountDisk /dev/disk4

# 3) 整盘写入。of 用 /dev/rdiskN（原始设备，比 /dev/diskN 快很多）。
#    rdisk 写错同样毁数据，先按容量确认 N。
sudo dd if=usb-image.bin of=/dev/rdisk4 bs=1M
#    想看进度：macOS 的 dd 不支持 status=progress，可另开一个终端按 Ctrl+T 看实时进度。

# 4) 写完确保缓冲落盘再拔：
sync
diskutil eject /dev/disk4
```

> 风险提示：macOS 上 `/dev/disk0` 通常是内置硬盘，**永远不要写 disk0**。
> 只用 `diskutil list` 里容量对得上的那块外接盘。

---

## 3. 真机 BIOS 设置清单

进 BIOS（开机狂按 Del / F2 / F12 视主板而定），逐项确认：

| 设置 | 应设为 | 说明 |
|---|---|---|
| **CSM / Legacy Boot / 兼容性支持模块** | **Enabled（开启）** | 纯 Legacy BIOS 内核，必须开 CSM 才能跑 16 位引导代码。 |
| **Secure Boot（安全启动）** | **Disabled（关闭）** | Secure Boot 只认签名 EFI，会直接拦掉我们的裸镜像。 |
| **Boot Mode / 启动模式** | 两种都行 | UEFI 模式需要 **关 Secure Boot**；legacy 模式（CSM 开）兼容性最好。 |
| **USB 启动项优先级** | 把 **USB-HDD / USB 设备** 挪到硬盘前面 | 否则主板会先去启动系统盘，跳过 U 盘。 |
| **USB 仿真类型（如有）** | 先试 **USB-HDD**；起不来再换 **USB-ZIP / FDD** | 见第 1 节最后的枚举说明。 |
| **SATA 模式（AHCI / IDE / RAID）** | 见下 | 决定你用 `setdrive` 选几号盘（见第 5 节排查表）。 |

**关于 SATA 模式（AHCI vs IDE）——与后面 `setdrive` 的关系：**
- **AHCI 模式**：SATA 控制器走 AHCI，内核扫描 PCI class `0x0106` 控制器，
  端口号 0~N，`setdrive 4-11` 选 AHCI 盘。这是 H1b 验证过的路径。
  **真机 bring-up 检查单（串口诊断速查 + 症状表）见 `docs/AHCI_BRINGUP.md`**。
- **IDE / 兼容模式（有时叫 RAID 或 ATA）**：控制器退化为 IDE（ATA PIO），
  内核走 `setdrive 0-3` 选 IDE 盘（主/从，主盘控制器 0/1，从盘 2/3）。
- 没把握就**先用 AHCI 模式**写盘试；进 shell 后用 `setdrive` + `ls` 看哪个盘能挂上。

---

## 4. 启动后"预期看到什么"（对照用）

接上 USB-TTL 线到主板 COM1（见第 5 节"串口一条都没有"里的接线），
115200 8N1，上电后串口应**依次**出现（屏幕也会同步显示，但无屏时看串口即可）：

```
SERIAL: COM1 115200 8N1 loopback OK          ; 串口自检通过，之后所有信息都镜像到这里
VBE: boot probe OK, LFB 0x........ (16bpp RGB565)   ; 或 "VBE: no LFB mode probed, will fallback to VGA 0x13 320x200x256"
SELFTEST: kmalloc  kernel heap        ... OK        ; 第 1 项
SELFTEST: paging   identity + map/unmap ... OK
SELFTEST: pmm      page frame allocator  ... OK
SELFTEST: elf      ELF32 loader        ... OK
SELFTEST: fpu      x87 arithmetic      ... OK
SELFTEST: calc     expression engine   ... OK
SELFTEST: exec     ring3 ELF run       ... OK
SELFTEST: fd       file descriptors    ... OK
SELFTEST: serial   COM1 diagnostic     ... OK        ; 以上 8 项 = 核心子系统
SELFTEST: pit      system timer tick   ... OK        ; 以下 13 项 = 硬件/软件探针
SELFTEST: rtc      CMOS wall clock     ... OK
SELFTEST: ata      block device MBR    ... OK
SELFTEST: pci      bus enumeration     ... OK
SELFTEST: nic      rtl8139 MAC         ... OK
SELFTEST: acpi     FADT/_S5 tables     ... OK
   （找不到 FADT 时打印：ACPI: FADT not found - legacy QEMU power）
SELFTEST: kbd      8042 controller     ... OK
SELFTEST: vga      text mem page1      ... OK
SELFTEST: tsc      cycle counter       ... OK
SELFTEST: div64    64-bit division     ... OK
SELFTEST: pipe     kernel pipe pair    ... OK
SELFTEST: string   str/fmt helpers     ... OK
AHCI: port 0 online (model: ...)                ; 若 SATA 在 AHCI 模式且有盘
AHCI: port 1 absent (SSTS.DET != 3)             ; 空端口
...
Cerulia>                                            ; 进 shell，可以敲命令了
```

> 自检共 **21 项**：8 个核心子系统（kmalloc/paging/pmm/elf/fpu/calc/exec/fd）
> \+ 13 个硬件/软件探针（serial/pit/rtc/ata/pci/nic/acpi/kbd/vga/tsc/div64/pipe/string）。
> 任何一项失败只会打印一行 `SELFTEST: ... FAIL`/异常，不会拦住启动；
> 但**那一行就是排查线索**——对照上面这串，看卡在第几项之后。

---

## 5. 排查清单（现象 → 最可能原因 → 怎么验证）

> 用法：从上到下，按你"实际看到的现象"找对应行，照"怎么验证"逐一排查。
> 没有屏幕时，**第 6~8 行（串口相关）是主战场**。

| # | 现象 | 最可能原因 | 怎么验证 / 怎么办 |
|---|---|---|---|
| 1 | **完全无显示、串口也一条都没有**（机器像没通电） | ① U 盘没插好 / 没被选为启动项；② 主板根本没从 U 盘启动；③ 电源/接线问题 | 进 BIOS 启动菜单（F12/Boot Menu）手动选 USB 设备；换 USB 口（优先后置主板直连口，别用前置面板或 hub）；确认 U 盘灯有活动。 |
| 2 | **有 BIOS 画面，但报 "No bootable device / 无可引导设备"** | ① 用了 ISO 模式（Rufus）或把镜像当文件拷进分区，LBA0 不是引导扇区；② 选了纯 UEFI 模式但没关 Secure Boot | 重做 U 盘，确认是 **整盘 DD 写入**（Rufus 选 DD Image）。UEFI 模式请**关 Secure Boot**；不行就改回 Legacy（CSM 开），两条路都通。 |
| 3 | **卡在读盘**（屏幕停在 `Loading kernel...` 或 `Disk read error!`） | ① 镜像没写完整（U 盘被提前拔出 / `conv=fsync` 没等）；② U 盘主控对 `INT 13h` 扩展读支持差；③ 写错盘导致镜像残缺 | 重新整盘写入并等 `sync`；换一个品牌/U 盘的盘（某些杂牌盘 INT13 扩展读有问题）；用 `tools/make_usb_boot.py` dry-run 确认首扇区 `0x55AA` 和大小。注：`Disk read error!` 是引导代码自身打印的，说明 BIOS 已加载引导扇区、但读内核扇区失败。 |
| 4 | **卡在 A20**（进不了保护模式，无任何后续输出） | 老机器 A20 门没开，三重回退仍失败（极少见，多见于很老的 486/早期 Pentium） | 串口若连着，看是否停在 VBE/SELFTEST 之前；换更老或更新的机器；这基本是硬件兼容问题，软件侧已做三重回退。 |
| 5 | **卡在 VBE**（屏幕花屏/黑屏，但串口可能还在走） | VBE 探测卡死或 LFB 地址异常（个别集成显卡 BIOS 有 bug） | 串口若打出 `VBE: no LFB mode probed, will fallback to VGA 0x13 320x200x256` 是正常的，会自动回退；若完全卡死无串口，是显卡 VBE BIOS 问题，换显示器接口/换机器。 |
| 6 | **串口一条都没有**（连 `SERIAL:` 都没有） | ① 串口线接法错（TX/RX 交叉、GND 没接）；② 波特率/参数不对（必须是 115200 8N1）；③ 主板 COM1 被禁用或地址不是 0x3F8；④ 用的不是 COM1 | **接线**：USB-TTL 模块的 **TX→主板 COM1 RX（接主板 9 针座的 2 脚）、RX→主板 COM1 TX（3 脚）、GND→GND（5 脚）**；注意是交叉（模块的 TX 接对方的 RX）。**参数**：终端软件 115200 8N1 无流控（无 XON/XOFF、无 RTS/CTS）。**BIOS**：进 BIOS 确认 `Serial Port / COM1` 是 Enabled，模式 Standard（不是 SOL/Disabled），地址 0x3F8/IRQ4。内核只接 COM1（0x3F8），别接 COM2。 |
| 7 | **串口有输出，但屏幕全黑** | 只是没接显示器或显示器输入源选错；内核本身正常 | 这是**最理想**的排障状态——所有信息都在串口。确认显示器信号源（VGA/HDMI 切对）；若坚持要屏，按第 5 节看 K 项。 |
| 8 | **只有 `SERIAL: COM1 115200 8N1 loopback OK` 一行，之后就没了** | 串口自检通过了，但内核早期（VBE/A20/保护模式切换）在某处静默挂死 | 对照第 4 节预期输出，缺的就是卡住的那一步：没 `VBE:` 行 → 卡 VBE（见第 5 行）；连 SELFTEST 都没有 → 卡在 A20/保护模式（见第 4 行）。若串口在 SERIAL 后彻底停，多半是显示/保护模式切换时的硬件异常。 |
| 9 | **进得了 shell（Cerulia> 出来了），但 AHCI/SATA 盘没识别** | ① SATA 模式是 IDE，却用 `setdrive 4-11`；② 没盘 / 端口空；③ 控制器不是 class 0x0106 | 在 shell 里：先 `pci` 看有没有 `0106` 类设备；`AHCI: port N online` 有没有打出来；按 BIOS 里 SATA 模式选盘：`AHCI` 模式用 `setdrive 4`（或 5/6…），`IDE` 模式用 `setdrive 0-3`；换端口号再 `ls` 试。空端口会打 `absent (SSTS.DET != 3)`，那是物理没接盘。 |
| 10 | **键盘/鼠标无响应** | 可能只有当前未驱动的 USB 控制器；无输入不一定表示启动失败 | 看串口是否已出现 shell 提示符；若有救援输入提示，可从 COM1 输入。也可尝试 PS/2 有线键盘、受支持的 USB 控制器，或固件提供的 USB Legacy 功能。 |
| 11 | **进 shell 但 `ls` 看不到数据盘/文件系统** | 没 `setdrive` 选盘，或所选盘没有内核支持的 FS | shell 里 `setdrive <n>` 切换盘号（AHCI 用 4-11，IDE 用 0-3），再 `ls`；内核支持 exFAT/FAT/ext4/NTFS/F2FS/EROFS/ReFS，盘得是这些格式之一。引导盘（0 号）不会自动挂载，防误格。 |
| 12 | **串口只到 `SERIAL:` 就 `SERIAL: COM1 not present - debug output disabled`** | 内核没找到 COM1（自检判定串口不存在），后续所有 klog 都不会镜像到串口 | 这是串口自检**失败**的标志（和"一行 OK"相反）。说明 COM1 没枚举到/地址不对。进 BIOS 确认 COM1 Enabled 且地址 0x3F8；或主板根本没 COM1（需用 PCI 串口卡——当前内核只认板载 0x3F8）。 |

> 口诀：**没串口输出先查线（TX/RX 交叉 + GND + 115200 8N1）；有串口但卡住就对照第 4 节看缺哪一行；进 shell 没盘查 `setdrive` 和 SATA 模式；键鼠不动换 PS/2。**

---

## 6. 附：一键检查镜像 + 安全写盘工具

仓库自带 `tools/make_usb_boot.py`，它**默认只做只读检查**，列出本机磁盘、
校验镜像（大小是 512 的倍数、首扇区以 `0x55AA` 结尾）、打印将要写入的字节数和
目标盘容量；**只有显式 `--write --disk N` 并二次输入盘号确认后才会真写**，
绝不自动选盘。详见该脚本内的 `--help`。

```bash
# 只读自检（不写任何东西）：列出磁盘 + 校验镜像
python3 tools/make_usb_boot.py

# 真的写盘（务必先核对 dry-run 打印的磁盘号和容量）
python3 tools/make_usb_boot.py --write --disk 2
# 脚本会再次要求你输入 "2" 确认，输错就中止，绝不误写。
```

> 想用脚本写盘，Windows 上请以**管理员**运行（写物理盘需要权限）；
> Linux/macOS 用 `sudo`。写错盘的后果脚本无法替你承担——它只负责"逼你确认两遍"。

#### Windows 上不要用 `os.open` / `os.write` 写物理盘（实测踩坑）

2026-11-24 实测：在 Windows 上用 Python 的 `os.open(r"\\.\PhysicalDriveN", os.O_WRONLY)`
写 U 盘，`os.open` **成功**（不报权限错），但第一次 `os.write` 必抛：

```
OSError: [Errno 9] Bad file descriptor
```

原因：MSVCRT 的 `_open` 对 `\\.\PhysicalDriveN` 只申请到 `GENERIC_WRITE`，
句柄没有读权限，内核的 `WriteFile` 返回 `ERROR_INVALID_HANDLE (6)`，被 Python
映射成 errno 9。**这与管理员权限无关**——提权到管理员后照样报同一个错，
很容易误判成"权限不够"。

所以 `tools/make_usb_boot.py` 在 Windows 上**绕开 CRT，直接调 Win32 API**：

- `CreateFileW(path, GENERIC_READ|GENERIC_WRITE, FILE_SHARE_READ|FILE_SHARE_WRITE, ...)`
  —— 同时要读写（回读校验用同一个句柄），且必须共享，否则盘上有活动卷时
  独占打开会失败（errno 32 sharing violation）。
- `SetFilePointerEx` + `WriteFile` / `ReadFile` 按偏移读写，
  `FILE_FLAG_WRITE_THROUGH` 保证落盘，`FlushFileBuffers` 收尾。
- 非 Windows 平台走 `os.pwrite` / `os.pread`，语义一致。

#### 更隐蔽的一个坑：卷锁会让"写到卷覆盖区"被拒

改用 Win32 API 后，写入推进到了第 2 块，又失败了：

```
OSError: [Errno 5] WriteFile(off=1048576,len=1048576) 失败: 拒绝访问。
```

**第 1 块（偏移 0，1 MiB）成功，第 2 块（偏移 1 MiB）被拒。** 原因是
NTFS 挂载后持有物理设备的写锁：对 `\\.\PhysicalDriveN` 的原始写入，
**只要落在卷覆盖的扇区范围内**，内核就拒绝，返回 `ERROR_ACCESS_DENIED`。

本机 NTFS 分区的偏移恰好是 1048576 = 1 MiB，正好和写块边界对齐，
所以失败点精准落在卷首扇区——看起来极像"写完 1MB 就不让写了"这种
玄学问题，实际是卷锁。

正确做法（微软文档指定的序列，与 Rufus / dd for Windows 一致）：

1. 找到目标盘上的卷。首选 PowerShell `Get-Partition -DiskNumber N |
   Get-Volume` 的 `UniqueId`，它直接给出 `\\?\Volume{GUID}\`；
   退路是 `FindFirstVolumeW` 枚举 + `IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS`
   查所属物理盘。
2. 对每个卷：`FSCTL_LOCK_VOLUME`（先加独占锁，dismount 才干净）
   → `FSCTL_DISMOUNT_VOLUME`（卸载文件系统，让 NTFS 刷完缓存元数据
   并交出该区域）。
3. **保持句柄打开直到写盘完成** —— 卷锁随句柄关闭才释放。

工具里的 `_WinVolumeGuard` 就是干这个的。另外两条注意事项：

- **卷设备路径带尾斜杠时，用默认 flag 打开会返回 `ERROR_PATH_NOT_FOUND (3)`**，
  必须去掉尾斜杠或加 `FILE_FLAG_BACKUP_SEMANTICS`。
- **本机 Storage 模块没有 `Dismount-Volume` cmdlet**（模块导出列表里只有
  `Dismount-DiskImage`）。用它做卸载会静默失败。更糟的是早期代码用
  `; "DONE"` 判断成功，cmdlet 不存在时 PowerShell 报错但 `"DONE"` 照样
  输出 → **假阳性**，卷从未被卸载，还顺手把真正的错误吞了。所以这里
  改用 Win32 原生 IOCTL，错误码直接拿得到。

#### 写盘前的准备与禁忌

- 工具在写入前会自动锁卷 + 卸载卷；万一仍被拒（errno 5），会自动
  兜底执行 `Clear-Disk -Number N -RemoveData`（diskpart `clean` 的
  PowerShell 等价物）清掉分区表后重写。
- **不要 `Set-Disk -Offline`**：磁盘离线后 `\\.\PhysicalDrive1` 会变成
  "设备未就绪"，反而写不进去。锁卷 + 卸载卷就够了。
- **不要用 PowerShell 的 `text=True`** 捕获输出：中文系统下 PowerShell
  输出是 GBK，按 UTF-8 解会抛 `UnicodeDecodeError`，把真正的错误
  冲掉。工具里的 `_run()` 改成收 bytes 再按 `utf-8 → gbk → latin-1`
  依次尝试解码。
