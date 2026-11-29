# -*- coding: utf-8 -*-
"""ezos_qemu.py - 并行回归的资源隔离（端口段 + 私有镜像副本）

为什么需要：run_tests.py 原来是纯串行的，因为所有测试共享三样东西——
os-image.bin、disk.vhd、以及写死在脚本里的 QEMU 端口。两个测试同时跑就会
互相踩：抢同一个端口、抢同一个镜像文件（Windows 上第二个 QEMU 直接起不
来），症状是莫名其妙的 ConnectionRefused。

隔离办法：每个并行 worker 一个 slot 号（环境变量 EZOS_SLOT，由 run_tests
在启动子进程时注入）。

  - 端口：每个 slot 优先使用自己的一段（100 个），跳过无法绑定的端口。
    Windows 若预留整个范围，改用系统分配的临时端口。
  - 镜像/数据盘：slot>0 时复制一份到 temp/slot<N>/，各写各的。
    **slot 0（也就是不开启并行时）一律用仓库里的原路径**，行为与以前完全
    一致——这样并行功能的风险不会波及默认回归路径。

用法（在测试脚本里替换掉写死的常量）：

    from ezos_qemu import alloc_port, image_path, disk_path
    PORT = alloc_port()
    QMP_PORT, SER_PORT = alloc_port(2)
    PORT_A = alloc_port(3)
    IMG  = image_path()
    DISK = disk_path()
"""
import os
import socket
import shutil

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# slot 号：run_tests 并行时为每个 worker 注入不同的值；直接跑脚本时为 0
try:
    SLOT = int(os.environ.get("EZOS_SLOT", "0") or "0")
except ValueError:
    SLOT = 0

PORTS_PER_SLOT = 100
PORT_BASE = 4400 + SLOT * PORTS_PER_SLOT

_next = [0]


def _in_use(port):
    """QEMU must be able to bind, even when nobody is listening on a reserved port."""
    with socket.socket() as s:
        try:
            s.bind(("127.0.0.1", port))
        except OSError:
            return True
    return False


def alloc_port(n=1):
    """优先分配本 slot 可绑定的端口。n=1 返回 int，否则 tuple。"""
    out = []
    tried = 0
    while len(out) < n and tried < PORTS_PER_SLOT:
        p = PORT_BASE + _next[0]
        _next[0] = (_next[0] + 1) % PORTS_PER_SLOT
        tried += 1
        if not _in_use(p):
            out.append(p)
    # Keep the temporary listeners open until all ports have been assigned,
    # so the OS cannot give the same port to two entries in this batch.
    from contextlib import ExitStack
    with ExitStack() as stack:
        while len(out) < n:
            s = stack.enter_context(socket.socket())
            s.bind(("127.0.0.1", 0))
            p = s.getsockname()[1]
            if p not in out:
                out.append(p)
    return out[0] if n == 1 else tuple(out)


def _slot_copy(name):
    """把仓库根的 name 复制到本 slot 的私有目录（只在必要时复制）。

    slot 0 直接用原文件：不开启并行时行为与以前逐字节一致。
    """
    src = os.path.join(ROOT, name)
    if SLOT == 0:
        return src.replace("\\", "/")
    d = os.path.join(ROOT, "temp", "slot%d" % SLOT)
    try:
        os.makedirs(d, exist_ok=True)
    except OSError:
        pass
    dst = os.path.join(d, name)
    try:
        if (not os.path.isfile(dst)
                or os.path.getmtime(dst) < os.path.getmtime(src)
                or os.path.getsize(dst) != os.path.getsize(src)):
            shutil.copyfile(src, dst)
    except OSError:
        return src.replace("\\", "/")
    return dst.replace("\\", "/")


def image_path():
    """os-image.bin 的路径（slot>0 时是本 slot 的私有副本）。"""
    return _slot_copy("os-image.bin")


_disk_cache = [None]


def disk_path():
    """disk.vhd 的路径：每个**测试进程**一份从源盘新复制的私有副本。

    为什么不再"slot 0 直接用仓库原文件"：disk.vhd 是**会被测试写脏**的
    （格式化、写文件、故意损坏做 fsck）。不管串行还是并行，只要两个测试
    共用同一个文件，前一个写脏的盘就会污染后一个 —— 实测 core/fs 层跑
    `fsck` 与 `autofmt` 时因此 FAIL（1.8s 就退出，是前置条件不满足而不是
    超时），而这两个测试单独跑都是 PASS：单独跑时源盘恰好是干净的。
    症状很有迷惑性：报的是"fsck 在健康卷上不该报错"，实际是它拿到的是
    上一个用例留下的坏卷。

    所以每个进程进来都从仓库根的源盘复制一份（16MB，一次约 0.1s）。
    进程内缓存：同一个测试里多次调用返回同一路径，**不会**中途把盘重置
    回干净状态——有些用例是"重启后检查上一步写进去的东西"。

    多 QEMU 同时打开同一个 raw 文件在 Windows 上会失败，副本也顺带解决了
    这个（各 slot 目录不同）。
    """
    if _disk_cache[0] is not None:
        return _disk_cache[0]
    src = os.path.join(ROOT, "disk.vhd")
    d = os.path.join(ROOT, "temp", "slot%d" % SLOT)
    try:
        os.makedirs(d, exist_ok=True)
    except OSError:
        pass
    dst = os.path.join(d, "disk.vhd")
    try:
        shutil.copyfile(src, dst)
    except OSError:
        _disk_cache[0] = src.replace("\\", "/")
        return _disk_cache[0]
    _disk_cache[0] = dst.replace("\\", "/")
    return _disk_cache[0]


def kill_stale_qemu(exe="qemu-system-x86_64.exe"):
    """清掉上一轮遗留的 QEMU。

    串行（slot 0）时和以前一样直接 taskkill 全体——那时候机器上确实只该有
    自己的 QEMU。
    并行时**绝不能**这么做：会把别的槽位正在跑的机器一起杀掉，症状是某个
    测试毫无理由地 FAIL（实测 regress/fs_matrix/mouse 并行全红、串行全绿，
    就是这个）。并行时各槽位端口独立、镜像独立，残留进程不碍事（alloc_port
    会跳过被占用的端口），留到整轮结束由 run_tests 统一清理。
    """
    if SLOT != 0:
        return 0
    import subprocess
    import sys
    if sys.platform.startswith("win"):
        return subprocess.call(["taskkill", "/F", "/IM", exe],
                               stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
    name = exe[:-4] if exe.endswith(".exe") else exe
    return subprocess.call(["pkill", "-f", name],
                           stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)


def slot():
    return SLOT


def log_path(path):
    """串口日志路径：并行时每个 slot 一份，slot 0 原样返回。

    两个测试共用同一个日志文件的后果很隐蔽——A 一直读到 B 写的内容，断言
    时红时绿。串行时不冲突（一个跑完才跑下一个），所以只在 slot>0 时改名。
    """
    p = path.replace("\\", "/")
    if SLOT == 0:
        return p
    d, base = os.path.split(p)
    return os.path.join(d, "slot%d_%s" % (SLOT, base)).replace("\\", "/")
