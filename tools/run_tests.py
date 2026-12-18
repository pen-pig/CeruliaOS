# -*- coding: utf-8 -*-
"""run_tests.py - 串行跑 E2E 回归（长程任务的验证回路）。

为什么需要：仓库里有 43 个测试脚本，每个要 1-15 分钟，手动一个个敲既慢
又容易漏。串行是硬要求——测试之间共享 os-image.bin 与 QEMU 端口，并行会
互相抢锁（症状是莫名其妙的 ConnectionRefused）。

分层（越靠前越该常跑）：
    core    每次改动都跑：镜像契约 + 总回归 + 对拍 + 输入
    fs      文件系统相关：exFAT/FAT/路径/系统卷
    usb     USB/输入栈
    net     网络栈
    static  静态检查：内核栈帧预算（tools/check_stack.py，不跑 QEMU）
    deep    慢但能抓到"只在坏盘上暴露"的缺陷：坏盘健壮性 + socket/TCP
    full    全部
    changed 按 git 改动自动选（长程任务里最常用）
    <名字>  直接跑指定测试（可多个）

用法：
    python tools/run_tests.py core
    python tools/run_tests.py changed
    python tools/run_tests.py full
    python tools/run_tests.py test_mouse test_hostfs

并行（--jobs / -j，默认 1 = 串行）：
    python tools/run_tests.py core fs -j 4

原来只能串行，因为所有测试共享 os-image.bin、disk.vhd 和写死在脚本里的
QEMU 端口——两个一起跑就会互相踩。现在每个并行槽位（EZOS_SLOT）有自己的
端口段和一份镜像/数据盘副本（见 tests/ezos_qemu.py），所以能并行：
core+fs 从 43 分钟降到十几分钟。slot 0 = 不并行，路径与以前逐字节一致，
所以并行功能的风险不会波及默认回归。

输出：每项 PASS/FAIL/TIMEOUT + 耗时，末尾汇总；报告同时写 temp/test_report.txt。
退出码非 0 = 有失败（可直接串进 CI/ninja）。
"""
import os
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS = os.path.join(ROOT, "tests")
REPORT = os.path.join(ROOT, "temp", "test_report.txt")
# 互斥锁：run_tests 每项开始前会 taskkill 掉所有 QEMU（清上一项残留）。
# 两个实例同时跑就会互相杀——症状是某项莫名其妙 ConnectionRefused/FAIL，
# 看起来像测试坏了。踩过一次，所以加文件锁挡住。
LOCK = os.path.join(ROOT, "temp", "run_tests.lock")
LOCK_MAX_AGE = 4 * 3600.0
PY = sys.executable

# 层级定义。key 是层级名，value 是测试模块名（不含 test_ 前缀与 .py）。
LAYERS = {
    "core": ["image", "vhd", "regress", "fs_matrix", "multilang", "mouse",
             "termwrap", "stackchk", "systest", "oomtest", "userfs", "cc", "foundation",
             "boot_compat", "shell_daily"],
    "fs":   ["fsref", "hostfs", "fatpath", "path", "sysvol", "rmdir",
             "reformat", "autofmt", "ext4vol", "f2fsvol", "refsvol", "exfatvol",
             "fsck", "save_exfat", "redirect_save"],
    "usb":  ["usbenum", "uhci", "uhci_control", "usb", "usbkbd", "usbmouse",
             "usbmsc", "usbboot", "ehci", "usb_browser_input", "usb_keyboard_hold",
             "usb_hotplug", "usb_hub_hid", "usb_tablet", "usb_keyboard_leds",
             "usb_composite", "usb_input_platforms", "usb_ohci", "usb_ehci_hid", "usb_ehci_hub",
             "usb_nkro", "usb_superspeed_hub", "usb_multi_controller",
             "usb_xhci_multi", "usb_multi_input"],
    "net":  ["netapp", "dhcp", "dns", "fetch", "browser_network", "browser_images", "browser_css", "browser_boxes", "browser_js"],
    "gui":  ["vi", "vi_big", "vi_color", "notepad_save", "cjk", "uefi3", "exitmode", "html"],
    # gprobe：GUI 交互探针（tests/probe_*.py）。与 gui 层不同——gui 层是
    # 像素/OCR 判据，gprobe 层是**交互行为**判据（点击生效、双击最大化、
    # 焦点排他、9 应用 + 7 游戏巡检、随机组合流）。两者互补：gui 红了说明
    # 画错了，gprobe 红了说明行为不对（但画对了）。
    # 名字不带 test_ 前缀，所以 resolve_script 要多试 probe_<name>.py。
    "gprobe": ["clickloss", "apps", "fuzz", "combo2", "interact"],
    # corrupt：故意把盘改坏后断言内核不卡死（6 FS，黄金盘 + 随机翻位 +
    # 定向损坏，约 45 分钟）
    "deep": ["step7_sock", "step7_tcp", "corrupt"],
    "hw":   ["ahci", "nvme", "power", "edge", "heap", "jobs", "lock"],
    "util": ["digest"],
    # 静态检查（不是 tests/test_*.py，而是 tools/*.py）
    # encoding：编码闸门（无 U+FFFD / 无 GBK 残留字节），几秒跑完，守住
    # 2026-10-09 重写过的那批注释不再被转码碾坏
    # help：命令表与 cmd_help 明细的一致性（tools/check_help.py）
    # cpu：指令集闸门（tools/check_cpu.py）——外来语言产物里不许有 SSE，
    # 内核只 fninit 不开 CR4.OSFXSR，撞上就是 #UD（已实测踩过）
    # vmx：VMware 配置闸门（tools/check_vmx.py）——缺 virtualHW.version /
    # config.version 时 VMware 26 只给一句 "Internal error"，极难定位
    # html：HTML 解析/断行对拍（tools/check_html.py -> tests/test_html_probe.py）
    # ——生产 Rust 实现 vs 独立 Python 参考实现逐字节比。放在 static 是因为它
    # 只编译一个宿主探针、跑几十条向量，几秒钟，不碰 QEMU。改 html.rs /
    # ref_html.py 必须跑它，否则"两边一起错"没人发现。
    #
    # **这里必须写 check_html 而不是 html**：解析器按
    # `tests/test_<name>.py` 优先匹配，"html" 会先命中 E2E 的
    # tests/test_html.py —— 那是起 QEMU 跑内核的慢测试（60s+、会删串口日志、
    # 在带删除钩子的环境里还会被拦成 FAIL），而 check_html.py 从来没被执行过。
    # 所以对拍闸门形同虚设，static 层每次都在跑 E2E。
    "static": ["check_stack", "stack", "encoding", "help", "check_cpu",
               "check_vmx", "check_html", "usbmsc_rules", "check_alloc",
               # lint：BANNED 家族 + 文件级 ERROR 规则（ahci.c 的 W 位/BOHC
               # 闸门住这儿）。以前 lint 只靠人手动跑——闸门不被调用等于
               # 没有，2026-10-18 接进回归。几秒跑完，不进 QEMU。
               "lint"],
}

# 改动文件 -> 必跑层级。键是路径子串。
WATCH = [
    ("exfat", "core fs"), ("fat.c", "core fs"), ("fs.c", "core fs"),
    # fsck 的破坏用例是定向改字节，改动任一端（内核扫描 / 宿主机参考实现）
    # 都可能让"好盘也报问题"这种假阳性溜过去
    ("fsck", "core fs"), ("ref_fat", "core fs"),
    # termwrap 直读 VGA 文本缓冲，判定的是"屏幕上看到什么"：tty.c / shell.c /
    # kernel.c 的开机输出一改就可能红。
    ("termwrap", "core fs"),
    ("sysvol", "core fs"), ("ref_exfat", "core fs"),
    ("mouse", "core usb gprobe"), ("usbmouse", "core usb"),
    ("usbkbd", "usb"),
    ("keyboard", "usb"), ("uhci", "usb"), ("ohci", "usb"), ("ehci", "usb"), ("usbc", "usb"),
    ("usb.", "usb"), ("usbenum", "usb"), ("usbhc", "usb"),
    ("net.c", "net"), ("rtl8139", "net"), ("dhcp", "net"), ("dns", "net"),
    # 静态检查不跑 QEMU，10~30s 就完事，所以 kernel/ 下任何 .c 改动都带上
    ("kernel/", "static"), ("shell", "core"),
    ("fs.c", "core fs"), ("ext4", "fs"), ("f2fs", "fs"), ("refs", "fs"),
    # 遍历循环的上界改动只有"坏盘"能验出来，好盘测不出来（见 test_corrupt.py）
    ("ntfs", "fs deep"),
    ("kmalloc", "core hw"), ("pmm", "core hw"), ("lockselftest", "core hw"),
    ("fd.c", "core"), ("elf", "core"), ("exec", "core"),
    ("syscall", "core"), ("kernel.c", "core"), ("build.ninja", "core"),
    ("make_image", "core"), ("gen_diskimg", "core fs"),
    ("vhd", "core"), ("boot", "core"), ("uefi", "core"),
    ("ahci", "hw"), ("nvme", "hw"), ("acpi", "hw"), ("ata", "hw"),
    # USB-MSC 的块设备接受判据（512 字节扇区 / 容量未知哨兵）在
    # QEMU 上永远走不到 —— 挂的是标准盘。要改判据就得跑这个闸门。
    ("usbmsc", "static hw"),
    ("gfx", "gui gprobe"), ("gui", "gui gprobe"), ("notepad", "notepad_save interact"),
    ("bearssl", "browser_network"), ("build_tls", "browser_network"),
    ("webimage", "browser_images"), ("wuffs", "browser_images"),
    ("webcss", "browser_css"),
    ("webcss", "browser_boxes"), ("tjpgdec", "browser_boxes"),
    ("webjs", "browser_js"), ("webipc", "browser_js"), ("webcompat", "browser_js"),
    ("desktop", "gui gprobe"), ("games", "gui gprobe"),
    # exitmode 守的是"进桌面只有 desktop 一条路"：shell.c 的 cmd_exit /
    # kernel.c 的主循环一改就可能把隐式通道放回来
    ("exitmode", "gui"),
    # 浏览器链路：解析在 Rust、排版在 webview.c，两边任一改都可能红。
    # 对拍走 static 的 check_html（宿主探针，几秒），webview/gfxwin 要真跑 QEMU。
    ("html.rs", "static check_html"), ("ref_html", "static check_html"),
    ("webview", "gui check_html browser_js"), ("browser", "gui"), ("http.c", "net gui"),
    ("kmalloc", "static"), ("pmm", "static"),
    # 堆的耗尽演练（oomtest）：改 kmalloc.c 必须跑
    # 栈守卫：改 task.c 的栈池布局或 stackchk.c 的判据，都会让"写穿了没人
    # 报出来"，所以两端都要跑（E2E 验行为、static 验源码判据）
    ("stackchk", "core"), ("task.c", "core"),
    # 安全边界：syscall 的恶意参数 fuzz（systest）+ 栈守卫（stackchk）
    ("syscall.c", "core"),
    ("rust_bridge", "static"),
]

# 单项超时（秒）。慢的（网络真对拍、GUI 像素）单独放宽。
TIMEOUT = {
    "step7_sock": 900, "step7_tcp": 900, "uefi3": 600,
    "vi_color": 420, "vi": 420, "dhcp": 420, "dns": 420,
    # cjk：起 1 台 QEMU + screendump 逐像素比对，实测 ~20 秒
    "cjk": 180,
    "fs_matrix": 600, "hostfs": 900, "netapp": 600, "edge": 700,
    "power": 420, "ahci": 420, "nvme": 600, "regress": 600,
    # userfs：起 1 台 QEMU，exec dirwalk 两轮（系统卷 + 数据盘），实测 ~2 分钟
    "userfs": 300,
    # edge 每用例独立起一个 QEMU，实测 416s；420 会刚好卡线超时
    # rmdir 用 screendump+OCR 逐个断言，6 个 FS x ~20 条命令，实测 ~7 分钟
    "rmdir": 900,
    # 卷容量测试：QEMU -icount 下格式化慢，单项实测 ~3 分钟。
    # exfatvol 要起两轮 QEMU（中间宿主机改写盘），放宽到 8 分钟。
    "ext4vol": 420, "f2fsvol": 420, "refsvol": 420, "exfatvol": 480,
    # reformat：10 轮 x 2 台 QEMU（格式化 + 重启探测）+ 5 轮分区@2048，
    # 实测 ~1.5 分钟；留 4 分钟余量给慢机器。
    "reformat": 240,
    # autofmt：四种未识别盘保持不变，另测手动格式化、保存及冷启动读回
    "autofmt": 180,
    # 坏盘健壮性：6 个 FS 各起 1 台机器做黄金盘 + 3 台跑坏盘，实测 ~15 分钟
    # corrupt：故意把盘改坏后断言内核不卡死。每个 FS 要重新格式化黄金盘，
    # 外加干净盘重启 + 3 个随机种子 + 定向用例，6 个 FS 约 45 分钟
    # （早期版本用例少，1800s 够；加了定向用例和"必须先 setdrive 1"之后
    # 每个用例多了几条命令，超时要跟着放，否则跑一半被砍成 TIMEOUT）。
    "corrupt": 3600,
    # GUI 交互探针：每项都要起 QEMU 走完整开机 -> desktop -> 交互。
    # clickloss 30 次连点 + 30 次快双击，实测 ~4 分钟；apps 9 应用 + 7 游戏
    # 巡检（每应用都要等窗口起来 + 渲染 + 截图），实测 ~12 分钟；
    # fuzz 150 个随机操作 + 21 次收尾，实测 ~18 分钟；
    # combo2 链式组合，实测 ~8 分钟。
    "clickloss": 600, "apps": 1200, "fuzz": 1800, "combo2": 900,
    "interact": 900,   # 3 场景像素判据，实测 ~6 分钟
}

# 这些测试要 GUI 像素/OCR，默认不进 core/full 的常规集合（太慢且脆）
OPTIONAL = {"vi_color", "uefi3", "step7_sock", "step7_tcp"}


def preflight():
    """构建产物与盘可用性。disk.vhd 被 Windows 挂载会让所有 QEMU 静默退出，
    症状伪装成端口连不上——所以先查，并把原因说清楚。"""
    problems = []
    for f in ("os-image.bin", "disk.vhd"):
        if not os.path.isfile(os.path.join(ROOT, f)):
            problems.append("缺 %s，先跑 ninja" % f)
    if problems:
        return problems
    try:
        import ctypes
        k = ctypes.windll.kernel32
        h = k.CreateFileW(os.path.join(ROOT, "disk.vhd"), 0x80000000, 0,
                          None, 3, 0x80, None)
        if h == -1:
            problems.append("disk.vhd 被其他进程独占（多半是 Windows 挂载了它）"
                            "——QEMU 会直接退出，症状伪装成端口连不上。"
                            "请在磁盘管理里分离 VHD 后重试。")
        else:
            k.CloseHandle(h)
    except Exception:
        pass
    return problems


def all_tests(include_optional):
    names = set()
    for v in LAYERS.values():
        names.update(v)
    found = {f[5:-3] for f in os.listdir(TESTS)
             if f.startswith("test_") and f.endswith(".py")}
    unknown = sorted(found - names)
    if unknown:
        # 新测试没登记就默认归到 full 跑，别让它悄悄不跑
        names.update(unknown)
    if not include_optional:
        names -= OPTIONAL
    return sorted(names)


def pick_changed():
    try:
        out = subprocess.run(["git", "diff", "--name-only", "HEAD"],
                             cwd=ROOT, capture_output=True, text=True,
                             timeout=30).stdout.split()
    except Exception:
        out = []
    layers = set()
    for path in out:
        low = path.lower()
        for key, lay in WATCH:
            if key in low:
                layers.update(lay.split())
    if not layers:
        layers = {"core"}
    # 静态检查（编码闸门 + 栈预算）看的是整个仓库，几秒就跑完，不管改了
    # 哪个文件都一起过一遍，免得"改 docs 顺手带进一串乱码"这种事溜过去
    layers.add("static")
    # WATCH may name a single regression as well as a whole layer.
    return sorted({n for lay in layers for n in LAYERS.get(lay, (lay,))}), out


def kill_stale_qemu():
    """每项测试前清掉上一次遗留的 QEMU。

    残留进程会占住串口/QMP 端口，症状是测试直接 abort 或 ConnectionRefused
    ——看起来像测试坏了，其实是上一轮没收拾干净。串行跑时上一项正常退出会
    回收，但被 kill/超时打断的那一项不会。
    """
    for exe in ("qemu-system-x86_64.exe", "qemu-system-i386.exe"):
        subprocess.run(["taskkill", "/F", "/IM", exe],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    argv = sys.argv[1:]
    # -j/--jobs：默认 1，也就是原来的串行路径（行为完全不变）。
    # 并行靠 EZOS_SLOT 给每个 worker 分端口段 + 私有镜像副本，见
    # tests/ezos_qemu.py。
    jobs, taken = 1, set()
    for i, a in enumerate(argv):
        if a in ("-j", "--jobs") and i + 1 < len(argv):
            jobs = max(1, int(argv[i + 1]))
            taken.add(i + 1)          # 别把 "4" 当成测试名
        elif a.startswith("--jobs="):
            jobs = max(1, int(a.split("=", 1)[1]))
    args = [a for i, a in enumerate(argv)
            if not a.startswith("-") and i not in taken]
    if not args:
        print(__doc__)
        return 2
    opt = "--all-optional" in sys.argv

    if args == ["changed"]:
        names, files = pick_changed()
        print("changed files: %s" % (", ".join(files) or "(none)"))
        print("=> 选中层级对应测试: %s\n" % " ".join(names))
    elif args in (["full"], ["all"]):
        names = all_tests(True)
    elif args in (["quick"],):
        names = LAYERS["core"] + LAYERS["fs"]
    else:
        names = []
        for a in args:
            if a in LAYERS:
                names.extend(LAYERS[a])
            else:
                names.append(a)
        seen, uniq = set(), []
        for n in names:
            if n not in seen:
                seen.add(n)
                uniq.append(n)
        names = uniq

    problems = preflight()
    if problems:
        for p in problems:
            print("PREFLIGHT FAIL: %s" % p)
        return 2

    # 互斥：见 LOCK 的注释。锁文件比进程探测可靠（Ctrl-C 死掉的进程留不下痕迹，
    # 但锁文件会——所以超过 4 小时的陈旧锁自动忽略）。
    if os.path.exists(LOCK):
        try:
            age = time.time() - os.path.getmtime(LOCK)
        except OSError:
            age = 0.0
        if age < LOCK_MAX_AGE:
            print("PREFLIGHT FAIL: %s 存在（%.1f 分钟前创建）\n"
                  "  run_tests 每项开始前会 taskkill 掉所有 QEMU，两个实例同时跑"
                  "会互相杀。\n  确认没有别的实例在跑后，删掉 %s 再重试。"
                  % (LOCK, age / 60.0, LOCK))
            return 2
    try:
        with open(LOCK, "w", encoding="utf-8") as f:
            f.write("pid=%d started=%s\n" % (os.getpid(), time.ctime()))
    except OSError as e:
        print("PREFLIGHT FAIL: 写不了锁文件 %s (%s)" % (LOCK, e))
        return 2

    try:
        return run_all(names, jobs)
    finally:
        try:
            os.remove(LOCK)
        except OSError:
            pass


def run_all(names, jobs=1):
    """调度入口。jobs<=1 走原来的串行路径（行为逐字不变）。"""
    if jobs <= 1:
        return run_serial(names)
    return run_parallel(names, jobs)


def resolve_script(name):
    """测试名 -> 脚本路径；找不到返回 None（静态检查类在 tools/ 下）。"""
    script = os.path.join(TESTS, "test_%s.py" % name)
    if os.path.isfile(script):
        return script
    # GUI 交互探针不带 test_ 前缀（tests/probe_<name>.py）
    script = os.path.join(TESTS, "probe_%s.py" % name)
    if os.path.isfile(script):
        return script
    for cand in (os.path.join(ROOT, "tools", "%s.py" % name),
                 os.path.join(ROOT, "tools", "check_%s.py" % name)):
        if os.path.isfile(cand):
            return cand
    return None


def run_one(name, script, limit, env):
    """跑一项，返回 (name, state, 耗时, 备注)。"""
    t0 = time.time()
    try:
        p = subprocess.run([PY, script], cwd=ROOT, timeout=limit,
                           capture_output=True, text=True,
                           encoding="latin1", errors="replace", env=env)
        code, tail = p.returncode, (p.stdout or "").strip().splitlines()
        state = "PASS" if code == 0 else "FAIL"
    except subprocess.TimeoutExpired:
        code, tail, state = -1, ["timeout after %ds" % limit], "TIMEOUT"
    except Exception as e:                                  # noqa: BLE001
        code, tail, state = -1, [str(e)], "ERROR"
    dt = time.time() - t0
    note = tail[-1][:110] if (state != "PASS" and tail) else ""
    return name, state, dt, note


def last_times():
    """从上一份报告里读耗时，用来把测试平均分给各 worker。

    没有历史就按 60s 估算——比平均分好不了多少，但至少 rmdir（10 分钟）
    不会被和一堆小测试塞进同一组。
    """
    times = {}
    try:
        with open(REPORT, encoding="utf-8") as f:
            for line in f:
                p = line.split()
                if len(p) >= 3 and p[0] in ("PASS", "FAIL", "TIMEOUT", "ERROR"):
                    try:
                        times[p[1]] = float(p[2].rstrip("s"))
                    except ValueError:
                        pass
    except OSError:
        pass
    return times


def split_groups(names, jobs):
    """贪心分组：长的先放，每次放进当前预计总耗时最小的组。"""
    times = last_times()
    groups = [[] for _ in range(jobs)]
    load = [0.0] * jobs
    for n in sorted(names, key=lambda x: -times.get(x, 60.0)):
        i = load.index(min(load))
        groups[i].append(n)
        load[i] += times.get(n, 60.0)
    return groups, load


def run_parallel(names, jobs):
    """并行跑。

    能并行的前提是三样东西都不再共享：端口（每个 slot 独占一段）、
    os-image.bin / disk.vhd（每个 slot 一份副本）、串口日志文件（加 slot
    前缀）——都由 tests/ezos_qemu.py 按 EZOS_SLOT 分配。

    注意这里**不做** kill_stale_qemu()：它 taskkill 的是所有 QEMU，并行时
    会杀掉别的 worker 正在跑的机器。残留进程改由端口探测规避（alloc_port
    会跳过已被监听的端口），全部跑完后再统一清理一次。
    """
    groups, load = split_groups(names, jobs)
    kill_stale_qemu()          # 此时还没有 worker 启动，清上一轮残留是安全的
    print("=== 并行回归：%d 项 / %d 路 ===" % (len(names), jobs))
    for i, (g, t) in enumerate(zip(groups, load)):
        if g:
            print("  槽位 %d: %s   (预计 %.1f min)"
                  % (i + 1, " ".join(g), t / 60.0))
    results, lock = [], threading.Lock()

    def worker(gid, group):
        # slot 0 留给"不并行"的路径；worker 从 1 开始编号
        env = dict(os.environ, EZOS_SLOT=str(gid + 1))
        for name in group:
            script = resolve_script(name)
            if script is None:
                with lock:
                    results.append((name, "MISSING", 0.0, ""))
                    print("[槽%d] %-14s MISSING" % (gid + 1, name))
                continue
            # CPU 被分摊了，超时放宽；宁可慢判也不要误判 TIMEOUT
            limit = int(TIMEOUT.get(name, 360) * 1.6)
            name_, state, dt, note = run_one(name, script, limit, env)
            with lock:
                results.append((name_, state, dt, note))
                print("[槽%d] %-14s %-7s %6.1fs %s"
                      % (gid + 1, name_, state, dt, note))
                write_report(sys.argv[1:], results)

    t_all = time.time()
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for gid, group in enumerate(groups):
            if group:
                ex.submit(worker, gid, group)
    kill_stale_qemu()
    return summarize(results, t_all, names)


def write_report(argv, results):
    order = {n: i for i, n in enumerate(results)}
    lines = ["run_tests %s" % " ".join(argv)]
    for n, s, d, note in sorted(results, key=lambda r: order.get(r[0], 0)):
        lines.append("  %-8s %-14s %6.1fs %s" % (s, n, d, note))
    try:
        with open(REPORT, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
    except OSError:
        pass


def summarize(results, t_all, names):
    pos = {n: i for i, n in enumerate(names)}
    results.sort(key=lambda r: pos.get(r[0], 999))
    bad = [r for r in results if r[1] != "PASS"]
    total = time.time() - t_all
    print("\n---- %d/%d passed, %.1f min ----"
          % (len(results) - len(bad), len(results), total / 60.0))
    if bad:
        print("FAILED: %s" % ", ".join("%s(%s)" % (n, s) for n, s, _, _ in bad))
    print("报告: %s" % REPORT)
    return 1 if bad else 0


def run_serial(names):
    """串行跑完所有项，返回退出码。"""
    print("=== 串行回归：%d 项 ===" % len(names))
    results = []
    t_all = time.time()
    for i, name in enumerate(names, 1):
        script = resolve_script(name)
        if script is None:
            results.append((name, "MISSING", 0.0, ""))
            print("[%2d/%2d] %-14s MISSING" % (i, len(names), name))
            continue
        limit = TIMEOUT.get(name, 360)
        kill_stale_qemu()
        print("[%2d/%2d] %-14s ... " % (i, len(names), name), end="",
              flush=True)
        t0 = time.time()
        try:
            # EZOS_SLOT=0：串行路径用仓库原镜像/原端口段，行为与以前一致。
            # 不显式给的话，探针脚本里 setdefault 的默认值（apps=1 等）
            # 会把串行跑批也拉进槽位副本模式。
            env = dict(os.environ, EZOS_SLOT="0")
            p = subprocess.run([PY, script], cwd=ROOT, timeout=limit,
                               capture_output=True, text=True,
                               encoding="latin1", errors="replace", env=env)
            code, tail = p.returncode, (p.stdout or "").strip().splitlines()
            state = "PASS" if code == 0 else "FAIL"
        except subprocess.TimeoutExpired:
            code, tail, state = -1, ["timeout after %ds" % limit], "TIMEOUT"
        except Exception as e:
            code, tail, state = -1, [str(e)], "ERROR"
        dt = time.time() - t0
        note = ""
        if state != "PASS" and tail:
            note = tail[-1][:110]
        print("%-7s %6.1fs %s" % (state, dt, note))
        results.append((name, state, dt, note))
        # 每项结束就落盘，中途被打断也留痕
        write_report(sys.argv[1:], results)

    return summarize(results, t_all, names)


if __name__ == "__main__":
    sys.exit(main())
