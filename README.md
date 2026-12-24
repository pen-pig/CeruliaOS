**这是一个AI生成的项目,只是因为作者朋友一时兴起做的**
**This is a AI generated project**

# CeruliaOS · 蔚蓝

Cerulia 是开发中的 32 位 x86 操作系统。BIOS 和 UEFI 加载器启动同一个 i686 内核。建议先用 QEMU 和独立的虚拟数据盘验证改动。

## Windows

按[工具链配置说明](docs/PORTABLE_BUILD.md)准备 i686-elf、NASM、Rust、Zig 和 QEMU。在仓库根目录打开命令提示符，执行以下命令构建镜像。

```bat
build_and_test_ninja.bat build-only
```

去掉 `build-only` 可在构建后启动 QEMU。

## Linux / WSL

在 Ubuntu 24.04 下准备基础工具。

```bash
sudo apt-get update
sudo apt-get install -y git python3 binutils nasm gcc-multilib g++-multilib clang qemu-system-x86 ovmf
```

另需安装 rustup 和 Zig 0.15.1，并将二者加入 PATH。Rust 版本和组件由 [rust-toolchain.toml](rust/ezos_rs/rust-toolchain.toml) 指定。首次构建可跳过 Chromium，单独验证系统镜像。

```bash
rustup toolchain install 1.99.0 --profile minimal --component rust-src
EZOS_SKIP_CHROMIUM=1 bash build_and_test.sh build-only
python3 tests/test_image.py
python3 tools/make_usb_image.py --require-x64 --check usb-image.bin
```

生成的 `os-image.bin` 用于 BIOS，`usb-image.bin` 用于 BIOS 和 IA32/x64 UEFI。用 `EZOS_SKIP_CHROMIUM=1 bash build_and_test.sh run` 重新构建并启动 BIOS 虚拟机。首次运行创建 `disk.vhd`，后续运行会复用该数据盘。`bash build_and_test.sh clean` 清理启动镜像并保留数据盘。

如需指定工具，可将 `EZOS_CC`、`EZOS_LD`、`EZOS_NASM`、`EZOS_CARGO`、`EZOS_ZIG`、`EZOS_PYTHON` 或 `EZOS_QEMU` 设为对应可执行文件的绝对路径。

## 提交前检查

在 Linux 或 WSL 中用 Python 3.10 及以上版本执行。第一条检查暂存区，新增的构建依赖需先加入 Git。

```bash
python3 tools/check_build_inputs.py --tracked --release
python3 tests/test_build_inputs.py
python3 tests/test_linux_build.py
```

更多资料见[测试说明](tests/README.md)、[USB 启动](docs/USB_BOOT.md)、[Chromium 移植进度](docs/CHROMIUM_PORT.md)和[品牌及兼容性约定](docs/BRANDING.md)。
