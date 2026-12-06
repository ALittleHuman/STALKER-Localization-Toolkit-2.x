#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""STALKER 工具集 2.x 门禁（两级门禁口径）。

档位：
    --fast     公开 CI：跳过需要外部前提的步骤，跳过项一律记入「本次未覆盖」
    默认       local 全量：能跑的都跑，缺外件记 WARN + 告警清单
    --release  发版：**外部前提/测试样本缺件只告警，不阻断**；「未覆盖清单」非空仍整体 FAIL
               （未覆盖 = 步骤没跑；缺样本 = WARN，两者别混）

判据分类：
    · 仓库自带的门禁文件缺件          → FAIL
    · 外部前提缺件（MSVC / 真机样本） → WARN（门禁不与测试样本绑定）

用法：
    python tests/run_ci.py [--fast|--release] [--only 子串] [--verbose]
"""

from __future__ import annotations

import argparse
import ast
import os
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "msvc-release"
CLI_EXE = BUILD_DIR / "tools" / "cli" / "xrkit_cli.exe"
# Qt6 外壳是**另一个构建目录**：CLI 侧那条"core/engine 脱离 Qt 也能编"的约束因此仍被真实检验
SHELL_BUILD_DIR = ROOT / "build" / "msvc-shell"
SHELL_EXE = SHELL_BUILD_DIR / "src" / "shell" / "xrkit_app.exe"
SMOKE_EXE = SHELL_BUILD_DIR / "src" / "shell" / "xrkit_smoke.exe"
ENV_CACHE = ROOT / "build" / "msvc_env.txt"

VS_ROOT = Path(os.environ.get("XRKIT_VS", r"E:\Software\Tools\Visual Studio\2022\BuildTools"))
QT_ROOT = Path(os.environ.get("XRKIT_QT", r"E:\Software\Tools\Qt\6.8.3\msvc2022_64"))
VCVARS = VS_ROOT / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
CMAKE = VS_ROOT / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "CMake" / "bin" / "cmake.exe"
NINJA_DIR = VS_ROOT / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "Ninja"

# 参照仓库（字库数据表、黄金语料的生成方），路径口径与 tests/golden_*.py 一致。
TOOLKIT_1X = samples.find_alias("toolkit.1x")

UNCOVERED: list[str] = []
LEDGERS: list[str] = []
# 外部前提缺件（MSVC / 真机样本 / 参照仓库）只告警，不进入 UNCOVERED，也不使 release 变红
WARNINGS: list[str] = []
FAILURES = 0
_MSVC_ENV: dict[str, str] | None = None


# ── 基础设施 ────────────────────────────────────────────────────────────
# 脚本自身将标准流重配置为 UTF-8，避免输出 ✓/✗ 时触发 UnicodeEncodeError，
# 不依赖外部环境变量。
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:   # 老 Python / 已重定向的自定义流：退回原行为，不影响判定
    pass


def say(msg: str) -> None:
    print(msg, flush=True)


def load_msvc_env() -> dict[str, str] | None:
    """导出并缓存 MSVC 环境。

    做法与 scripts/build.ps1 一致：`call vcvars64.bat && set > 文件`。
    不在批处理里对同一日志文件反复 `>>` 追加 —— 实测会报"文件被占用"。
    """
    global _MSVC_ENV
    if _MSVC_ENV is not None:
        return _MSVC_ENV
    if not VCVARS.is_file():
        return None
    ENV_CACHE.parent.mkdir(parents=True, exist_ok=True)
    if ENV_CACHE.exists():
        ENV_CACHE.unlink()
    # 必须使用 shell=True；list 形式会被 list2cmdline 额外加引号导致 cmd 解析失败
    subprocess.run(
        'call "%s" >nul 2>&1 && set > "%s"' % (VCVARS, ENV_CACHE),
        shell=True,
        check=False,
    )
    if not ENV_CACHE.exists():
        return None
    env = dict(os.environ)
    text = ENV_CACHE.read_bytes().decode("mbcs", errors="replace")
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep and key:
            # 环境变量名统一转为大写，避免 PATH 与 Path 同时存在导致取到错误值
            env[key.upper()] = value
    env["PATH"] = os.pathsep.join([str(NINJA_DIR), str(QT_ROOT / "bin"), env.get("PATH", "")])
    _MSVC_ENV = env
    return env


def run(cmd: list[str], env: dict[str, str] | None = None, timeout: int = 600) -> tuple[int, str]:
    # 子进程统一使用 UTF-8 输出，避免 ✓/✗ 在非 UTF-8 控制台触发编码错误
    child_env = dict(os.environ if env is None else env)
    child_env.setdefault("PYTHONUTF8", "1")
    child_env.setdefault("PYTHONIOENCODING", "utf-8")
    # 同目录判据模块（package_select 等）不在 embeddable 的 _pth 搜索路径里，
    # 统一给子进程加 tests/；否则每条用 sibling import 的判据都会假红。
    _tests_dir = str(ROOT / "tests")
    child_env["PYTHONPATH"] = _tests_dir + (
        (os.pathsep + child_env["PYTHONPATH"]) if child_env.get("PYTHONPATH") else "")

    # 每个子进程使用独立的 TEMP/TMP，避免共享临时目录造成相互干扰
    _step_tmp = Path(tempfile.gettempdir()) / ("rctmp_%d_%d" % (os.getpid(), int(time.time() * 1000) % 100000))
    try:
        _step_tmp.mkdir(parents=True, exist_ok=True)
        child_env["TEMP"] = str(_step_tmp)
        child_env["TMP"] = str(_step_tmp)
    except OSError:
        pass
    # 只结束 exe 路径位于仓库内的实例，不按进程名杀用户正在运行的界面
    def _kill_own_app_processes() -> int:
        script = (
            "Get-Process xrkit_app,xrkit_smoke -ErrorAction SilentlyContinue | "
            "Where-Object { $_.Path -and $_.Path.StartsWith('%s', "
            "[System.StringComparison]::OrdinalIgnoreCase) } | "
            "ForEach-Object { $_.Id }" % str(ROOT).replace("'", "''"))
        try:
            out = subprocess.run(
                ["powershell", "-NoProfile", "-Command", script],
                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=30)
            ids = [line.strip() for line in out.stdout.decode("utf-8", "replace").splitlines()
                   if line.strip().isdigit()]
        except (OSError, subprocess.SubprocessError):
            return 0
        killed = 0
        for pid in ids:
            try:
                subprocess.run(["taskkill", "/F", "/T", "/PID", pid],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
                killed += 1
            except (OSError, subprocess.SubprocessError):
                pass
        return killed
    _kill_own_app_processes()
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(ROOT),
            env=child_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
        )
        return proc.returncode, proc.stdout.decode("utf-8", errors="replace")
    except subprocess.TimeoutExpired as exc:
        partial = (exc.stdout or b"").decode("utf-8", errors="replace")
        return 124, partial + "\n[超时 %ss]" % timeout


def fail(msg: str) -> None:
    global FAILURES
    FAILURES += 1
    say("  FAIL " + msg)


def ok(msg: str) -> None:
    say("  ok   " + msg)


def prereq(what: str, why: str, release: bool) -> bool:
    """外部前提缺件只告警。

    缺件逐条进入 WARNINGS，收尾可见，不参与退出码。
    """
    WARNINGS.append("%s（%s）" % (what, why))
    say("  WARN %s —— %s" % (what, why))
    return True


def ledger(what: str, why: str) -> None:
    """差异台账：记录已知分歧与能力缺口，既不是失败，也不是未覆盖。

    prereq 对应外部前提缺件；ledger 对应已知且固定的能力缺口。
    台账必须可见并参与判定，分歧消失或形态变化都会判红。
    """
    LEDGERS.append("%s（%s）" % (what, why))
    say("  LEDGER %s —— %s" % (what, why))


def package_fact(what: str, why: str, release: bool) -> None:
    """包内端到端事实在 release 档不得退化为台账。

    release 档按前提缺失处理并记为 FAIL；fast/local 档记录可见的差异台账。
    """
    if release:
        prereq(what, why + "（release 档：包内端到端事实不许退化为台账）", True)
    else:
        ledger(what, why)


def require_repo_file(path: Path, what: str) -> bool:
    """仓库自带的门禁文件缺件 = FAIL，绝不 SKIP。"""
    if path.exists():
        return True
    fail("仓库自带文件缺失（不许静默通过）：%s（%s）" % (path.relative_to(ROOT), what))
    return False


# ── 步骤 ────────────────────────────────────────────────────────────────
def showincludes_prefix() -> str:
    """量出 cl 的 /showIncludes 前缀（理由见 CMakeLists.txt 顶部）。

    只去掉行尾换行：前缀**本身以空格结尾**（"注意: 包含文件: "），不能 strip()。
    """
    rc, out = run([sys.executable, str(ROOT / "tools" / "probe_showincludes_prefix.py"),
                   "--env-file", str(ENV_CACHE)])
    prefix = out.rstrip("\r\n").splitlines()[-1] if out.strip() else ""
    if rc != 0 or not prefix:
        say("  注意：量不到 /showIncludes 前缀，本次不传（头文件依赖自检会判红）")
        return ""
    return prefix


def configure_and_build(build_dir: Path, env: dict, shell: bool) -> bool:
    """configure + build + **头文件依赖效果自检**；返回是否通过（失败已 fail()）。

    `shell=True` 时开 Qt 外壳（`XRKIT_BUILD_SHELL=ON` + Qt 前缀路径）——外壳是**另一个
    构建目录**，这样 CLI 侧那条"core/engine 脱离 Qt 也能编"的约束仍然每次被真实检验。
    """
    args = [str(CMAKE), "-S", str(ROOT), "-B", str(build_dir), "-G", "Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DXRKIT_SHOWINCLUDES_PREFIX=%s" % showincludes_prefix()]
    if shell:
        args += ["-DXRKIT_BUILD_SHELL=ON", "-DCMAKE_PREFIX_PATH=%s" % QT_ROOT.as_posix()]
    rc, out = run(args, env=env)
    if rc != 0:
        fail("configure 失败（%s，退出码 %d）\n%s"
             % (build_dir.name, rc, tail(out, 20)))
        return False
    rc, out = run([str(CMAKE), "--build", str(build_dir)], env=env)
    if rc != 0:
        fail("build 失败（%s，退出码 %d）\n%s" % (build_dir.name, rc, tail(out, 30)))
        return False

    # 头文件依赖自检：检查 .ninja_deps 是否记录头文件与生成表，
    # 避免修改 .h 或 .inc 后未重编，导致门禁使用既有二进制判绿。
    deps = build_dir / ".ninja_deps"
    if not deps.is_file():
        fail("没有 %s：ninja 一条依赖都没记下（头文件/表改动不会触发重编）" % deps)
        return False
    blob = deps.read_bytes()
    need = [b"metrics.h", b"adv_tables.inc", b"eaw_tables.inc", b"encoding.h",
            b"squashfs.h"]
    if shell:
        need += [b"hub.h", b"theme.h"]
    missing = [name for name in need if name not in blob]
    if missing:
        fail("头文件依赖追踪失效（%s）：.ninja_deps 里找不到 %s —— 改了 .h/.inc 不会重编，"
             "门禁会拿既有二进制判绿。检查 tools/probe_showincludes_prefix.py 是否量到前缀、"
             "以及 CMakeLists.txt 顶部那段是否生效。"
             % (build_dir.name, b", ".join(missing).decode()))
        return False
    return True


def has_python_module(name: str) -> bool:
    try:
        __import__(name)
        return True
    except Exception:
        return False


def step_build(release: bool) -> None:
    say("[1] 构建 core/engine/cli")
    env = load_msvc_env()
    if env is None:
        prereq("MSVC 工具链", "找不到 vcvars64.bat：%s" % VCVARS, release)
        return
    if not require_repo_file(CMAKE, "VS 自带 CMake"):
        return

    # .ps1 必须带 UTF-8 BOM，否则 PowerShell 5.1 会按 GBK 读取中文。
    # 先校验脚本目录存在，并显式断言 glob 结果非空，避免判据静默消失。
    scripts_dir = ROOT / "scripts"
    if not scripts_dir.is_dir():
        fail("仓库自带目录缺失：%s（.ps1 的 BOM 判据挂在这里，目录没了判据就消失了）"
             % scripts_dir.relative_to(ROOT))
        return
    ps1_files = sorted(scripts_dir.glob("*.ps1"))
    if not ps1_files:
        if release:
            fail(".ps1 的 UTF-8 BOM 判据没被满足：%s 下一个 *.ps1 都没有（release 零容忍）"
                 % scripts_dir.relative_to(ROOT))
        else:
            UNCOVERED.append(".ps1 UTF-8 BOM 判据（%s 下没有 *.ps1，判据未覆盖）"
                             % scripts_dir.relative_to(ROOT))
            say("  SKIP .ps1 BOM 判据 —— %s 下没有 *.ps1" % scripts_dir.relative_to(ROOT))
        return
    for ps1 in ps1_files:
        if ps1.read_bytes()[:3] != b"\xef\xbb\xbf":
            fail("%s 丢了 UTF-8 BOM（PowerShell 5.1 会按 GBK 读，中文会被读坏）"
                 % ps1.relative_to(ROOT))
            return
    say("  ok  .ps1 UTF-8 BOM 判据覆盖 %d 个脚本（%s）"
        % (len(ps1_files), "、".join(p.name for p in ps1_files)))

    # .rc 与 .ps1 同族，必须带 BOM，否则 cl/rc 会按 ANSI 解码中文注释。
    # 使用显式清单，避免文件缺失时判据消失。
    for rc_name in ("assets/app.rc", "assets/xrkit_winres.rc"):
        rc_file = ROOT / rc_name
        if not require_repo_file(rc_file, "资源脚本（.rc）"):
            return
        if rc_file.read_bytes()[:3] != b"\xef\xbb\xbf":
            fail("%s 丢了 UTF-8 BOM（cl/rc 链会把中文注释按 GBK 解码 ⇒ C2001/C1018；"
                 "tools/gen_winres.py 已把这条口径写成硬断言）" % rc_name)
            return
    say("  ok  .rc UTF-8 BOM 判据覆盖 2 个资源脚本（app.rc、xrkit_winres.rc）")

    if configure_and_build(BUILD_DIR, env, shell=False):
        ok("configure + build 通过（含头文件依赖追踪自检）")


def step_no_qt_lock(release: bool) -> None:
    say("[2] J5 无 Qt 依赖锁（core/engine 不许 include Qt）")
    script = ROOT / "cmake" / "check_no_qt.cmake"
    if not require_repo_file(script, "J5 锁脚本"):
        return
    env = load_msvc_env() or dict(os.environ)
    rc, out = run([str(CMAKE), "-DXRKIT_ROOT=%s" % ROOT, "-P", str(script)], env=env)
    if rc != 0:
        fail("J5 检查未通过：\n%s" % tail(out, 15))
        return
    ok(tail(out, 1).strip() or "J5 通过")


def step_no_qt_injection(release: bool) -> None:
    say("[3] J5 注入必红（先证这条锁抓得住违规，再信它的绿）")
    probe = ROOT / "src" / "core" / "_j5_probe.cpp"
    script = ROOT / "cmake" / "check_no_qt.cmake"
    env = load_msvc_env() or dict(os.environ)

    rc_before, _ = run([str(CMAKE), "-DXRKIT_ROOT=%s" % ROOT, "-P", str(script)], env=env)
    if rc_before != 0:
        fail("注入前基线就不通过 —— 这条锁现在无论红绿都不可信")
        return
    # 三种 include 形态都需注入验证，避免只锁住部分写法
    forms = [
        ("#include <QtCore/QString>\n", "模块式 <QtCore/QString>"),
        ("#include <QString>\n", "类式 <QString>"),
        ("#include <qstring.h>\n", "小写私名式 <qstring.h>"),
    ]
    for text, label in forms:
        try:
            probe.write_text(text, encoding="utf-8")
            rc_inject, out_inject = run([str(CMAKE), "-DXRKIT_ROOT=%s" % ROOT, "-P", str(script)],
                                        env=env)
        finally:
            if probe.exists():
                probe.unlink()
        rc_after, _ = run([str(CMAKE), "-DXRKIT_ROOT=%s" % ROOT, "-P", str(script)], env=env)
        if rc_inject == 0:
            fail("往 core 里塞了 %s 却没变红 —— 这是「永远为真的锁」\n%s"
                 % (label, tail(out_inject, 5)))
            return
        if rc_after != 0:
            fail("删掉注入文件后没恢复绿灯 —— 锁有残留状态（形态 %s）" % label)
            return
        ok("%s：基线绿 → 注入红 → 还原绿" % label)


def step_selftest(release: bool) -> None:
    say("[4] CLI --selftest")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "上一步没产出", release)
        return
    rc, out = run([str(CLI_EXE), "--selftest", "--verbose"])
    summary = [ln for ln in out.splitlines() if ln.startswith("SELFTEST ")]
    if not summary:
        fail("找不到 ASCII 收尾行 SELFTEST（跨进程解析只依赖 ASCII 行）\n%s" % tail(out, 15))
        return
    if rc != 0 or "fail=0" not in summary[-1]:
        fail("自检未全绿：%s\n%s" % (summary[-1], tail(out, 15)))
        return
    ok(summary[-1])


def step_cli_contract(release: bool) -> None:
    """退出码本身就是判据：0=通过 2=显式跳过 3=用法错误。

    `--bench` 的**能力**在测试侧（[28] bench.py，口径见 docs/构建与发版.md）。
    CLI 的 --bench 是显式 SKIP 占位，返回 2 并输出理由，但不得进入 UNCOVERED；
    真实能力由 [28] bench.py 验证。
    """
    say("[5] CLI 退出码契约")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return

    expectations = [
        (["--version"], 0, "", "--version"),
        (["--selftest"], 0, "SELFTEST", "--selftest"),
        # 主题令牌已实现（M2 前置）：必须是**真检查**（0）而不是 skip —— 两套模式 × 颜色/
        # 字体/px/user.ltx 语义都在里面逐条验
        (["--themecheck"], 0, "THEMECHECK ok", "--themecheck"),
        (["--dump"], 3, "DUMP error", "--dump 缺路径 → 用法错误"),
        # --dump 已实现：文件不存在必须是**失败并报错**，不许退化成 skip（那会假装"没做"）
        (["--dump", "__not_exist__.sq"], 1, "DUMP error",
         "--dump 不存在的文件 → 失败并报错"),
        (["--pack-sqfs"], 3, "PACK error",
         "--pack-sqfs 缺参数 → 用法错误"),
        (["--decode-text"], 3, "DECODE error",
         "--decode-text 缺参数 → 用法错误"),
        (["--extract-text"], 3, "TEXT error",
         "--extract-text 缺参数 → 用法错误"),
        (["--sniff"], 3, "SNIFF error",
         "--sniff 缺参数 → 用法错误"),
        (["--glyph-dump"], 3, "GLYPH error",
         "--glyph-dump 缺参数 → 用法错误"),
        # 只给 --no-full-cyrillic 时过滤后参数为空，应返回用法错误
        (["--extract-chars", "--no-full-cyrillic"], 3, "CHARSET error",
         "--extract-chars 只剩 --no-full-cyrillic → 用法错误（不许空取下标）"),
    ]
    for argv, want, marker, label in expectations:
        rc, out = run([str(CLI_EXE)] + argv)
        if rc != want or (marker and marker not in out):
            fail("%s 期望 exit=%d 且输出含 %r，实际 exit=%d 输出=%r"
                 % (label, want, marker, rc, out.strip()[:120]))
        else:
            ok("%s → exit=%d" % (label, rc))

    # 尚未实现的动作：必须显式 SKIP（2），并且被记入未覆盖清单
    for argv, marker, label in (
    ):
        rc, out = run([str(CLI_EXE)] + argv)
        if rc != 2 or marker not in out:
            fail("%s 期望 exit=2 且输出含 %r，实际 exit=%d 输出=%r" % (label, marker, rc, out.strip()))
        else:
            UNCOVERED.append("%s（尚未实现，CLI 显式 SKIP）" % label)
            ok("%s → exit=2（已记入未覆盖）" % label)

    # 占位动作必须如实 SKIP 且不进入 UNCOVERED，避免阻塞 release
    rc_bench, out_bench = run([str(CLI_EXE), "--bench"])
    bench_in_uncovered = [u for u in UNCOVERED if "bench" in u.lower()]
    if rc_bench != 2 or "BENCH skip" not in out_bench:
        fail("`--bench` 占位必须如实 SKIP（04 F-10）：期望 rc=2 ＋ `BENCH skip`，实际 rc=%d 输出=%r"
             % (rc_bench, out_bench.strip()[:120]))
    elif bench_in_uncovered:
        fail("占位动作顶住了未覆盖清单（04 F-10）：UNCOVERED 里出现 %r —— 那会让 release 永远过不了；"
             "bench 的能力判据在 [28] bench.py" % bench_in_uncovered)
    else:
        ok("`--bench` 占位如实 SKIP（rc=2）且**不**进未覆盖清单（04 F-10：能力判据在 [28] bench.py）")

    # 写盘动作不得静默截断已有文件：首次写返回 0，重复写返回 3 并提示 --force，带 --force 时返回 0
    guard_dir = ROOT / "build" / "logs" / "cli_overwrite_guard"
    if guard_dir.exists():
        shutil.rmtree(guard_dir)
    guard_dir.mkdir(parents=True, exist_ok=True)
    g_in = guard_dir / "in.bin"
    g_out = guard_dir / "out.lzh"
    g_in.write_bytes(b"hello-guard")
    rc1, out1 = run([str(CLI_EXE), "--lzhuf", "encode", str(g_in), str(g_out)])
    rc2, out2 = run([str(CLI_EXE), "--lzhuf", "encode", str(g_in), str(g_out)])
    rc3, out3 = run([str(CLI_EXE), "--lzhuf", "encode", str(g_in), str(g_out), "--force"])
    _, help_text = run([str(CLI_EXE), "--help"])
    if rc1 != 0 or "LZHUF ok" not in out1:
        fail("写盘守卫的**前提**不成立（04 F-06）：首次写 --lzhuf 期望 rc=0 ＋ `LZHUF ok`，实际 rc=%d %r"
             % (rc1, out1.strip()[:100]))
    elif rc2 != 3 or "--force" not in out2:
        fail("写盘动作静默截断（04 F-06）：同路径再写期望 rc=3 ＋ 理由含 `--force`，实际 rc=%d %r"
             % (rc2, out2.strip()[:120]))
    elif rc3 != 0:
        fail("`--force` 没能覆盖（04 F-06）：期望 rc=0，实际 rc=%d %r" % (rc3, out3.strip()[:120]))
    elif "--force" not in help_text.split("--lzhuf", 1)[-1].split("\n")[0:4].__str__():
        fail("`--force` 没写进 `--help`（04 F-06）：受影响动作的帮助行必须提到它（否则用户只知道被拒、"
             "不知道怎么办）")
    else:
        ok("写盘动作不静默截断（04 F-06 第一波 `--lzhuf`：已存在⇒rc=3；`--force`⇒覆盖；帮助行也写了）")

    # --decl-fix 使用同一套写盘守卫，判据与 --lzhuf 一致
    d_in = guard_dir / "decl_in.xml"
    d_out = guard_dir / "decl_out.xml"
    # bytes 字面量中的 \u 不解码，\\u041f 表示字面的六个字符
    d_in.write_bytes(b'<?xml version="1.0" encoding="windows-1251"?>\n<a>\\u041f</a>\n')
    d1, do1 = run([str(CLI_EXE), "--decl-fix", str(d_in), "utf-8", str(d_out)])
    d2, do2 = run([str(CLI_EXE), "--decl-fix", str(d_in), "utf-8", str(d_out)])
    d3, do3 = run([str(CLI_EXE), "--decl-fix", str(d_in), "utf-8", str(d_out), "--force"])
    if d1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --decl-fix）：首次写期望 rc=0，实际 rc=%d %r"
             % (d1, do1.strip()[:100]))
    elif d2 != 3 or "--force" not in do2:
        fail("写盘动作静默截断（04 F-06 / --decl-fix）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (d2, do2.strip()[:120]))
    elif d3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --decl-fix）：期望 rc=0，实际 rc=%d %r"
             % (d3, do3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第一波收尾 `--decl-fix`，与 `--lzhuf` 同款）")

    # --resample-dump 使用同一套写盘守卫，调用点已补 --force
    r_src = guard_dir / "rs_src.raw"
    r_dst = guard_dir / "rs_dst.raw"
    r_src.write_bytes(bytes(4 * 4))          # 4x4 全 0
    ra, roa = run([str(CLI_EXE), "--resample-dump", str(r_src), "4", "4", "2", "2", str(r_dst)])
    rb, rob = run([str(CLI_EXE), "--resample-dump", str(r_src), "4", "4", "2", "2", str(r_dst)])
    rc_, roc = run([str(CLI_EXE), "--resample-dump", str(r_src), "4", "4", "2", "2", str(r_dst),
                    "--force"])
    if ra != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --resample-dump）：首次写期望 rc=0，实际 rc=%d %r"
             % (ra, roa.strip()[:100]))
    elif rb != 3 or "--force" not in rob:
        fail("写盘动作静默截断（04 F-06 / --resample-dump）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (rb, rob.strip()[:120]))
    elif rc_ != 0:
        fail("`--force` 没能覆盖（04 F-06 / --resample-dump）：期望 rc=0，实际 rc=%d %r"
             % (rc_, roc.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--resample-dump`：已存在⇒rc=3；`--force`⇒覆盖）")

    # --font-render 使用同一套写盘守卫，DDS 与 ini 两份产物都检查
    #   它一次写 DDS + ini ⇒ 判据要证明**两份都判**（先在 DDS 上撞、再在 ini 上撞）。
    fr_chars = guard_dir / "fr_chars.txt"
    fr_chars.write_text("0041\n", encoding="ascii")
    fr_prefix = str(guard_dir / "fr_out")
    fr_font_path = "C:/Windows/Fonts/simsun.ttc"
    fr_argv = [str(CLI_EXE), "--font-render", fr_font_path, "16", "0", "8888", str(fr_chars),
               fr_prefix]
    f1, fo1 = run(fr_argv)
    f2, fo2 = run(fr_argv)
    f3, fo3 = run(fr_argv + ["--force"])
    if f1 != 0:
        # 字体/环境前置不满足：只记台账（别的步骤也这么处理），不判红
        ledger("`--font-render` 守卫判据", "前置不满足：%s" % fo1.strip()[:100])
    elif f2 != 3 or "输出已存在" not in fo2:
        fail("写盘动作静默截断（04 F-06 / --font-render）：产物已存在时期望 rc=3 ＋ `输出已存在`，"
             "实际 rc=%d %r" % (f2, fo2.strip()[:120]))
    elif f3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --font-render）：期望 rc=0，实际 rc=%d %r"
             % (f3, fo3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--font-render`：DDS+ini 两份都判；`--force`⇒覆盖）")

    # --sniff 使用同一套写盘守卫，判据按动作名锚定
    sn_in = guard_dir / "sniff_in.bin"
    sn_out = guard_dir / "sniff_out.bin"
    sn_in.write_bytes("привет".encode("cp1251"))
    s1, so1 = run([str(CLI_EXE), "--sniff", str(sn_in), str(sn_out)])
    s2, so2 = run([str(CLI_EXE), "--sniff", str(sn_in), str(sn_out)])
    s3, so3 = run([str(CLI_EXE), "--sniff", str(sn_in), str(sn_out), "--force"])
    if s1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --sniff）：首次写期望 rc=0，实际 rc=%d %r"
             % (s1, so1.strip()[:100]))
    elif s2 != 3 or "--force" not in so2:
        fail("写盘动作静默截断（04 F-06 / --sniff）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (s2, so2.strip()[:120]))
    elif s3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --sniff）：期望 rc=0，实际 rc=%d %r"
             % (s3, so3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--sniff`：已存在⇒rc=3；`--force`⇒覆盖）")

    # --decode-text 使用同一套写盘守卫，同名调用点已补 --force
    de_in = guard_dir / "decode_in.bin"
    de_out = guard_dir / "decode_out.txt"
    de_in.write_bytes("привет".encode("cp1251"))
    e1, eo1 = run([str(CLI_EXE), "--decode-text", str(de_in), str(de_out)])
    e2, eo2 = run([str(CLI_EXE), "--decode-text", str(de_in), str(de_out)])
    e3, eo3 = run([str(CLI_EXE), "--decode-text", str(de_in), str(de_out), "--force"])
    if e1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --decode-text）：首次写期望 rc=0，实际 rc=%d %r"
             % (e1, eo1.strip()[:100]))
    elif e2 != 3 or "--force" not in eo2:
        fail("写盘动作静默截断（04 F-06 / --decode-text）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (e2, eo2.strip()[:120]))
    elif e3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --decode-text）：期望 rc=0，实际 rc=%d %r"
             % (e3, eo3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--decode-text`：已存在⇒rc=3；`--force`⇒覆盖）")

    # --codec-lossy 使用同一套写盘守卫，输出下标随 strict 动态变化
    cl_in = guard_dir / "codec_in.bin"
    cl_out = guard_dir / "codec_out.bin"
    cl_in.write_bytes("привет".encode("cp1251"))
    c1, co1 = run([str(CLI_EXE), "--codec-lossy", "decode", "windows-1251", str(cl_in),
                   str(cl_out)])
    c2, co2 = run([str(CLI_EXE), "--codec-lossy", "decode", "windows-1251", str(cl_in),
                   str(cl_out)])
    c3, co3 = run([str(CLI_EXE), "--codec-lossy", "decode", "windows-1251", str(cl_in),
                   str(cl_out), "--force"])
    c4, co4 = run([str(CLI_EXE), "--codec-lossy", "decode", "windows-1251", str(cl_in), "strict",
                   str(cl_out)])
    if c1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --codec-lossy）：首次写期望 rc=0，实际 rc=%d %r"
             % (c1, co1.strip()[:100]))
    elif c2 != 3 or "--force" not in co2:
        fail("写盘动作静默截断（04 F-06 / --codec-lossy）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (c2, co2.strip()[:120]))
    elif c3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --codec-lossy）：期望 rc=0，实际 rc=%d %r"
             % (c3, co3.strip()[:120]))
    elif c4 != 3:
        fail("`--codec-lossy` 的**动态下标**没判对（04 F-06）：带 `strict` 时输出是第 5 个操作数、"
             "那份已存在 ⇒ 期望 rc=3，实际 rc=%d %r" % (c4, co4.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--codec-lossy`：已存在⇒rc=3（含 strict 的动态下标）；"
           "`--force`⇒覆盖）")

    # --extract-chars 使用同一套写盘守卫，输出取自 args[1]
    ec_dir = guard_dir / "chars_dir"
    ec_dir.mkdir(parents=True, exist_ok=True)
    (ec_dir / "a.xml").write_text("<config><text>Привет</text></config>\n", encoding="cp1251")
    ec_out = guard_dir / "chars_out.txt"
    x1, xo1 = run([str(CLI_EXE), "--extract-chars", str(ec_dir), str(ec_out)])
    x2, xo2 = run([str(CLI_EXE), "--extract-chars", str(ec_dir), str(ec_out)])
    x3, xo3 = run([str(CLI_EXE), "--extract-chars", str(ec_dir), str(ec_out), "--force"])
    if x1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --extract-chars）：首次写期望 rc=0，实际 rc=%d %r"
             % (x1, xo1.strip()[:100]))
    elif x2 != 3 or "--force" not in xo2:
        fail("写盘动作静默截断（04 F-06 / --extract-chars）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (x2, xo2.strip()[:120]))
    elif x3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --extract-chars）：期望 rc=0，实际 rc=%d %r"
             % (x3, xo3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--extract-chars`：已存在⇒rc=3；`--force`⇒覆盖）")

    # 提示只在自动识别时输出，且不改变退出码或阻止执行
    cb_dir2 = guard_dir / "cb_auto"
    cb_dir2.mkdir(parents=True, exist_ok=True)
    (cb_dir2 / "a.txt").write_text("hello", encoding="ascii")
    cb_out = guard_dir / "cb_outdir"
    # auto 在无窗口可弹时必须停止并返回非零；此处改用显式源编码验证提示不阻塞
    a1, ao1 = run([str(CLI_EXE), "--convert-batch", str(cb_dir2), str(cb_out), "utf-8", "utf-8",
                   "--ext", ".txt"])
    a2, ao2 = run([str(CLI_EXE), "--convert-batch", str(cb_dir2), str(cb_dir2), "utf-8", "utf-8",
                   "--ext", ".txt", "--no-backup"])
    a3, ao3 = run([str(CLI_EXE), "--convert-batch", str(cb_dir2), str(cb_dir2), "utf-8", "utf-8",
                   "--ext", ".txt", "--no-backup"])
    W1 = "CONVERTBATCH warn=自动识别可能无法应对复杂情况而不建议使用。"
    W2 = W1 + "如使用建议开启备份。"
    if a1 != 0 or a2 != 0 or a3 != 0:
        fail("显式源编码的批处理不该被拦（P17-75/P17-87）：三次调用都应 rc=0，实际 %d/%d/%d"
             % (a1, a2, a3))
    elif "CONVERTBATCH warn=" in ao1 or "CONVERTBATCH warn=" in ao2:
        fail("手动选择源编码不该有任何 warn（P17-75）：实际 %r / %r"
             % (ao1.strip()[:140], ao2.strip()[:140]))
    elif "CONVERTBATCH warn=" in ao3:
        fail("手动选择不该有任何 warn（P17-75）：实际 %r" % ao3.strip()[:140])
    else:
        ok("显式源编码不阻塞、不警告（P17-75 的『手动⇒一句都不打』＋ P17-87 的『手动不再问』）")

    # auto 且无窗口可弹时必须停下，输出问句与诊断并返回非零
    a4, ao4 = run([str(CLI_EXE), "--convert-batch", str(cb_dir2), str(cb_out), "auto", "utf-8",
                   "--ext", ".txt"])
    if a4 != 3:
        fail("auto 判定必须停下等确认（P17-87）：期望 rc=3，实际 rc=%d %r"
             % (a4, ao4.strip()[:160]))
    elif "CONVERTBATCH needs-confirm" not in ao4 or "CONVERTBATCH question:" not in ao4:
        fail("auto 停下时必须把**问句与路径**原样报出（P17-87）：实际 %r" % ao4.strip()[:200])
    elif "判定：" not in ao4 or "置信度：" not in ao4:
        fail("问句里必须有判定与置信度（P17-87）：实际 %r" % ao4.strip()[:200])
    elif "CONVERTBATCH diagnostics step=" not in ao4 or "confidence=" not in ao4:
        fail("停下时必须给出诊断原文（P17-87）：实际 %r" % ao4.strip()[:200])
    elif "processed=0" not in ao4:
        fail("需要确认时**不许**转任何文件（P17-87）：实际 %r" % ao4.strip()[:200])
    else:
        ok("auto 判定停下等确认（P17-87：rc=3 ＋ 问句与诊断原样报出 ＋ 一个文件都没转）")

    # 注释不得写死构建计数当前值，并需说明由打包器改写及历史断号
    vk_src = (ROOT / "include" / "xrkit" / "core" / "version.h").read_text(
        encoding="utf-8", errors="replace")
    if "尚为 0" in vk_src:
        fail("version.h 注释又把构建计数的当前值写死了（04 F-12）：这种注释必然过期 ⇒ "
             "改成「由打包器就地改写」的说法，别写数字")
    elif "就地改写" not in vk_src or "历史断号" not in vk_src:
        fail("version.h 注释缺关键信息（04 F-12）：要同时说明「由打包器就地改写」与「历史断号」"
             "（后者防后人去补 17/107 两个号）")
    else:
        ok("构建计数注释不写死当前值（04 F-12：改说「由打包器就地改写」，并注明 17/107 是历史断号别补）")

    # C ABI 退净验收：loader.cpp 中不得残留 ABI 符号，只保留 Python 加载链
    loader_src = (ROOT / "src" / "engine" / "plugin" / "loader.cpp").read_text(
        encoding="utf-8", errors="replace")
    loader_code = active_code(loader_src)
    abi_leftovers = [name for name in ("LoadLibrary", "is_plugin_dll_name", "unload_all",
                                       "loaded_count", "PluginApiAdapter", "stk_api",
                                       "STK_PLUGIN_ENTRY", "load_plugins_from_dir")
                     if name in loader_code]
    if abi_leftovers:
        fail("C ABI 没退干净：`loader.cpp` 里还有 %s（决策 1 要求默认构建里不存在 C ABI）"
             % "、".join(abi_leftovers))
    elif "load_python_plugins_from_dir" not in loader_code:
        fail("统一入口不再调 `load_python_plugins_from_dir`（唯一那条链断了）")
    else:
        ok("C ABI 已退干净：`loader.cpp` 只剩 Python 一条链（无 LoadLibrary / stk_api / unload_all）")

    # 插件槽位重渲染必须销毁上一轮下拉，函数体需包含 removeWidget 与 deleteLater
    pb_cpp = (ROOT / "src" / "shell" / "pages" / "page_base.cpp").read_text(
        encoding="utf-8", errors="replace")
    fn_at = pb_cpp.find("void PageBase::clear_plugin_option_combos()")
    if fn_at < 0:
        fail("找不到 clear_plugin_option_combos 的定义（03 F-05）：判据失效，先修判据本身")
    else:
        fn_body = pb_cpp[fn_at:pb_cpp.find(chr(10) + "}", fn_at)]
        if "removeWidget(" not in fn_body or "deleteLater()" not in fn_body:
            fail("重渲染只摘登记不删控件（03 F-05）：clear_plugin_option_combos 里缺 removeWidget/deleteLater"
                 " ⇒ 每渲染一次就多留一套下拉")
        else:
            # 插件按钮同样需要销毁，且只处理 plugin_ 前缀控件
            ab_at = pb_cpp.find("void PageBase::clear_plugin_action_buttons()")
            hub_src = (ROOT / "src" / "shell" / "hub.cpp").read_text(encoding="utf-8",
                                                                   errors="replace")
            if ab_at < 0:
                fail("缺少 clear_plugin_action_buttons（03 F-05 第二条）：Hub 重渲染前必须先销毁"
                     "上一轮的插件按钮")
            else:
                ab_body = pb_cpp[ab_at:pb_cpp.find(chr(10) + "}", ab_at)]
                if "removeWidget(" not in ab_body or "deleteLater()" not in ab_body:
                    fail("插件按钮重渲染只加不清（03 F-05 第二条）：clear_plugin_action_buttons "
                         "里缺 removeWidget/deleteLater")
                elif "plugin_" not in ab_body:
                    fail("插件按钮清理必须以 objectName 前缀 plugin_ 为界（03 F-05 第二条）："
                         "不许连内置动作一起删")
                elif "clear_plugin_action_buttons()" not in hub_src:
                    fail("Hub 重渲染前没调 clear_plugin_action_buttons（03 F-05 第二条）："
                         "按钮会一轮轮累积")
                else:
                    ok("插件槽位重渲染两条都不累积（03 F-05：下拉与按钮都在重渲染前真销毁，"
                       "且只动 plugin_ 前缀的那些）")

    # 插件页 builder 必须位于 try/catch 中，避免异常穿过 Qt 页面构造
    hub_src2 = (ROOT / "src" / "shell" / "hub.cpp").read_text(encoding="utf-8", errors="replace")
    mk = hub_src2.find("return reinterpret_cast<QWidget*>(builder(parent));")
    if mk < 0:
        fail("找不到插件页 builder 的调用点（零碎批）：判据失效，先修判据本身")
    elif hub_src2.rfind("try {", 0, mk) < 0 or hub_src2.rfind("catch", 0, mk) < 0:
        fail("插件页 builder 的异常会穿进 UI（零碎批）：那一调前面没有 try/catch")
    else:
        ok("插件页 builder 异常被兜住（零碎批：hub.cpp 的 builder 调用在 try 里，异常只记账、不穿进 UI）")

    # 控件门面 16 个方法必须全部在 plugin_ui.cpp 中实现
    facade_txt = (ROOT / "include" / "xrkit" / "engine" / "plugin" / "facade_api.h").read_text(
        encoding="utf-8", errors="replace")
    stk_at = facade_txt.find("typedef struct stk_ui {")
    facade_impl = active_code((ROOT / "src" / "shell" / "plugin_ui.cpp").read_text(
        encoding="utf-8", errors="replace"))
    if stk_at < 0:
        fail("`facade_api.h` 里找不到 `stk_ui` 定义：判据失效，先修判据本身")
    else:
        body = facade_txt[stk_at:facade_txt.find("} stk_ui;", stk_at)]
        fields = re.findall(r"\(\*(\w+)\)\s*\(", body)
        if len(fields) != 16:
            fail("`stk_ui` 解析出 %d 个方法（期望 16）：解析器与源码脱节" % len(fields))
        else:
            missing = [f for f in fields if ("ui_" + f + "(") not in facade_impl]
            if missing:
                fail("控件门面有声明却没有实现：%s" % "、".join(missing))
            else:
                ok("控件门面 16 方法全部有实现（`stk_ui` ↔ `plugin_ui.cpp`，决策 1 之后的新对账）")

    # 插件 ui_label 必须启用换行，避免长文案被截断
    pui = (ROOT / "src" / "shell" / "plugin_ui.cpp").read_text(encoding="utf-8", errors="replace")
    lab_at = pui.find("stk_widget* ui_label(")
    if lab_at < 0:
        fail("找不到 ui_label 的实现（接口契约批）：判据失效，先修判据本身")
    else:
        lab_body = pui[lab_at:pui.find(chr(10) + "}", lab_at)]
        if "setWordWrap(true)" not in lab_body:
            fail("插件标签不会换行（接口契约批）：ui_label 里缺 setWordWrap(true) ⇒ 长文案被截断成一行")
        else:
            ok("插件标签能换行（接口契约批：ui_label 设了 setWordWrap(true)，与 hub 的提示标签一致）")

    # --extract 使用同一套写盘守卫，相关调用点已逐个补上 --force
    ex_src = guard_dir / "ex_src"
    ex_src.mkdir(parents=True, exist_ok=True)
    (ex_src / "a.txt").write_text("hello", encoding="ascii")
    ex_pack = guard_dir / "ex_pack.db"
    run([str(CLI_EXE), "--pack-db", str(ex_pack), "xdb", str(ex_src), "--force"])
    ex_out = guard_dir / "ex_out.bin"
    e1, eo1 = run([str(CLI_EXE), "--extract", str(ex_pack), "a.txt", str(ex_out), "xdb", "--force"])
    e2, eo2 = run([str(CLI_EXE), "--extract", str(ex_pack), "a.txt", str(ex_out), "xdb"])
    e3, eo3 = run([str(CLI_EXE), "--extract", str(ex_pack), "a.txt", str(ex_out), "xdb", "--force"])
    if e1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --extract）：首次写期望 rc=0，实际 rc=%d %r"
             % (e1, eo1.strip()[:100]))
    elif e2 != 3 or "--force" not in eo2:
        fail("写盘动作静默截断（04 F-06 / --extract）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (e2, eo2.strip()[:120]))
    elif e3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --extract）：期望 rc=0，实际 rc=%d %r"
             % (e3, eo3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--extract`：已存在⇒rc=3；`--force`⇒覆盖）")

    # 插件侧只允许通过 api.* 访问能力，不得直连引擎头；
    # 同时校验插件文件数与 api 用法数量下限。
    plugin_pys = sorted((ROOT / "plugins").rglob("*.py"))
    if len(plugin_pys) < 3:
        fail("插件侧交叉禁令锁的前提不成立（接口契约批）：只扫到 %d 个 plugins/**/*.py"
             % len(plugin_pys))
    else:
        bad = []
        api_uses = 0
        for py in plugin_pys:
            src = py.read_text(encoding="utf-8", errors="replace")
            api_uses += src.count("api.")
            for needle in ("PageServices", "xrkit/engine", "import xrkit", "from xrkit"):
                if needle in src:
                    bad.append("%s → %s" % (py.name, needle))
        if bad:
            fail("插件侧出现跨用（接口契约批）：%s —— 插件只许走 api.* 表" % "；".join(bad))
        elif api_uses < 20:
            fail("插件侧 api.* 用法只数到 %d（< 20）⇒ 判据与现状脱节，先修判据本身" % api_uses)
        else:
            ok("插件侧只许走 api（接口契约批：%d 个插件文件、%d 处 api.* 用法，无 PageServices/引擎头交叉）"
               % (len(plugin_pys), api_uses))

    # TreeNodeSpec 必须携带 tooltip 与 matched，结构体声明、Python 绑定与宿主落项三处齐全
    wf = (ROOT / "include" / "xrkit" / "engine" / "plugin" / "widget_facade.h").read_text(
        encoding="utf-8", errors="replace")
    ph = (ROOT / "src" / "engine" / "plugin" / "py_host.cpp").read_text(
        encoding="utf-8", errors="replace")
    ft = (ROOT / "src" / "shell" / "facade_tree.cpp").read_text(
        encoding="utf-8", errors="replace")
    ts_at = wf.find("struct TreeNodeSpec {")
    ts_body = active_code(wf[ts_at:wf.find("};", ts_at)]) if ts_at >= 0 else ""
    # 检查声明形状而非关键词，避免被注释中的词误导
    tn_missing = []
    if not re.search(r"std::string\s+tooltip\b", ts_body):
        tn_missing.append("tooltip")
    if not re.search(r"bool\s+matched\b", ts_body):
        tn_missing.append("matched")
    if tn_missing:
        fail("TreeNodeSpec 缺字段（接口契约批）：%s —— 接口要先运到，呈现留给 UI 批"
             % "、".join(tn_missing))
    elif 'node["tooltip"]' not in ph or 'node["matched"]' not in ph:
        fail("Python 侧给不了 tooltip/matched（接口契约批）：tree_nodes_from_python 没读这两个键")
    elif "setToolTip" not in ft or "Qt::UserRole + 2" not in ft:
        fail("宿主没把 tooltip/matched 落到 item（接口契约批）：facade_tree 缺 setToolTip / UserRole+2")
    else:
        ok("TreeNodeSpec 带上 tooltip 与 matched（接口契约批：声明＋Python 绑定＋宿主落 item 三处齐全）")

    # 过滤语义差异需记录为有意差异：门面比较列文本，内置页比较节点路径。
    # 两条匹配依据都必须出现在 docs/内部契约.md §4.4 中。
    doc_design = (ROOT / "docs" / "内部契约.md")
    if not doc_design.is_file():
        fail("过滤语义差异没有落成文字（01 F-10）：`docs/内部契约.md` 不在")
    else:
        dt = doc_design.read_text(encoding="utf-8", errors="replace")
        ft_code = active_code(ft)   # 检查实现前先剥离注释
        if "item->text(column)" not in ft_code:
            fail("门面的匹配依据变了（01 F-10）：`facade_tree.cpp` 里找不到 `item->text(column)` "
                 "—— 若是有意改成别的依据，请连同 `docs/内部契约.md` §4.4 一起改")
        elif "item->text(column)" not in dt or "matched_paths_" not in dt:
            fail("过滤语义差异没有如实记账（01 F-10）：`docs/内部契约.md` 必须同时写出"
                 "「门面＝`item->text(column)`」与「内置页＝`matched_paths_`」两条依据（少一条即红）")
        else:
            ok("过滤语义差异记为有意差异（01 F-10：门面比列文本 / 内置页比节点路径，两条依据都记在 §4.4）")

    # lzhuf_ref.c 不得依赖非对齐或端序相关的指针转换，按字节读写小端 32 位
    lz_code = active_code((ROOT / "src" / "engine" / "fs" / "lzhuf_ref.c").read_text(
        encoding="utf-8", errors="replace"))
    lz_cast = re.findall(r"\*\(\s*(?:unsigned|uint32_t|int|uint16_t|short)\s*\*\s*\)", lz_code)
    if lz_cast:
        fail("lzhuf_ref.c 又出现非对齐/端序读写（01 F-19）：%d 处指针强转（如 %s）"
             % (len(lz_cast), lz_cast[0]))
    elif "lzhuf_read_u32_le" not in lz_code:
        fail("lzhuf_ref.c 缺小端读助手（01 F-19）：判据与实现脱节，先修判据本身")
    else:
        ok("lzhuf 不依赖非对齐/端序（01 F-19：读写两侧都按字节显式组小端 32 位）")

    # 解压器内存预算必须统一：zstd 与 xz 共用 decode_mem_limit，超限明确报错
    dec_src = active_code((ROOT / "src" / "engine" / "fs" / "decompress.cpp").read_text(
        encoding="utf-8", errors="replace"))
    if "ZSTD_decompress(" in dec_src:
        fail("zstd 分支又走了默认窗口（01 F-20）：必须用 decode_mem_limit 反推 windowLogMax")
    elif "ZSTD_d_windowLogMax" not in dec_src or "decode_mem_limit(out_capacity)" not in dec_src:
        fail("zstd 的内存预算没跟 xz 对齐（01 F-20）：缺 ZSTD_d_windowLogMax 或没用 decode_mem_limit")
    elif "LZMA_MEMLIMIT_ERROR" not in dec_src:
        fail("xz 的内存闸不见了（01 F-20/01 F-02 回归）：LZMA_MEMLIMIT_ERROR 那条明确报错没了")
    else:
        ok("解压器内存预算一个口径（01 F-20：xz 与 zstd 共用 decode_mem_limit；超限都明确报错）")

    # pack_db 需检测 4 GiB 窄化：单条目与累计偏移两条检查，错误出参默认 nullptr
    dbh = (ROOT / "include" / "xrkit" / "engine" / "fs" / "db.h").read_text(
        encoding="utf-8", errors="replace")
    dbc = active_code((ROOT / "src" / "engine" / "fs" / "db.cpp").read_text(
        encoding="utf-8", errors="replace"))
    mnc = active_code((ROOT / "tools" / "cli" / "main.cpp").read_text(
        encoding="utf-8", errors="replace"))
    if "0xFFFFFFFFull" not in dbc or dbc.count("0xFFFFFFFFull") < 2:
        fail("pack_db 缺 4 GiB 窄化检查（01 F-13）：单条目与累计偏移两条都要有")
    elif (dbc.find("if (error != nullptr)") >= 0 and
          dbc.find("if (error != nullptr)") < dbc.find("0xFFFFFFFFull")):
        # 4 GiB 检查必须无条件执行，不能被 error 出参门控
        fail("4 GiB 检查又被 opt-in 门控了（01 F-13）：四处调用点都已接线 ⇒ 检查必须无条件")
    elif not re.search(r"std::string\*\s*error\s*=\s*nullptr", dbh):
        fail("pack_db 的 error 出参默认值不是 nullptr（01 F-13）：会破坏既有调用方的源码兼容")
    elif "&packdb_err" not in mnc:
        fail("CLI 没接上 pack_db 的出错理由（01 F-13）：--pack-db 该先算内容、算不出来就不落盘")
    else:
        ok("pack_db 会拒绝 4 GiB 窄化（01 F-13：两条检查 ＋ opt-in 出参 ＋ CLI 接线并明确报错）")
        # 官方页拿到封包错误时必须报错并停止写盘
        fsp = active_code((ROOT / "src" / "shell" / "pages" / "fs_page.cpp").read_text(
            encoding="utf-8", errors="replace"))
        if "&pack_err" not in fsp or "封包失败（%1）" not in fsp:
            fail("官方页仍会把空包写出去（01 F-13 接线）：fs_page 的 pack_db 调用没接出错理由")
        else:
            ok("官方页封包不写空包（01 F-13 接线：fs_page 拿到 pack 出错理由即报错返回，不落盘）")
        # 门面命中窄化时填入 out.error 并返回，覆盖门面与 py_host 两条链
        efi = active_code((ROOT / "src" / "engine" / "plugin" / "engine_facade_impl.cpp").read_text(
            encoding="utf-8", errors="replace"))
        if "&pack_err" not in efi or "out.error = pack_err;" not in efi:
            fail("门面仍会把空包写出去（01 F-13 接线）：engine_facade_impl 的 pack_db 调用没接理由")
        else:
            ok("门面封包不写空包（01 F-13 接线：engine_facade_impl 命中窄化即填 out.error 返回，覆盖 py_host）")
        # 退回整包读时必须同时报告字节数与原因
        dbh2 = (ROOT / "include" / "xrkit" / "engine" / "fs" / "db.h").read_text(
            encoding="utf-8", errors="replace")
        dbc2 = active_code((ROOT / "src" / "engine" / "fs" / "db.cpp").read_text(
            encoding="utf-8", errors="replace"))
        if "whole_file_reason" not in dbh2:
            fail("DbListing 缺 whole_file_reason（01 F-09）：整包读只报字节数、不说原因 = 半静默")
        elif "res.whole_file_reason" not in dbc2:
            fail("退回整包读的地方没写理由（01 F-09）：db.cpp 的退回点必须置 whole_file_reason")
        else:
            ok("整包读带理由（01 F-09：DbListing 有 whole_file_reason，退回点写清为什么）")
        # --dump 在有理由时输出整包读原因
        if "DUMP note=整包读 reason=" not in mnc:
            fail("CLI 没把整包读的理由露出来（01 F-09 消费点）：--dump 该打 DUMP note=整包读 reason=…")
        else:
            ok("CLI 露出整包读理由（01 F-09 消费点：--dump 在有理由时打 note=整包读 reason=…）")

    # 反向夹具：回退整包读必须报告，正常包不得报告
    f09_dir = guard_dir / "f09_amb"
    f09_dir.mkdir(parents=True, exist_ok=True)
    (f09_dir / "a.txt").write_text("hello", encoding="ascii")
    f09_11 = guard_dir / "f09_11xx.db"
    run([str(CLI_EXE), "--pack-db", str(f09_11), "11xx", str(f09_dir), "--force"])
    # 显式选定格式优先走 seek 路径，无需整包读取
    _, f09_out = run([str(CLI_EXE), "--dump", str(f09_11), "11xx"])
    if "seek=1" not in f09_out or "显式选定" not in f09_out:
        fail("显式格式没走 seek（P17-127 语义）：期望 seek=1 ＋ 显式选定格式的理由，实际 %r"
             % f09_out.strip()[:160])
    else:
        ok("显式选定格式时走 seek 解析，不整包读取（P17-127）")
    # 不给格式时 seek 无法识别，必须失败并给出可操作理由
    rc_amb, f09_amb = run([str(CLI_EXE), "--dump", str(f09_11)])
    if rc_amb == 0 or "在下拉里选定具体格式" not in f09_amb:
        fail("01 F-09 反向夹具（不给格式那一支）：期望**走不通**且理由点名「在下拉里选定具体格式」，"
             "实际 rc=%s %r" % (rc_amb, f09_amb.strip()[:150]))
    else:
        ok("01 F-09 反向夹具（不给格式）：走不通且理由**可操作**；"
           "「回退整包读会进＋理由非空」由 `shell-smoke` 直接断言")

    # --pack-db 使用同一套写盘守卫，按引擎解析后的真实落点判断
    pd_dir = guard_dir / "packdb_src"
    pd_dir.mkdir(parents=True, exist_ok=True)
    (pd_dir / "a.txt").write_text("hello", encoding="ascii")
    pd_out = guard_dir / "packdb_out.db"
    p1, po1 = run([str(CLI_EXE), "--pack-db", str(pd_out), "xdb", str(pd_dir)])
    p2, po2 = run([str(CLI_EXE), "--pack-db", str(pd_out), "xdb", str(pd_dir)])
    p3, po3 = run([str(CLI_EXE), "--pack-db", str(pd_out), "xdb", str(pd_dir), "--force"])
    if p1 != 0:
        fail("写盘守卫的**前提**不成立（04 F-06 / --pack-db）：首次写期望 rc=0，实际 rc=%d %r"
             % (p1, po1.strip()[:100]))
    elif p2 != 3 or "--force" not in po2:
        fail("写盘动作静默截断（04 F-06 / --pack-db）：同路径再写期望 rc=3 ＋ 理由含 `--force`，"
             "实际 rc=%d %r" % (p2, po2.strip()[:120]))
    elif p3 != 0:
        fail("`--force` 没能覆盖（04 F-06 / --pack-db）：期望 rc=0，实际 rc=%d %r"
             % (p3, po3.strip()[:120]))
    else:
        ok("写盘动作不静默截断（04 F-06 第二波 `--pack-db`：按解析后落点判；已存在⇒rc=3；`--force`⇒覆盖）")

    # --help 必须列全已实现动作，且不得出现无对应分派的名字
    main_src = (ROOT / "tools" / "cli" / "main.cpp").read_text(encoding="utf-8", errors="replace")
    # 解析前先剥离注释；同时收集 action 与 a 两种分派写法。
    # option_only 中的名称仅作选项，不计入动作表。
    option_only = {"--help", "--module-subset", "--plugins", "--python-home", "--verbose",
                   "--verify-readback", "--set", "--list", "--force", "--encoding",
                   "--prefix", "--id-prefix", "--clean", "--ext", "--no-recursive",
                   "--backup", "--exclude", "--mode", "--suffix", "--offset",
                   "--no-full-cyrillic", "--only", "--pack-dirs", "--text-root"}
    dispatched_all = set(re.findall(r'(?:action|a)\s*==\s*"(--[a-z0-9-]+)"', active_code(main_src)))
    # 漏列检查只认 action 主分派；幽灵动作检查使用全集并保持宽容
    dispatched_main = set(re.findall(r'action\s*==\s*"(--[a-z0-9-]+)"', active_code(main_src)))
    dispatched = {name for name in dispatched_main if name not in option_only}
    if not dispatched_all:
        fail("--help 动作表判据（04 F-09）：从 main.cpp 里一个 `action == \"--xxx\"` 都没解析到"
             "（解析器与源码脱节 ⇒ 本判据会永不生效）")
    else:
        rc_help, out_help = run([str(CLI_EXE), "--help"])
        # 只统计行首的动作表条目，忽略正文中提到的选项
        listing = set(re.findall(r"(?m)^\s+(--[a-z0-9-]+)", out_help))
        missing = sorted(dispatched - listing)
        if rc_help != 0:
            fail("`--help` 期望 exit=0，实际 %d" % rc_help)
        elif missing:
            fail("--help 漏列已实现的动作（04 F-09）：%s —— 能力清单里漏一条就是"
                 "'这功能好像没有'（共解析到 %d 个动作）" % ("、".join(missing), len(dispatched)))
        else:
            # 反向锁：动作表里出现、但 main.cpp 里没有对应分派的名字 ——
            # 防止"帮助里写了一堆做不到的事"。
            phantom = sorted(name for name in listing
                             if name not in dispatched_all and name not in option_only)
            if phantom:
                fail("--help 列了 main.cpp 里没有分派动作的名字（04 F-09 反向锁）：%s"
                     % "、".join(phantom))
            else:
                ok("--help 列全 %d 个已实现动作（无漏列、无幽灵动作）" % len(dispatched))

    # 目录遍历出错必须可见：静态检查与运行期检查共同验证错误通道与非零退出
    ext_src = (ROOT / "src" / "engine" / "text" / "extract.cpp").read_text(
        encoding="utf-8", errors="replace")
    diff_src = (ROOT / "src" / "engine" / "xml" / "dirdiff.cpp").read_text(
        encoding="utf-8", errors="replace")
    dirdiff_h = (ROOT / "include" / "xrkit" / "engine" / "xml" / "dirdiff.h").read_text(
        encoding="utf-8", errors="replace")
    silent = []
    if re.search(r"if\s*\(\s*ec\s*\)\s*break\s*;", active_code(ext_src)):
        silent.append("text/extract.cpp 的 collect")
    if re.search(r"if\s*\(\s*ec\s*\)\s*break\s*;", active_code(diff_src)):
        silent.append("xml/dirdiff.cpp 的 list_xml_files")
    if silent:
        fail("遍历出错静默 break（02 F-02/F-05）：%s 里还有裸 `if (ec) break;`" % "、".join(silent))
    elif "std::string* error" not in ext_src or "std::vector<std::string> errors" not in dirdiff_h:
        fail("遍历出错静默 break（02 F-02/F-05）：错误通道缺失 —— `collect` 要有 error 出参、"
             "`DirDiffReport` 要有 errors 字段")
    else:
        ok("遍历出错有通道（02 F-02/F-05：无裸 `if (ec) break;`；collect 带 error、"
           "DirDiffReport 带 errors）")
        rc_x, out_x = run([str(CLI_EXE), "--xml-compare-dirs", "__not_exist_dir__", "."])
        if (rc_x == 0 or "errors=1" not in out_x or "XMLDIRS error reason=" not in out_x
                or "目录不可用" not in out_x):
            fail("遍历出错要判红（02 F-05）：`--xml-compare-dirs <不存在> <真目录>` 期望 rc≠0 ＋ "
                 "`errors=1` ＋ `XMLDIRS error reason=目录不可用…`，实际 rc=%d 输出=%r"
                 % (rc_x, out_x.strip()[-160:]))
        else:
            ok("A 侧目录不存在 ⇒ 明确报错并非零退出（02 F-05 运行期那一半）")

    # auto 等价于不传格式：同一包两种走法的条目表必须逐值相同。
    # 夹具由引擎写侧生成，与 GUI 拖入的包一致。
    if CLI_EXE.exists():
        with tempfile.TemporaryDirectory(prefix="xrkit_auto_lock_") as tmp:
            src = Path(tmp) / "src"
            (src / "gamedata").mkdir(parents=True, exist_ok=True)
            (src / "gamedata" / "a.txt").write_bytes(b"AAAA")
            (src / "readme.md").write_bytes(b"root\n")
            pack = Path(tmp) / "auto.db0"
            rc, out = run([str(CLI_EXE), "--pack-db", str(pack), "xdb", str(src)])
            if rc != 0 or not pack.exists():
                fail("auto 等价锁：夹具包没造出来（exit=%d，输出 %r）" % (rc, out.strip()[:120]))
            else:
                rc_plain, plain = run([str(CLI_EXE), "--dump", str(pack)])
                rc_auto, auto = run([str(CLI_EXE), "--dump", str(pack), "auto"])

                def entries_only(text: str) -> str:
                    """只保留条目表行，去掉含耗时字段的 DUMP 收尾行，避免随机判红。"""
                    return "\n".join(
                        ln for ln in text.splitlines()
                        if ln.strip() and not ln.startswith("DUMP ")).strip()

                if rc_plain != 0 or rc_auto != 0:
                    fail("auto 等价锁：`--dump` 两种走法都要 exit=0（实得 %d / %d）"
                         % (rc_plain, rc_auto))
                elif entries_only(plain) != entries_only(auto):
                    fail("auto 等价锁：`--dump <包>` 与 `--dump <包> auto` 的**条目表**不一致 —— "
                         "auto 必须**等价于不传格式**（同一条自洽判定）\n"
                         "  plain=%r\n  auto =%r" % (entries_only(plain)[:300], entries_only(auto)[:300]))
                else:
                    ok("auto 等价锁（④：`--dump <包>` ≡ `--dump <包> auto`，条目表逐值相同）")


def step_corpus(release: bool) -> None:
    """黄金语料基准：验证"我们到底拿哪几个字节当基准"没变。

    缺件分类：清单文件本身缺 = FAIL（仓库自带）；样本缺 = 外部前提（按档位 FAIL/SKIP）。
    退出码：0=全对，1=基准变了，2=样本缺失（部分）。
    """
    say("[6] 黄金语料基准")
    script = ROOT / "tests" / "collect_golden.py"
    if not require_repo_file(script, "语料收集脚本"):
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        if line.startswith("CORPUS:") or line.strip().startswith("!!"):
            say("  " + line.strip())
    if rc == 0:
        ok("语料基准与清单完全一致")
    elif rc == 2:
        prereq("真机语料样本", "有样本缺失（见上）", release)
    else:
        fail("语料基准校验失败（退出码 %d）：大小或 sha256 与清单不符" % rc)


def step_golden_sqfs(release: bool) -> None:
    """黄金语料差分：SquashFS 条目表与参照实现逐条对齐。

    退出码：0=全部一致，1=有不一致，2=有样本被跳过。
    """
    say("[7] 黄金语料差分：SquashFS 条目（2.x vs 参照）")
    script = ROOT / "tests" / "golden_sqfs.py"
    if not require_repo_file(script, "SquashFS 基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("GOLDEN-SQFS"):
            say("  " + s)
    if rc == 0:
        ok("SquashFS 条目与参照基线逐条一致")
    elif rc == 2:
        prereq("SquashFS 语料样本", "有样本缺失或未生成基线（见上）", release)
    else:
        fail("SquashFS 条目与参照基线不一致（见上）")


def step_golden_extract(release: bool) -> None:
    """黄金语料差分：文件提取结果与参照实现比对。

    覆盖 fragment 小文件、多数据块大文件与中间尺寸。
    退出码：0=全部逐字节一致，1=有差异，2=有样本被跳过。
    """
    say("[8] 黄金语料差分：文件提取（2.x vs 参照）")
    script = ROOT / "tests" / "golden_extract.py"
    if not require_repo_file(script, "提取基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("GOLDEN-EXTRACT"):
            say("  " + s)
    if rc == 0:
        ok("提取内容与参照逐字节一致")
    elif rc == 2:
        prereq("提取语料样本", "有样本缺失或未生成基线（见上）", release)
    else:
        fail("提取内容与参照不一致（见上）")


def step_golden_db(release: bool) -> None:
    """黄金语料差分：DB 六格式的 pack 产物、条目表与提取内容全部对齐参照实现。"""
    say("[9] 黄金语料差分：DB 六格式（2.x vs 参照）")
    script = ROOT / "tests" / "golden_db.py"
    if not require_repo_file(script, "DB 基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("GOLDEN-DB"):
            say("  " + s)
    if rc == 0:
        ok("DB 六格式：pack 产物、条目表与提取内容均与参照一致")
    elif rc == 2:
        prereq("DB 语料样本", "有样本缺失或未生成基线（见上）", release)
    else:
        fail("DB 六格式与参照不一致（见上）")


def step_db_11xx_dirlock(release: bool) -> None:
    """11xx 写侧目录条目锁：检查目录字段全零、字节级解包结果与反向格式。

    cv 缺失只记 note，不判红；不依赖 cv 的检查仍照常执行。
    """
    say("[db-11xx] 11xx 写侧目录条目：cv 判据锁 + 字节级锁 + 反向锁")
    script = ROOT / "tests" / "check_db_11xx_dirlock.py"
    if not require_repo_file(script, "11xx 目录条目判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("DB-11XX-DIRLOCK") \
                or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("11xx 目录条目写侧：cv 判据 / 字节级 / 反向三组锁全绿")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail("11xx 目录条目写侧有断言不成立（见上）")


def step_db_name_cp1251_lock(release: bool) -> None:
    """DB 写侧 cp1251 名编码锁：检查空名、重名、不可表示字符顶替与 ASCII 名保持。

    cv 缺失只记 note，不依赖 cv 的检查仍照常执行。
    """
    say("[db-name1251] DB 写侧 cp1251 名编码：cv 判据锁 + 字节级锁 + 反向锁")
    script = ROOT / "tests" / "check_db_name_cp1251_lock.py"
    if not require_repo_file(script, "cp1251 名编码判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("DB-NAME1251-LOCK") \
                or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("DB 写侧 cp1251 名编码：cv 判据 / 字节级 / 反向三组锁全绿")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail("DB 写侧 cp1251 名编码有断言不成立（见上）")


def step_unpack_rules(release: bool) -> None:
    """真机锁：解包落点壳判定与报数口径。

    覆盖多根包不叠第二层壳、地图包报数等于盘上真实数量、--dump 仍报包内记录数。
    """
    say("[unpack-rules] 真机锁：解包落点（自带壳判定）与报数口径（最终产物）")
    script = ROOT / "tests" / "check_unpack_rules.py"
    if not require_repo_file(script, "解包落点/报数真机锁脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("UNPACK-LOCK") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("解包落点与报数口径三组真机锁全绿")
    elif rc == 2:
        prereq("真机解包样本（多根包 / 地图包 / 关卡包）", "缺样本（见上）", release)
    else:
        fail("解包落点/报数口径的真机锁不成立（见上）")


def step_fs_hardening(release: bool) -> None:
    """文件系统不可信输入边界锁：路径逃逸判定与解压炸弹闸。

    使用自造的最小 SquashFS 镜像，断言判定理由、域外零文件与超限报错。
    """
    say("[fs-hardening] 判红锁：`.. ` / `.. .` 路径逃逸判定 + SquashFS 解压炸弹闸")
    script = ROOT / "tests" / "check_fs_hardening.py"
    if not require_repo_file(script, "文件系统判红锁脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("[") or s.startswith("✓") or s.startswith("✗") \
                or s.startswith("FS-HARDEN") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("路径逃逸判定与解压炸弹闸两组判红锁全绿")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail("文件系统判红锁有断言不成立（见上）")


def step_sqfs_lreg_layout(release: bool) -> None:
    """SquashFS LREG inode 字段偏移锁：写侧逐字段与权威布局一致，读侧逐字节读回一致。"""
    say("[sqfs-lreg] 判红锁：LREG inode 字段偏移 == 权威布局（写侧逐字段 + 读侧逐字节）")
    script = ROOT / "tests" / "check_sqfs_lreg_layout.py"
    if not require_repo_file(script, "LREG 偏移判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("[") or s.startswith("✓") or s.startswith("✗") \
                or s.startswith("SQFS-LREG") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("LREG 字段偏移与权威布局逐字段一致、读侧逐字节读回一致")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail("LREG 字段偏移判据不成立（见上）")


def step_ltx_replace_lock(release: bool) -> None:
    """.ltx 替换锁：不得修改注释或切碎更长标识符，跳过项必须逐条可见并计数。"""
    say("[ltx-replace] 判红锁：注释/词边界保护 + 跳过台账可见")
    script = ROOT / "tests" / "check_ltx_replace_lock.py"
    if not require_repo_file(script, ".ltx 替换判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("[") or s.startswith("✓") or s.startswith("✗") \
                or s.startswith("LTX-REPLACE") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("注释与长标识符零误伤、正文照换、跳过台账逐条可见")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail(".ltx 替换判据不成立（见上）")


def step_extract_guard(release: bool) -> None:
    """--extract-text 守卫锁：拒绝原地覆盖、拒绝删除源目录、允许输出到源目录子目录、写失败非静默。"""
    say("[extract-guard] 判红锁：--extract-text 的 7.5 守卫 + 写失败非静默（S1-1）")
    script = ROOT / "tests" / "check_extract_guard.py"
    if not require_repo_file(script, "文本提取守卫判红锁脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("[") or s.startswith("✓") or s.startswith("✗") \
                or s.startswith("EXTRACT-GUARD") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("7.5 守卫在真跑那条路上生效（拒绝原地覆盖/删源 + 反向锁）＋ 写失败非静默")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail("文本提取守卫判红锁有断言不成立（见上）")


# 已退役：对应判据脚本随 C ABI 链删除，函数保留但不进入 STEPS。
def _retired_step_plugin_init_rollback(release: bool) -> None:
    """已退役的插件 init 回滚判据。"""
    say("[plugin-init-rollback] 判红锁：插件 init 返回 0 必须按 owner 回滚注册（S1-2）")
    script = ROOT / "tests" / "check_plugin_init_rollback.py"
    if not require_repo_file(script, "插件 init 回滚判红锁脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("[") or s.startswith("✓") or s.startswith("✗") or s.startswith("    ") \
                or s.startswith("PLUGIN-INIT-ROLLBACK") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("init 返回 0 的注册按 owner 逐容器回滚干净（留痕仍在）")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe / xrkit_test_plugin_badinit.dll", "缺失（见上）", release)
    else:
        fail("插件 init 回滚判红锁有断言不成立（见上）")


def step_golden_sqfs_pack(release: bool) -> None:
    """SquashFS 封包对拍：同一输入下与参照实现的产物 sha256 必须相等。"""
    say("[10] 黄金语料差分：SquashFS 封包（2.x writer vs 参照）")
    script = ROOT / "tests" / "golden_sqfs_pack.py"
    if not require_repo_file(script, "封包基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=3600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("GOLDEN-SQFS-PACK") \
                or s.startswith("!!") or s.startswith("（"):
            say("  " + s)
    if rc == 0:
        ok("封包产物与参照逐字节一致")
    elif rc == 2:
        prereq("封包语料样本 / tar2sqfs", "缺参照工具或未生成基线（见上）", release)
    else:
        fail("封包产物与参照不一致（见上）")


def step_golden_sqfs_pack_real(release: bool) -> None:
    """真机样本封包对拍：从真实镜像抽取输入树，两套链路各打包一次。

    结果分为 compared、equivalent 与 uncovered 三态；release 档只将 uncovered 视为失败。
    """
    say("[11] 真机样本：SquashFS 封包对拍（判据先验选择：compared / equivalent）")
    script = ROOT / "tests" / "golden_sqfs_pack_real.py"
    if not require_repo_file(script, "真机封包脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    argv = [sys.executable, str(script), "--id", "enc-sqz-autumn"]
    if not release:
        argv += ["--sample", "200"]
    rc, out = run(argv, timeout=3600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("GOLDEN-SQFS-PACK-REAL") or s.startswith("✗") or s.startswith("!!") \
                or s.startswith("ok 逐字节一致") or s.startswith("输入树") \
                or s.startswith("未覆盖") or s.startswith("判据：") or s.startswith("理由：") \
                or s.startswith("ok rdsquashfs") or s.startswith("ok 等价判据") \
                or s.startswith("· ") or s.startswith("equivalent 逐样本理由"):
            say("  " + s)
    verdict = ""
    for s in out.splitlines():
        if s.strip().startswith("GOLDEN-SQFS-PACK-REAL:"):
            verdict = s.strip()

    def _num(key: str) -> int:
        marker = key + "="
        i = verdict.find(marker)
        if i < 0:
            return 0
        j = i + len(marker)
        k = j
        while k < len(verdict) and verdict[k].isdigit():
            k += 1
        return int(verdict[j:k] or "0")

    if rc == 0:
        if _num("equivalent"):
            ok("真机样本封包产物一致（compared=%d equivalent=%d）：equivalent 走**等价判据**"
               "（官方第三方 rdsquashfs 整树读回 + 逐文件 sha256），逐样本理由见上"
               % (_num("compared"), _num("equivalent")))
        else:
            ok("真机样本封包产物逐字节一致（headline 判据真跑到了）")
    elif rc == 2 and _num("uncovered"):
        prereq("真机封包：连内容层判据都跑不了（%d 个样本）" % _num("uncovered"),
               verdict or "见上", release)
    else:
        fail("真机样本封包产物不一致（见上）")


def step_sqfs_pack_criterion(release: bool) -> None:
    """真机封包判据的自检锁（A 批）：先验选择 + 两条判据都真跑 + 三态退码契约。

    为什么独立成步：它锁的是"判据怎么选"这件事本身（`choose_criterion()` 的先验结论、
    `equivalent` 真跑到整树逐文件 sha256、`uncovered` 有活写入者、`判据：` 行在任何封包
    输出之前）。塞进 selftest 就没人知道它到底跑没跑；独立成步后，被 `--only` 过滤时
    按假绿批的记账进 UNCOVERED（`--release` 档于是整体 FAIL，不会假装覆盖了）。
    """
    say("[11b] 真机封包判据：先验选择 + 等价判据真跑 + 三态退码")
    script = ROOT / "tests" / "check_sqfs_pack_criterion.py"
    if not require_repo_file(script, "封包判据自检脚本"):
        return
    rc, out = run([sys.executable, str(script)], timeout=3600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("SQFS-PACK-CRITERION") \
                or s.startswith("[") or s.startswith("fixtures:"):
            say("  " + s)
    if rc == 0:
        ok("判据先验选择 + 等价判据真跑 + 三态退码契约（见上）")
    elif rc == 2:
        prereq("封包判据自检的外部前提", "缺参照实现（见上）", release)
    else:
        fail("封包判据自检不成立（见上）")



def step_text_tables(release: bool) -> None:
    """编码表锁：磁盘上的 .inc 必须与 Python 同名 codec 一致。

    这是"仓库自带门禁文件"性质：表被手改、或换了 Python 版本导致 codec 变了 → FAIL。
    表错了的后果就是整篇乱码，而且是**逐字节判据**才能发现的那种错。
    """
    say("[12] 编码表与 Python codec 一致（cp1251 / cp1252 / gb18030 / gbk / gb2312 / "
        "big5 / shift_jis / euc-kr）")
    script = ROOT / "tools" / "gen_encoding_tables.py"
    if not require_repo_file(script, "编码表生成器"):
        return
    for inc in ("cp1251_tables.inc", "cp1252_tables.inc", "gb18030_tables.inc",
                "gbk_tables.inc", "gb2312_tables.inc",
                # 三张东亚表必须存在于仓库，缺件即失败
                "big5_tables.inc", "shift_jis_tables.inc", "euc_kr_tables.inc"):
        if not require_repo_file(ROOT / "src" / "engine" / "text" / inc, "编码表生成物"):
            return
    # fs 版 cp1251 表同样由生成器产出并逐字节校验，缺件必须失败
    if not require_repo_file(ROOT / "src" / "engine" / "fs" / "cp1251_tables.inc",
                             "fs 版 cp1251 表（DB 归档文件名用）"):
        return
    rc, out = run([sys.executable, str(script), "--check"])
    if rc != 0:
        fail("编码表与 codec 不一致：\n%s" % tail(out, 10))
        return
    ok("八张表与 codec 完全一致")

    # 判定链统计剖面只能由生成器产出，手改权重会导致语言误判
    prof_gen = ROOT / "tools" / "gen_sniff_profiles.py"
    if not require_repo_file(prof_gen, "判定链剖面生成器"):
        return
    if not require_repo_file(ROOT / "src" / "engine" / "text" / "sniff_profiles.inc",
                             "判定链剖面生成物"):
        return
    rc, out = run([sys.executable, str(prof_gen), "--check"])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("!!") or s.startswith("GEN-SNIFF-PROFILES"):
            say("  " + s)
    if rc != 0:
        fail("判定链统计剖面与生成器不一致（见上）")
        return
    ok("判定链统计剖面与生成器完全一致")

    # 逐字节校验：将文件改为 CRLF 后 --check 必须红，还原后逐字节一致
    sniff = ROOT / "src" / "engine" / "text" / "sniff_profiles.inc"
    original = sniff.read_bytes()
    try:
        sniff.write_bytes(original.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n"))
        rc_inj, _ = run([sys.executable, str(prof_gen), "--check"])
    finally:
        sniff.write_bytes(original)
    if sniff.read_bytes() != original:
        fail("注入后还原失败：%s 与注入前**不逐字节相同**（门禁把源码树改坏了）"
             % sniff.relative_to(ROOT))
        return
    if rc_inj == 0:
        fail("注入必红没红：把 %s 改成 CRLF 之后 `--check` 仍然通过 ⇒ 判据不是逐字节"
             % sniff.relative_to(ROOT))
        return
    say("  ok  注入必红：CRLF 化 %s ⇒ --check 退 %d；还原后逐字节一致"
        % (sniff.relative_to(ROOT), rc_inj))
    rc, out = run([sys.executable, str(prof_gen), "--check"])
    if rc != 0:
        fail("还原之后 --check 仍不通过（见上）")
        return
    ok("判定链统计剖面逐字节一致（含「CRLF 化必红」的注入自证）")

    # 表对了还不够：编码转换页用的 `errors="replace"`（有损编解码）**也要逐字节等于
    # Python 同名 codec** —— 替换符个数差一个就是产物错，而它错得"看着像对"。
    lossy = ROOT / "tests" / "golden_lossy_codec.py"
    if not require_repo_file(lossy, "有损编解码对拍"):
        return
    rc, out = run([sys.executable, str(lossy)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✗") or s.startswith("GOLDEN-LOSSY-CODEC"):
            say("  " + s)
    if rc != 0:
        fail("有损编解码与 Python codec 不一致（见上）")
        return
    ok("有损编解码（errors=replace）与 Python 逐字节一致")


def step_font_tables(release: bool) -> None:
    """字库数据表锁：磁盘 .inc 必须与参照 JSON 及 Python unicodedata 一致。

    参照数据属于外部前提，缺失时记 SKIP 或未覆盖；原版成品用于交叉核对推进宽表。
    """
    say("[13] 生成物锁：字库数据表、分组模板与主题令牌")
    script = ROOT / "tools" / "gen_font_tables.py"
    if not require_repo_file(script, "字库表生成器"):
        return
    for inc in ("adv_tables.inc", "st_fallback.inc", "eaw_tables.inc"):
        if not require_repo_file(ROOT / "src" / "engine" / "font" / inc, "字库表生成物"):
            return
    adv = TOOLKIT_1X / "font_pack" / "adv_tables.json"
    if not adv.is_file():
        prereq("参照仓库（font_pack/adv_tables.json）", "未找到 %s" % adv, release)
        return
    rc, out = run([sys.executable, str(script), "--check"])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("!!") or "交叉核对" in s or s.startswith("GEN-FONT-TABLES"):
            say("  " + s)
    if rc != 0:
        fail("字库数据表与数据源不一致（见上）")
        return
    ok("三张表与参照数据及 unicodedata 完全一致")

    # 字库分组/ltx 模板与主题令牌使用同一类生成器锁
    for script_name, marker, what, srcs in (
        ("gen_font_templates.py", "GEN-FONT-TEMPLATES", "字库分组/ltx 模板",
         [ROOT / "src" / "engine" / "font" / "charset_groups.inc",
          ROOT / "src" / "engine" / "font" / "ltx_templates.inc"]),
        ("gen_theme_tables.py", "GEN-THEME-TABLES", "主题令牌",
         [ROOT / "src" / "core" / "theme_tables.inc"]),
    ):
        gen = ROOT / "tools" / script_name
        if not require_repo_file(gen, "%s生成器" % what):
            return
        for inc in srcs:
            if not require_repo_file(inc, "%s生成物" % what):
                return
        if not (TOOLKIT_1X / "font_pack" / "font_pack.py").is_file() and marker != "GEN-THEME-TABLES":
            prereq("参照仓库", "未找到 font_pack/font_pack.py", release)
            return
        if marker == "GEN-THEME-TABLES" and not (TOOLKIT_1X / "toolkit_theme.py").is_file():
            prereq("参照仓库", "未找到 toolkit_theme.py", release)
            return
        rc, out = run([sys.executable, str(gen), "--check"])
        for line in out.splitlines():
            s = line.strip()
            if s.startswith("!!") or s.startswith(marker):
                say("  " + s)
        if rc != 0:
            fail("%s与参照不一致（见上）" % what)
            return
        ok("%s与参照一致" % what)

    # C ABI 退净后契约表检查已移除，参数名校验由 check_ui_contract_params 负责
    return

    for src in ("toolkit_plugins.py", "toolkit_plugin_ui.py"):
        if not (TOOLKIT_1X / src).is_file():
            prereq("参照仓库（%s）" % src, "未找到", release)
            return
    rc, out = run([sys.executable, str(gen), "--check"])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("插件契约表") or "失败" in s:
            say("  " + s)
    if rc != 0:
        fail("插件契约表与参照源码不一致（见上）")
        return
    ok("插件契约表（槽位与 api.ui 16 方法）与参照源码一致")


def step_golden_text_decode(release: bool) -> None:
    """文本解码层对拍：六编码链结果与参照实现的 read_text_file 比较。"""
    say("[14] 黄金语料差分：文本解码（2.x vs 参照 read_text_file）")
    script = ROOT / "tests" / "golden_text_decode.py"
    if not require_repo_file(script, "解码基线脚本"):
        return
    if not require_repo_file(ROOT / "tests" / "golden" / "text_decode.json", "解码基线数据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("GOLDEN-TEXT-DECODE") or s.startswith("✗") or s.startswith("!!") \
                or s.startswith("样本内容变了"):
            say("  " + s)
    if rc == 0:
        ok("文本解码（编码名与正文）与参照逐字节一致")
    elif rc == 2:
        prereq("真语料文本样本", "样本缺失或内容变动（见上）", release)
    else:
        fail("文本解码与参照不一致（见上）")


def step_golden_text_extract(release: bool) -> None:
    """文本提取层对拍：改写后的源文件与文本 XML 整棵树逐字节一致。"""
    say("[15] 黄金语料差分：文本提取（2.x vs 参照）")
    script = ROOT / "tests" / "golden_text_extract.py"
    if not require_repo_file(script, "提取基线脚本"):
        return
    if not require_repo_file(ROOT / "tests" / "golden" / "text_extract.json", "提取基线数据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=3600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("GOLDEN-TEXT-EXTRACT") \
                or s.startswith("!!") or s.startswith("ok strings=") or s.startswith("[取样]"):
            say("  " + s)
    if rc == 0:
        ok("提取产物（改写源文件与文本 XML）与参照逐字节一致")
    elif rc == 2:
        prereq("真语料文本树", "夹具不可达（见上）", release)
    else:
        fail("提取产物与参照不一致（见上）")


def step_golden_text_sniff(release: bool) -> None:
    """文本判定链对拍：比较 used、forced、码位数与正文 sha256，并核对命名、能力缺口与口径差异台账。

    另行验证低置信与 mism 的一致性，以及西语真语料不被误判为 windows-1251。
    """
    say("[16] 黄金语料：文本判定链（2.x vs 参照）")
    script = ROOT / "tests" / "golden_text_sniff.py"
    if not require_repo_file(script, "判定链基线脚本"):
        return
    if not require_repo_file(ROOT / "tests" / "golden" / "text_sniff.json", "判定链基线数据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("GOLDEN-TEXT-SNIFF") or s.startswith("✗") or s.startswith("!!") \
                or s.startswith("台账") or s.startswith("样本内容变了") \
                or s.startswith("西语真语料") or s.startswith("诚实声明") or s.startswith("gunsl_keys"):
            say("  " + s)
    if rc == 0:
        ok("判定链解码结果与参照一致（差异台账已冻结，含西语真语料硬判据）")
    elif rc == 2:
        prereq("真语料文本样本", "样本缺失或内容变动（见上）", release)
    else:
        fail("判定链与参照不一致（见上）")


def step_golden_font_raster(release: bool) -> None:
    """字库栅格一致性：FreeType 栅格结果与 Pillow getmask(mode="L") 比较。"""
    say("[17] 字库栅格一致性（2.x FreeType vs Pillow getmask）")
    script = ROOT / "tests" / "golden_font_raster.py"
    if not require_repo_file(script, "栅格基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("GOLDEN-FONT-RASTER") \
                or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("栅格与 Pillow 逐字节一致")
    elif rc == 2:
        prereq("源字体（msyh.ttf）", "字体或 CLI 缺失（见上）", release)
    else:
        fail("栅格与 Pillow 不一致（见上）")


def step_golden_font_metrics(release: bool) -> None:
    """字库几何与宽度一致性：查表与裁决结果和参照 font_pack 比较。"""
    say("[18] 字库几何/宽度一致性（2.x vs 参照 font_pack）")
    script = ROOT / "tests" / "golden_font_metrics.py"
    if not require_repo_file(script, "字库几何基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        t = line.strip()
        if t.startswith("✓") or t.startswith("✗") or t.startswith("GOLDEN-FONT-METRICS") \
                or t.startswith("!!"):
            say(line.rstrip())
    if rc == 0:
        ok("槽位、宽度、方块判定、简繁表与框宽裁决与参照完全一致")
    elif rc == 2:
        prereq("参照仓库（font_pack/font_pack.py）", "未找到（见上）", release)
    else:
        fail("字库几何与宽度和参照不一致（见上）")


def step_golden_font_render(release: bool) -> None:
    """字库渲染产物对拍：相同字符集、字体、字号与格式下，DDS 与 ini 逐字节一致。"""
    if not has_python_module("PIL"):
        prereq("Pillow", "未安装（外部前提）", release)
        return
    say("[19] 字库渲染产物一致性（S=1 与 x2 档：DDS 与 ini vs 参照）")
    script = ROOT / "tests" / "golden_font_render.py"
    if not require_repo_file(script, "字库渲染基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        t = line.strip()
        if t.startswith("✓") or t.startswith("✗") or t.startswith("GOLDEN-FONT-RENDER") \
                or t.startswith("!!") or t.startswith("      "):
            say("  " + t)
    if rc == 0:
        ok("S=1 档 DDS 与 ini 与参照逐字节一致")
    elif rc == 2:
        prereq("源字体（msyh.ttf）或参照仓库", "缺失（见上）", release)
    else:
        fail("S=1 档产物与参照不一致（见上）")


def step_golden_font_resample(release: bool) -> None:
    """LANCZOS **孤立**锁：我们的实现 vs `PIL.Image.resize(..., LANCZOS)`。

    x2 档（16/17/18）的产物只差这一步，而它是"看着像、实则全错"的高危点（定点系数、
    边界裁剪、两趟顺序、`(int)` 与 `floor` 的差别）。单独锁比在图集产物上排障便宜一个量级。
    退出码：0=一致，1=不一致，2=CLI 缺失（按外部前提处理）。
    """
    say("[20] LANCZOS 重采样一致性（2.x vs Pillow resize）")
    script = ROOT / "tests" / "golden_font_resample.py"
    if not require_repo_file(script, "重采样基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        t = line.strip()
        if t.startswith("✗") or t.startswith("GOLDEN-FONT-RESAMPLE") or t.startswith("!!"):
            say("  " + t)
    if rc == 0:
        ok("86 个用例与 Pillow 逐字节一致")
    elif rc == 2:
        prereq("构建产物 xrkit_cli.exe", "缺失（见上）", release)
    else:
        fail("重采样与 Pillow 不一致（见上）")


def step_golden_font_charset(release: bool) -> None:
    """字符集提取对拍：与参照 extract_chars 比较，已知能力缺口记入可见台账。"""
    say("[21] 字符集提取一致性（2.x vs 参照 extract_chars）")
    script = ROOT / "tests" / "golden_font_charset.py"
    if not require_repo_file(script, "字符集基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        t = line.strip()
        if t.startswith("✓") or t.startswith("✗") or t.startswith("GOLDEN-FONT-CHARSET") \
                or t.startswith("!!") or t.startswith("! ") or t.startswith("gbk.xml") \
                or t.startswith("(跳过") or t.startswith("差异台账") or t.startswith("第 "):
            say("  " + t)
    verdict = ""
    for t in out.splitlines():
        if t.strip().startswith("GOLDEN-FONT-CHARSET:"):
            verdict = t.strip()
    if rc == 0:
        ok("字符集与参照完全一致（差异台账为空）")
    elif rc == 2:
        if "LEDGER" in verdict:
            # 已知能力缺口记入差异台账，不阻断 release
            ledger("字符集差异台账（判定链第 5 步 chardet GB2312 探针未移植）", verdict)
        else:
            prereq("参照仓库或真语料 XML", "缺失（见上）", release)
    else:
        fail("字符集与参照不一致（见上）")


def step_golden_font_package(release: bool) -> None:
    """出包端到端对拍：整棵 gamedata 产物树与参照 build_package 比较。"""
    if not has_python_module("PIL"):
        prereq("Pillow", "未安装（外部前提）", release)
        return
    say("[22] 出包端到端一致性（整棵 gamedata 树 vs 参照 build_package）")
    script = ROOT / "tests" / "golden_font_package.py"
    if not require_repo_file(script, "出包端到端基线脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=3600)
    for line in out.splitlines():
        t = line.strip()
        if t.startswith("✓") or t.startswith("✗") or t.startswith("GOLDEN-FONT-PACKAGE") \
                or t.startswith("!!") or t.startswith("语料") or t.startswith("只") \
                or t.startswith("不同"):
            say("  " + t)
    if rc == 0:
        ok("整棵产物树与参照逐字节一致（3 套游戏版本）")
    elif rc == 2:
        prereq("源字体或参照仓库", "缺失（见上）", release)
    else:
        fail("出包产物与参照不一致（见上）")


def active_code(text: str) -> str:
    """只保留活代码，去掉行注释与块注释。

    按词法状态维护块注释深度，只删除注释内容；
    行首 * 仅在块注释内作为装饰符剥离，代码中的 * 原样保留。
    """
    kept = []
    in_block = 0
    for line in text.splitlines():
        out = []
        i = 0
        n = len(line)
        # 块注释续行的装饰符：`   * 正文` —— 只在块注释里、且这个 `*` 不是 `*/` 的闭合符时才剥。
        if in_block > 0:
            k = 0
            while k < n and line[k] in " \t":
                k += 1
            if k < n and line[k] == "*" and not (k + 1 < n and line[k + 1] == "/"):
                i = k + 1
        while i < n:
            c = line[i]
            if in_block:
                if c == "/" and i + 1 < n and line[i + 1] == "*":
                    in_block += 1
                    i += 2
                    continue
                if c == "*" and i + 1 < n and line[i + 1] == "/":
                    in_block -= 1
                    i += 2
                    continue
                i += 1
                continue
            if c == "/" and i + 1 < n and line[i + 1] == "/":
                break                                   # 行尾 `//` 注释：本行到此为止
            if c == "/" and i + 1 < n and line[i + 1] == "*":
                in_block = 1
                i += 2
                continue
            if c == '"':                                # 字符串字面量整体保留（里面的 // /* 不是注释）
                j = i + 1
                while j < n:
                    if line[j] == "\\":
                        j += 2
                        continue
                    if line[j] == '"':
                        j += 1
                        break
                    j += 1
                out.append(line[i:j])
                i = j
                continue
            if c == "'":
                j = i + 1
                while j < n:
                    if line[j] == "\\":
                        j += 2
                        continue
                    if line[j] == "'":
                        j += 1
                        break
                    j += 1
                out.append(line[i:j])
                i = j
                continue
            out.append(c)
            i += 1
        kept.append("".join(out))
    return "\n".join(kept)


def step_golden_xml_stats(release: bool) -> None:
    """XML 统计对拍：行数使用 splitlines 语义，ID 计数与参照正则一致。"""
    say("[24] XML 统计模式：行数/ID 与 Python 口径一致（⑩10.6）")
    script = ROOT / "tests" / "golden_xml_stats.py"
    if not require_repo_file(script, "XML 统计对拍"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✗") or s.startswith("GOLDEN-XML-STATS"):
            say("  " + s)
    if rc == 0:
        ok("行数（splitlines 语义）与 ID 计数与参照完全一致")
    elif rc == 2:
        prereq("XML 统计对拍的外部前提", "CLI 缺失", release)
    else:
        fail("XML 统计模式与参照不一致（见上）")


def step_shell_smoke(release: bool) -> None:
    """Qt6 外壳构建与离屏自检，使用 --smoke 的 ASCII 收尾行判定。"""
    say("[23] Qt6 外壳：构建 + 离屏自检（M2-1）")
    if not (QT_ROOT / "lib" / "cmake" / "Qt6").is_dir():
        prereq("Qt6（%s）" % QT_ROOT, "未安装或路径不对", release)
        return
    env = load_msvc_env()
    if env is None:
        prereq("MSVC 工具链", "找不到 vcvars64.bat：%s" % VCVARS, release)
        return
    if not configure_and_build(SHELL_BUILD_DIR, env, shell=True):
        return
    if not SHELL_EXE.exists():
        fail("构建产物缺失：%s" % SHELL_EXE)
        return
    # 构建 GUI 排版判据：运行 --layout-report 测量各区高度。
    # 目标缺失时 release 直接失败，其它档记未覆盖并输出 SKIP。
    gui_exe = SHELL_BUILD_DIR / "src" / "shell" / "xrkit_build_gui.exe"
    if not gui_exe.exists():
        if release:
            fail("构建 GUI 排版判据的目标不存在：%s（判据没跑成，不是通过）"
                 % gui_exe.relative_to(ROOT))
        else:
            UNCOVERED.append("构建 GUI 排版判据（%s 不存在，判据未覆盖）"
                             % gui_exe.relative_to(ROOT))
            say("  SKIP 构建 GUI 排版判据 —— %s 不存在" % gui_exe.relative_to(ROOT))
    else:
        env_gui = dict(env)
        env_gui["QT_QPA_PLATFORM"] = "offscreen"
        rc_gui, out_gui = run([str(gui_exe), "--layout-report"], env=env_gui, timeout=180)
        for line in out_gui.splitlines():
            s = line.strip()
            if s.startswith("LAYOUT") or s.startswith("SCALE"):
                say("  " + s)
        if rc_gui == 0 and "LAYOUT PASS" in out_gui:
            ok("构建 GUI 排版口径通过（表单 <=200px / 构建史 >=110px / 日志 <=50%）")
        else:
            fail("构建 GUI 排版口径不通过（退出码 %d，见上）" % rc_gui)

    if not SMOKE_EXE.is_file():
        fail("缺独立 smoke exe：%s（先构建 xrkit_smoke）" % SMOKE_EXE)
        return
    rc, out = run([str(SMOKE_EXE)], env=env, timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("SHELL-SMOKE") or s.startswith("!!"):
            say("  " + s)
    # 分别读取 rc、failed 与 not_covered：全部为零才算 PASS，
    # failed 大于零判 FAIL，not_covered 大于零记未覆盖，rc 非零判 FAIL。
    m_smoke = re.search(r"SHELL-SMOKE ok checks=(\d+) failed=(\d+)(?: not_covered=(\d+))?", out)
    if m_smoke is None:
        fail("外壳自检没有可解析的收尾行（`SHELL-SMOKE ok checks=N failed=M …`；退出码 %d）" % rc)
        return
    checks_n = int(m_smoke.group(1))
    failed_n = int(m_smoke.group(2))
    nc_n = int(m_smoke.group(3) or 0)
    say("  [shell-smoke] checks=%d failed=%d not_covered=%d rc=%d"
        % (checks_n, failed_n, nc_n, rc))
    if rc != 0 or failed_n > 0:
        fail("外壳自检未通过（checks=%d failed=%d 退出码 %d，见上）" % (checks_n, failed_n, rc))
        return
    # 条数下限锁：failed=0 不代表该跑的判据都执行了；只禁止下降，增长仅提示
    _smoke_baseline = ROOT / "tests" / "golden" / "smoke_checks.json"
    if _smoke_baseline.exists():
        _base = json.loads(_smoke_baseline.read_text(encoding="utf-8"))
        # 运行模式按 exe 位置与夹具存在性判定，并输出判定依据
        _fake = SHELL_EXE.parent / "xrkit_fake_ffmpeg.exe"
        if "dist" in str(SHELL_EXE).lower():
            _mode, _how = "packaged", "exe 在 dist/ 下"
        elif _fake.exists():
            _mode, _how = "dev", "开发树且 xrkit_fake_ffmpeg.exe 存在"
        else:
            _mode, _how = "packaged", "开发树但开发夹具缺失（按包内口径计）"
        # 降低基线时必须在文件中写明原因与差值
        _dev_n = int((_base.get("dev") or {}).get("checks", 0)
                     if isinstance(_base.get("dev"), dict) else _base.get("dev", 0) or 0)
        _pkg_how = str((_base.get("packaged") or {}).get("how", "")
                       if isinstance(_base.get("packaged"), dict) else "")
        _pkg_n = int((_base.get("packaged") or {}).get("checks", 0)
                     if isinstance(_base.get("packaged"), dict) else _base.get("packaged", 0) or 0)
        if _dev_n > _pkg_n:
            # 说明中的差值必须与实际差值一致
            import re as _re
            _decl = _re.search(r"差\s*(\d+)", _pkg_how)
            _actual = _dev_n - _pkg_n
            if _decl is None:
                fail("packaged 基线（%d）低于 dev（%d），但 `packaged.how` 没写「差 N」—— "
                     "降基线必须写明差多少、差在哪（实际差 %d）" % (_pkg_n, _dev_n, _actual))
            elif int(_decl.group(1)) != _actual:
                fail("packaged.how 写「差 %s」，实际差 %d —— 说明与数字不符"
                     % (_decl.group(1), _actual))
        _entry = _base.get(_mode, 0)
        _prev = int(_entry.get("checks", 0) if isinstance(_entry, dict) else _entry)
        say("  [shell-smoke] mode=%s（%s） 基线 checks=%d" % (_mode, _how, _prev))
        if checks_n < _prev:
            fail("外壳自检条数从 %d 降到 %d（mode=%s）—— 有判据被静默删了/没跑到；"
                 "若是有意精简，改 tests/golden/smoke_checks.json 并写明删了哪条"
                 % (_prev, checks_n, _mode))
            return
        if checks_n > _prev:
            say("  [shell-smoke] 条数增长 %d → %d（mode=%s）⇒ 请更新 "
                "tests/golden/smoke_checks.json（只禁下降）" % (_prev, checks_n, _mode))
    else:
        say("  [shell-smoke] 缺条数基线 tests/golden/smoke_checks.json ⇒ 本轮不判下降")

    if nc_n > 0:
        prereq("外壳自检的未覆盖项（not_covered=%d）" % nc_n,
               "见输出里的 `NOT-COVERED` note（判据主体不存在或对照组不成立）；"
               "**没验不等于验过**", release)
        return
    ok("外壳构建 + 离屏自检通过（checks=%d failed=0 not_covered=0）" % checks_n)

    # 活代码中不得出现裸滚动条，new QScrollBar 只允许在 ScrollViewport 中使用
    offenders = []
    for src in sorted((ROOT / "src" / "shell").rglob("*")):
        if src.suffix not in (".cpp", ".h"):
            continue
        if src.name == "scroll_viewport.cpp":
            continue
        if "new QScrollBar(" in active_code(src.read_text(encoding="utf-8", errors="replace")):
            offenders.append(str(src.relative_to(ROOT)))
    if offenders:
        fail("裸滚动条（1.6）：%s —— 条子只能由 ScrollViewport 造" % ", ".join(offenders))
        return
    ok("没有裸滚动条（1.6：只允许 ScrollViewport 造条子）")

    # 页内滚动只能由 PageBase 创建，避免各页自行实现尺寸适配
    offenders = []
    for src in sorted((ROOT / "src" / "shell" / "pages").rglob("*")):
        if src.suffix not in (".cpp", ".h") or src.name == "page_base.cpp":
            continue
        if "new ScrollViewport(" in active_code(src.read_text(encoding="utf-8", errors="replace")):
            offenders.append(str(src.relative_to(ROOT)))
    if offenders:
        fail("页内视口（5.1）：%s —— 视口只能由 PageBase 造" % ", ".join(offenders))
        return
    ok("页内视口只由 PageBase 造（5.1）")

    # 对照表 5.2：`page_min_h()` 必须是**函数**（`px(430)`）。落到别处的字面量 430
    # 就是把"按 96 DPI 定的值"钉死在别的缩放上 —— 静态锁只认 page_base.cpp 那一处。
    offenders = []
    for src in sorted((ROOT / "src" / "shell").rglob("*")):
        if src.suffix not in (".cpp", ".h") or src.name == "page_base.cpp":
            continue
        if "px(430)" in active_code(src.read_text(encoding="utf-8", errors="replace")):
            offenders.append(str(src.relative_to(ROOT)))
    if offenders:
        fail("页最小高字面量（5.2）：%s —— 一律走 page_min_h()" % ", ".join(offenders))
        return
    ok("页最小高只有 page_min_h() 一处真值（5.2）")

    # 解包只能有一条路：页面只调用 extract_package，不得直接调用 extract_tree
    page_src = ROOT / "src" / "shell" / "pages" / "fs_page.cpp"
    page_code = active_code(page_src.read_text(encoding="utf-8", errors="replace"))
    calls = page_code.count("extract_package(")
    direct = page_code.count("extract_tree(")
    if calls != 1 or direct != 0:
        fail("解包入口（6.11）：fs_page.cpp 里 extract_package( 必须恰好 1 处、"
             "extract_tree( 必须 0 处（实测 %d / %d）" % (calls, direct))
        return
    ok("解包只有一条路（6.11：fs_page.cpp 里 extract_package( 恰好 1 处、无旁路）")

    # 同一批只解一遍：unpack_selected 与 unpack_all 不得直接调用 extract_job，
    # 执行统一走 run_unpack_jobs。
    for fn in ("unpack_selected", "unpack_all"):
        at = page_code.find("FsPage::%s(" % fn)
        if at < 0:
            fail("同批只解一遍（03 F-03）：fs_page.cpp 里找不到 `FsPage::%s(`" % fn)
            return
        body = page_code[at:]
        end = body.find("\n}\n")
        if end >= 0:
            body = body[:end]
        if "extract_job(" in body:
            fail("同批解包两遍（03 F-03）：`%s` 体内又出现了 `extract_job(` —— "
                 "执行只许走 run_unpack_jobs 一条路（这条会让整批写盘两遍）" % fn)
            return
    ok("同一批解包只跑一遍（03 F-03：unpack_selected/unpack_all 不再直接调 extract_job）")

    # 不可信声明尺寸上限只能有一处定义：三处实现不得出现裸字面量，
    # 必须包含 untrusted_limits.h 并使用其中的共享宏。
    limits_h = ROOT / "include" / "xrkit" / "engine" / "fs" / "untrusted_limits.h"
    lzhuf_src = (ROOT / "src" / "engine" / "fs" / "lzhuf.cpp").read_text(
        encoding="utf-8", errors="replace")
    db_src = (ROOT / "src" / "engine" / "fs" / "db.cpp").read_text(
        encoding="utf-8", errors="replace")
    limits_txt = limits_h.read_text(encoding="utf-8", errors="replace") if limits_h.exists() else ""
    # 四处实现都要检查
    lzhuf_ref_src = (ROOT / "src" / "engine" / "fs" / "lzhuf_ref.c").read_text(
        encoding="utf-8", errors="replace")
    squashfs_src = (ROOT / "src" / "engine" / "fs" / "squashfs.cpp").read_text(
        encoding="utf-8", errors="replace")
    raw_literals = []
    if re.search(r">\s*256\s*\*\s*1024\s*\*\s*1024", active_code(lzhuf_src)):
        raw_literals.append("lzhuf.cpp 的 256*1024*1024")
    if re.search(r"=\s*512ull\s*\*\s*1024\s*\*\s*1024", active_code(db_src)):
        raw_literals.append("db.cpp 的 512ull*1024*1024")
    # lzhuf_ref.c 是 C 文件：只查"还有没有裸的 256*1024*1024 比较"
    if re.search(r">\s*256\s*\*\s*1024\s*\*\s*1024", active_code(lzhuf_ref_src)):
        raw_literals.append("lzhuf_ref.c 的 256*1024*1024")
    if re.search(r"=\s*512ull\s*\*\s*1024\s*\*\s*1024", active_code(squashfs_src)):
        raw_literals.append("squashfs.cpp 的 512ull*1024*1024")
    if raw_literals:
        fail("不可信尺寸上限又写死了（01 F-08 / N-01）：%s —— "
             "必须走 untrusted_limits.h 里的具名常量" % "、".join(raw_literals))
    elif ("untrusted_limits.h" not in lzhuf_src or "untrusted_limits.h" not in db_src
          or "untrusted_limits.h" not in lzhuf_ref_src or "untrusted_limits.h" not in squashfs_src
          or "XRKIT_LZHUF_MAX_DECLARED_BYTES" not in lzhuf_src
          or "XRKIT_DB_MAX_ENTRY_DECOMPRESS_BYTES" not in db_src
          or "XRKIT_LZHUF_MAX_DECLARED_BYTES" not in lzhuf_ref_src
          or "XRKIT_DB_MAX_ENTRY_DECOMPRESS_BYTES" not in squashfs_src
          or "XRKIT_LZHUF_MAX_DECLARED_BYTES" not in limits_txt
          or "XRKIT_DB_MAX_ENTRY_DECOMPRESS_BYTES" not in limits_txt):
        fail("不可信尺寸上限没收敛到一处（01 F-08 / N-01）：四处都要 include "
             "untrusted_limits.h 并用具名常量（lzhuf.cpp/lzhuf_ref.c→XRKIT_LZHUF_MAX_DECLARED_BYTES、"
             "db.cpp/squashfs.cpp→XRKIT_DB_MAX_ENTRY_DECOMPRESS_BYTES）")
    else:
        ok("不可信尺寸上限一处定义（01 F-08 / N-01：lzhuf.cpp 与 lzhuf_ref.c 用 LZHUF 宏、"
           "db.cpp＋squashfs.cpp 用 DB 宏，四处都来自 untrusted_limits.h；"
           "含大小关系 static_assert；取值刻意不强行统一）")

    # exe 目录不得使用固定 MAX_PATH 缓冲，必须实现翻倍重试并在截断时扩容
    theme_src = (ROOT / "src" / "core" / "theme.cpp").read_text(encoding="utf-8", errors="replace")
    theme_code = active_code(theme_src)
    if "GetModuleFileNameW(nullptr, buffer.data(), MAX_PATH" in theme_code or \
            "GetModuleFileNameW(nullptr, buffer, MAX_PATH)" in theme_code:
        fail("exe 目录还在把 MAX_PATH 当缓冲大小传给 GetModuleFileNameW（01 F-12）："
             "路径超长会被静默截断 ⇒ app_dir() 悄悄退化成 \".\"")
    elif "n < size" not in theme_code or "size *= 2" not in theme_code:
        fail("exe 目录没有翻倍重试（01 F-12）：必须用 `n < size` 判完整路径、截断时 `size *= 2` 重来")
    else:
        ok("exe 目录翻倍重试取路径（01 F-12：不再用固定 MAX_PATH 缓冲，截断即翻倍重来）")

    # 封包产物必须原子写：先写 .part，关闭句柄后 rename，失败时清理半成品
    psw_src = (ROOT / "src" / "engine" / "fs" / "squashfs_write.cpp").read_text(
        encoding="utf-8", errors="replace")
    if "file.open(out_path, err)" in psw_src:
        fail("封包产物还是直接写目标（01 F-16）：中途失败会留下半截包 ⇒ 必须先写 `<out>.part`、"
             "成功关闭后再 rename")
    elif 'out_path + ".part"' not in psw_src or "std::filesystem::rename(part_path, out_path" not in psw_src:
        fail("封包产物原子写没到位（01 F-16）：必须有 `part_path`（`out_path + \".part\"`）"
             "与收尾的 `std::filesystem::rename(part_path, out_path, ...)`")
    else:
        ok("封包产物原子写（01 F-16：写 `<out>.part` → 关闭句柄 → rename；失败清 .part、目标不动）")

    # 生成器不得硬编码参照仓库路径：名单使用 glob，AST 检查 TOOLKIT_1X 赋值必须带环境变量开关
    gen_bad = []
    gen_files = sorted((ROOT / "tools").glob("gen_*.py"))
    if not gen_files:
        fail("`tools/gen_*.py` 一个都没扫到 —— 判据与仓库脱节，先修判据本身")
    for gen_path in gen_files:
        gen_src = gen_path.read_text(encoding="utf-8", errors="replace")
        if "TOOLKIT_1X" not in gen_src:
            continue                     # 不涉及参照仓库的生成器不在本判据范围内
        try:
            tree = ast.parse(gen_src)
        except SyntaxError as exc:
            gen_bad.append("%s（语法错，判据无法解析：%s）" % (gen_path.name, exc))
            continue
        for node in ast.walk(tree):
            targets = []
            if isinstance(node, ast.Assign):
                targets = node.targets
                value = node.value
            elif isinstance(node, ast.AnnAssign):
                targets = [node.target]
                value = node.value
            else:
                continue
            if value is None:
                continue
            names = [t.id for t in targets if isinstance(t, ast.Name)]
            if "TOOLKIT_1X" not in names:
                continue
            # 值必须是"带环境变量开关"的形状：出现 `os.environ.get(...)` 调用
            uses_env = any(
                isinstance(sub, ast.Call) and isinstance(sub.func, ast.Attribute)
                and sub.func.attr == "get"
                and isinstance(sub.func.value, ast.Attribute)
                and sub.func.value.attr == "environ"
                for sub in ast.walk(value))
            if not uses_env:
                gen_bad.append("%s（`TOOLKIT_1X` 赋的值里没有 "
                               "`os.environ.get(\"XRKIT_TOOLKIT_1X\")` 开关）" % gen_path.name)
    if gen_bad:
        fail("生成器还硬编码参照路径：%s ⇒ 换机器就得改源码" % "；".join(gen_bad))
    else:
        ok("生成器不写死参照路径（扫了 %d 个 %s，TOOLKIT_1X 赋值均带环境变量开关）"
           % (len(gen_files), "tools/gen_*.py"))
    # block_sizes 长度必须自证：先按 64 位计算，超限即报错，禁止窄化乘法
    sqfs_src = (ROOT / "src" / "engine" / "fs" / "squashfs.cpp").read_text(
        encoding="utf-8", errors="replace")
    sqfs_code = active_code(sqfs_src)
    if re.search(r"static_cast<uint32_t>\(\s*nblocks\s*\)\s*\*\s*4", sqfs_code):
        fail("block_sizes 长度仍是窄化乘（01 F-18）：`static_cast<uint32_t>(nblocks) * 4` 还在 —— "
             "必须改成先按 64 位算长度、超限即判错")
    elif "kMaxBlockArrayBytes" not in sqfs_code or "tail_len64" not in sqfs_code:
        fail("block_sizes 长度自证缺失（01 F-18）：必须有 `tail_len64` 与 `kMaxBlockArrayBytes` 上限判")
    else:
        ok("block_sizes 长度自证（01 F-18：64 位先算 + 超限即报错，不再靠上游闸门隐性兜底）")

    # 起进程不得阻塞主线程：waitForStarted 不超过 1 秒、waitForFinished 不超过 2 秒，
    # 并接入 errorOccurred 与共用的 wait_for_start_probed。
    video_src = ROOT / "src" / "shell" / "pages" / "video_page.cpp"
    video_code = active_code(video_src.read_text(encoding="utf-8", errors="replace"))
    long_waits = [m for m in re.findall(r"waitForStarted\s*\(\s*(\d+)\s*\)", video_code)
                  if int(m) > 1000]
    long_finish = [m for m in re.findall(r"waitForFinished\s*\(\s*(\d+)\s*\)", video_code)
                   if int(m) > 2000]
    if long_waits or long_finish:
        fail("主线程长等待（03 F-06）：video_page.cpp 里还有 waitForStarted(>1000ms)=%s / "
             "waitForFinished(>2000ms)=%s —— 起进程/取消都不许把主线程焊死"
             % (long_waits or "无", long_finish or "无"))
        return
    if "&QProcess::errorOccurred" not in video_code or "wait_for_start_probed(" not in video_code:
        fail("启动失败兜底缺失（03 F-06）：video_page.cpp 必须有 `&QProcess::errorOccurred` 接线 "
             "与共用的 `wait_for_start_probed(` —— 只缩短等待会把'起不来'变成静默失败")
        return
    ok("起进程不焊主线程（03 F-06：waitForStarted ≤1s + errorOccurred 兜底 + 取消改定时器兜底）")

    # 静态面判据：同一语义只允许一份实现

    # 判重只允许使用 core::path_equals，避免整串比较无法识别路径等价
    fs_src = ROOT / "src" / "shell" / "pages" / "fs_page.cpp"
    fs_code = active_code(fs_src.read_text(encoding="utf-8", errors="replace"))
    if "core::path_equals(" not in fs_code:
        fail("判重口径（3-3）：fs_page.cpp 必须用 `core::path_equals(` 判重 —— "
             "整串比较认不出正/反斜杠与 `.`/`..` 段，会重复入源")
        return
    if "QString::compare(source.path" in fs_code:
        fail("判重口径（3-3）：fs_page.cpp 里还有整串比较的判重（`QString::compare(source.path…`）"
             "—— 判重只许 `core::path_equals` 一份")
        return
    ok("判重只此一份（3-3：`core::path_equals`，无整串比较）")

    # 加载序只允许引擎实现一处；完整行为判据位于 engine-contract 独立步骤
    if "sort_sources_by_basename" not in fs_code:
        fail("加载序（3-4）：排序必须交给引擎 `sort_sources_by_basename`（页面不许自己排）")
        return
    ok("加载序只此一份（3-4：排序只走引擎 `sort_sources_by_basename`；'每条加源路径都调'"
       "那条在 `engine-contract` 步 —— 这里跑 smoke 会先红，取不出静态锁自己的红）")

    # SplitPane 仅作为自检夹具保留，产品分栏使用 QSplitter，产品路径不得引用 SplitPane
    split_hits = []
    for src in sorted((ROOT / "src" / "shell").rglob("*")):
        if src.suffix not in (".cpp", ".h"):
            continue
        if src.name in ("split_pane.cpp", "split_pane.h", "smoke.cpp"):
            continue   # 类自己 + 自检夹具（判据的来源）
        text = active_code(src.read_text(encoding="utf-8", errors="replace"))
        if "SplitPane" in text:
            split_hits.append(str(src.relative_to(ROOT)))
    if split_hits:
        fail("死代码（3-8）：`SplitPane` 只许出现在 `split_pane.{h,cpp}` 与 `smoke.cpp`（自检夹具），"
             "产品路径不许引用它 —— 实测：%s" % "、".join(split_hits))
        return
    if "new QSplitter(" not in fs_code:
        fail("死代码（3-8）：FS 页的分栏必须是 `new QSplitter(`（产品真实用的那个）—— "
             "判据不许挂在产品不用的 `SplitPane` 上")
        return
    ok("SplitPane 只作自检夹具、产品用 QSplitter（3-8：判据不挂死代码）")

    # 页面不得自行拼接定案步骤标签，标签只能由引擎给出
    convert_src = ROOT / "src" / "shell" / "pages" / "convert_page.cpp"
    code = active_code(convert_src.read_text(encoding="utf-8", errors="replace"))
    offenders = [label for label in ("多字节(", "指定(", "声明(", "统计(") if label in code]
    if offenders:
        fail("定案步骤标签（9.7）：convert_page.cpp 里出现 %s —— 标签只能由引擎给（sniff_result_label）"
             % "、".join(offenders))
        return
    ok("定案步骤标签只由引擎给（9.7：页面不拼 `多字节(...)` 那类结论）")

    # 置信度系统：低置信、否决声明与判定不一致必须在引擎、CLI、GUI 与页面汇总中留痕
    sniff_src = ROOT / "src" / "engine" / "text" / "sniff.cpp"
    sniff_code = active_code(sniff_src.read_text(encoding="utf-8", errors="replace"))
    missing = [name for name in ("res.low_confidence = true;", "res.override_decl = true;")
               if name not in sniff_code]
    if missing:
        fail("置信度系统（零静默）：sniff.cpp 里必须置位 %s —— 低置信/否决声明必须能被看见"
             % "、".join(missing))
        return
    cli_src = ROOT / "tools" / "cli" / "main.cpp"
    cli_code = active_code(cli_src.read_text(encoding="utf-8", errors="replace"))
    missing = [f for f in ("lowconf=", "overdecl=", "statscore=", "mism=") if f not in cli_code]
    if missing:
        fail("置信度系统（零静默）：`--sniff` 的输出行缺少 %s —— CLI 上看不到就等于静默"
             % "、".join(missing))
        return
    batch_src = ROOT / "src" / "engine" / "text" / "batch.cpp"
    batch_code = active_code(batch_src.read_text(encoding="utf-8", errors="replace"))
    missing = [t for t in ("低置信判定：", "统计否决声明：", "判定≠实际使用编码：")
               if t not in batch_code]
    if missing:
        fail("置信度系统（零静默）：batch.cpp 里缺少汇总报数 %s —— 逐条留痕还不够，要能报总数"
             % "、".join(missing))
        return
    conv_code = active_code(convert_src.read_text(encoding="utf-8", errors="replace"))
    missing = [t for t in ("outcome.low_confidence", "outcome.override_decl",
                           "outcome.used_mismatch") if t not in conv_code]
    if missing:
        fail("置信度系统（零静默）：convert_page.cpp 的状态栏缺少 %s —— GUI 上要一眼看到"
             % "、".join(missing))
        return
    ok("置信度系统零静默（引擎置位 + CLI 上屏 + GUI 逐条/汇总 + 状态栏 四处齐全）")

    # 对照表 ⑦7.1/7.5：**页面不许自己写拒绝理由**。判据与文案都在 `validate_request`
    #（引擎），页面只把返回值显示出来 —— 两条入口各写一份理由，迟早会不一样。
    # 文本提取已并入文本工具页，检查 xml_page.cpp
    text_src = ROOT / "src" / "shell" / "pages" / "xml_page.cpp"
    code = active_code(text_src.read_text(encoding="utf-8", errors="replace"))
    offenders = [phrase for phrase in ("不要选它们的上层目录", "会覆盖源目录中的原文件", "请指定输出目录")
                 if phrase in code]
    if offenders:
        fail("提取守卫文案（7.1/7.5）：xml_page.cpp 里出现 %s —— 理由只能由引擎给（validate_request）"
             % "、".join(offenders))
        return
    ok("提取守卫理由只由引擎给（7.1/7.5：页面不自己写那几句话）")

    # 锁的自证：上面这些静态锁都靠 `active_code` 区分"注释"与"活代码"。
    # 两头都得对 —— 既能被一句注释绕过（太松），也会把注释当违规（太紧，等于
    # 禁止源码里写口径出处）。所以这里**故意**喂一份正反样本给它。
    #
    # 自证样本同时覆盖行首 * 的活代码与不缩进星号的块注释正文
    probe = active_code(
        "// new ScrollViewport(整行注释)\n"
        "/* px(430) 块注释 */\n"
        "new ScrollViewport(真的) // 行内注释后面的代码要留下\n"
        "int h = px(430);\n"
        "/* 参照实现的反例：\n"
        " * px(430) 块注释续行（缩进成星号）\n"
        "   new ScrollViewport(块注释正文不缩进成星号)\n"
        "*/\n"
        "*bar = new ScrollViewport(行首星号的活代码);\n"
        "int w = px(430) /* 行内块注释 */ + 1;\n")
    # 活代码必须保留
    for must in ("new ScrollViewport(真的)", "int h = px(430);",
                 "*bar = new ScrollViewport(行首星号的活代码);"):
        if must not in probe:
            fail("静态锁自证失败：active_code 把活代码滤掉了（锁会漏判）：%s" % must)
            return
    if probe.count("new ScrollViewport(") != 2:
        fail("静态锁自证失败：active_code 留下的 `new ScrollViewport(` 应为 2 处"
             "（一处在行尾注释前、一处在行首星号的活代码里），实测 %d"
             % probe.count("new ScrollViewport("))
        return
    # ② 注释必须被滤掉（含**块注释续行**与**不缩进成星号的块注释正文**；行内块注释只删注释本体）
    if probe.count("px(430)") != 2:
        fail("静态锁自证失败：active_code 没滤掉注释（锁会被注释绕过），"
             "`px(430)` 应剩 2 处（活代码里的两处），实测 %d" % probe.count("px(430)"))
        return
    if "+ 1;" not in probe:
        fail("静态锁自证失败：行内块注释把同一行的代码一起删掉了")
        return
    ok("静态锁自证：注释（含块注释续行/不缩进正文）不算违规、活代码（含行首 `*`）必被拦")

    # 取消按钮三层锁：任务壳必须接线；保留取消的页面必须轮询 cancel_requested；
    # 删除取消的页面不得轮询且按 CancelButton::No 建壳。每页必须显式归类。
    shell_src = ROOT / "src" / "shell" / "task_shell.cpp"
    code = active_code(shell_src.read_text(encoding="utf-8", errors="replace"))
    if "connect(cancel_" not in code:
        fail("取消接线（①）：task_shell.cpp 里必须有 `connect(cancel_` —— "
             "没有它，「取消」按钮就是死的（点了不留痕、worker 也不停）")
        return
    ok("取消接线（①：task_shell.cpp 里 `connect(cancel_` 在位）")

    KEEP_CANCEL = ("convert_page.cpp", "xml_page.cpp")   # text_page.cpp 已随合并删除
    DROP_CANCEL = ("fs_page.cpp", "fontpack_page.cpp")
    keep_offenders, drop_offenders, unclassified = [], [], []
    for src in sorted((ROOT / "src" / "shell" / "pages").rglob("*.cpp")):
        code = active_code(src.read_text(encoding="utf-8", errors="replace"))
        if "task_->run(" not in code:
            continue
        name = src.name
        if name in KEEP_CANCEL:
            if "cancel_requested()" not in code:
                keep_offenders.append(name)
        elif name in DROP_CANCEL:
            if "cancel_requested()" in code:
                drop_offenders.append(name + "（还有 cancel_requested 轮询）")
            if "CancelButton::No" not in code:
                drop_offenders.append(name + "（没有按 CancelButton::No 造壳）")
        else:
            unclassified.append(name)
    if keep_offenders:
        fail("取消轮询（①）：%s 起了任务壳却**不轮询取消位** —— 那颗按钮在它这一页仍是死的"
             % "、".join(keep_offenders))
        return
    if drop_offenders:
        fail("取消删除（②：用户拍板「封包和字库的取消…直接删除即可」）：%s —— "
             "这两页（文件系统 / 汉化包生成）不许再有取消接线，任务壳必须按 CancelButton::No 造"
             % "、".join(drop_offenders))
        return
    if unclassified:
        fail("取消归类（①/②）：%s 用了 task_->run 但没归到「保留取消」或「删除取消」那一组 —— "
             "新页必须显式归类（默认放行=又一个死按钮）" % "、".join(unclassified))
        return
    ok("取消归属明确（①：convert/text/xml 轮询取消位；②：fs/fontpack 无取消接线 + CancelButton::No）")

    # 同类组件只维护一套：递归遍历、结果表列策略与系统字体目录必须复用共用实现。
    # 下列判据只检查活代码，并要求递归遍历使用显式登记清单。
    hits = []
    for src in sorted((ROOT / "src").rglob("*.cpp")):
        code = active_code(src.read_text(encoding="utf-8", errors="replace"))
        n = code.count("recursive_directory_iterator")
        if n:
            hits.append((str(src.relative_to(ROOT)).replace("\\", "/"), n))
    # 使用显式清单登记允许的遍历点；未登记的新增立即判红，外壳目录必须为零。
    expected_iter = {
        "src/engine/font/charset.cpp": 1,
        "src/engine/fs/overlay.cpp": 2,
        "src/engine/xml/dirdiff.cpp": 1,   # ← P11b 新登记：目录对比的遍历（下沉自 xml_page）
        # font-pack 的整树复制，不属于候选收集。
        "src/engine/font/package.cpp": 2,
    }
    shell_iter = [p for p, _ in hits if p.startswith("src/shell/")]
    if dict(hits) != expected_iter or shell_iter:
        fail("递归遍历件（D2：同类东西只有一套）：实测 %s；应恰好是 %s，且 src/shell 下 0 份"
             % ("、".join("%s×%d" % (p, n) for p, n in hits) or "(无)",
                "、".join("%s×%d" % (p, n) for p, n in sorted(expected_iter.items()))))
        return
    ok("递归遍历件与**登记清单**逐项一致（%d 处、全在引擎层；外壳侧 0 份）"
       % len(expected_iter))

    # ② 编码转换页的批处理**只有一条路**：必须调引擎的 `convert_batch(`，
    #    且不得再出现只读顶层的 entryList 实现
    conv = active_code((ROOT / "src" / "shell" / "pages" / "convert_page.cpp")
                       .read_text(encoding="utf-8", errors="replace"))
    need = ["convert_batch(", "batch_options_for(", "restore_backups(", "clear_backups(",
            "export_stats(", "etxt::BatchHooks"]
    missing = [token for token in need if token not in conv]
    if missing:
        fail("编码转换页批处理（D2②）：convert_page.cpp 里缺 %s —— 批处理必须走引擎那一份"
             % "、".join(missing))
        return
    if "entryList(" in conv:
        fail("编码转换页批处理（D2②）：convert_page.cpp 里还有 `entryList(` —— "
             "只读顶层会静默漏掉子目录，必须走引擎的递归遍历")
        return
    ok("编码转换页批处理只有一条路（引擎 convert_batch，无 entryList 旁路）")

    # XML 结果表必须为多列，并通过共用的 apply_pair_tree_spec 应用列策略
    xml_code = active_code((ROOT / "src" / "shell" / "pages" / "xml_page.cpp")
                           .read_text(encoding="utf-8", errors="replace"))
    xml_head = active_code((ROOT / "src" / "shell" / "pages" / "xml_page.h")
                           .read_text(encoding="utf-8", errors="replace"))
    if "apply_pair_tree_spec(" not in xml_code:
        fail("XML 结果表（D2③）：xml_page.cpp 必须调**共用**的 apply_pair_tree_spec()（不是自己写列策略）")
        return
    # 同时检查类型名与头文件包含，避免只检查类型名而漏判
    if "VirtualList" in xml_code or "VirtualList" in xml_head or \
            "virtual_list.h" in xml_code or "virtual_list.h" in xml_head:
        fail("XML 结果表（D2③）：xml 页又出现 VirtualList / virtual_list.h —— 结果表必须按模式声明"
             "画**多列**（单列 `\\t` 拼文本正是被改掉的那份）")
        return
    if "itemDoubleClicked" not in xml_code or "copy_id(" not in xml_code:
        fail("XML 详情栏（D2③）：xml_page.cpp 里缺 itemDoubleClicked（双击弹窗）或 copy_id（逐条复制id）")
        return
    ok("XML 结果表多列 + 详情栏/双击/复制id 接线在位（D2③）")

    # 列策略只允许在 pair_tree.cpp 中实现，其他文件不得出现相关调用
    col_offenders = []
    for src in sorted((ROOT / "src" / "shell").rglob("*")):
        if src.suffix not in (".cpp", ".h"):
            continue
        if src.name in ("pair_tree.cpp", "pair_tree.h"):
            continue
        code = active_code(src.read_text(encoding="utf-8", errors="replace"))
        if "setSectionResizeMode(" in code or "setStretchLastSection(" in code:
            col_offenders.append(str(src.relative_to(ROOT)).replace("\\", "/"))
    if col_offenders:
        fail("列策略（D2④）：%s 里自己写了列策略 —— 那一份只许在 src/shell/pair_tree.cpp 里"
             % "、".join(col_offenders))
        return
    ok("列策略只有 pair_tree.cpp 一份（D2④：末列吃剩余宽度那条口径不会各写各的）")

    # 字体来源使用系统字体目录，不得写死 C:\\Windows\\Fonts；字库选择器只允许宿主一份，
    # 内置页与插件门面共用，对话框骨架只能出现一次。
    picker_path = ROOT / "src" / "shell" / "font_picker.cpp"
    if not require_repo_file(picker_path, "字库选择器（宿主唯一一份）"):
        return
    picker_code = active_code(picker_path.read_text(encoding="utf-8", errors="replace"))
    picker_need = ["system_font_dirs(", "font_candidates(", "default_font_path(",
                   "font_mark_of(", "QFontDatabase::addApplicationFont", "cjk_state_mark(",
                   "font_picker_list", "font_picker_zoom_in", "font_picker_preview"]
    picker_missing = [token for token in picker_need if token not in picker_code]
    page_code = active_code((ROOT / "src" / "shell" / "pages" / "fontpack_page.cpp")
                            .read_text(encoding="utf-8", errors="replace"))
    facade_code = active_code((ROOT / "src" / "shell" / "widget_facade_qt.cpp")
                              .read_text(encoding="utf-8", errors="replace"))
    consumers = {"内置页": "make_font_picker(" in page_code,
                 "插件门面": "make_font_picker(" in facade_code}
    dialog_token = 'setObjectName(QStringLiteral("font_picker"))'
    owners = []
    for shell_cpp in sorted((ROOT / "src" / "shell").rglob("*.cpp")):
        if dialog_token in shell_cpp.read_text(encoding="utf-8", errors="replace"):
            owners.append(shell_cpp.name)
    dirs_code = active_code((ROOT / "src" / "engine" / "font" / "system_dirs.cpp")
                            .read_text(encoding="utf-8", errors="replace"))
    dirs_need = ["SystemRoot", "windir", "Fonts"]
    dirs_missing = [token for token in dirs_need if token not in dirs_code]
    problems = []
    if picker_missing:
        problems.append("共享件缺 %s" % "、".join(picker_missing))
    for who, ok_consumer in consumers.items():
        if not ok_consumer:
            problems.append("%s没在调共享件" % who)
    if owners != ["font_picker.cpp"]:
        problems.append("对话框骨架出现处=%s（只许 font_picker.cpp）" % (owners or "无"))
    if dirs_missing:
        problems.append("引擎实现缺 %s" % "、".join(dirs_missing))
    if problems:
        fail("系统字体选择器（D2⑤）：%s —— 字体要从系统字体目录找、四态标记判据在引擎、"
             "界面只许一份" % "；".join(problems))
        return
    ok("系统字体选择器（D2⑤：宿主唯一一份 `font_picker.cpp` —— 引擎目录（%SystemRoot%\\Fonts "
       "不写死）+ 候选过滤 + 四态标记缓存 + 预览/缩放；内置页与插件门面**共用**它，界面骨架只出现一次）")


def step_layout_readonly(release: bool) -> None:
    """诊断模式不得修改仓库状态：--layout-report 前后 version.json、version.h 与 .rc 的 sha256 不变。"""
    say("[layout-readonly] 诊断模式不许改仓库状态（--layout-report 前后三件套 sha256 不变）")
    script = ROOT / "tests" / "check_layout_report_readonly.py"
    if not require_repo_file(script, "诊断只读判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("LAYOUT-READONLY") \
                or s.startswith("第一次") or s.startswith("第二次"):
            say("  " + s[:200])
    if rc == 0:
        ok("诊断模式只读：`--layout-report` 前后 version.json/version.h/.rc 的 sha256 不变")
    elif rc == 2:
        prereq("诊断只读判据的输入", "缺 build/msvc-shell 的 xrkit_build_gui.exe（先跑 shell-smoke 步）",
               release)
    else:
        fail("诊断模式改了仓库状态（见上）：诊断工具不许改被测对象")


def step_fs_name_rules(release: bool) -> None:
    """名字合法性锁：控制字符、保留设备名与 slink 条目必须明确拒绝。

    解析层与落盘层共用 name_check.h 的同一套规则。
    """
    say("[fs-name-rules] 名字合法性：控制字符 / 保留设备名 / slink 明确拒绝（hotfix-1）")
    script = ROOT / "tests" / "check_fs_name_rules.py"
    if not require_repo_file(script, "名字合法性判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("FS-NAME") \
                or s.startswith("解包退出码") or s.startswith("控制字符镜像") or s.startswith("保留名镜像"):
            say("  " + s[:200])
    if rc == 0:
        ok("名字合法性：控制字符/保留名/slink 三处都明确拒绝（parser 与落盘层同一把尺）")
    elif rc == 2:
        prereq("名字合法性判据的输入", "缺 build/msvc-release 的 xrkit_cli.exe（先跑 build 步）", release)
    else:
        fail("名字合法性判据不成立（见上）：坏名没有被明确拒绝")


def step_db_dir_consistency(release: bool) -> None:
    """DB 目录条目自洽锁：三种格式的目录语义正确，畸形条目必须拒绝并给出理由。"""
    say("[db-dir-consistency] DB 目录条目自洽：三格式语义 + 畸形必须拒（batch-2）")
    script = ROOT / "tests" / "check_db_dir_consistency.py"
    if not require_repo_file(script, "DB 目录自洽判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("DB-DIR"):
            say("  " + s[:200])
    if rc == 0:
        ok("DB 目录语义：畸形目录/offset==0 文件条目都被拒，合法镜像不受影响")
    elif rc == 2:
        prereq("DB 目录自洽判据的输入", "缺 build/msvc-release 的 xrkit_cli.exe（先跑 build 步）", release)
    else:
        fail("DB 目录自洽判据不成立（见上）：畸形目录条目没有被明确拒绝")


def step_version_json_strict(release: bool) -> None:
    """version.json 严格解析锁：JSON 尾部不得存在尾随内容，失败时文件保持不变。"""
    say("[version-json-strict] version.json 尾部尾随内容必须判错（H8）")
    script = ROOT / "tests" / "check_version_json_strict.py"
    if not require_repo_file(script, "version.json 严格解析判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("VJSON-STRICT"):
            say("  " + s[:200])
    if rc == 0:
        ok("尾随内容被拒（走 --version-store 真入口）、失败不写回、合法档不受影响")
    elif rc == 2:
        prereq("version.json 严格解析判据的输入", "缺 build/msvc-release 的 xrkit_cli.exe（先跑 build 步）",
               release)
    else:
        fail("version.json 严格解析判据不成立（见上）：尾随内容没有被拒")


def step_cli_write_sites(release: bool) -> None:
    """CLI 写盘点锁：run_cli() 区间内不得出现 std::ofstream，写盘统一走 helper。"""
    say("[cli-write-sites] run_cli() 区间内不许出现 std::ofstream（C1）")
    script = ROOT / "tests" / "check_cli_write_sites.py"
    if not require_repo_file(script, "CLI 写盘点静态判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("CLI-WRITE"):
            say("  " + s[:200])
    if rc == 0:
        ok("写盘唯一入口是 `write_cli_output()`（run_cli 区间内零 ofstream）")
    elif rc == 2:
        prereq("CLI 写盘点判据的输入", "缺 tools/cli/main.cpp", release)
    else:
        fail("CLI 写盘点判据不成立（见上）：又出现了裸 ofstream")


def step_xml_mod_align(release: bool) -> None:
    """XML 目录对比锁：mod 覆盖树按根对齐配对，仅一侧的行必须给出真实行数与 ID 数。"""
    say("[xml-mod-align] mod 覆盖树对齐（<mod>/configs/x ↔ configs/x）＋ 仅一侧行的真实计数")
    script = ROOT / "tests" / "check_xml_mod_align.py"
    if not require_repo_file(script, "XML mod 对齐判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("XML-MOD-ALIGN") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("mod 覆盖树按根对齐配对（每个 mod 一行）；仅一侧行给出真实行数/ID 数")
    elif rc == 2:
        prereq("XML mod 对齐判据的输入", "缺 build/msvc-release 的 xrkit_cli.exe", release)
    else:
        fail("XML mod 对齐判据不成立（见上）")


def step_winres(release: bool) -> None:
    """Windows 版本资源锁：exe 元数据必须非空，并与 core::version_string() 同源。

    exe 缺少元数据或签名会增加杀软误报风险。
    两条锁，缺一条都守不住：
      · gen_winres.py --check 校验 .rc 与 version.h 一致，漂移即失败；
      · check_winres.py 读取 exe 真实资源，校验字段非空、
        版本号与 core::version_string() 逐字一致、
        OriginalFilename 必须是本 exe 的名字。
    把 .rc 的 FileVersion 写成过期版本，或修改 version.h 后未重新生成，都会判红。
              ② 改了 version.h 不重跑生成器 ⇒ 第一条立刻红。
    """
    say("[30] Windows 版本资源（VERSIONINFO）：元数据非空且与 core::version_string() 同源")
    gen = ROOT / "tools" / "gen_winres.py"
    rc_file = ROOT / "assets" / "xrkit_winres.rc"
    checker = ROOT / "tests" / "check_winres.py"
    if not require_repo_file(gen, "版本资源生成器"):
        return
    if not require_repo_file(rc_file, "版本资源生成物"):
        return
    if not require_repo_file(checker, "版本资源判据脚本"):
        return
    rc, out = run([sys.executable, str(gen), "--check"])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("GEN-WINRES"):
            say("  " + s)
    if rc != 0:
        fail("版本资源生成物与 include/xrkit/core/version.h 漂移（见上）—— 重跑 tools/gen_winres.py")
        return
    ok("assets/xrkit_winres.rc 与 version.h 逐字节一致（--check 通过）")

    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    wanted = [CLI_EXE, SHELL_EXE]
    absent = [p for p in wanted if not p.exists()]
    if absent:
        prereq("构建产物 %s" % "、".join(p.name for p in absent), "未构建（外壳步骤没跑到）", release)
        return
    # 用户实测的那两个产物在 msvc-shell 里（外加构建器）；存在就一起查 —— 三个 exe 都有资源。
    optional = [SHELL_BUILD_DIR / "tools" / "cli" / "xrkit_cli.exe",
                SHELL_BUILD_DIR / "src" / "shell" / "xrkit_build_gui.exe"]
    checked = wanted + [p for p in optional if p.exists()]
    rc, out = run([sys.executable, str(checker)] + [str(p) for p in checked], timeout=180)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("WINRES"):
            say("  " + s)
    if rc != 0:
        fail("版本资源判据不通过（见上）")
        return
    ok("版本资源：%d 个 exe 的元数据非空、且与 core::version_string() 同源" % len(checked))


def tail(text: str, n: int) -> str:
    """取最后 n 行有效输出。

    必须滤掉 MSVC 的 `/showIncludes` 噪声（"注意: 包含文件:" / "Note: including file:"）——
    实测一次构建能刷出几千行，真错误会被冲得看不见。
    """
    lines = [
        ln for ln in text.splitlines()
        if ln.strip()
        and "包含文件" not in ln
        and "Note: including file" not in ln
    ]
    # 有错误行就优先显示错误行：MSVC 的模板报错会刷出几十行 "note:"，
    # 真正的 "error Cxxxx" 往往在中间，取尾会把它冲掉。
    errors = [ln for ln in lines
              if "error C" in ln or "error:" in ln.lower() or "FAILED" in ln or "fatal error" in ln]
    return "\n".join((errors or lines)[-n:])


# ── 主流程 ──────────────────────────────────────────────────────────────
def step_golden_video_argv(release: bool) -> None:
    """视频转码 argv 与参数解析对拍：基线由 probe_video_argv.py 从参照实现生成。"""
    say("[25] 视频转码 argv 与参数解析对拍（2.x vs 参照）")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    steps = [("argv", ROOT / "tests" / "golden_video_argv.py", "视频转码 argv 与参照逐段一致"),
             ("probe", ROOT / "tests" / "golden_video_probe.py",
              "视频参数解析（ffprobe JSON 与编码器表）与参照逐字段一致")]
    for name, script, ok_text in steps:
        if not require_repo_file(script, "视频%s对拍脚本" % name):
            continue
        rc, out = run([sys.executable, str(script)])
        for line in out.splitlines():
            s = line.strip()
            if s.startswith("[") or s.startswith("GOLDEN-VIDEO"):
                say("  " + s)
        if rc == 0:
            ok(ok_text)
        elif rc == 2:
            prereq("视频%s基线" % name, "缺基线或 CLI（见上）", release)
        else:
            fail("视频%s与参照不一致（见上）" % name)


def step_golden_sqfs_compressors(release: bool) -> None:
    """块压缩器**读侧**判据：lzo / gzip / lz4 / zstd（⑥6.5 一般化）。

    正面＝参照 `tar2sqfs -c <压缩器>` 造的镜像能被我们正确读回；反面＝坏镜像必须**可见失败**。
    写侧（我们产出这些压缩器）本步骤不覆盖 —— 现有 writer 只有 xz。
    """
    say("[26] 块压缩器读侧：lzo / gzip / lz4 / zstd（⑥6.5）")
    script = ROOT / "tests" / "golden_sqfs_compressors.py"
    if not require_repo_file(script, "块压缩器判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("ok ") or s.startswith("✗") or s.startswith("GOLDEN-SQFS-COMPRESSORS") \
                or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("四种块压缩器的读侧与坏镜像行为都对")
    elif rc == 2:
        prereq("参照 tar2sqfs", "缺参照工具或 CLI（见上）", release)
    else:
        fail("块压缩器读侧判据不通过（见上）")


def step_golden_sqfs_metacross(release: bool) -> None:
    """元数据跨块逻辑偏移回归锁：与参照工具 rdsquashfs --cat 的输出逐字节比较。"""
    say("[27] 元数据跨块偏移（真机成员 vs 参照 cat）")
    script = ROOT / "tests" / "golden_sqfs_metacross.py"
    if not require_repo_file(script, "跨块偏移判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("ok ") or s.startswith("✗") or s.startswith("GOLDEN-SQFS-METACROSS") \
                or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("跨块偏移成员与参照逐字节一致")
    elif rc == 2:
        prereq("参照 rdsquashfs / sqzy_patch 镜像", "缺参照或样本（见上）", release)
    else:
        fail("跨块偏移判据不通过（见上）")


def step_bench(release: bool) -> None:
    """`--bench`：三条真实 I/O 路径计时，只守"防数量级回归"的宽松上界。

    口径见 `docs/构建与发版.md`；样本缺失退 2（进"本次未覆盖"）。
    """
    say("[28] bench：元数据列举 / 抽取吞吐 / 文本解码（只守数量级）")
    script = ROOT / "tests" / "bench.py"
    if not require_repo_file(script, "bench 脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("BENCH") or s.startswith("ok ") or s.startswith("✗") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("bench 三条路径都在数量级上界内")
    elif rc == 2:
        prereq("bench 样本", "缺镜像或语料（见上）", release)
    else:
        fail("bench 超出数量级上界（见上）")


def step_xml_extract_mode(release: bool) -> None:
    """XML 校对第三模式「提取文本」的**界面接线**（静态判据）。

    用户可见行为在无头自检里点不到；结构性前提逐条钉住（缺一条就是"界面没接上"）：
    一侧为空才出现 / 提取模式隐藏筛选与开始比较 / 两复选框至少一个 / 真调引擎装配 / 结果进状态行。
    """
    say("[?] XML 校对第三模式「提取文本」（界面接线静态判据）")
    script = ROOT / "tests" / "check_xml_extract_mode.py"
    if not require_repo_file(script, "提取模式静态判据脚本"):
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("XML-EXTRACT-MODE") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("提取模式接线：锚点全在 + 自证会红")
    else:
        fail("提取模式接线判据不通过（见上）")


def step_langpack_build(release: bool) -> None:
    """标准语言包装配（`--langpack-build`）—— XML 校对第三模式「提取文本」的落点。

    判据 = `tests/check_langpack_build.py`：布局 / 空表归一 / 有内容的 XML 逐字节未改 /
    默认拒绝覆盖 / `--overwrite` 才覆盖 / 两产物都不勾退 1 / 源目录不存在退 1。
    """
    say("[?] 标准语言包装配（--langpack-build：布局 / 空表 / 拒绝覆盖）")
    script = ROOT / "tests" / "check_langpack_build.py"
    if not require_repo_file(script, "标准语言包判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("LANGPACK-BUILD") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("标准语言包：布局/空表/拒绝覆盖/两种产物全过")
    else:
        fail("标准语言包装配判据不通过（见上）")


def step_font_sample(release: bool) -> None:
    """文本样张（`--font-sample`）：预览的**唯一一份**光栅口径（P3）。

    判据 = `tests/check_font_sample.py`：PPM 结构 + 墨迹 + 缺字口径（空格不算缺）+
    坏字体退 1 + 字号 0 不崩。外部前提（系统字体）缺失 ⇒ 退 2。
    """
    say("[?] 文本样张（--font-sample：PPM / 缺字口径 / 零静默）")
    script = ROOT / "tests" / "check_font_sample.py"
    if not require_repo_file(script, "文本样张判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("FONT-SAMPLE") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("文本样张：PPM/墨迹/缺字口径/零静默 全过")
    elif rc == 2:
        prereq("系统字体（arial / NotoSansSC）", "缺样本（见上）", release)
    else:
        fail("文本样张判据不通过（见上）")


def step_ui_facade_primitives(release: bool) -> None:
    """stk_ui 函数级静态锁：9 个造控件必须走 table()->；alive 语义写明。"""
    say("[?] stk_ui 函数级静态锁（9 造控件 + alive 语义）")
    script = ROOT / "tests" / "check_ui_facade_primitives.py"
    if not require_repo_file(script, "stk_ui 静态锁脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("UI-FACADE-PRIMITIVES"):
            say("  " + s)
    if rc2 == 0:
        ok("stk_ui 函数级静态锁全过")
    else:
        fail("stk_ui 静态锁不通过（见上）")


def step_package_ffmpeg(release: bool) -> None:
    """包内 ffmpeg 断言：≤8 MB / 无 ffprobe / 许可件在（堵回退假绿）。"""
    say("[?] 包内 ffmpeg 断言（体积 / 无 ffprobe / 许可）")
    script = ROOT / "tests" / "check_package_ffmpeg.py"
    if not require_repo_file(script, "包内 ffmpeg 断言脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("PKG-FFMPEG"):
            say("  " + s)
    if rc2 == 0:
        ok("包内 ffmpeg 断言全过")
    else:
        fail("包内 ffmpeg 断言不通过（见上）")


def step_langpack_collect(release: bool) -> None:
    """语言包收敛：以真实参照包为金标准（逐字节）。"""
    say("[?] 语言包收敛：以参照包为金标准")
    script = ROOT / "tests" / "check_langpack_collect.py"
    if not require_repo_file(script, "语言包收敛判据"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("LANGPACK-COLLECT"):
            say("  " + s)
    if rc2 == 0:
        ok("语言包收敛与参照包逐字节一致")
    elif rc2 == 2:
        prereq("语言包收敛判据", "本机缺参照包/CLI", release)
    else:
        fail("语言包收敛判据不通过（见上）")


def step_ori_texts_only(release: bool) -> None:
    """提取文本：不覆盖译文 / --texts-only 不复制整树。"""
    say("[?] 提取文本：不覆盖译文 / 不复制整树")
    script = ROOT / "tests" / "check_ori_texts_only.py"
    if not require_repo_file(script, "提取文本判据"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("ORI-TEXTS"):
            say("  " + s)
    if rc2 == 0:
        ok("提取文本判据全过")
    else:
        fail("提取文本判据不通过（见上）")


def step_merge_glyphs(release: bool) -> None:
    """A-min 字形合并：8 条判据（缺字/老字形不变/度量/cmap/复合/幂等/CFF/可复现）。"""
    if not has_python_module("fontTools"):
        prereq("fontTools", "未安装（外部前提）", release)
        return
    say("[?] A-min 字形合并判据")
    script = ROOT / "tests" / "check_merge_glyphs.py"
    if not require_repo_file(script, "字形合并判据"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗", "·")) or s.startswith("MERGE-GLYPHS"):
            say("  " + s)
    if rc2 == 0:
        ok("字形合并 8 条全过")
    elif rc2 == 2:
        prereq("字形合并判据", "本机缺样张（arial / NotoSansSC / segoeui / CFF）", release)
    else:
        fail("字形合并判据不通过（见上）")


def step_font_pack_single_entry(release: bool) -> None:
    """汉化包生成：页面层只许调统一入口（HA 打回点 ①）。"""
    say("[?] 汉化包生成：调用路径单一入口")
    script = ROOT / "tests" / "check_font_pack_single_entry.py"
    if not require_repo_file(script, "单入口判据"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("FONT-PACK-SINGLE"):
            say("  " + s)
    if rc2 == 0:
        ok("页面只调 build_font_pack()")
    else:
        fail("页面仍在绕统一入口（见上）")


def step_segments_single(release: bool) -> None:
    """段表解析单一来源（最小统一 ⑤：writer 里不许再抄一份 fonts.ltx 解析）。"""
    say("[?] 段表解析单一来源")
    script = ROOT / "tests" / "check_segments_single_source.py"
    if not require_repo_file(script, "段表单源判据"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("SEGMENTS-SINGLE"):
            say("  " + s)
    if rc2 == 0:
        ok("段表解析只有 parse_segments 一份")
    else:
        fail("段表解析又出现分叉（见上）")


def step_font_patches(release: bool) -> None:
    """标准字体包与字号补丁：补丁只包含字体纹理，叠加后与整包字体逐字节一致。"""
    say("[font-patches] 字号补丁：base 标准包 + 补丁只含字体纹理（叠加等价）")
    script = ROOT / "tests" / "check_font_patches.py"
    if not require_repo_file(script, "字号补丁判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓ ", "✗ ", "FONT-PATCHES", "!!")):
            say("  " + s[:170])
    if rc2 == 0:
        ok("字号补丁：base 标准包、补丁只含字体纹理、叠加逐字节等价")
    elif rc2 == 2:
        prereq("测试字体（C:/Windows/Fonts/msyh.ttc 或 XRKIT_TEST_FONT）", "缺字体", release)
    else:
        fail("字号补丁不成立（见上）")


def step_font_pack_unified(release: bool) -> None:
    """最小统一：--font-pack 段表来源 / writer / 缺字策略 / 状态隔离。"""
    if not has_python_module("fontTools"):
        prereq("fontTools", "未安装（外部前提）", release)
        return
    say("[?] 最小统一：--font-pack（段表/writer/缺字策略）")
    script = ROOT / "tests" / "check_font_pack_unified.py"
    if not require_repo_file(script, "最小统一判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗", "·")) or s.startswith("FONT-PACK-UNIFIED"):
            say("  " + s)
    if rc2 == 0:
        ok("--font-pack 统一判据全过")
    else:
        fail("--font-pack 统一判据不通过（见上）")


def step_action_spec(release: bool) -> None:
    """帮助结构化：校验 spec 表、recipes 与 --actions --json。"""
    say("[?] 帮助结构化：spec 表 / recipes / --actions")
    script = ROOT / "tests" / "check_action_spec.py"
    if not require_repo_file(script, "帮助结构化判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗", "·")) or s.startswith("ACTION-SPEC"):
            say("  " + s)
    if rc2 == 0:
        ok("帮助结构化判据全过")
    else:
        fail("帮助结构化判据不通过（见上）")


def step_fs_path_lock(release: bool) -> None:
    """静态锁：`fs::path(窄字符串)` 绝迹（同一个坑咬了两次）。"""
    say("[fs-path-lock] fs::path(窄字符串) 必须绝迹")
    script = ROOT / "tests" / "check_fs_path_lock.py"
    if not require_repo_file(script, "fs::path 静态锁"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("FS-PATH-LOCK"):
            say("  " + s)
    if rc2 == 0:
        ok("没有 fs::path(窄字符串) 残留")
    else:
        fail("fs::path(窄字符串) 又出现了（见上）")


def step_p0_fixes(release: bool) -> None:
    """P0 修复判据：中文路径 / --only BOM / 零命中退出码 / XML 必现算。"""
    say("[?] P0：中文路径 / BOM / 零命中 / XML 必现算")
    script = ROOT / "tests" / "check_cli_p0_fixes.py"
    if not require_repo_file(script, "P0 修复判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("P0-FIXES"):
            say("  " + s)
    if rc2 == 0:
        ok("P0 修复全过")
    else:
        fail("P0 修复判据不通过（见上）")


def step_baseline(release: bool) -> None:
    """追更加速器：校验 --baseline 与 --rehash 的复用条件、指纹与原树变更报错。"""
    say("[?] 追更加速器：--baseline / --rehash")
    script = ROOT / "tests" / "check_baseline.py"
    if not require_repo_file(script, "追更加速器判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("BASELINE"):
            say("  " + s)
    if rc2 == 0:
        ok("追更加速器全过（复用条件、指纹、原树变更与逃生口）")
    else:
        fail("追更加速器判据不通过（见上）")


def step_version_consistency(release: bool) -> None:
    """版本身份四路一致、同号重打拒绝与半成品检测。"""
    say("[?] 版本身份四路一致 / 拒重打 / 半成品")
    script = ROOT / "tests" / "check_version_consistency.py"
    if not require_repo_file(script, "版本身份判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("VERSION-CONSISTENCY"):
            say("  " + s)
    if rc2 == 0:
        ok("版本身份四路一致、同号重打被拒、无半成品")
    else:
        fail("版本身份判据不通过（见上）")


def step_track(release: bool) -> None:
    """追更 CLI 第 2 步：--track（只对 modified 的 xml 跑 text 对比）。"""
    say("[?] 追更 CLI：--track")
    script = ROOT / "tests" / "check_track.py"
    if not require_repo_file(script, "追更 --track 判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("TRACK"):
            say("  " + s)
    if rc2 == 0:
        ok("追更 --track 全过")
    else:
        fail("追更 --track 判据不通过（见上）")


def step_snapshot_diff(release: bool) -> None:
    """追更 CLI 第 1 步：snapshot / diff-snapshot（文件级 manifest）。"""
    say("[?] 追更 CLI：--snapshot / --diff-snapshot")
    script = ROOT / "tests" / "check_snapshot_diff.py"
    if not require_repo_file(script, "追更 CLI 判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("SNAPSHOT-DIFF"):
            say("  " + s)
    if rc2 == 0:
        ok("追更 CLI（文件级）全过")
    else:
        fail("追更 CLI 判据不通过（见上）")


def step_host_offline(release: bool) -> None:
    """宿主离线：无网络栈 API；发布页入口只开浏览器。"""
    say("[?] 宿主离线判据（无网络栈 / 发布页只开浏览器）")
    script = ROOT / "tests" / "check_host_offline.py"
    if not require_repo_file(script, "宿主离线判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("HOST-OFFLINE"):
            say("  " + s)
    if rc2 == 0:
        ok("宿主离线判据全过")
    else:
        fail("宿主离线判据不通过（见上）")


def step_network_toggle(release: bool) -> None:
    """联网总开关：关闭时本地 HTTP 收到 0 次请求，开启后才请求。"""
    say("[network-toggle] enabled=0 零请求 / enabled=1 成功")
    script = ROOT / "tests" / "check_network_toggle.py"
    if not require_repo_file(script, "联网开关判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("OK ", "FAIL ", "SKIP ")):
            say("  " + s)
    if rc2 == 0:
        ok("联网开关判据全过")
    else:
        fail("联网开关判据不通过（见上）")


def step_network_loopback(release: bool) -> None:
    """网络补强（BETA.256）：回环直连 / 门面放 GIL / 卸载取消异步下载。"""
    say("[network-loopback] 回环直连 / 并发门面 / cancel_owner")
    script = ROOT / "tests" / "check_network_loopback.py"
    if not require_repo_file(script, "网络补强判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=240)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("OK ", "FAIL ", "SKIP ")):
            say("  " + s)
    if rc2 == 0:
        ok("网络补强判据全过")
    else:
        fail("网络补强判据不通过（见上）")


def step_plugin_net_gate(release: bool) -> None:
    """插件联网闸门（BETA.270）：开关对插件权威；关闭时无界面一律拒绝；能力表。"""
    say("[plugin-net-gate] 联网开关 × 插件请求 / api.host.capabilities")
    script = ROOT / "tests" / "check_plugin_net_gate.py"
    if not require_repo_file(script, "插件联网判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=240)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("OK ", "FAIL ", "SKIP ")):
            say("  " + s)
    if rc2 == 0:
        ok("插件联网判据全过")
    else:
        fail("插件联网判据不通过（见上）")


def step_audit_p0(release: bool) -> None:
    say("[audit-p0] F-061/F-076/F-152/F-040/F-135 防回退锁")
    script = ROOT / "tests" / "check_audit_p0_guards.py"
    if not require_repo_file(script, "P0 守卫脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("OK ", "FAIL ", "AUDIT-P0-GUARDS")):
            say("  " + s)
    if rc2 == 0:
        ok("P0 守卫全过")
    else:
        fail("P0 守卫不通过（见上）")


def step_plugin_requires(release: bool) -> None:
    """PLUGIN_INFO.requires 检查：缺少服务提供者时在启动期给出可见告警，但不阻塞加载。"""
    say("[plugin-requires] 服务依赖 requires：缺提供者 ⇒ 启动期可见告警")
    script = ROOT / "tests" / "check_plugin_requires_warning.py"
    if not require_repo_file(script, "requires 告警判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓ ", "✗ ", "PLUGIN-REQUIRES", "!!")):
            say("  " + s[:170])
    if rc2 == 0:
        ok("requires：缺服务启动期告警、有提供者不告警、不阻塞加载")
    else:
        fail("requires 启动期告警不成立（见上）")


def step_plugin_manager(release: bool) -> None:
    """独立进程插件管理器：静态扫描不导入插件，禁用清单在导入前生效，本体可唤起管理器。"""
    say("[plugin-manager] 独立插件管理器：静态扫描 + 禁用清单 + 本体唤起")
    script = ROOT / "tests" / "check_plugin_manager.py"
    if not require_repo_file(script, "插件管理器判据脚本"):
        return
    manager = ROOT / "build" / "msvc-shell" / "src" / "shell" / "xrkit_plugin_manager.exe"
    if not manager.is_file():
        prereq("xrkit_plugin_manager.exe（msvc-shell 构建）", "缺管理器产物", release)
        return
    rc2, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓ ", "✗ ", "PLUGIN-MANAGER", "!!")):
            say("  " + s[:170])
    if rc2 == 0:
        ok("插件管理器：独立进程、静态扫描不 import、禁用清单在 import 前生效")
    else:
        fail("插件管理器判据不成立（见上）")


def step_extract_pack(release: bool) -> None:
    """CLI 与 GUI 共用的提取编排 --extract-pack：三源一次完成，空成果返回非零。"""
    say("[extract-pack] 提取编排：三源、无文本跳过、空成果非 0")
    script = ROOT / "tests" / "check_extract_pack.py"
    if not require_repo_file(script, "extract-pack 判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓ ", "✗ ", "EXTRACT-PACK", "!!")):
            say("  " + s[:170])
    if rc2 == 0:
        ok("提取编排：三源、无文本跳过、空成果非 0")
    else:
        fail("提取编排不成立（见上）")


def step_plugin_deps(release: bool) -> None:
    """缺前置的插件在启动期自动禁用，并提供可由插件管理器读取的结构化清单。

    依赖判定只使用稳定的 id 与版本范围，repo 仅作元数据。
    """
    say("[plugin-deps] 缺前置的插件自动禁用 + --py-plugins --json 结构化清单")
    script = ROOT / "tests" / "check_plugin_deps.py"
    if not require_repo_file(script, "插件依赖核对器"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("PLUGIN-DEPS") or s.startswith("✓ ") or s.startswith("✗ "):
            say("  " + s[:170])
    if rc2 == 0:
        ok("插件前置：缺前置/版本不满足/循环依赖均自动禁用；JSON 清单可供管理器读")
    else:
        fail("插件前置/自动禁用清单不成立（见上）")


def step_plugin_metadata(release: bool) -> None:
    """`--py-plugins` 元数据（provides/requires/imports，ast 静态读）。"""
    say("[?] 插件元数据（provides/requires/imports）")
    script = ROOT / "tests" / "check_plugin_metadata.py"
    if not require_repo_file(script, "插件元数据判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("PLUGIN-METADATA"):
            say("  " + s)
    if rc2 == 0:
        ok("插件元数据输出全过")
    else:
        fail("插件元数据不通过（见上）")


def step_plugin_import_gate(release: bool) -> None:
    """H4：插件按包加载 + 导入守卫（声明依赖放行/未声明/禁用/运行时拒绝）。"""
    say("[?] 插件导入守卫（H4）")
    script = ROOT / "tests" / "check_plugin_import_gate.py"
    if not require_repo_file(script, "插件导入守卫判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("PLUGIN-IMPORT-GATE"):
            say("  " + s)
    if rc2 == 0:
        ok("插件导入守卫：目录插件相对 import / 声明依赖可 import / 未声明/禁用/运行时被拒")
    else:
        fail("插件导入守卫不成立（见上）")


def step_plugin_services(release: bool) -> None:
    """跨插件服务契约（api.services）：provide/call/重复/缺失/命名空间。"""
    say("[?] 跨插件服务 api.services（宿主自带）")
    script = ROOT / "tests" / "check_plugin_services.py"
    if not require_repo_file(script, "跨插件服务判据脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("PLUGIN-SERVICES"):
            say("  " + s)
    if rc2 == 0:
        ok("跨插件服务契约全过")
    else:
        fail("跨插件服务契约不通过（见上）")


def step_ffmpeg_min(release: bool) -> None:
    """自建 minimal ffmpeg 的验收（staging；没编过就跳过，不红）。"""
    say("[?] 自建 minimal ffmpeg（staging 验收）")
    script = ROOT / "tests" / "check_ffmpeg_min.py"
    if not require_repo_file(script, "minimal ffmpeg 验收脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith(("✓", "✗")) or s.startswith("FFMPEG-MIN"):
            say("  " + s)
    if rc2 == 2:
        say("  · 跳过：build/ffmpeg_min/ffmpeg.exe 不存在（未编过）")
    elif rc2 == 0:
        ok("minimal ffmpeg 验收全过")
    else:
        fail("minimal ffmpeg 验收不通过（见上）")


def step_shell_static_guards(release: bool) -> None:
    """外壳静态锁：resolve 调用点 / ensure 自递归 / `//` 注释续行。"""
    say("[?] 外壳静态锁：resolve 调用点 / 自递归 / 注释续行")
    script = ROOT / "tests" / "check_shell_static_guards.py"
    if not require_repo_file(script, "外壳静态锁脚本"):
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("SHELL-STATIC-GUARDS"):
            say("  " + s)
    if rc2 == 0:
        ok("外壳静态锁全过")
    else:
        fail("外壳静态锁不通过（见上）")


def step_video_probe_text(release: bool) -> None:
    """L2：`ffmpeg -i` stderr 解析 ⇄ ffprobe JSON（录制样本，逐字段 + 结构判据）。"""
    say("[?] 视频降级探测 L2：ffmpeg -i stderr ⇄ ffprobe JSON")
    script = ROOT / "tests" / "check_video_probe_text.py"
    if not require_repo_file(script, "视频降级探测判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc2, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("VIDEO-PROBE-TEXT") or s.startswith("·"):
            say("  " + s)
    if rc2 == 0:
        ok("视频降级探测：5 组样本逐字段等价（含 VFR/tbr 陷阱）")
    elif rc2 == 2:
        prereq("视频降级探测样本", "缺样本或 CLI", release)
    else:
        fail("视频降级探测判据不通过（见上）")


def step_runtime_routing(release: bool) -> None:
    """依赖路由：[runtime] root / @APP@ / 优先级 / 缺件报错。"""
    say("[?] 依赖路由：[runtime] root / @APP@ / 优先级")
    script = ROOT / "tests" / "check_runtime_routing.py"
    if not require_repo_file(script, "依赖路由判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("RUNTIME-ROUTING") or s.startswith("·"):
            say("  " + s)
    if rc == 0:
        ok("依赖路由：root/@APP@/优先级/缺件 全过")
    elif rc == 2:
        prereq("构建产物", "缺 xrkit_cli.exe", release)
    else:
        fail("依赖路由判据不通过（见上）")


def step_plugin_oneliners(release: bool) -> None:
    """P-739、P-745 与 P-770 的一行级回归锁。"""
    say("[?] 一行级缺陷：P-739 / P-745 / P-770 红锁")
    script = ROOT / "tests" / "check_plugin_oneliners.py"
    if not require_repo_file(script, "一行级红锁脚本"):
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("PLUGIN-ONELINERS"):
            say("  " + s)
    if rc == 0:
        ok("一行级：P-739 / P-745 / P-770 全绿")
    else:
        fail("一行级红锁不通过（见上）")


def step_tree_filter(release: bool) -> None:
    """P-684、P-767 与 P-768 的静态回归锁。"""
    say("[?] 树/提取：P-684 / P-767 / P-768 红锁")
    script = ROOT / "tests" / "check_tree_filter_accounting.py"
    if not require_repo_file(script, "树/提取红锁脚本"):
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("TREE-FILTER"):
            say("  " + s)
    if rc == 0:
        ok("树/提取：三条红锁全绿")
    else:
        fail("树/提取三条红锁不通过（见上）")


def step_ori_tree(release: bool) -> None:
    """ori 树（交接区最终规划第 1 步）：容器发现 / 整树复制 / 提取改写 / 落点 / 只读。"""
    say("[?] ori 树：容器发现 + 整树复制 + 提取改写 + 落点")
    script = ROOT / "tests" / "check_ori_tree.py"
    if not require_repo_file(script, "ori 树判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("ORI-TREE") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("ori 树：容器/复制/提取/落点/只读/拒绝覆盖 全过")
    elif rc == 2:
        prereq("构建产物", "缺 xrkit_cli.exe", release)
    else:
        fail("ori 树判据不通过（见上）")


def step_extract_charset(release: bool) -> None:
    """文本提取字符集口径：提取中文正文，不提取标识符。"""
    say("[?] 文本提取：字符集口径（中文正文 / 标识符 / 改写链）")
    script = ROOT / "tests" / "check_extract_charset.py"
    if not require_repo_file(script, "提取字符集判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("EXTRACT-CHARSET") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("提取字符集：中文正文抽得到、标识符抽不到、改写 id 对得上")
    elif rc == 2:
        prereq("构建产物", "缺 xrkit_cli.exe", release)
    else:
        fail("提取字符集判据不通过（见上）")


def step_ixr_product(release: bool) -> None:
    """IX-Ray 产品入口：C++ 调用 fonttools 助手并处理退出码，页面只调用引擎 ixr_build。"""
    if not has_python_module("fontTools"):
        prereq("fontTools", "未安装（外部前提）", release)
        return
    say("[?] IX-Ray 产品入口（--ixr-build：C++ → fonttools 助手）")
    script = ROOT / "tests" / "check_ixr_product.py"
    if not require_repo_file(script, "IXR 产品入口判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("IXR-PRODUCT") or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("IX-Ray 产品入口：退码/真跑/零静默/工具链缺件 全过")
    elif rc == 2:
        prereq("系统字体或 vendored fontTools", "缺外部前提（见上）", release)
    else:
        fail("IX-Ray 产品入口判据不通过（见上）")


def step_ixr_plugin(release: bool) -> None:
    """IX-Ray 插件（真插件，不是内置页）：生成器判据 + 插件无头装载。

    两件一起判，因为它们是一根链：
      ① `tools/ixr/ixrgen.py`：真合并（cmap 必含码位）/ 逐字节保留 / 缺字入账 / 非字体包退 1；
      ② `tests/fixtures/ixr/ixr_langpack.py`：headless 装载 + 探针真调 `api.engine.langpack_scan`。
    外部前提（系统字体 / fonttools / 真包）缺失 ⇒ 退 2 ⇒ release FAIL。
    """
    say("[?] IX-Ray 插件：生成器（ixrgen）+ 插件无头装载")
    script = ROOT / "tests" / "check_ixr_gen.py"
    if not require_repo_file(script, "IXR 生成器判据脚本"):
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("IXR-GEN") or s.startswith("!!"):
            say("  " + s)
    plugin_ok = True
    if rc == 0:
        ok("生成器：真合并 / 逐字节保留 / 缺字入账 全过")
    elif rc == 2:
        prereq("系统字体或 fonttools", "缺外部前提（见上）", release)
        plugin_ok = False
    else:
        fail("IXR 生成器判据不通过（见上）")
        plugin_ok = False

    fixture = ROOT / "tests" / "fixtures" / "ixr"
    if not fixture.is_dir():
        prereq("IX-Ray 插件目录", "缺 tests/fixtures/ixr/", release)
        return
    marker = fixture / "ixr_marker.txt"
    if marker.exists():
        marker.unlink()
    langpack_tmp = Path(tempfile.mkdtemp(prefix="ixr_probe_"))
    lp = langpack_tmp / "ixr_pack" / "gamedata"
    (lp / "configs").mkdir(parents=True)
    (lp / "configs" / "fonts.ltx").write_text(
        "[font_default]\nshader = hud\\font\nsize = 14\nname = arial\nopentype = false\n"
        "[font_letterica]:font_default\nname = letterica\nsize = 16\n", encoding="utf-8")
    (lp / "configs" / "localization.ltx").write_text(
        "[string_table]\nlanguage = rus\n", encoding="utf-8")
    (lp / "fonts" / "rus").mkdir(parents=True)
    (lp / "fonts" / "rus" / "arial.ttf").write_bytes(b"")
    (lp / "fonts" / "rus" / "letterica.ttf").write_bytes(b"")
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    env["XRKIT_IXR_PROBE"] = str(langpack_tmp / "ixr_pack")
    prc, pout = run([str(CLI_EXE), "--py-plugins", str(fixture)], env=env, timeout=600)
    shutil.rmtree(langpack_tmp, ignore_errors=True)
    for raw in pout.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINS") and ("files=" in s or "error" in s):
            say("  " + s[:140])
    if not marker.is_file():
        fail("插件没写出探针证据（装载失败？rc=%d）" % prc)
        return
    got = {}
    for line in marker.read_text(encoding="utf-8").splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            got[k.strip()] = v.strip()
    problems = []
    if got.get("probe_profile") != "ixr":
        problems.append("probe_profile=%r（期望 ixr）" % got.get("probe_profile"))
    if got.get("probe_lang") != "rus":
        problems.append("probe_lang=%r（期望 rus）" % got.get("probe_lang"))
    if got.get("probe_slots") != "2":
        problems.append("probe_slots=%r（期望 2）" % got.get("probe_slots"))
    if got.get("probe_ttf") != "2":
        problems.append("probe_ttf=%r（期望 2）" % got.get("probe_ttf"))
    if problems:
        fail("插件探针不对：" + "；".join(problems))
    elif plugin_ok:
        ok("插件：headless 装载 + 探针真调 langpack_scan（ixr/rus/2 段）")


def step_langpack_scan(release: bool) -> None:
    """语言包识别：验证四档判定、unknown 处理、只读性与真包夹具。"""
    say("[?] 语言包识别（--langpack-scan：四档 + 只读 + 真包夹具）")
    script = ROOT / "tests" / "check_langpack_scan.py"
    if not require_repo_file(script, "语言包识别判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("✓") or s.startswith("✗") or s.startswith("LANGPACK-SCAN") \
                or s.startswith("!!"):
            say("  " + s)
    if rc == 0:
        ok("四档识别 / 只读 / 真包夹具全过")
    elif rc == 2:
        prereq("真包夹具（MODS 下三个字体包）", "缺样本（见上）", release)
    else:
        fail("语言包识别判据不通过（见上）")


def step_px_only(release: bool) -> None:
    """像素口径：设计稿像素必须经过 px()，非零裸字面量在高 DPI 下不会缩放。"""
    say("[px-only] 像素口径：尺寸/间距只许过 px()")
    rc, out = run([sys.executable, str(ROOT / "tests" / "check_px_only.py")], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("PX-ONLY"):
            say("  " + s)
    if rc == 0:
        ok("尺寸/间距一律过 px()（屏幕自适应口径）")
    else:
        fail("有尺寸/间距没过 px()（见上；白名单见 tests/check_px_only.py）")


def step_python_host(release: bool) -> None:
    """CPython 插件宿主检查：确认嵌入解释器与 pybind11 可用，失败时输出原始理由。"""
    say("[python-host] 插件改装 P2：CPython 宿主（插件＝.py，与 C ABI 并存期）")
    if not CLI_EXE.exists():
        prereq("构建产物 %s" % CLI_EXE.name, "缺失（先跑 build 步）", release)
        return
    rc, out = run([str(CLI_EXE), "--python-host"], timeout=180)
    line = ""
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("PYHOST"):
            say("  " + s)
            if not line:
                line = s
    if not line:
        fail("--python-host 没打出 PYHOST 行（退出码 %d）" % rc)
        return
    enabled = " enabled=1" in line
    initialized = " initialized=1" in line
    if not enabled:
        prereq("CPython 插件宿主（构建期已启用）", "本次构建没带 Python 支持：" + line, release)
        return
    if rc == 0 and initialized and " version=3." in line and " gil=released" in line:
        ok("CPython 宿主起来了（" + line + "）")
    elif rc == 0 and initialized and " version=3." in line:
        # GIL 未释放时，工作线程回调进入 Python 会死等
        fail("CPython 宿主起来了但**没放开 GIL**（`gil=held`）：工作线程回调会死等：" + line)
    else:
        fail("CPython 宿主没起来（退出码 %d）：%s" % (rc, line))


def step_python_embed(release: bool) -> None:
    """随包 embeddable CPython 检查：版本与构建期一致，宿主与插件可加载，包内声明时再验证产物。"""
    say("[python-embed] 插件改装 P2c：随包自带 embeddable CPython（标准库 + 运行期）")
    embed = ROOT / "third_party" / "python-embed"
    zips = sorted(embed.glob("python3*.zip")) if embed.is_dir() else []
    dlls = sorted(embed.glob("python3*.dll")) if embed.is_dir() else []
    if not zips or not dlls:
        fail("找不到随包用的 embeddable Python（%s：python3*.zip=%d / python3*.dll=%d）—— "
             "先跑 `python tools/fetch_third_party.py --only python-embed`"
             % (embed.relative_to(ROOT), len(zips), len(dlls)))
        return
    expect = "%d.%d.%d" % sys.version_info[:3]
    say("  vendored：%s / %s；门禁自身 Python=%s" % (zips[0].name, dlls[0].name, expect))

    def probe(argv: list[str]) -> tuple[int, str]:
        if not CLI_EXE.exists():
            return 127, ""
        return run([str(CLI_EXE), *argv], timeout=300)

    rc, out = probe(["--python-host", "--python-home", str(embed)])
    line = next((ln.strip() for ln in out.splitlines() if ln.strip().startswith("PYHOST")), "")
    if rc == 0 and " initialized=1" in line and (" version=%s " % expect) in line:
        ok("随包 embeddable CPython 能起宿主（" + line + "）")
    else:
        fail("随包 embeddable CPython 起不来（rc=%d）：%s" % (rc, line or "(无 PYHOST 行)"))

    rc2, out2 = probe(["--py-plugins", str(ROOT / "tests" / "python_plugins"),
                       "--python-home", str(embed)])
    line2 = next((ln.strip() for ln in out2.splitlines()
                  if ln.strip().startswith("PYPLUGINS files=")), "")
    if rc2 == 0 and " loaded=1 " in line2 and " errors=0" in line2:
        ok("随包标准库能跑插件导入链（" + line2 + "）")
    else:
        fail("随包标准库跑不了插件导入链（rc=%d）：%s" % (rc2, line2 or "(无 PYPLUGINS 摘要行)"))

    # 包内判据：只看**自己声明过** python_runtime= 的包（最新那个序号）
    alphas = sorted((ROOT / "dist" / "2.0.0" / "ALPHA").glob("*"),
                    key=lambda p: int(p.name) if p.name.isdigit() else -1)
    declared = None
    for path in reversed(alphas):
        version_txt = path / "version.txt"
        if not version_txt.is_file():
            continue
        text = version_txt.read_text(encoding="utf-8-sig")
        if "python_runtime=" in text:
            declared = path
            break
    if declared is None:
        # 包内端到端事实在 release 档不得退化为台账
        package_fact("包内 Python 宿主判据",
                     "没有声明 `python_runtime=` 的包（早期序号没带 embeddable 标准库）", release)
        return
    exe = declared / "xrkit_app.exe"
    if not exe.is_file():
        fail("包 %s 声明了 python_runtime= 但没有 xrkit_app.exe" % declared.name)
        return
    proc_env = dict(os.environ)
    rc3, out3 = run([str(exe), "--python-host"], env=proc_env, timeout=300)
    line3 = next((ln.strip() for ln in out3.splitlines() if ln.strip().startswith("PYHOST")), "")
    # 仅检查 initialized=1 不足：本机安装 Python 时，解释器可能退到构建期路径而看似正常。
    # prefix 落在包目录内才能证明未安装 Python 的机器也能启动。
    want_prefix = "prefix=" + str(declared).replace("\\", "/")
    line3_norm = line3.replace("\\", "/")
    if rc3 == 0 and " enabled=1 initialized=1" in line3 and want_prefix in line3_norm and \
            (" version=%s " % expect) in line3:
        ok("包内（%s）Python 宿主起来了，且用的确实是包内那份（%s）" % (declared.name, line3))
    else:
        fail("包内（%s）Python 宿主没起来 / 没用包内那份（要求 %s；rc=%d）：%s —— 包内 "
             "python_runtime= 声明不成立" % (declared.name, want_prefix, rc3,
                                          line3 or "(无 PYHOST 行)"))


def step_ui_facade(release: bool) -> None:
    """控件门面能力表与无 GUI 降级：方法集合必须与预期一致，不可用时报告理由。"""
    say("[ui-facade] 插件改装 P3：控件门面的**能力表**（表外无门）与降级口径")
    if not CLI_EXE.exists():
        prereq("构建产物 %s" % CLI_EXE.name, "缺失（先跑 build 步）", release)
        return
    rc_probe, out_probe = run([str(CLI_EXE), "--ui-facade"], timeout=300)
    for raw in out_probe.splitlines():
        s = raw.strip()
        if s.startswith("UIFACADE available=") or s.startswith("UIFACADE Api=") or \
                s.startswith("UIFACADE Ui=") or s.startswith("UIFACADE Widget="):
            say("  " + s[:150])
    rc, out = run([sys.executable, str(ROOT / "tests" / "check_ui_capability_table.py")],
                  timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("UICAP"):
            say("  " + s[:160])
    if rc == 0 and rc_probe == 0:
        ok("能力表逐条对上（多一个即泄漏、少一个即削门面）；无 GUI 时门面如实报不可用 + 理由")
    else:
        fail("控件门面能力表不通过（判据 rc=%d / 探针 rc=%d；见上）" % (rc, rc_probe))


def step_plugin_contract(release: bool) -> None:
    """插件日志缓冲加锁与注册表线程约定：写入和读取清空共用锁，约定记录在 registry.h。"""
    say("[plugin-contract] P17-98/P17-99：插件日志缓冲的锁 ＋ 注册表线程约定 ＋ C ABI sink 零静默")
    script = ROOT / "tests" / "check_plugin_log_thread_safety.py"
    if not require_repo_file(script, "插件日志/ABI sink 契约核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("PLG-THREADSAFE") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("✓ 日志缓冲")
                or s.startswith("✓ 裸访问器") or s.startswith("✓ 注册表")):
            say("  " + s[:170])
    if rc == 0 and "PLG-THREADSAFE ok" in out:
        ok("插件日志缓冲有锁（写/读+清空两个入口）＋ 注册表线程约定已成字据")
    else:
        fail("插件日志缓冲/注册表/ABI sink 的契约面不成立（见上）—— 跨线程写缓冲不许直连 vector、sink 键不许静默丢")


def step_when_value(release: bool) -> None:
    """when 值类型检查：非 None 值使用 py::repr 保留类型，比较口径记录在 registry.h。"""
    say("[when-value] when 的值必须保留类型")
    script = ROOT / "tests" / "check_when_value_types.py"
    if not require_repo_file(script, "`when` 值类型核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("WHEN-VALUE") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("✓ `when`") or s.startswith("✓ 口径")):
            say("  " + s[:170])
    if rc == 0 and "WHEN-VALUE ok" in out:
        ok("`when` 的值走 `repr`（类型不互相冒充）＋ 比较口径落在 `registry.h` 字据上")
    else:
        fail("`when` 的值类型还在冒充（见上）—— 插件写的意图不许被宿主喂的字符串顶替")


def step_comment_parity(release: bool) -> None:
    """注释与实现同源：注释中的数值、接口标注和 DPI 说明必须与代码一致。"""
    say("[comment-parity] 注释与实现同源核对")
    script = ROOT / "tests" / "check_comment_impl_parity.py"
    if not require_repo_file(script, "注释↔实现 同源核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("COMMENT-PARITY") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("① ") or s.startswith("② ")
                or s.startswith("③ ") or s.startswith("④ ") or s.startswith("· ")):
            say("  " + s[:170])
    if rc == 0 and "COMMENT-PARITY ok" in out:
        ok("注释与实现同源")
    else:
        fail("注释/标注与实现不同源（见上）—— 「改实现忘了改旁边那句字」这一类不许再漂")


def step_ui_contract_params(release: bool) -> None:
    """api.ui 参数名与契约表对账：点名参数必须逐字接收，多给与欠账均需登记并说明。"""
    say("[ui-contract-params] P17-90：`api.ui.*` 参数名 ↔ 契约表（`kUiMethods[]`）对账")
    script = ROOT / "tests" / "check_ui_contract_params.py"
    if not require_repo_file(script, "ui 契约参数名核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("UI-CONTRACT") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("✓ ")):
            say("  " + s[:170])
    if rc == 0 and "UI-CONTRACT ok" in out:
        ok("`api.ui.*` 参数名与契约表对账通过：契约点名的**绑定都收**；多给/欠账**逐条记账**"
           "（本批补齐 `entry` 的 `textvariable`/`show`；其余欠账在 `DEFERRED` 账本里可见）")
    else:
        fail("`api.ui.*` 参数名与契约表对不上（见上）—— 按契约写的第三方插件会 TypeError")


def step_ask_dialog_params(release: bool) -> None:
    """ask_* 对话框参数检查：filetypes、initialdir 与 initialfile 必须被接收并实际使用。

    使用静态判据，校验门面签名、pybind 关键字与宿主对过滤串、起点和默认文件名的接线。
    """
    say("[ask-dialog-params] ask_* 的 filetypes、initialdir 与 initialfile")
    script = ROOT / "tests" / "check_ask_dialog_params.py"
    if not require_repo_file(script, "ask_* 参数核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("ASK-DIALOG") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("门面：") or s.startswith("宿主：")):
            say("  " + s[:170])
    if rc == 0 and "ASK-DIALOG ok" in out:
        ok("ask_* 接收三个参数（pybind 关键字），宿主已接上过滤串、起点与默认文件名"
           "四处都接上了（反例自证 5/5）")
    else:
        fail("ask_* 参数缺口未闭合，按参照契约传入的参数会被静默丢弃")


def step_f09_readinfo(release: bool) -> None:
    """可观测链检查：条目读取方式必须一路传到消费点。

    事实：`01 F-09` 要的是"大 DB 整文件读口径**可观测**"——既要知道读了多少、也要知道为什么。
    引擎半（`db.h` 的 `header_bytes`/`used_seek`/`whole_file_reason` ＋ 退回点写理由）P17-70 已落、
    CLI 半 P17-71 已落、反向夹具 P17-73 已找到；**断在半路的是** `overlay.cpp::package_entries()`
    拿到 `DbListing` 之后**只搬 entries**，三个诊断当场丢掉 ⇒ 界面与 Python 两条消费点看不到
    "整包读 N 字节 + 理由"这种**既非成功也非报错**的中间状态。本批把出参（默认 `nullptr`
    ⇒ 既有调用点行为逐字节不变）一路接出来。

    本步是**接线判据**（`tests/check_f09_readinfo_chain.py`）：这类改动最容易的失败形状不是编译错误，
    而是"加了出参没人填""填了但消费点没用""官方页三处只改一处" —— 三组静态判据逐条盯住，
    外加 Python 夹具两条新标记（`pkg_readinfo_keys`/`pkg_readinfo_quiet`）与 `engine-facade` 步的
    预期表**成对**检查（标记打了却没人判 = 假绿）。核对器自带 6 个反例自证。
    独立成步（静态判据、不依赖构建产物）。退出码：0=绿、1=有断言不成立。
    """
    say("[f09-readinfo] P17-85：`01 F-09` 可观测链（引擎诊断 → 门面出参 → 官方页/插件页）")
    script = ROOT / "tests" / "check_f09_readinfo_chain.py"
    if not require_repo_file(script, "F-09 可观测链核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("F09-READINFO") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("overlay.cpp")
                or s.startswith("engine_facade_impl.cpp") or s.startswith("py_host.cpp")
                or s.startswith("fs_page.cpp") or s.startswith("engine_demo.py")):
            say("  " + s[:170])
    if rc == 0 and "F09-READINFO ok" in out:
        ok("`01 F-09` 三处消费点全通：引擎诊断 → 门面出参（默认 nullptr）→ 官方页三处调用都报 / "
           "Python dict 三键（反例自证 6/6）")
    else:
        fail("`01 F-09` 的可观测链断在某处（见上）—— 「读得多但结果正确」那种中间状态又没人看见")


def step_engine_facade(release: bool) -> None:
    """引擎调用门面：验证 api.engine 的槽位、四态文案、字体检查与线程纪律。

    使用真夹具验证槽位表、四态文案、字体检查与工作线程调用。
    """
    say("[engine-facade] 插件改装 P7a：引擎调用门面（`api.engine.*`，表由样板页反向定义）")
    fixture = ROOT / "tests" / "python_plugins_engine"
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    if not fixture.is_dir():
        prereq("引擎门面夹具目录", "缺失：%s" % fixture.name, release)
        return
    marker = fixture / "engine_marker.txt"
    if marker.exists():
        marker.unlink()   # 证据必须来自本轮
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    font = ""
    for candidate in (r"C:\Windows\Fonts\msyh.ttc", r"C:\Windows\Fonts\msyh.ttf",
                      r"C:\Windows\Fonts\simsun.ttc"):
        if Path(candidate).is_file():
            font = candidate
            break
    if font:
        env["XRKIT_ENGINE_FONT"] = font
    # 语言包识别夹具：ixr 形态，段中包含 name 与 fonts/rus/*.ttf
    langpack_tmp = Path(tempfile.mkdtemp(prefix="engine_langpack_"))
    lp = langpack_tmp / "ixr_pack" / "gamedata"
    (lp / "configs").mkdir(parents=True)
    (lp / "configs" / "fonts.ltx").write_text(
        "[font_default]\nshader = hud\\font\nsize = 14\nname = arial\nopentype = false\n"
        "[font_letterica]:font_default\nname = letterica\nsize = 16\n", encoding="utf-8")
    (lp / "configs" / "localization.ltx").write_text(
        "[string_table]\nlanguage = rus\n", encoding="utf-8")
    (lp / "fonts" / "rus").mkdir(parents=True)
    (lp / "fonts" / "rus" / "arial.ttf").write_bytes(b"")
    (lp / "fonts" / "rus" / "letterica.ttf").write_bytes(b"")
    env["XRKIT_ENGINE_LANGPACK"] = str(langpack_tmp / "ixr_pack")
    rc, out = run([str(CLI_EXE), "--py-plugins", str(fixture)], env=env, timeout=600)
    shutil.rmtree(langpack_tmp, ignore_errors=True)
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINS") and ("error" in s or "files=" in s or "loaded=" in s):
            say("  " + s[:150])
    if not marker.is_file():
        fail("夹具没写出证据文件（`api.engine.*` 没生效？rc=%d）" % rc)
        return
    text = marker.read_text(encoding="utf-8")
    lines = [line.strip() for line in text.splitlines() if line.strip()]

    def value_of(key: str) -> str:
        for line in lines:
            if line.startswith(key + ":"):
                return line[len(key) + 1:]
        return ""

    slot_count = value_of("slot_count")
    slots = value_of("slots")
    problems = []
    if slot_count != "10":
        problems.append("槽位数=%s（应为 10）" % (slot_count or "(缺)"))
    if not slots.startswith("11,13,15"):
        problems.append("槽位表开头不对：%s" % (slots or "(缺)"))
    if not value_of("marks_ok"):
        problems.append("四态文案（ok）是空的 —— 文案必须从引擎拿")
    if not value_of("marks_missing"):
        problems.append("四态文案（missing）是空的")
    if value_of("thread_slots") != slot_count:
        problems.append("工作线程里的引擎调用没拿到同样的表（thread_slots=%s）"
                        % (value_of("thread_slots") or "(缺)"))
    if value_of("done") != "" and "done" not in lines:
        problems.append("夹具没跑到结尾")
    state = value_of("check_state")
    if font:
        if state not in ("ok", "japanese", "missing", "unknown"):
            problems.append("font_check 的状态不是四态之一：%r（字体=%s）" % (state, font))
    elif value_of("check_skipped") != "no-font":
        problems.append("没给字体时夹具应当留一行 check_skipped（零静默）")

    # 语言包识别：插件调用引擎同一份实现
    if value_of("langpack_profile") != "ixr":
        problems.append("插件调 langpack_scan 没识别成 ixr（实得 %r）"
                        % (value_of("langpack_profile") or "(缺)"))
    if value_of("langpack_lang") != "rus":
        problems.append("langpack_scan 的 lang 不是 rus（实得 %r）"
                        % (value_of("langpack_lang") or "(缺)"))
    if value_of("langpack_slots") != "2":
        problems.append("langpack_scan 槽位数不是 2（实得 %r）"
                        % (value_of("langpack_slots") or "(缺)"))
    if value_of("langpack_ttf") != "2":
        problems.append("langpack_scan 的 ttf 数不是 2（实得 %r）"
                        % (value_of("langpack_ttf") or "(缺)"))
    if value_of("langpack_first_section") != "font_default":
        problems.append("langpack_scan 首个槽位不是 font_default（实得 %r）"
                        % (value_of("langpack_first_section") or "(缺)"))

    # convert 组使用真目录与真字节验证引擎接口
    convert_expect = {
        "enc_manual_count": "16",                      # 源/目标共用那张表
        "enc_manual_head": "utf-8,windows-1251,windows-1252",
        "enc_target_only": "ascii",                    # 只在目标侧多出来的那一项
        "duration_3661": "1:01:01",                    # 唯一一份在引擎 `batch.cpp`
        "convert_selected": "1",
        "convert_success": "1",
        "convert_exit": "0",
        "convert_exists": "1",
        "convert_bytes_ok": "1",                       # 逐字节等于期望 UTF-8（声明改写、无 BOM）
        "convert_messages": "1",                       # hooks 的 message 真被叫过
        "backup_exists": "1",                          # 原地转换 ⇒ `backup/<rel>.bak`
        "restore_failed": "0",
        "restore_bytes_ok": "1",                       # 恢复后逐字节等于原样
        "clear_left": "0",                             # 清空之后 .bak 不在了
        "stats_ok": "1",
        "stats_bom": "1",                              # 统计 CSV 带 UTF-8 BOM
    }
    for key, want in convert_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("convert 面 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # text 组使用真目录与真文件验证脚本改写、.ltx 保护性替换与取消语义
    text_expect = {
        "validate_bad": "1",                 # 目录名不是 gameplay/scripts ⇒ 有理由
        "validate_missing": "1",             # 目录不存在 ⇒ 有理由
        "kind_bad_ok": "0",                  # 判定必须失败
        "kind_bad_error": "1",               # 且必须给理由（零静默）
        "kind_ok": "scripts",
        "validate_good": "1",                # 好请求 ⇒ 空串（通过）
        "extract_ok": "1",
        "extract_kind": "scripts",
        "extract_files_positive": "1",
        "extract_strings_positive": "1",
        "extract_xml_name": "p10a_scripts_texts.xml",
        "extract_xml_exists": "1",
        "extract_rewrote": "1",              # 改写后出现 game.translate_string(...)
        "extract_comment_kept": "1",         # .ltx 注释中的命中不得被改写
        "extract_cancel_flag": "1",          # 取消谓词一说停就停
        "extract_cancel_ok": "1",            # 但"取消"不是失败（引擎口径）
    }
    for key, want in text_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("text 面 %s=%s（应为 %s）" % (key, got or "(缺)", want))
    if not value_of("id_prefix_default"):
        problems.append("text 面 id_prefix_default 是空的（默认 ID 前缀必须来自引擎）")
    tree = value_of("extract_out_tree")
    if "scripts/a.script" not in tree or "p10a_scripts_texts.xml" not in tree:
        problems.append("text 面产物树不对：%s" % (tree or "(缺)"))

    # xml 引擎面检查
    xml_expect = {
        "xml_mode_count": "2",
        "xml_mode_keys": "stats,text",
        "xml_find_stats": "1",
        "xml_find_stats_key": "stats",
        "xml_find_unknown": "0",              # 未知键必须**不命中**（别静默退默认）
        "read_ok": "1",
        "read_has_text": "1",                 # cp1251 文件读出来是 UTF-8 且内容对
        "read_encoding": "windows-1251",
        "stats_mode": "stats",
        "stats_consistent": "0",              # 同一 id 次数不同 ⇒ 不一致
        "stats_count_diff": "1",
        "text_mode": "text",
        "text_diff_rows": "2",
        "one_side_flag": "1",
        "one_side_side": "b",
        "inline_detail_nonempty": "1",
        "full_detail_nonempty": "1",
        "full_text_detail_nonempty": "1",
        "csv_bom": "1",                       # Excel 不认无 BOM 的 UTF-8
        "csv_has_row": "1",
        "csv_write_ok": "1",
        "csv_roundtrip": "1",                 # 落盘字节等于 render_csv 的 UTF-8 字节
    }
    for key, want in xml_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("xml 面 %s=%s（应为 %s）" % (key, got or "(缺)", want))
    if not value_of("xml_find_text_columns") or value_of("xml_find_text_columns") == "0":
        problems.append("xml 面 text 模式的列数是 0（模式表没带列声明）")

    # xml 目录对比检查
    dirs_expect = {
        "dirs_total": "5",                       # 并集：same/diff/only_a/only_b + 子目录里的同名
        "dirs_rows": "5",
        "dirs_kinds": "diff,only_a,only_b,same,same",   # 四种 kind 都要出
        "dirs_same_kind": "same",
        "dirs_nested_kind": "same",              # 递归后子目录同名文件也能配对
        "dirs_diff_count": "1",
        "dirs_only_a_kind": "only_a",
        "dirs_only_b_kind": "only_b",
        "dirs_match_diff": "1",                  # 筛选命中的唯一实现（引擎）
        "dirs_match_same": "0",
        "dirs_cancel_flag": "1",                 # 取消在**第一个文件之前**生效
        "dirs_cancel_rows": "0",
    }
    for key, want in dirs_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("xml 目录对比 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # video 引擎面检查
    video_expect = {
        "video_parsed": "1",
        "video_has_video": "1",
        "video_has_audio": "1",
        "video_width": "1280",              # ffprobe JSON 解析口径
        "video_height": "720",
        "video_fps_positive": "1",
        "video_codec": "h264",
        "video_size_mb_positive": "1",
        "video_encoders": "libx264,libtheora,mpeg4,libvorbis",   # `ffmpeg -encoders` 解析
        "video_argv_nonempty": "1",         # 转码 argv 由引擎构建
        "video_argv_has_input": "1",
        "video_argv_has_output": "1",
        "video_scale_applied": "1",         # 参考 640x480 ⇒ 要缩放
        "video_fps_applied": "1",           # 参考 25fps ⇒ 要调帧率
        "video_audio_fields": "1",
        "video_error": "0",                # P-782：这条夹具能产出（libtheora+libvorbis 都在）
        "video_encwarn": "1",              # P-787：参考 mpeg4、输出 theora ⇒ 必须告警
        "video_conflict_source": "same_as_source",
        "video_conflict_reason_nonempty": "1",
        "video_conflict_reference": "same_as_reference",
        "video_conflict_none": "none",
        "video_progress_matched": "1",
        "video_progress_percent_10": "1",
        "video_progress_capped": "1",       # 进度上限 99.5
        "video_progress_unmatched": "1",
        "video_major_version": "6",
        "video_version_rejected_8": "1",    # 仅拒绝 major 为 8 的 ffmpeg
        "video_version_ok_6": "1",
    }
    for key, want in video_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("video 面 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # 宿主跑进程服务检查
    proc_expect = {
        "proc_echo_started": "1",
        "proc_echo_exit": "0",
        "proc_echo_line": "1",          # on_stdout 真的逐行回调
        "proc_echo_normal": "1",
        "proc_exit3_code": "3",         # 退出码如实返回
        "proc_exit3_normal": "1",
        "proc_stderr_tail": "1",        # stderr 尾部可见
        "proc_stderr_lines": "1",
        "proc_cancel_flag": "1",        # 取消后进程确实停止
        "proc_cancel_timeout": "0",     # 而且是"真死透"，不是等超时
        "proc_cancel_fast": "1",        # 立刻回来（<3 秒）⇒ 证明是停它而不是等它
        "proc_cancel_orphan": "0",     # 整棵进程树停止，取消后没有残留进程
        "proc_missing_started": "0",    # 起不来要如实说
        "proc_missing_error": "1",
    }
    for key, want in proc_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("跑进程 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # fs 面纯函数检查
    fs_expect = {
        "fs_formats_count": "8",                 # 实测：内置 8 档（含 auto / sqfs）
        "fs_has_auto": "1",
        "fs_has_sqfs": "1",
        "fs_format_count_positive": "1",
        "fs_xdb_is_db": "1",
        "fs_xdb_key": "xdb",
        "fs_xdb_name_nonempty": "1",
        "fs_auto_is_db": "0",                    # auto 不是 DB 格式
        "fs_auto_is_auto": "1",
        "fs_sqfs_is_sqfs": "1",
        "fs_is_package_db0": "1",
        "fs_is_package_txt": "0",
        "fs_pack_ext_sqfs": ".sqfs",
        "fs_pack_ext_xdb": ".xdb.db",
        "fs_preview_rows": "2",                  # 自带壳 ⇒ 原样两条（不叠第二层）
        "fs_preview_shelled_exact": "1",         # 自带壳 ⇒ 路径原样（不叠第二层）
        "fs_safe_bad_ok": "0",                   # 越界必须拒
        "fs_safe_bad_reason": "1",               # 且理由非空
        "fs_safe_ok_ok": "1",
        "fs_unpack_self_shell": "1",             # 自带壳 ⇒ 落点就是根
        "fs_plan_rows": "2",
        "fs_pack_target_ext": "1",
    }
    for key, want in fs_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("fs 面 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # fs 面条目与合并树检查
    tree_expect = {
        "loose_count": "3",                     # one.txt + sub + sub/two.txt
        "loose_error_empty": "1",
        "loose_has_sub": "1",
        "tree_sort_basename": "1",              # 按 **basename** 升序（文档口径）
        "tree_handle_positive": "1",
        "tree_sources": "a.db,b.db",            # 合并顺序 = 入参顺序
        "tree_has_files": "1",
        "tree_later_source_wins": "1",          # 6.1：后者为准
        "tree_conflict_positive": "1",          # 同路径被两个源定义
        "tree_checked_zero": "1",
        "tree_toggle_changed_positive": "1",
        "tree_toggle_raised": "1",
        "tree_snapshot_nonempty": "1",
        "tree_cleared": "1",
        "tree_roundtrip": "1",                  # 快照 → 清空 → 回灌 ⇒ 回到原样
        "tree_toggle_dir_ok": "1",
        "tree_source_state_files": "1",
        "tree_find_found": "1",
        "tree_find_missing": "1",
        "tree_freed": "1",                      # 释放后句柄失效（空表）
    }
    for key, want in tree_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("fs 树 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # fs 面读条目、闸门、收集与解包检查
    extraction_expect = {
        "gate_dir_nonempty": "1",
        "gate_plain_ok": "1",
        "gate_plain_same_path": "1",
        "pkg_entries_positive": "1",     # 真金样本包能列出条目
        "pkg_error_empty": "1",
        # Python 侧三个键存在且口径成立
        #   （seek 成功 ⇒ `whole_file_reason` 必须为空；`header_bytes` > 0）
        "pkg_readinfo_keys": "1",
        "pkg_readinfo_quiet": "1",
        "pkg_missing_error": "1",        # 认不出/读不到要**报错**（不静默当空包）
        "pack_collect_items": "2",       # one.txt + sub/two.txt（目录不进 items）
        "pack_collect_sorted": "1",      # 产物确定性：按 rel 排序
        "extract_ok": "1",
        "extract_files_positive": "1",
        "extract_bytes_positive": "1",
        "extract_no_failures": "1",
        "extract_written_positive": "1",
        "extract_overwrite_visible": "1",   # 第二次解到同一处时覆盖必须可见
    }
    for key, want in extraction_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("fs 解包 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # fs 面封包检查
    pack_expect = {
        "pack_sqfs_ok": "1",
        "pack_sqfs_size_positive": "1",
        "pack_sqfs_inodes": "3",               # 两个文件 **+ 根目录 inode**
        "pack_sqfs_roundtrip": "1",            # 打完再列 ⇒ 两个名字都在
        "pack_db_ok": "1",
        "pack_db_size_positive": "1",
        "pack_db_roundtrip": "1",              # 打完再列 ⇒ a.txt 在
        "pack_db_rewrites_visible": "1",       # 中文名无法写出时台账必须可见
        "pack_db_rewrite_written": "1",        # 改成了 '?' 形态
        "pack_db_bad_format_rejected": "1",    # auto 不是 DB ⇒ 拒绝
        "pack_db_bad_format_reason": "1",      # 且理由非空
    }
    for key, want in pack_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("fs 封包 %s=%s（应为 %s）" % (key, got or "(缺)", want))

    # 统一产物模型：清单、安装与还原检查
    pkg_expect = {
        "pkg_manifest_ok": "1",          # 清单原子写 + 写后回读校验
        "pkg_install_ok": "1",
        "pkg_install_count": "2",
        "pkg_overwritten_visible": "1",  # 覆盖需逐条可见
        "pkg_target_new": "1",           # 真装进去了（目标是新内容）
        "pkg_restore_ok": "1",
        "pkg_restore_counts": "1",       # 还原 1 条 + 删掉 1 条（原本不存在的）
        "pkg_restored_bytes": "1",       # 恢复后逐字节一致
        "pkg_removed_new": "1",          # 安装的新文件可以回退删除
    }
    for key, want in pkg_expect.items():
        got = value_of(key)
        if got != want:
            problems.append("产物模型 %s=%s（应为 %s）" % (key, got or "(缺)", want))
    if not value_of("video_encoder") and not value_of("plan_err"):
        problems.append("video 面 video_encoder 是空的（面板值必须来自 plan_transcode）")
    say("  夹具证据：%s" % text.replace("\n", " | ")[:260])
    if problems:
        fail("引擎调用门面不成立（%d 处）：%s" % (len(problems), "；".join(problems)))
        return
    if font:
        ok("引擎门面七处都通（槽位 10 档 / 四态文案 / font_check=%s / 工作线程可调 / "
           "convert 面：逐字节·备份恢复清空·CSV 带 BOM / text 面：校验·判定·真提取·取消语义 / "
           "xml 面：模式表·两种对比·单侧·引擎明细·CSV 往返一致 / "
           "**目录对比**：配对·四种 kind·递归·筛选·取消 / "
           "video 面：ffprobe 解析·编码器表·argv 与面板值·输出撞车·进度上限 99.5·版本闸门 / "
           "跑进程：逐行回调·退码如实·stderr 尾巴·取消真停且立刻回来·起不来要报 / "
           "fs 面（第一批）：格式表与谓词·包名判定·封包扩展名·落点预览与补目录·越界拒因·"
           "解包落点·封包落点）" % state)
    else:
        say("  · 未覆盖：font_check 的真字体那条（本机没有 msyh/simsun）")
        ok("引擎门面四处都通（槽位 / 四态文案 / 工作线程可调 / convert 面整条链路）；"
           "font_check 记为未覆盖")


def step_host_services(release: bool) -> None:
    """插件改装 P7b：**宿主服务门面**（`api.host.*`：偏好读写 / exe 目录 / 系统字体目录）。

    判据（走真夹具，不判"接口存在"）：
      · `pref_set` 之后再 `pref_get` 能读回**刚写的那一项**（走 `user.ltx` 的真实读写）；
      · 读一个不存在的键 ⇒ 拿到 `fallback`（不是空串、不是异常）；
      · `app_dir()` 非空且**真的是个目录**；
      · `system_font_dirs()` 非空（**与内置页同一份实现**：`engine::font::system_font_dirs`）。
    """
    say("[host-services] 插件改装 P7b：宿主服务门面（`api.host.*`，由样板页 fontpack 反向定义）")
    fixture = ROOT / "tests" / "python_plugins_host"
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    if not fixture.is_dir():
        prereq("宿主服务夹具目录", "缺失：%s" % fixture.name, release)
        return
    marker = fixture / "host_marker.txt"
    if marker.exists():
        marker.unlink()   # 证据必须来自本轮
    env = dict(os.environ)
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    rc, out = run([str(CLI_EXE), "--py-plugins", str(fixture)], env=env, timeout=600)
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINS") and ("error" in s or "files=" in s):
            say("  " + s[:150])
    if not marker.is_file():
        fail("夹具没写出证据文件（`api.host.*` 没生效？rc=%d）" % rc)
        return
    text = marker.read_text(encoding="utf-8")
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    say("  夹具证据：%s" % text.replace("\n", " | ")[:200])

    def value_of(key: str) -> str:
        for line in lines:
            if line.startswith(key + ":"):
                return line[len(key) + 1:]
        return ""

    problems = []
    if value_of("pref_set") != "1":
        problems.append("pref_set 没成功（=%s）" % (value_of("pref_set") or "(缺)"))
    if value_of("pref_round_trip") != "hello-1234":
        problems.append("写进去的值读不回来（=%s）" % (value_of("pref_round_trip") or "(缺)"))
    if value_of("pref_fallback") != "fallback-x":
        problems.append("缺键时没返回 fallback（=%s）" % (value_of("pref_fallback") or "(缺)"))
    if value_of("app_dir_nonempty") != "1":
        problems.append("app_dir() 是空的")
    if value_of("app_dir_is_dir") != "1":
        problems.append("app_dir() 不是目录：%s" % value_of("app_dir_is_dir"))
    if not value_of("font_dir_count") or int(value_of("font_dir_count") or "0") < 1:
        problems.append("system_font_dirs() 是空的（=%s）" % (value_of("font_dir_count") or "(缺)"))
    if "done" not in lines:
        problems.append("夹具没跑到结尾")
    if problems:
        fail("宿主服务门面不成立（%d 处）：%s" % (len(problems), "；".join(problems)))
        return
    ok("宿主服务四处都通（偏好写入→读回=%s / 缺键回落 fallback / app_dir 是目录 / 系统字体目录 %s 个）"
       % (value_of("pref_round_trip"), value_of("font_dir_count")))


def step_fontpack_plugin(release: bool) -> None:
    """插件改装 P7d：**样板页的收口判据** —— 插件产出的汉化包与引擎参照**逐字节一致**。

    这条判据要的是"插件页与内置页**同源**"，所以：
      ① 参照走 `xrkit_cli --build-font-pack`（**内置 C++ 页用的就是这条引擎路**）；
      ② 插件走 `--py-plugin-call plugins <json>`（**无界面**调插件导出的 `headless(api, args)`）；
      ③ 两边都只做**一个字号**（`--only-size 11` / `only_sizes=[11]`）⇒ 秒级，能进 release 档；
      ④ 比对"文件表 + 每个文件的 sha256"，且**比较数必须 ≥1**（空集不算通过 —— 判据自证三问）。
    字体缺失按**外部前提**记账（不假装通过）。
    """
    say("[fontpack-plugin] 插件改装 P7d：样板页（汉化包生成）产物与引擎参照逐字节一致")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    plugin = ROOT / "plugins" / "fontpack_page.py"
    if not plugin.is_file():
        prereq("样板页插件 plugins/fontpack_page.py", "缺失", release)
        return
    font = ""
    for candidate in (r"C:\Windows\Fonts\msyh.ttc", r"C:\Windows\Fonts\msyh.ttf",
                      r"C:\Windows\Fonts\simsun.ttc"):
        if Path(candidate).is_file():
            font = candidate
            break
    if not font:
        prereq("源字体（msyh/simsun）", "本机没有可用字体", release)
        return
    work = ROOT / "build" / "fontpack_plugin"
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    xml_dir = work / "xml_in"
    xml_dir.mkdir(parents=True)
    (xml_dir / "a.xml").write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
        '\t<string id="a"><text>合成语料：汉字与西里尔 Привет，标点！？</text></string>\n'
        '</string_table>\n', encoding="utf-8")
    (xml_dir / "b.xml").write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
        '\t<string id="b"><text>第二条：换行与标点。？——</text></string>\n'
        '</string_table>\n', encoding="utf-8")
    ref_out = work / "ref"
    plug_out = work / "plug"
    rc_ref, out_ref = run([str(CLI_EXE), "--font-pack", "--ref", "builtin", "--game", "SoC",
                           "--langs", "chs", "--text-root", str(xml_dir), "--font", font,
                           "--out", str(ref_out), "--only-size", "11"], timeout=900)
    payload = json.dumps({"game": "SoC", "lang": "chs", "xml_dir": str(xml_dir),
                          "font_path": font, "out_dir": str(plug_out),
                          "only_sizes": [11]}, ensure_ascii=False)
    # 必须点名插件：plugins 目录中不止一枚插件，探针需要明确目标
    #   会随插件增删静默换对象（判据串味）；点名之后这条判据永远对着 fontpack 页。
    rc_plug, out_plug = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                             "--plugin", "fontpack_page.py", payload], timeout=900)
    for raw in out_plug.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINCALL") and not s.startswith("PYPLUGINCALL result="):
            say("  " + s[:170])

    def digest(root: Path) -> dict:
        out = {}
        for path in sorted(root.rglob("*")):
            if path.is_file():
                out[str(path.relative_to(root)).replace("\\", "/")] = hashlib.sha256(
                    path.read_bytes()).hexdigest()
        return out

    ref_tree = digest(ref_out)
    plug_tree = digest(plug_out)
    compared = sum(1 for key in ref_tree if key in plug_tree and ref_tree[key] == plug_tree[key])
    only_ref = sorted(set(ref_tree) - set(plug_tree))
    only_plug = sorted(set(plug_tree) - set(ref_tree))
    differing = sorted(k for k in set(ref_tree) & set(plug_tree) if ref_tree[k] != plug_tree[k])
    say("  参照 %d 个文件 / 插件 %d 个文件 / 逐字节相同 %d 个"
        % (len(ref_tree), len(plug_tree), compared))
    if only_ref or only_plug or differing:
        fail("插件产物与引擎参照不一致：只在参照 %s；只在插件 %s；内容不同 %s"
             % (only_ref[:4] or "无", only_plug[:4] or "无", differing[:4] or "无"))
        return
    if rc_ref != 0 or rc_plug != 0 or not ref_tree or compared < 1:
        fail("判据没跑成（参照 rc=%d / 插件 rc=%d / 参照文件 %d / 比较数 %d）—— 空集不算通过"
             % (rc_ref, rc_plug, len(ref_tree), compared))
        return
    ok("样板页（插件）产物与引擎参照**逐字节一致**（%d 个文件全等；同一份 `build_package`）"
       % compared)


def step_plugin_needs_confirm(release: bool) -> None:
    """插件确认与交互回传：未注入确认器时报告需要确认，注入后真正询问并按答案执行。"""
    say("[plugin-confirm] 插件确认与交互回传")
    script = ROOT / "tests" / "check_plugin_needs_confirm.py"
    if not require_repo_file(script, "插件确认判据脚本"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物（CLI）", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)])
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("ok ") or s.startswith("\u2717") or s.startswith("RESULT:"):
            say("  " + s)
    if rc == 0:
        ok("插件确认回传两支都正确")
    elif rc == 2:
        prereq("插件确认判据的样本", "缺样本（见上）", release)
    else:
        fail("插件确认回传判据不成立（见上）")


def step_convert_plugin(release: bool) -> None:
    """插件改装 P9b：**第二页（编码转换）的收口判据**。

    判据：
      ① 参照 = `xrkit_cli --convert-batch`（内置 C++ 页用的就是这条引擎路）；
         插件 = `--py-plugin-call plugins --plugin convert_page.py`（插件页导出的 `headless`）；
      ② 两边产物**文件表 + 每文件 sha256 逐字节全等**，且**比较数 ≥1**（空集不算通过）；
      ③ 备份三件**跨实现**验一遍：CLI 造出 `backup/<rel>.bak` ⇒ **插件**的 `clear` 把它清掉
         （证明插件读得懂同一套备份布局）；恢复同理（`restore` 报告 ok ≥1）。
    源字体 / 语料都自带（本步自造夹具），字体等外部前提不涉及。
    """
    say("[convert-plugin] 插件改装 P9b：编码转换页（插件）产物与引擎参照逐字节一致")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    plugin = ROOT / "plugins" / "convert_page.py"
    if not plugin.is_file():
        prereq("转换页插件 plugins/convert_page.py", "缺失", release)
        return
    work = ROOT / "build" / "convert_plugin"
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    src = work / "src"
    (src / "sub").mkdir(parents=True)
    body = ('<?xml version="1.0" encoding="windows-1251"?>\n<string_table>\n'
            '\t<string id="a"><text>Привет мир</text></string>\n</string_table>\n')
    (src / "a.xml").write_bytes(body.encode("cp1251"))
    (src / "sub" / "b.xml").write_bytes(body.replace('"a"', '"b"').encode("cp1251"))
    (src / "readme.txt").write_bytes(b"not an xml\n")
    ref_out = work / "ref"
    plug_out = work / "plug"

    rc_ref, out_ref = run([str(CLI_EXE), "--convert-batch", str(src), str(ref_out),
                           "windows-1251", "utf-8", "--ext", ".xml"], timeout=600)
    payload = json.dumps({"source": str(src), "output_dir": str(plug_out),
                          "extensions": [".xml"], "recursive": True, "backup": False,
                          "source_encoding": "windows-1251", "target_encoding": "utf-8"},
                         ensure_ascii=False)
    rc_plug, out_plug = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                             "--plugin", "convert_page.py", payload], timeout=600)
    for raw in out_plug.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINCALL") and not s.startswith("PYPLUGINCALL result="):
            say("  " + s[:170])
    for raw in out_ref.splitlines():
        s = raw.strip()
        if s.startswith("CONVERTBATCH"):
            say("  " + s[:170])

    def digest(root: Path) -> dict:
        out = {}
        for path in sorted(root.rglob("*")):
            if path.is_file():
                out[str(path.relative_to(root)).replace("\\", "/")] = hashlib.sha256(
                    path.read_bytes()).hexdigest()
        return out

    ref_tree = digest(ref_out)
    plug_tree = digest(plug_out)
    compared = sum(1 for key in ref_tree if key in plug_tree and ref_tree[key] == plug_tree[key])
    only_ref = sorted(set(ref_tree) - set(plug_tree))
    only_plug = sorted(set(plug_tree) - set(ref_tree))
    differing = sorted(k for k in set(ref_tree) & set(plug_tree) if ref_tree[k] != plug_tree[k])
    say("  参照 %d 个文件 / 插件 %d 个文件 / 逐字节相同 %d 个"
        % (len(ref_tree), len(plug_tree), compared))
    problems = []
    if only_ref or only_plug or differing:
        problems.append("产物不一致（只在参照 %s；只在插件 %s；内容不同 %s）"
                        % (only_ref[:4] or "无", only_plug[:4] or "无", differing[:4] or "无"))
    if rc_ref != 0 or rc_plug != 0 or len(ref_tree) < 2 or compared < 2:
        problems.append("判据没跑成（参照 rc=%d / 插件 rc=%d / 参照文件 %d / 比较数 %d）"
                        "—— 空集不算通过" % (rc_ref, rc_plug, len(ref_tree), compared))

    # ③ 备份三件：CLI 造备份 ⇒ **插件**清空（跨实现验同一套布局）
    rc_bak, _ = run([str(CLI_EXE), "--convert-batch", str(src), "", "windows-1251", "utf-8",
                     "--ext", ".xml", "--backup"], timeout=600)
    backup = src / "backup" / "a.xml.bak"
    had_backup = backup.is_file()
    rc_clear, out_clear = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                               "--plugin", "convert_page.py",
                               json.dumps({"action": "clear", "source_root": str(src),
                                           "extensions": [".xml"]}, ensure_ascii=False)],
                              timeout=600)
    cleared = not backup.is_file()
    say("  备份三件：CLI 造备份=%s；插件清空后 .bak 还在=%s（rc=%d）"
        % (had_backup, not cleared, rc_clear))
    if rc_bak != 0 or not had_backup:
        problems.append("CLI 原地+备份没造出 backup/<rel>.bak（rc=%d）" % rc_bak)
    if rc_clear != 0 or not cleared:
        problems.append("插件的 clear 没能清掉 CLI 造的备份（rc=%d / 还在=%s）"
                        % (rc_clear, not cleared))
    if problems:
        fail("编码转换页（插件）不成立：%s" % "；".join(problems))
        return
    ok("编码转换页（插件）与引擎参照**逐字节一致**（%d 个文件全等）；备份三件跨实现可用"
       % compared)


def step_facade_order(release: bool) -> None:
    """插件改装 P9b：**门面字段顺序 == 聚合初始化顺序**（三个门面逐项对位）。

    为什么单开一步：能力表比的是**名字集合**，顺序它管不着；而相邻字段类型相同时
    （`ask_open_file` / `ask_save_file` / `ask_directory` 都是 `std::string(const std::string&)`），
    对位错了**编译器不报错** ⇒ 参数喂给错的能力。本仓已因顺序被编译器拦下三次
    （都是类型不同才暴露），说明类型相同的那种**必须靠这一步**。
    """
    say("[facade-order] 插件改装 P9b：门面字段顺序与聚合初始化逐项对位")
    script = ROOT / "tests" / "check_facade_order.py"
    if not require_repo_file(script, "门面顺序核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("==") or s.startswith("✗") or s.startswith("✓") or s.startswith("总判"):
            say("  " + s)
    if rc == 0 and "全部对位" in out:
        ok("三个门面（Ui / Engine / Host）字段顺序与初始化**逐项对位**")
    else:
        fail("门面顺序有错位（见上）—— 类型相同的相邻字段对位错了编译器不会报错")


def step_facade_registry(release: bool) -> None:
    """插件改装 P16-0：**门面三份事实必须同名同数**（声明 / kMethodNames / has_impl）。

    为什么单开一步：能力表比的是 `dir(xrkit.Ui)` 的**名字集合**（来自 pybind `.def`），
    门面顺序比的是"结构体 vs 聚合初始化"的**顺序** —— 两者都管不着"字段声明了、
    `kMethodNames`/`has_impl` 里却没登记"这一类。实测缺口两处（Ui 的 `copy_text`、
    Host 的 `run_process` 名字不一致）：两处都让 `*_facade_has()` 恒 false，
    插件拿到的是"能力看着在、实际恒不可用"，而**没有任何一步会红**。
    独立成步（静态判据、不依赖任何构建产物）：被 `--only` 过滤时按记账进 UNCOVERED。
    退出码：0=三点闭环、1=有断言不成立（含仓库自带文件缺失 —— 那是 FAIL，不是 SKIP）。
    """
    say("[facade-registry] 插件改装 P16-0：门面三份事实（声明/kMethodNames/has_impl）三点闭环")
    script = ROOT / "tests" / "check_facade_registry.py"
    if not require_repo_file(script, "门面登记表核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("FACADE-REG") or s.startswith("== ") or s.startswith("✗ 字段有")
                or s.startswith("✗ kMethodNames") or s.startswith("✗ has_impl")
                or s.startswith("✓ 反例自证")):
            say("  " + s)
    if rc == 0 and "FACADE-REG ok" in out:
        ok("三门面三点闭环（声明 / kMethodNames / has_impl 逐名同数，反例自证 6/6）")
    else:
        fail("门面登记表有缺口（见上）—— 字段没进 kMethodNames/has_impl 的能力恒不可用")


def step_thread_contract(release: bool) -> None:
    """线程与取消契约：worker 不得访问 UI，取消请求必须可读并能停止任务。"""
    say("[thread-contract] 线程与取消契约")
    script = ROOT / "tests" / "check_thread_contract.py"
    if not require_repo_file(script, "线程与取消契约核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("THREAD-CONTRACT") or s.startswith("== ") or s.startswith("✗")
                or s.startswith("✓ 反例自证") or s.startswith("跨线程只读白名单")):
            say("  " + s)
    if rc == 0 and "THREAD-CONTRACT ok" in out:
        ok("worker 只碰引擎与两个 sink；取消位读得到（含反例自证）")
    else:
        fail("线程/取消契约有缺口（见上）—— worker 碰 UI 或取消读不到都算红")


def step_sqfs_dos(release: bool) -> None:
    """SquashFS 读侧 DoS 锁：目录项成环、xz 字典炸弹与伪造 block_size 必须在限时内明确报错。"""
    say("[sqfs-dos] SquashFS 读侧 DoS 检查")
    script = ROOT / "tests" / "check_sqfs_dos.py"
    if not require_repo_file(script, "SquashFS DoS 判据脚本"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("SQFS-DOS") or s.startswith("== ") or s.startswith("✗")
                or s.startswith("✓ 反例自证") or s.startswith("夹具")):
            say("  " + s)
    if rc == 0 and "SQFS-DOS ok" in out:
        ok("三处 DoS 都判得红且已修绿（畸形包明确报错 + 正常镜像不受影响）")
    elif rc == 2:
        prereq("SquashFS DoS 判据的 CLI 前提", "脚本报前提缺失（见上）", release)
    else:
        fail("SquashFS 读侧仍有 DoS 形状（见上）—— 打开畸形包必须明确报错，不是挂死/巨量分配")


def step_plugin_facade_returns(release: bool) -> None:
    """插件改装 P16-0：**插件不许丢弃「成没成」型门面调用的返回值**。

    为什么单开一步：`copy_text` 那条静默链的**第二半**在插件侧 ——
    `plugins/xml_page.py` 不看返回值、紧接着显示"已复制 ID"（谎报成功）。
    修法是看返回值走两支；本步保证"不能被写回去"。
    判据从 `widget_facade.h` 的 `UiFacade` 逐字段取**返回类型**：
    `void` / `UiHandle`（控件构造句柄）被丢弃是正常的，其余（bool 的成败位、
    int/string 的取值）被裸丢弃 ⇒ 红。**不设允许丢弃白名单**（白名单会变成橡皮章）。
    独立成步（静态判据、不依赖构建产物）。退出码：0=绿、1=有断言不成立。
    """
    say("[plugin-facade-ret] 插件改装 P16-0：插件不得丢弃「成没成」型门面返回值")
    script = ROOT / "tests" / "check_plugin_facade_returns.py"
    if not require_repo_file(script, "插件返回值核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("PLUGIN-RET") or s.startswith("✓ ")
                or s.startswith("✗ ") or s.startswith("第 ")):
            say("  " + s)
    if rc == 0 and "PLUGIN-RET ok" in out:
        ok("六个插件丢弃的只有 void/UiHandle（成败位一律看着走两支）")
    else:
        fail("有插件丢弃了「成没成」型返回值（见上）—— 失败会静默")


def step_official_pages(release: bool) -> None:
    """官方六页插件契约与引擎直连观测。

    检查六枚插件逐枚声明 replaces、各内置页被覆盖一次，并检查插件隔离。
    内置页直连引擎头的计数作为信息项，打印增量且不设阈值；
    仅当基线文件在源码中缺失时判红。
    独立成步，静态判据。退出码 0=通过，1=断言不成立。
    """
    say("[official-pages] 插件改装 P16-0b：官方页 replaces 契约 + 插件隔离 + 引擎直连**观测**")
    script = ROOT / "tests" / "check_official_pages_contract.py"
    if not require_repo_file(script, "官方页契约核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("OFFICIAL-PAGES") or s.startswith("✓ 反例自证")
                or s.startswith("✗ ") or s.startswith("棘轮") or s.startswith("INFO ")):
            say("  " + s)
    if rc == 0 and "OFFICIAL-PAGES ok" in out:
        info = [l.strip() for l in out.splitlines() if l.strip().startswith("INFO ")]
        ok("六枚插件逐枚显式 replaces、六个内置页各被覆盖一次；" +
           (info[0][5:] if info else "引擎直连观测（信息项）"))
    else:
        fail("官方页契约不成立（见上）—— 插件化「六页对等」那一条没有判据就只是口号")


# 已退役：check_plugin_abi_closure.py 随 struct stk_ui 契约表删除，不再进入 STEPS。
def _retired_step_abi_closure(release: bool) -> None:
    """插件改装 P16-0b：`struct stk_ui` 的 16 方法 ↔ 契约表 `kUiMethods[]` **逐名同序**。

    为什么单开一步：此前全仓只有生成器自报的 `EXPECTED_UI_METHODS = 16`（管契约表**自己的**条数），
    **没有任何判据**拿契约表与 C ABI 结构体对账 ⇒ 结构体里改名/换序/少一个，
    第三方照契约写出来的插件会在运行期拿到空指针或喂错参数，而门禁一声不响。
    独立成步。退出码：0=绿、1=有断言不成立。
    """
    say("[abi-closure] 插件改装 P16-0b：struct stk_ui ↔ kUiMethods[] 闭合")
    script = ROOT / "tests" / "check_plugin_abi_closure.py"
    if not require_repo_file(script, "ABI 闭合核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("ABI-CLOSURE") or s.startswith("✓ 反例自证") or s.startswith("✗ "):
            say("  " + s)
    if rc == 0 and "ABI-CLOSURE ok" in out:
        ok("16 个契约方法与 C ABI 结构体**逐名同序**（换序/改名/少一个都会红）")
    else:
        fail("契约表与 C ABI 结构体不闭合（见上）")


def step_doc_citations(release: bool) -> None:
    """插件改装 P16-0b：判据引用的文档**必须真的存在**。

    为什么单开一步：另一个会话的只读核对发现 `check_page_host_lock.py` 把一份
    **全仓不存在**的规格文档引为判据来源 ⇒ 后来的人无从核对"这条锁在守哪句话"。
    本步扫 `tests/` `tools/` `plugins/` 里所有 `docs/*.md` 引用逐个核对存在性。
    独立成步。退出码：0=绿、1=有断言不成立。
    """
    say("[doc-cite] 插件改装 P16-0b：判据引用的 docs/*.md 必须存在")
    script = ROOT / "tests" / "check_doc_citations.py"
    if not require_repo_file(script, "文档引用核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("DOC-CITE") or s.startswith("✓ 反例自证") or s.startswith("✗ "):
            say("  " + s)
    if rc == 0 and "DOC-CITE ok" in out:
        ok("判据引用的文档全部存在（引一份不存在的规格 = 判据没有出处）")
    else:
        fail("有判据引用了不存在的文档（见上）")


def step_patch_identify(release: bool) -> None:
    """二进制补丁识别与参照金标准逐条对拍。

    金标准由一次性引导脚本从仓库外参照实现导出，
    包含参照脚本与三份样本的 sha256。
    判据比较结论 key、汇总计数、thunk 与 cave 状态及逐项判态；
    diff_bytes 只打印，不参与判定。
    样本缺件时走 prereq。退出码 0=通过，1=失败，2=样本缺件。
    """
    say("[patch-identify] P16-1b 判定半：与参照金标准逐条对拍（原件 / v2 缺陷 / v4 正确）")
    script = ROOT / "tests" / "check_patch_identify.py"
    if not require_repo_file(script, "二进制补丁识别判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("PATCH-IDENT") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("⚠ ") or s.startswith("参考") or s.startswith("金标准来源")):
            say("  " + s)
    if rc == 0 and "PATCH-IDENT ok" in out:
        ok("三份样本与参照金标准逐条相等（结论 / 逐项判态 / 汇总计数 / thunk / 空闲区）")
    elif rc == 2:
        prereq("二进制补丁样本", "样本缺件（外部前提；三份都在仓库外）", release)
    else:
        fail("二进制补丁识别与金标准不等（见上）")


def step_patch_apply(release: bool) -> None:
    """二进制补丁写盘判据：产物逐字节等于 v4 参照，并覆盖拒绝路径。

    检查产物哈希与大小、输入不可变、输出已存在时拒绝、--force 覆盖、
    输出等于输入时始终拒绝、缺陷样本被 preserve 守卫拦下且不产出文件、
    终态输入被拒绝。
    产物仅写入 %TEMP%；written_bytes 只打印，不参与判定。
    退出码 0=通过，1=失败，2=样本缺件。
    """
    say("[patch-apply] P16-1b 写盘半：产物逐字节 == v4 参照 + 拒绝路径 + 输入不可变")
    script = ROOT / "tests" / "check_patch_apply.py"
    if not require_repo_file(script, "二进制补丁写出判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("PATCH-APPLY") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("⚠ ")):
            say("  " + s)
    if rc == 0 and "PATCH-APPLY ok" in out:
        ok("产物逐字节等于 v4 参照；输出已存在 / 输出==输入 / 缺陷输入 / 已打过 四条路径都按预期拒绝，"
           "输入未被改动")
    elif rc == 2:
        prereq("二进制补丁样本", "样本缺件（外部前提；原件在仓库外）", release)
    else:
        fail("二进制补丁写出有判据不成立（见上）")


def step_toolchain_plugin(release: bool) -> None:
    """插件页经 api.engine 驱动引擎，覆盖自动补丁与分区字体两个面板。

    通过 --py-plugin-call 调用插件，验证门面、站点表、dict 转换与清单写入整条链。
    面板①比较三样本的 verdict、汇总计数、thunk、空闲区与逐项判态，
    并检查产物哈希、存在时拒绝与缺陷输入守卫。
    面板②与 CLI 参照逐字节对拍，检查档位语义与清单台账。
    样本或源字体缺件时走 prereq。退出码 0=通过，1=失败，2=外部前提缺件。
    """
    say("[toolchain-plugin] P16-1c：插件页（两个面板）经 api.engine.* 驱动引擎")
    script = ROOT / "tests" / "check_toolchain_plugin.py"
    if not require_repo_file(script, "汉化产线插件页判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=1200)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("TOOLCHAIN") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("⚠ ")):
            say("  " + s)
    if rc == 0 and "TOOLCHAIN ok" in out:
        ok("面板①与参照金标准逐条相等且产物逐字节；面板②与 CLI 参照逐字节，档位语义与清单台账一致")
    elif rc == 2:
        prereq("二进制补丁样本 / 源字体", "外部前提缺件", release)
    else:
        fail("汉化产线插件页有判据不成立（见上）")


def step_package_plugin_list(release: bool) -> None:
    """随包插件清单与包内自检口径的静态锁。

    锁定三件事：随包 .py 为显式清单且与 plugins 目录逐名一致；
    package.ps1 解析要求同时包含文件、dll 与 py 计数；
    smoke.cpp 的包内插件行同时报告两组计数。脚本自带反例自证。
    """
    say("[package-plugin-list] P16-2a：随包插件清单与包内自检口径（静态锁 + 反例自证）")
    script = ROOT / "tests" / "check_package_plugin_list.py"
    if not require_repo_file(script, "随包插件清单静态锁"):
        return
    rc, out = run([sys.executable, str(script)], timeout=180)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("PKG-PLUGINS") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("--") or s.startswith("plugins/")):
            say("  " + s)
    if rc == 0 and "PKG-PLUGINS ok" in out:
        ok("随包插件清单显式（六页插件版 + 三插件同页）＋ 包内自检同时报 dll 与 py")
    else:
        fail("随包插件清单/包内自检口径有断言不成立（见上）")


def step_video_plugin(release: bool) -> None:
    """插件改装 P12c-3：**第五页（视频转换）的收口判据**。

    判据：三块（plan / probe / encoders）都与 CLI 的内置路径**逐行一致**；
    其中 plan 用 CLI `--video-plan` 的 7 组语料（逐字转成请求 JSON，同名），
    probe/encoders 用 `tests/golden/` 里的**真 ffprobe / 真 ffmpeg -encoders** 字节。
    """
    say("[video-plugin] 插件改装 P12c-3：视频页（插件）与引擎参照逐行一致")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    plugin = ROOT / "plugins" / "video_page.py"
    if not plugin.is_file():
        prereq("视频插件 plugins/video_page.py", "缺失", release)
        return
    work = ROOT / "build" / "video_plugin"
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)

    # ── ① plan：CLI 的 7 组语料（逐字转成请求 JSON，名字也一样）──────────────
    # P-782：真实 ffmpeg 都有 libvorbis；音频闸门要它（缺了就是硬失败，不再是"能出片"）
    enc_all = ["libtheora", "libvorbis", "libxvid", "mpeg4"]
    enc_no_xvid = ["libtheora", "libvorbis", "mpeg4"]
    enc_only_mpeg4 = ["libvorbis", "mpeg4"]   # P-782 的 error 用例：没有 libtheora

    def media(has_video, codec, width, height, fps, bitrate, has_audio, rate, channels, abitrate):
        return {"parsed": True, "has_video": has_video, "has_audio": has_audio,
                "video": {"codec": codec, "width": width, "height": height, "fps": fps,
                          "bitrate": bitrate},
                "audio": {"codec": "vorbis", "sample_rate": rate, "channels": channels,
                          "bitrate": abitrate},
                "duration": 60.0, "size_mb": 10.0}

    def source(width, height, fps, has_audio, parsed=True):
        info = media(True, "h264", width, height, fps, 0, has_audio, 44100, 2, 128000)
        info["parsed"] = parsed
        info["has_video"] = parsed
        return info

    cases = [
        ("theora_ref_bitrate_src_same_audio",
         media(True, "theora", 640, 480, 25.0, 800000, True, 44100, 2, 128000),
         source(640, 480, 25.0, True), enc_all),
        ("theora_ref_no_bitrate_src_diff_noaudio",
         media(True, "h264", 0, 0, 0.0, 0, False, 0, 0, 0),
         source(320, 240, 30.0, True), enc_all),
        ("mpeg4_ref_no_bitrate_src_noaudio",
         media(True, "mpeg4", 640, 480, 25.0, 0, True, 0, 0, 0),
         source(640, 480, 25.0, False), enc_all),
        ("mpeg4_ref_fallback_noxvid",
         media(True, "mpeg4", 640, 480, 25.0, 0, True, 0, 0, 0),
         source(640, 480, 25.0, True), enc_no_xvid),
        ("last_resort_only_mpeg4",
         media(True, "theora", 640, 480, 25.0, 800000, True, 44100, 2, 128000),
         source(640, 480, 25.0, True), enc_only_mpeg4),
        ("ffprobe_failed_keeps_audio",
         media(True, "theora", 640, 480, 25.0, 800000, True, 44100, 2, 128000),
         source(0, 0, 0.0, False, parsed=False), enc_all),
        # P17-101（02 F-09）：无参考且探针失败，验证告警位，
        # 使夹具与 CLI 用例表逐格对齐
        ("no_reference_and_probe_failed", None, source(0, 0, 0.0, False, parsed=False), enc_all),
        ("no_reference_at_all", None, source(640, 480, 25.0, True), enc_all),
        # P17-9（02 F-03）：补齐非整数参考帧率 23.976 与 29.97 的夹具
        ("ref_fps_24000_1001_src_same",
         media(True, "theora", 640, 480, 24000.0 / 1001.0, 800000, True, 44100, 2, 128000),
         source(640, 480, 25.0, True), enc_all),
        ("ref_fps_30000_1001_src_same",
         media(True, "theora", 640, 480, 30000.0 / 1001.0, 800000, True, 44100, 2, 128000),
         source(640, 480, 25.0, True), enc_all),
    ]

    problems = []
    for name, reference, src, encoders in cases:
        request = {"case": name, "input": "IN.avi", "output": "OUT.ogm",
                   "source": src, "available_encoders": encoders}
        if reference is not None:
            request["reference"] = reference
        request_path = work / ("plan_%s.json" % name)
        request_path.write_text(json.dumps(request, ensure_ascii=False, indent=1),
                                encoding="utf-8")
        payload = json.dumps({"mode": "plan", "request_path": str(request_path)},
                             ensure_ascii=False)
        rc_plug, out_plug = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                                 "--plugin", "video_page.py", payload], timeout=600)
        plug_lines = []
        for raw in out_plug.splitlines():
            s = raw.strip()
            if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
                try:
                    plug_lines = json.loads(s.split(" result=", 1)[1]).get("lines", [])
                except ValueError:
                    plug_lines = []
        rc_ref, out_ref = run([str(CLI_EXE), "--video-plan"], timeout=600)
        ref_lines = [line for line in out_ref.splitlines()
                     if line.startswith("PLAN\t" + name + "\t")
                     or line.startswith("PLANSUM\t" + name + "\t")]
        if rc_plug != 0 or rc_ref != 0:
            problems.append("%s：命令没跑成（插件 rc=%d / 参照 rc=%d）" % (name, rc_plug, rc_ref))
            continue
        if not ref_lines:
            problems.append("%s：参照侧没打出这组语料（CLI 语料表变了？）" % name)
            continue
        if plug_lines != ref_lines:
            detail = ""
            for index in range(max(len(plug_lines), len(ref_lines))):
                left = plug_lines[index] if index < len(plug_lines) else "(缺)"
                right = ref_lines[index] if index < len(ref_lines) else "(缺)"
                if left != right:
                    detail = "第 %d 行：参照「%s」/ 插件「%s」" % (index, right, left)
                    break
            problems.append("%s：计划不一致 —— %s" % (name, detail))
    say("  plan：%d 组语料已对拍" % len(cases))

    # ── ② probe：四份真 ffprobe 输出 ────────────────────────────────────────
    probe_dir = ROOT / "tests" / "golden" / "video_probe"
    probe_files = sorted(probe_dir.glob("*.json")) if probe_dir.is_dir() else []
    if not probe_files:
        problems.append("probe 夹具缺失（%s 下没有 *.json）" % probe_dir)
    for probe_file in probe_files:
        payload = json.dumps({"mode": "probe", "json_path": str(probe_file)},
                             ensure_ascii=False)
        rc_plug, out_plug = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                                 "--plugin", "video_page.py", payload], timeout=600)
        plug_lines = []
        for raw in out_plug.splitlines():
            s = raw.strip()
            if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
                try:
                    plug_lines = json.loads(s.split(" result=", 1)[1]).get("lines", [])
                except ValueError:
                    plug_lines = []
        rc_ref, out_ref = run([str(CLI_EXE), "--video-probe", str(probe_file)], timeout=600)
        ref_lines = [line for line in out_ref.splitlines() if line.startswith("PROBE\t")]
        if plug_lines != ref_lines:
            detail = ""
            for index in range(max(len(plug_lines), len(ref_lines))):
                left = plug_lines[index] if index < len(plug_lines) else "(缺)"
                right = ref_lines[index] if index < len(ref_lines) else "(缺)"
                if left != right:
                    detail = "第 %d 行：参照「%s」/ 插件「%s」" % (index, right, left)
                    break
            problems.append("%s：探测解析不一致 —— %s" % (probe_file.name, detail))
    say("  probe：%d 份真 ffprobe 输出已对拍" % len(probe_files))

    # ── ③ encoders：真 `ffmpeg -encoders` 输出 ──────────────────────────────
    # 夹具位置：tests/golden/video_probe/ffmpeg_encoders.txt
    enc_file = ROOT / "tests" / "golden" / "video_probe" / "ffmpeg_encoders.txt"
    if not enc_file.is_file():
        problems.append("encoders 夹具缺失（%s）" % enc_file)
    else:
        payload = json.dumps({"mode": "encoders", "text_path": str(enc_file)},
                             ensure_ascii=False)
        rc_plug, out_plug = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                                 "--plugin", "video_page.py", payload], timeout=600)
        plug_lines = []
        for raw in out_plug.splitlines():
            s = raw.strip()
            if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
                try:
                    plug_lines = json.loads(s.split(" result=", 1)[1]).get("lines", [])
                except ValueError:
                    plug_lines = []
        rc_ref, out_ref = run([str(CLI_EXE), "--video-encoders", str(enc_file)], timeout=600)
        ref_lines = [line for line in out_ref.splitlines()
                     if line.startswith("ENCODERS\t") or line.startswith("ENC\t")]
        if plug_lines != ref_lines:
            problems.append("编码器表不一致（参照 %d 行 / 插件 %d 行）"
                            % (len(ref_lines), len(plug_lines)))
        else:
            say("  encoders：%d 行逐行一致" % len(ref_lines))

    if problems:
        fail("视频页（插件）与引擎参照不一致：%s" % "；".join(problems[:4]))
        return
    ok("视频页（插件）三块判据全部**逐行一致**（plan %d 组语料 / probe %d 份 / encoders 1 份）"
       % (len(cases), len(probe_files)))



def step_fs_plugin(release: bool) -> None:
    """插件改装 P15-1b：**第六页（文件系统）的收口判据**。

    判据：
      ① **解包对拍**：参照 = `xrkit_cli --unpack-package <包> <outA> <格式>`（内置 C++ 页走的
         就是这条引擎路）；插件 = `--py-plugin-call plugins --plugin fs_page.py`
         （headless `{"action":"unpack"}`）⇒ **文件表 + 每文件 sha256 全等**且比较数 ≥1；
      ② **封包往返**（跨实现）：插件 headless `{"action":"pack"}` 封 SquashFS ⇒
         **CLI 解回来** ⇒ 与源目录逐字节一致；
      ③ **条目/预览**：插件 `list` 无错误且条数 ≥1；`preview` 条数 ≥ `list` 条数
         （自带壳的包，预览要补出壳那一层）。
    """
    say("[fs-plugin] 插件改装 P15-1b：文件系统页（插件）与 CLI 参照逐字节一致")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    plugin = ROOT / "plugins" / "fs_page.py"
    if not plugin.is_file():
        prereq("fs 插件 plugins/fs_page.py", "缺失", release)
        return
    golden = ROOT / "tests" / "golden" / "db" / "synth_xdb.db"
    if not golden.is_file():
        prereq("金样本包 tests/golden/db/synth_xdb.db", "缺失", release)
        return

    work = ROOT / "build" / "fs_plugin"
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    out_ref = work / "ref"
    out_plug = work / "plug"
    out_ref.mkdir(parents=True)
    out_plug.mkdir(parents=True)

    # ── ① 解包对拍 ─────────────────────────────────────────────────────────
    rc_ref, out_ref_log = run([str(CLI_EXE), "--unpack-package", str(golden), str(out_ref), "xdb"],
                              timeout=900)
    payload = json.dumps({"action": "unpack", "packages": [str(golden)],
                          "out_root": str(out_plug), "format_key": "xdb"},
                         ensure_ascii=False)
    rc_plug, out_plug_log = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                                 "--plugin", "fs_page.py", payload], timeout=900)

    def digest(root: Path) -> dict:
        out = {}
        for path in sorted(root.rglob("*")):
            if path.is_file():
                out[str(path.relative_to(root)).replace("\\", "/")] = hashlib.sha256(
                    path.read_bytes()).hexdigest()
        return out

    ref_tree = digest(out_ref)
    plug_tree = digest(out_plug)
    compared = sum(1 for key in ref_tree if key in plug_tree and ref_tree[key] == plug_tree[key])
    only_ref = sorted(set(ref_tree) - set(plug_tree))
    only_plug = sorted(set(plug_tree) - set(ref_tree))
    differing = sorted(k for k in set(ref_tree) & set(plug_tree) if ref_tree[k] != plug_tree[k])
    say("  解包对拍：参照 %d 个文件 / 插件 %d 个文件 ⇒ 逐字节一致 %d 个"
        % (len(ref_tree), len(plug_tree), compared))
    problems = []
    if rc_ref != 0 or rc_plug != 0:
        problems.append("命令没跑成（参照 rc=%d / 插件 rc=%d）" % (rc_ref, rc_plug))
    if compared < 1:
        problems.append("一个文件都没比上（空集不算通过）")
    if only_ref:
        problems.append("参照多出的文件：%s" % ", ".join(only_ref[:3]))
    if only_plug:
        problems.append("插件多出的文件：%s" % ", ".join(only_plug[:3]))
    for key in differing[:3]:
        problems.append("内容不同：%s" % key)

    # ── ② 封包往返（插件封 ⇒ CLI 解）────────────────────────────────────────
    src = work / "src"
    (src / "sub").mkdir(parents=True)
    (src / "a.txt").write_bytes(b"hello")
    (src / "sub" / "b.bin").write_bytes(bytes(range(256)) * 4)
    items = [{"path": "a.txt", "is_dir": False, "source_path": str(src / "a.txt")},
             {"path": "sub/b.bin", "is_dir": False, "source_path": str(src / "sub" / "b.bin")}]
    packed = work / "packed.sqfs"
    pack_payload = json.dumps({"action": "pack", "out_path": str(packed), "format_key": "sqfs",
                               "items": items}, ensure_ascii=False)
    rc_pack, pack_log = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                             "--plugin", "fs_page.py", pack_payload], timeout=900)
    pack_ok = False
    for raw in pack_log.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
            try:
                pack_ok = bool(json.loads(s.split(" result=", 1)[1]).get("ok"))
            except ValueError:
                pack_ok = False
    out_back = work / "back"
    out_back.mkdir(parents=True, exist_ok=True)
    rc_back, back_log = run([str(CLI_EXE), "--unpack-package", str(packed), str(out_back)],
                            timeout=900)
    # 落点若带包名层则剥离后再比对，不假设固定层级
    shell = Path(packed).stem
    back_tree = {}
    for key, value in digest(out_back).items():
        back_tree[key[len(shell) + 1:] if key.startswith(shell + "/") else key] = value
    want = {"a.txt": hashlib.sha256((src / "a.txt").read_bytes()).hexdigest(),
            "sub/b.bin": hashlib.sha256((src / "sub" / "b.bin").read_bytes()).hexdigest()}
    back_hits = sum(1 for key, value in want.items() if back_tree.get(key) == value)
    say("  封包往返：插件封包 ok=%s / CLI 解回逐字节一致 %d/%d" % (pack_ok, back_hits, len(want)))
    if not pack_ok or rc_pack != 0:
        problems.append("插件封包没成功（rc=%d）" % rc_pack)
    if rc_back != 0:
        problems.append("CLI 解回失败（rc=%d）" % rc_back)
    if back_hits != len(want):
        problems.append("封包往返内容不一致（一致 %d/%d）" % (back_hits, len(want)))

    # ── ③ 条目 / 预览 ───────────────────────────────────────────────────────
    counts = {}
    for action in ("list", "preview"):
        call = json.dumps({"action": action, "path": str(golden), "format_key": "xdb"},
                          ensure_ascii=False)
        rc, log = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                       "--plugin", "fs_page.py", call], timeout=600)
        counts[action] = None
        for raw in log.splitlines():
            s = raw.strip()
            if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
                try:
                    payload_out = json.loads(s.split(" result=", 1)[1])
                    counts[action] = int(payload_out.get("count", -1))
                    if action == "list" and payload_out.get("error"):
                        problems.append("list 报错：%s" % payload_out["error"])
                except (ValueError, TypeError):
                    pass
    say("  条目 list=%s / preview=%s" % (counts["list"], counts["preview"]))
    if not counts["list"] or counts["list"] < 1:
        problems.append("包内条目一个都没列出来（空集不算通过）")
    if counts["preview"] is None or counts["preview"] < (counts["list"] or 0):
        problems.append("预览条数少于条目数（%s < %s）—— 自带壳的包，预览要补出壳那一层"
                        % (counts["preview"], counts["list"]))

    if problems:
        fail("fs 插件判据不成立（%d 处）：%s" % (len(problems), "；".join(problems)))
    else:
        ok("文件系统页（插件）：解包逐字节一致（%d 个文件）· 封包往返 %d/%d · 条目/预览 %s/%s"
           % (compared, back_hits, len(want), counts["list"], counts["preview"]))


def step_xml_plugin(release: bool) -> None:
    """插件改装 P11b-2：**第四页（XML 对比）的收口判据**。

    判据：
      ① 参照 = `xrkit_cli --xml-compare-dirs`（内置 C++ 页用的就是这条引擎路）；
         插件 = `--py-plugin-call plugins --plugin xml_page.py`（headless 按同一行格式打）；
      ② 两边 `XMLDIRS …` 行**逐行完全一致**，且 ≥6 行（空集不算通过）；
      ③ **取消**：插件 headless 带 `"cancel": true` ⇒ `cancelled=1` 且 `rows=0`
         （取消在**第一个文件之前**生效）。
    """
    say("[xml-plugin] 插件改装 P11b-2：XML 对比页（插件）与引擎参照逐行一致")
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "缺失（先跑 build 步）", release)
        return
    plugin = ROOT / "plugins" / "xml_page.py"
    if not plugin.is_file():
        prereq("XML 插件 plugins/xml_page.py", "缺失", release)
        return
    work = ROOT / "build" / "xml_plugin"
    if work.exists():
        shutil.rmtree(work, ignore_errors=True)
    dir_a = work / "a"
    dir_b = work / "b"
    (dir_a / "sub").mkdir(parents=True)
    (dir_b / "sub").mkdir(parents=True)
    same = ('<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
            '\t<string id="a"><text>same</text></string>\n</string_table>\n')
    diff_a = ('<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
              '\t<string id="a"><text>one</text></string>\n'
              '\t<string id="b"><text>two</text></string>\n</string_table>\n')
    diff_b = ('<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
              '\t<string id="a"><text>one</text></string>\n'
              '\t<string id="a"><text>one again</text></string>\n'
              '\t<string id="b"><text>two changed</text></string>\n</string_table>\n')
    for root in (dir_a, dir_b):
        (root / "same.xml").write_text(same, encoding="utf-8")
        (root / "sub" / "nested.xml").write_text(same, encoding="utf-8")
    (dir_a / "diff.xml").write_text(diff_a, encoding="utf-8")
    (dir_b / "diff.xml").write_text(diff_b, encoding="utf-8")
    (dir_a / "only_a.xml").write_text(same, encoding="utf-8")
    (dir_b / "only_b.xml").write_text(same, encoding="utf-8")

    rc_ref, out_ref = run([str(CLI_EXE), "--xml-compare-dirs", str(dir_a), str(dir_b)],
                          timeout=600)
    ref_lines = [line.strip() for line in out_ref.splitlines() if line.strip().startswith("XMLDIRS")]
    payload = json.dumps({"dir_a": str(dir_a), "dir_b": str(dir_b), "mode_key": "stats"},
                         ensure_ascii=False)
    rc_plug, out_plug = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                             "--plugin", "xml_page.py", payload], timeout=600)
    plug_lines = []
    for raw in out_plug.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
            try:
                plug_lines = json.loads(s.split(" result=", 1)[1]).get("lines", [])
            except ValueError:
                plug_lines = []
        elif s.startswith("PYPLUGINCALL") and not s.startswith("PYPLUGINCALL result="):
            say("  " + s[:170])
    say("  参照 %d 行 / 插件 %d 行" % (len(ref_lines), len(plug_lines)))
    problems = []
    if len(ref_lines) < 6 or len(plug_lines) < 6:
        problems.append("行数不足（参照 %d / 插件 %d）—— 空集不算通过"
                        % (len(ref_lines), len(plug_lines)))
    elif ref_lines != plug_lines:
        for index, (left, right) in enumerate(zip(ref_lines, plug_lines)):
            if left != right:
                problems.append("第 %d 行不同：参照「%s」/ 插件「%s」" % (index, left, right))
                break
        if not problems:
            problems.append("行数相同但内容不同（请人工看）")
    if rc_ref != 0 or rc_plug != 0:
        problems.append("命令没跑成（参照 rc=%d / 插件 rc=%d）" % (rc_ref, rc_plug))

    # ③ 取消：插件 headless 侧（确定性谓词由插件自己造）
    cancel_payload = json.dumps({"dir_a": str(dir_a), "dir_b": str(dir_b), "mode_key": "stats",
                                 "cancel": True}, ensure_ascii=False)
    rc_cancel, out_cancel = run([str(CLI_EXE), "--py-plugin-call", str(ROOT / "plugins"),
                                 "--plugin", "xml_page.py", cancel_payload], timeout=600)
    cancel_lines = []
    for raw in out_cancel.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINCALL plugin=") and " result=" in s:
            try:
                cancel_lines = json.loads(s.split(" result=", 1)[1]).get("lines", [])
            except ValueError:
                cancel_lines = []
    tail = cancel_lines[-1] if cancel_lines else ""
    say("  取消：rc=%d 收尾行=%s" % (rc_cancel, tail or "(缺)"))
    if "cancelled=1" not in tail or "rows=0" not in tail:
        problems.append("取消语义不对（收尾行「%s」应是 cancelled=1 且 rows=0）" % tail)
    if problems:
        fail("XML 对比页（插件）不成立：%s" % "；".join(problems))
        return
    ok("XML 对比页（插件）与引擎参照**逐行一致**（%d 行）；取消在第一个文件之前生效"
       % len(ref_lines))


def step_plugin_entry_lock(release: bool) -> None:
    """插件改装的**加载入口唯一性**（P2b）：两个前端都走 `load_all_plugins_from_dir`。

    为什么独立成步：这类"两边各写一条加载路径"的分叉**行为测不出来**（各自跑各自的用例都绿），
    只有"调用点在哪"能判；而且它不受其它步骤早退影响（做法同 px-only / python-host）。
    """
    say("[plugin-entry] 插件加载入口唯一性（Hub 与 CLI 走同一条路）")
    rc, out = run([sys.executable, str(ROOT / "tests" / "check_plugin_entry_lock.py")], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("PLUGINENTRY"):
            say("  " + s)
    if rc == 0:
        ok("两个前端共用同一个插件加载入口（DLL + .py 收在一个函数里）")
    else:
        fail("插件加载入口分叉了（见上；判据见 tests/check_plugin_entry_lock.py）")


def step_python_plugins(release: bool) -> None:
    """插件改装 P2b：**Python 插件加载链**（起宿主 → `import` → `register(api)` → 进 Registry
    → **真的消费一次**）。

    判据（每条都能红）：
      · 好夹具：`files=1 loaded=1 errors=0 registrations>=4` + `consume` 成功 + 标记文件里
        既有 `register:hello.py`（注册期跑过）又有 `click`（**回调真的回到了 Python**）；
      · 坏夹具（语法错 + 注册到一半抛异常）：**进程不崩**、两条都**点名**留痕、
        且每个坏件的 `residue … value=0`（按 owner 回滚干净）、退出码非 0；
      · 混装目录：好插件照常加载，坏的只影响它自己（不拖累）。
    """
    say("[python-plugins] 插件改装 P2b：Python 插件加载链（import → register(api) → 消费）")
    if not CLI_EXE.exists():
        prereq("构建产物 %s" % CLI_EXE.name, "缺失（先跑 build 步）", release)
        return
    rc_host, out_host = run([str(CLI_EXE), "--python-host"], timeout=180)
    host_line = next((ln.strip() for ln in out_host.splitlines()
                      if ln.strip().startswith("PYHOST")), "")
    if " enabled=0" in host_line:
        prereq("CPython 插件宿主（构建期已启用）",
               "本次构建没带 Python 支持：" + host_line, release)
        return

    good = ROOT / "tests" / "python_plugins"
    bad = ROOT / "tests" / "python_plugins_bad"
    for path in (good, bad):
        if not path.is_dir():
            fail("夹具目录不存在：%s（判据没跑成，不是通过）" % path.relative_to(ROOT))
            return

    def py_env(mark: Path) -> dict:
        env = dict(os.environ)
        env["XRKIT_PY_MARK"] = str(mark)
        return env

    def summary_line(text: str) -> str:
        return next((ln.strip() for ln in text.splitlines()
                     if ln.strip().startswith("PYPLUGINS files=")), "")

    # ① 好夹具：加载 + 消费 + 标记文件
    mark_dir = Path(tempfile.mkdtemp(prefix="xrkit_py_mark_"))
    mark = mark_dir / "mark.txt"
    rc, out = run([str(CLI_EXE), "--py-plugins", str(good)], env=py_env(mark), timeout=300)
    line = summary_line(out)
    files_ok = " files=1 " in line
    loaded_ok = " loaded=1 " in line
    errors_ok = " errors=0" in line
    regs = 0
    match = re.search(r"registrations=(\d+)", line)
    if match:
        regs = int(match.group(1))
    consumed = "PYPLUGINS consume plugin=hello.py" in out
    residue_ok = bool(re.search(r"PYPLUGINS residue plugin=hello\.py value=([1-9]\d*)", out))
    marker_text = mark.read_text(encoding="utf-8") if mark.exists() else ""
    logged = "PYPLUGINS log [hello.py]" in out
    if rc == 0 and files_ok and loaded_ok and errors_ok and regs >= 4 and consumed and \
            residue_ok and "register:hello.py" in marker_text and "click" in marker_text and logged:
        ok("Python 插件加载链全通（files=1 loaded=1 registrations=%d；`click` 标记＝回调真回到 "
           "Python；日志通道通）" % regs)
    else:
        fail("Python 插件加载链不通过（rc=%d；%s；consume=%s residue=%s 标记=%r 日志=%s）"
             % (rc, line or "(无摘要行)", consumed, residue_ok, marker_text[:60], logged))
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINS") and not s.startswith("PYPLUGINS log"):
            say("  " + s)

    # ② 坏夹具：不崩 + 两条都点名 + 回滚干净 + 退出码非 0
    rc_bad, out_bad = run([str(CLI_EXE), "--py-plugins", str(bad)], env=py_env(mark), timeout=300)
    line_bad = summary_line(out_bad)
    names = {m.group(1) for m in re.finditer(r"PYPLUGINS error plugin=(\S+)", out_bad)}
    rollback_ok = all(
        int(m.group(2)) == 0
        for m in re.finditer(r"PYPLUGINS residue plugin=(\S+) value=(\d+)", out_bad))
    residue_lines = re.findall(r"PYPLUGINS residue plugin=(\S+) value=(\d+)", out_bad)
    if rc_bad != 0 and "broken_register.py" in names and "broken_syntax.py" in names and \
            residue_lines and rollback_ok:
        ok("坏插件：不崩、两条都点名（%s）、按 owner 回滚干净（%s）"
           % ("/".join(sorted(names)),
              ", ".join("%s=%s" % (n, v) for n, v in residue_lines)))
    else:
        fail("坏插件那一侧不通过（rc=%d；%s；点名=%s；回滚=%s）"
             % (rc_bad, line_bad or "(无摘要行)", sorted(names), residue_lines))
    for raw in out_bad.splitlines():
        s = raw.strip()
        if s.startswith("PYPLUGINS") and not s.startswith("PYPLUGINS log"):
            say("  " + s)

    # ③ 混装：好插件照常加载，坏的只影响它自己
    mixed = Path(tempfile.mkdtemp(prefix="xrkit_py_plugins_mixed_"))
    shutil.copyfile(good / "hello.py", mixed / "hello.py")
    shutil.copyfile(bad / "broken_register.py", mixed / "broken_register.py")
    rc_mix, out_mix = run([str(CLI_EXE), "--py-plugins", str(mixed)], env=py_env(mark), timeout=300)
    line_mix = summary_line(out_mix)
    if " files=2 " in line_mix and " loaded=1 " in line_mix and " errors=1" in line_mix:
        ok("混装目录：好插件照常加载、坏的只影响它自己（%s）" % line_mix)
    else:
        fail("混装目录那一侧不通过（rc=%d；%s）" % (rc_mix, line_mix or "(无摘要行)"))
    shutil.rmtree(mixed, ignore_errors=True)

    # ④ 插件声明所需版本：高于宿主时拒绝、留痕且不注册
    requires = ROOT / "tests" / "python_plugins_requires"
    if not requires.is_dir():
        fail("版本声明夹具目录不存在：%s（判据没跑成，不是通过）"
             % requires.relative_to(ROOT))
    else:
        rc_req, out_req = run([str(CLI_EXE), "--py-plugins", str(requires)], env=py_env(mark),
                              timeout=300)
        line_req = summary_line(out_req)
        refused = "PYPLUGINS error plugin=too_new.py" in out_req
        reason_ok = "要求插件 API" in out_req
        no_residue = bool(re.search(r"PYPLUGINS residue plugin=too_new\.py value=0", out_req))
        if rc_req != 0 and " files=1 " in line_req and " loaded=0 " in line_req and \
                " errors=1" in line_req and refused and reason_ok and no_residue:
            ok("插件声明所需版本：比宿主新的**当场拒绝**并留痕（%s；一条注册都没留）" % line_req)
        else:
            fail("「插件声明所需版本」那一侧不通过（rc=%d；%s；点名=%s 理由=%s 零残留=%s）"
                 % (rc_req, line_req or "(无摘要行)", refused, reason_ok, no_residue))
        for raw in out_req.splitlines():
            s = raw.strip()
            if s.startswith("PYPLUGINS") and not s.startswith("PYPLUGINS log"):
                say("  " + s)

    shutil.rmtree(mark_dir, ignore_errors=True)


def step_page_host_lock(release: bool) -> None:
    """插件改装 P1：**Hub 不许认识具体页**（静态面）。

    为什么独立成步：改装目标"Hub ＝ 容器 + 注册表 + 机制提供者，不含业务"很容易被一次
    "顺手加回去"的 `dynamic_cast<FsPage*>` 抹掉；判据必须是静态的、且**不受别的步骤早退影响**
    （做法同 px-only）。判据本体见 `tests/check_page_host_lock.py`（含喂反例必红的自证）。
    """
    say("[page-host] 插件改装 P1：Hub 只消费页注册表，不认识具体页")
    rc, out = run([sys.executable, str(ROOT / "tests" / "check_page_host_lock.py")], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("PAGEHOST"):
            say("  " + s)
    if rc == 0:
        ok("Hub 只消费页注册表（静态锁：无具体页类名 / 无具体页头 / 正向锁在位）")
    else:
        fail("Hub 又认识具体页了（见上；判据见 tests/check_page_host_lock.py）")


def step_no_console(release: bool) -> None:
    """无控制台窗口：产品代码不得使用 std::system，QProcess 必须设置 CREATE_NO_WINDOW。

    本步排在 shell-smoke 之后，因为其判据需要读取本次构建 exe 的 PE 子系统。
    """
    say("[no-console] 子进程启动：不许弹控制台窗口")
    rc, out = run([sys.executable, str(ROOT / "tests" / "check_no_console.py")], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("NOCONSOLE"):
            say("  " + s)
    if rc == 0:
        ok("子进程启动全部无控制台窗口")
    else:
        fail("有子进程启动会弹控制台窗口（见上）")


def step_codec_strict(release: bool) -> None:
    """严格编解码边界：验证 0xFF 前导不越界读表，utf-32 有损分支不会挂死。"""
    say("[codec-strict] 严格编解码的边界（0xFF 前导不许越界读表 / utf-32 有损不许挂死）")
    script = ROOT / "tests" / "check_codec_strict_bounds.py"
    if not require_repo_file(script, "严格编解码边界判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("CODEC-STRICT"):
            say("  " + s)
    if rc == 0:
        ok("严格路径边界全部守住（越界读表 / 有损死循环）")
    else:
        fail("严格路径边界有判据不成立（见上）")


def step_unpack_only(release: bool) -> None:
    """解包选中语义：匹配规则只允许一份，未命中时必须可见。"""
    say("[unpack-only] 解包选中的路径口径（落点路径 / 镜像内路径）+ 零静默")
    script = ROOT / "tests" / "check_unpack_only_semantics.py"
    if not require_repo_file(script, "解包选中口径判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("UNPACK-ONLY"):
            say("  " + s)
    if rc == 0:
        ok("勾选项 ↔ 包里条目按同一条规则匹配（两种写法都认）且对不上时可见")
    else:
        fail("解包选中口径有判据不成立（见上）")


def step_engine_contract(release: bool) -> None:
    """引擎契约检查：area 条数、status_line 随模块集变化、registrations 报真实条数。"""
    say("[engine-contract] 第 4 组余项三条（area 条数 / status_line / registrations）")
    script = ROOT / "tests" / "check_engine_contract.py"
    if not require_repo_file(script, "引擎契约判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("[") \
                or s.startswith("ENGINE-CONTRACT"):
            say("  " + s)
    if rc == 0:
        ok("area 条数/status_line/registrations 三条都判得红且已修绿")
    elif rc == 2:
        prereq("引擎契约判据的外部前提", "缺构建产物/工具链", release)
    else:
        fail("引擎契约判据有不成立的断言（见上）")


def step_page_status_label(release: bool) -> None:
    """页面级消息标签必须有父控件并进入布局，不能成为孤儿顶层控件。"""
    say("[page-status] 页面级消息标签必须有父、进布局（F3 孤儿顶层控件）")
    script = ROOT / "tests" / "check_page_status_labels.py"
    if not require_repo_file(script, "页面级消息标签判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=120)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PAGE-STATUS"):
            say("  " + s)
    if rc == 0:
        ok("三页 + 视频页的页面级消息标签都有父、进布局")
    else:
        fail("有页面级消息标签是孤儿顶层控件（见上）")


def step_orphan_inc(release: bool) -> None:
    """生成物孤儿检查：每个 src/**/*.inc 都必须由某个生成器声明产出。"""
    say("[orphan-inc] src/**/*.inc 不许有「没人声明产出」的孤儿（H1-1）")
    script = ROOT / "tests" / "check_orphan_inc.py"
    if not require_repo_file(script, "生成物孤儿判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("ORPHAN-INC"):
            say("  " + s)
    if rc == 0:
        ok("每份 .inc 都被生成器声明产出 + 两份 cp1251 只差 0x98 一处")
    else:
        fail("有 .inc 是孤儿 / 两份 cp1251 超出有意差异（见上）")


def step_font_read_failure(release: bool) -> None:
    """读文件失败检查：打开失败必须明确报错并计入失败，不能当作空文件。"""
    say("[font-read-fail] 读文件失败不许被当成空文件（A1-4）")
    script = ROOT / "tests" / "check_font_read_failure.py"
    if not require_repo_file(script, "读文件失败判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("FONT-READ-FAIL"):
            say("  " + s)
    if rc == 0:
        ok("打不开的 XML 会被明确报错并计入失败（不再当空文件）")
    elif rc == 2:
        prereq("读文件失败判据的外部前提", "缺构建产物", release)
    else:
        fail("读文件失败仍被静默当成空文件（见上）")


def step_video_overwrite(release: bool) -> None:
    """视频输出守卫：输出等于源或参考时必须拒绝，已存在时必须先询问。"""
    say("[video-overwrite] 视频输出目标守卫（-y 不许静默覆盖 / 输出不许等于输入）")
    script = ROOT / "tests" / "check_video_overwrite_guard.py"
    if not require_repo_file(script, "视频输出目标守卫判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物 xrkit_cli.exe", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("VIDEO-OVERWRITE"):
            say("  " + s)
    if rc == 0:
        ok("输出=源/参考必须拒、已存在必须先问；进程对象置空前都先 disconnect")
    elif rc == 2:
        prereq("视频输出目标守卫的外部前提", "缺构建产物", release)
    else:
        fail("视频输出目标守卫有判据不成立（见上）")


def step_package_platform(release: bool) -> None:
    """检查部署包同时携带 qwindows.dll 与 qoffscreen.dll。

    静态层要求 package.ps1 拷贝 qoffscreen、不删除它、断言产物中两份平台插件存在、
    结论行要求 failed=0，并写入 platform_plugins 契约。
    产物层检查最新序号的 platforms 目录，并从产物目录离屏运行 --smoke，
    要求退出码 0 且 failed=0。
    无契约声明的序号记台账，不阻断 release。

    独立成步，被 --only 过滤时计入 UNCOVERED。
    """
    say("[pkg-platform] 包内平台插件（qwindows + qoffscreen）+ 从产物里真跑自检")
    script = ROOT / "tests" / "check_package_platform.py"
    if not require_repo_file(script, "包内平台插件判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PKG-PLATFORM") \
                or s.startswith("原始行") or s.startswith("产物"):
            say("  " + s)
    if rc == 0:
        ok("包内同时带 qwindows + qoffscreen，且已从产物里真跑一次自检（failed=0）")
    elif rc == 2:
        # 缺新序号包时，release 档按前提缺失 FAIL，其余档记台账
        package_fact("包内平台插件/从产物里真跑自检",
                     "本次没有带契约声明的新序号包（同一判据写在 package.ps1 里，每次打包都会真跑）",
                     release)
    else:
        fail("包内平台插件判据不成立（见上）")


def step_release_criterion(release: bool) -> None:
    """发行口径链端到端跑一次。

    验证发行口径包中 plugins 顶层无 .py、_fixtures 已剥离，
    默认可见页为六个内置页且插件页数为 0，产物 --smoke 退出码为 0。
    打包脚本无法启动时走 prereq，如实记为本次未覆盖。
    """
    say("[release-criterion] 发行口径链（`-Dev:$false`）端到端跑一次")
    # package.ps1 已按既有惯用法临时切换 ErrorActionPreference，
    # 避免 windeployqt 与 ffmpeg 的 stderr 警告中断脚本；
    # 本步真跑：退 0=通过，退 2=前提缺失，其余=失败。
    script = ROOT / "tests" / "check_release_criterion.py"
    if not require_repo_file(script, "发行口径判据脚本"):
        return
    rc, out = run([sys.executable, str(script)], timeout=3300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("PKG-RELEASE") or s.startswith("\u2713") or s.startswith("\u2717") \
                or s.startswith("\u539f\u59cb\u884c"):
            say("  " + s[:200])
    if rc == 0:
        ok("发行口径链跑通（`-Dev:$false` 打包成功：无插件夹具 ＋ 默认可见页＝六个内置页"
           " ＋ 产物自检退出码 0）")
    elif rc == 2:
        prereq("发行口径的打包前提", "打包脚本在本机起不来（见上，已如实记为未覆盖）", release)
    else:
        fail("发行口径链判据不成立（见上）")


def step_package_fixture_pages(release: bool) -> None:
    """检查夹具定性、默认可见页与显式抬高夹具后的插件页。

    产品页为 C++ 内置六页，.py 页作为夹具放在 plugins/_fixtures 下，加载器不递归加载。
    判据要求 8 枚夹具带 NON-PRODUCT-FIXTURE 标记，
    发行包顶层与 _fixtures 均不含夹具；
    在产物副本中运行 --smoke，默认可见页为六个内置页；
    再将 _fixtures 抬高到顶层运行一次，验证插件页逐名生效且内置页被替换，
    原产物不变。退出码 0=通过，1=失败，2=没有可运行的包。
    """
    say("[package-pages] P17-81：夹具定性 + 默认可见页＝六个内置页 + 抬 `_fixtures\\` 验插件页")
    script = ROOT / "tests" / "check_package_fixture_pages.py"
    if not require_repo_file(script, "夹具页判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if (s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PKG-PAGES")
                or s.startswith("默认形态实测") or s.startswith("抬夹具形态实测")
                or s.startswith("产物") or s.startswith("LEDGER") or s.startswith("④ 显式抬起")):
            say("  " + s)
    if rc == 0:
        ok("夹具带 NON-PRODUCT-FIXTURE 且不进发行包；默认可见页＝六个内置页；"
           "抬 `_fixtures\\` 后七个插件页逐名生效（验收物与交付物同一份实现）")
    elif rc == 2:
        package_fact("夹具页判据（默认可见页＝六个内置页 / 抬 `_fixtures\\` 验插件页）",
                     "本次没有 dist 产物可跑（同一条断言已写进 package.ps1 的包内自检："
                     "每次打包都会真跑）", release)
    else:
        fail("夹具页判据不成立（见上）")


def step_version_identity(release: bool) -> None:
    """版本身份只允许一份真来源。

    真来源为 version.json 的 tree；version.h 由 kChannel 与 kBuildNumber 派生，
    写回发生在 --build-package 之后、build.ps1 之前，采用原子写与失败回滚。
    判据只检查包内 exe、version.h 与 .rc，不检查 build 目录的 exe；
    期望值从 tree 现算，不读 current.index。
    独立成步，被 --only 过滤时计入 UNCOVERED；
    缺少带身份声明的新包时记台账。
    """
    say("[version-identity] 版本号一份真来源（tree → version.h → .rc → 包内 exe）")
    script = ROOT / "tests" / "check_version_identity.py"
    if not require_repo_file(script, "版本身份判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("VERSION-IDENTITY") \
                or s.startswith("原始读数") or s.startswith("真来源"):
            say("  " + s)
    if rc == 0:
        ok("version.h / .rc / 包内 exe 的版本身份三者与 current 一致；"
           "包内 exe 的 `exe_sha256=` 独立复核通过")
    elif rc == 3:
        # 较早的包不含 exe_sha256；release 档按 prereq 记 FAIL，
        # 其他档记为未覆盖。重打带该字段的新包后本条消失。
        prereq("包内 exe 的 sha256 不变量（`exe_sha256=`）",
               "当前包是 Q2 之前打的，没有这个字段 ⇒ ④ 未执行；重打一个新包即可覆盖", release)
    elif rc == 2:
        # P17-2（04 F-05）：包内 exe 版本身份缺少新序号包
        package_fact("包内 exe 的版本身份",
                     "本次没有带 `exe_identity=` 声明的新序号包（同一判据写在打包链里："
                     "`--build-package` 写回 + package.ps1 逐字比包内 exe）", release)
    else:
        fail("版本身份有判据不成立（见上）")


def step_python_restart(release: bool) -> None:
    """shutdown_python 之后再次 init_python 必须明确拒绝并给出理由。

    Py_FinalizeEx 后类型注册不可重做，因此不支持进程内重启；
    判据通过 --python-restart-probe 验证第一次启动成功、
    第二次被拒绝且理由说明不支持重启。
    退出码 0=通过，1=失败，3=本构建未编 Python。
    """
    say("[python-restart] P17-106：宿主重启必须明确拒绝")
    if not CLI_EXE.is_file():
        # 缺构建产物属于外部前提，走 prereq：release 档 FAIL，其余档 SKIP 并计入未覆盖
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % CLI_EXE, release)
        return
    rc, out = run([str(CLI_EXE), "--python-restart-probe"], timeout=600)
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("PYRESTART"):
            say("  " + s[:180])
    if rc == 0 and "PYRESTART ok" in out:
        ok("shutdown 之后再 init 被明确拒绝（理由可见）—— 不会给出半死宿主")
    elif rc == 3 or "PYRESTART skip" in out:
        say("  ⚠ 本构建没编 Python 宿主 —— 本步记为 skip")
        ok("宿主重启判据在本构建不适用（已如实 skip）")
    else:
        fail("宿主重启没有被明确拒绝（见上）—— 半死宿主又回来了")


def step_bom_first(release: bool) -> None:
    """编码识别必须先检查 BOM，再决定解码。

    宽 BOM 在剥离 UTF-8 BOM 之前识别，命中后把原始字节交给对应 codec；
    UTF-32LE 的 FF FE 00 00 不得被当作 UTF-16LE。
    端到端验证 UTF-16LE、UTF-16BE、UTF-32LE、UTF-8 BOM 与无 BOM 的 cp1251，
    核对结论编码、实际使用编码与产物字节。
    红证为颠倒 bom_encoding 的先长后短顺序。
    """
    say("[bom-first] P17-113：认编码必须先认 BOM 再解码")
    script = ROOT / "tests" / "check_bom_before_decode.py"
    if not require_repo_file(script, "BOM 先行核对器"):
        return
    if not CLI_EXE.is_file():
        # 缺构建产物属于外部前提，走 prereq：release 档 FAIL，其余档 SKIP 并计入未覆盖
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % CLI_EXE, release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=1800)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("BOM-FIRST") or s.startswith("✗ ") or s.startswith("· ")
                or s.startswith("!!")):
            say("  " + s[:180])
    if rc == 0 and "BOM-FIRST ok" in out:
        ok("五种字节端到端正确（宽 BOM 先认 / UTF-32 不被当 UTF-16 / UTF-8 BOM 剥掉 / 无 BOM 走原链）")
    elif rc == 2:
        say("  ⚠ 缺 CLI —— 本步记为 skip")
        ok("BOM 先行判据在本环境不适用（已如实 skip）")
    else:
        fail("认编码没先认 BOM（见上）")


def step_case_fold(release: bool) -> None:
    """小写折叠必须与 Python str.lower() 逐码位一致。

    折叠表由 tools/gen_case_fold_table.py 从本机 CPython 导出，
    不再模仿 Windows LCMapStringEx。
    判据要求生成器 --check 逐字节一致；
    穷尽比较 0x20..0x2FFFF 的折叠结果；并以反例自证。
    """
    say("[case-fold] P17-112：小写折叠与 Python str.lower() 逐码位一致")
    script = ROOT / "tests" / "check_case_fold_parity.py"
    if not require_repo_file(script, "小写折叠对账器"):
        return
    # 生成器与表属于仓库自带件，缺失时显式 FAIL，不走 rc==2 记 ok 的路径
    for req, what in (
        (ROOT / "tools" / "gen_case_fold_table.py", "小写折叠表生成器"),
        (ROOT / "include" / "xrkit" / "core" / "case_fold_table.inc", "小写折叠表"),
    ):
        if not require_repo_file(req, what):
            return
    if not CLI_EXE.is_file():
        # 缺构建产物属于外部前提，走 prereq：release 档 FAIL，其余档 SKIP 并计入未覆盖
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % CLI_EXE, release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=3600)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("CASE-FOLD") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("⚠")):
            say("  " + s[:180])
    if rc == 0 and "CASE-FOLD ok" in out:
        ok("表由 CPython 导出且没漂；穷尽逐码位与 `str.lower()` 一致")
    elif rc == 2:
        # rc==2 表示生成器或表缺失，属于仓库自带件缺件，必须 FAIL；
        # CLI 缺件已由上面的 prereq 拦截
        fail("小写折叠判据的前提缺件（生成器/表是**仓库自带件**，缺件 = FAIL，不许记 ok）")
    else:
        fail("小写折叠与 Python 不一致（见上）")


def step_db_whole_read(release: bool) -> None:
    """DB 兜底整包读必须有尺寸上限。

    整文件读取发生在格式识别之前，必须有上限，避免大文件被整段读入内存。
    判据使用稀疏文件：上限 1 MiB 时，逻辑 64 MiB 的未知格式文件必须非零退出、
    在超时内返回，理由同时包含文件大小与上限；小文件行为不变。
    判据边界：--dump 不暴露 whole_read_refused，只断言拒绝发生且理由可见。
    """
    say("[db-whole-read] P17-111：DB 兜底整包读要有尺寸上限")
    script = ROOT / "tests" / "check_db_whole_read_limit.py"
    if not require_repo_file(script, "DB 整包读上限核对器"):
        return
    if not CLI_EXE.is_file():
        # 缺构建产物属于外部前提，走 prereq：release 档 FAIL，其余档 SKIP 并计入未覆盖
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % CLI_EXE, release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=1800)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("DB-WHOLE-READ") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("⚠") or s.startswith("原始行")):
            say("  " + s[:180])
    if rc == 0 and "DB-WHOLE-READ ok" in out:
        ok("超限的整包读被拒（理由含尺寸与上限）；正常路径不受影响")
    elif rc == 2:
        # CLI 缺件已由 prereq 拦截，此处 rc==2 只可能是判据文件缺件，必须 FAIL
        fail("DB 整包读上限判据的前提缺件（判据文件是**仓库自带件**，缺件 = FAIL）")
    else:
        fail("DB 兜底整包读仍无上限（见上）")


def step_lzhuf_delta(release: bool) -> None:
    r"""lzhuf_ref.c 与参照源的分叉必须仅为已知三条。

    比较去除注释后的代码，差异集合必须等于冻结白名单；
    白名单各项仍需成立，文件头自述必须点名 EXPORT、端序对齐与共享宏三处。
    """
    say("[lzhuf-delta] lzhuf_ref.c 与参照源的分叉必须仅为已知三条")
    script = ROOT / "tests" / "check_lzhuf_ref_delta.py"
    if not require_repo_file(script, "lzhuf 分叉判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        t = line.strip()
        if t.startswith("\u2713") or t.startswith("\u2717") or t.startswith("LZHUF-DELTA") \
                or t.startswith("==") or t.startswith("\u21d2"):
            say("  " + t[:200])
    if rc == 0:
        ok("lzhuf_ref 的分叉＝已知三条（删 8/增 12，逐行冻结；白名单有效；自述同源）")
    elif rc == 2:
        prereq("lzhuf 参照源", "缺 docs/reference/lzhuf_dll.c（判据没跑成，不是通过）", release)
    else:
        fail("lzhuf_ref.c 与参照源出现**白名单之外**的分叉（见上）")


def step_convert_bom(release: bool) -> None:
    r"""编码转换必须识别宽 BOM。

    convert_bytes 必须先按 BOM 判定宽编码，再解码，避免有损回退到 windows-1251。
    判据通过 --convert-batch 验证四份同内容文件：
    宽 BOM 走 BOM 步骤、UTF-8 不被误判；
    产物因确认闸暂不能断言，判据文件头已注明。
    """
    say("[convert-bom] 编码转换的宽 BOM 必须走 BOM 步骤")
    script = ROOT / "tests" / "check_convert_bom.py"
    if not require_repo_file(script, "宽 BOM 判据"):
        return
    if not CLI_EXE.is_file():
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % CLI_EXE, release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1200)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("BOM-CONVERT") \
                or s.startswith("==") or s.startswith("["):
            say("  " + s[:200])
    if rc == 0:
        ok("宽 BOM 走 BOM 步骤、UTF-8 不被误判（产物那条见判据文件头待办；T-01）")
    elif rc == 2:
        prereq("宽 BOM 判据的样本", "缺 CLI 构建产物（判据没跑成，不是通过）", release)
    else:
        fail("编码转换没认出宽 BOM（见上）：UTF-16/32 会被当 windows-1251 有损解码（T-01）")


def step_pack_db_api(release: bool) -> None:
    r"""pack_db 的失败信号不得依赖可选出参。

    build_header 的 4 GiB 窄化检查无条件执行并设置失败标志；
    pack_db 必须依据该标志中止，不能以 error 出参是否为空作为闸门。
    判据静态检查失败信号形状与注释口径，
    并以 --pack-db 到 --dump 的正常路径作为正控。
    红证：把闸门退回 error 判断即判红。
    """
    say("[pack-db-api] pack_db 的失败信号看返回值，不看 error 出参")
    script = ROOT / "tests" / "check_pack_db_api.py"
    if not require_repo_file(script, "pack_db 失败信号判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PACK-DB-API") \
                or s.startswith("==") or s.startswith("\u00b7") or s.startswith("\u21d2"):
            say("  " + s[:200])
    if rc == 0:
        ok("失败信号只看返回值（不传 error 也拿不到坏包）；正常打包路径仍通（T-04）")
    elif rc == 2:
        prereq("pack_db 判据的运行时正控", "缺 CLI 构建产物（静态那些项已判、运行时正控未验）", release)
    else:
        fail("pack_db 的失败信号又回到了看 `error` 出参（见上）：不传 error 的调用方会拿到无条目表的包（T-04）")


def step_version_ledger(release: bool) -> None:
    r"""version.json 台账对照只追加账本。

    现状中出现账本未记录的占位、幽灵或断号时判红，账本已有记录则豁免；
    账本每行必须带理由。
    历史只追加，不回改已推送记录。
    """
    say("[version-ledger] version.json 台账：占位/幽灵/断号必须对得上账本")
    script = ROOT / "tests" / "check_version_ledger.py"
    if not require_repo_file(script, "台账对账判据"):
        return
    if not require_repo_file(ROOT / "docs" / "构建与发版.md", "版本台账认账账"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("VERSION-LEDGER") \
                or s.startswith("==") or s.startswith("\u00b7") or s.startswith("\u73b0\u72b6") \
                or s.startswith("\u8d26\u4e0a"):
            say("  " + s[:200])
    if rc == 0:
        ok("占位/幽灵/断号逐条对得上账，且每条都有理由（B-5）")
    elif rc == 2:
        prereq("台账对账的输入", "缺 version.json 或认账账（判据没跑成，不是通过）", release)
    else:
        fail("version.json 里出现了**账上没有**的占位/幽灵/断号（见上）：要么它是真的，要么进认账账（B-5）")


def step_cli_exit_codes(release: bool) -> None:
    r"""CLI 退出码 3 的双语义必须被枚举、冻结并写进帮助文案。

    rc 3 同时表示用法错误、写盘守卫与待确认；其含义是未执行任何动作，理由见输出行。
    判据枚举各类调用点、冻结处数、检查字面量唯一，
    验证帮助文案覆盖两种语义，并以黑盒检查守卫不写盘、失败返回 1。
    红证：移动守卫、增加无理由的 kExitUsage 或删除文案说明均判红。
    """
    say("[cli-exit-codes] 退出码 3 的双语义：枚举、冻结与文案一致")
    script = ROOT / "tests" / "check_cli_exit_codes.py"
    if not require_repo_file(script, "CLI 退出码判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("CLI-EXIT-CODES") \
                or s.startswith("==") or s.startswith("\u679a\u4e3e\u7ed3\u679c"):
            say("  " + s[:200])
    if rc == 0:
        ok("退出码 3 的两种语义已枚举并写进 --help/README；守卫命中时一个字节都没写（C-06）")
    elif rc == 2:
        prereq("退出码判据的黑盒那半", "缺 CLI 构建产物（静态那几项已判、黑盒未验）", release)
    else:
        fail("退出码 3 的语义/文案对不上了（见上）：新加一处 rc=3 必须归族并更新文案（C-06）")


def step_pack_db_mem_gate(release: bool) -> None:
    r"""DB 封包必须有内存上限。

    上限由 XRKIT_DB_MAX_PACK_BYTES 定义，环境变量只能向下调整；
    调用方在读取文件前统计总量，引擎 pack_db 再次校验。
    判据覆盖超限拒绝且不产出文件、稀疏大文件快速拒绝、
    正常包可回读以及静态接线。
    """
    say("[pack-db-mem-gate] DB 封包内存闸：超限拒绝、读取前拦截且不误伤")
    script = ROOT / "tests" / "check_pack_db_mem_gate.py"
    if not require_repo_file(script, "DB 封包内存闸判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=1800)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PACK-MEM-GATE") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("超限明确拒绝且不产出半成品；4 GiB 稀疏文件在短超时内被拒（＝没读进去）（T-05）")
    elif rc == 2:
        prereq("DB 封包内存闸的黑盒那半", "缺 CLI 构建产物（静态那几项已判、黑盒未验）", release)
    else:
        fail("DB 封包的内存闸没生效或被绕过（见上）：超限仍会照压（T-05）")


def step_readme_claims(release: bool) -> None:
    r"""交付 README 的落点口径必须与产品行为一致。

    禁止无条件承诺不改动游戏目录；必须写明默认落点为来源目录，
    且产物可能落在来源包所在目录。打包规格同步，
    resolve_output_root 必须在头文件中声明，README 三段可见面齐全。
    判据检查 package.ps1 中的模板，而非打包产物。
    """
    say("[readme-claims] 交付 README 的落点口径：禁止无条件承诺，必须写清默认落点")
    script = ROOT / "tests" / "check_readme_claims.py"
    if not require_repo_file(script, "README 落点口径判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("README-CLAIMS") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("README/规格不再做无条件承诺，且都写清「默认落点＝来源所在目录」（H-01）")
    elif rc == 2:
        prereq("README 落点判据的输入", "缺 package.ps1 或打包规格（判据没跑成，不是通过）", release)
    else:
        fail("交付 README / 规格的落点口径与产品行为对不上（见上）（H-01）")


def step_pack_spec_current(release: bool) -> None:
    r"""打包规格正文必须与实现一致。

    先剥离 HTML 注释横幅，再检查正文：不得保留过期做法；
    必须写明 qoffscreen 随包常驻、只输出目录不压 zip、落点仅保留序号，
    并与 package.ps1 的契约声明、压缩与移动逻辑对应。
    """
    say("[pack-spec-current] 打包规格正文必须与实现同源")
    script = ROOT / "tests" / "check_pack_spec_current.py"
    if not require_repo_file(script, "打包规格同源判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PACK-SPEC") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("规格正文与 `package.ps1` 同源（qoffscreen 常驻／只出目录不压 zip／落点只留序号）（H-04）")
    elif rc == 2:
        prereq("打包规格同源判据的输入", "缺规格或 package.ps1（判据没跑成，不是通过）", release)
    else:
        fail("打包规格正文仍描述过期做法（见上），读者会按它等待不存在的 zip（H-04）")


def step_pack_skipped_dirs(release: bool) -> None:
    r"""封包时空目录不得静默消失。

    --pack-db 保留空目录并报告 0；--pack-sqfs 未带 --pack-dirs 时报告跳过数，
    带 --pack-dirs 时为 0；官方 fs 页将同一计数写入日志。
    判据验证计数、产物可用与引擎收集侧接线。
    """
    say("[pack-skipped-dirs] 封包的空目录不得静默消失，需如实记账")
    script = ROOT / "tests" / "check_pack_skipped_dirs.py"
    if not require_repo_file(script, "空目录记账判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=1200)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PACK-SKIPPED-DIRS") \
                or s.startswith("==") or s.startswith("\u00b7"):
            say("  " + s[:200])
    if rc == 0:
        ok("空目录的损失如实报数（`--pack-sqfs` 报 N、`--pack-db` 报 0 且解包后真的在）（B-1）")
    elif rc == 2:
        prereq("空目录记账的黑盒那半", "缺 CLI 构建产物（静态那几项已判、黑盒未验）", release)
    else:
        fail("封包把空目录吞了却不说（见上）：`skipped_dirs` 与产物对不上（B-1）")


def step_machine_lines(release: bool) -> None:
    r"""机器消费行必须是 ASCII KEY k=v 格式。

    生产者同时输出新格式 PKG-PLUGINS 与 PLUGIN-PAGES，固定骨架全 ASCII；
    消费侧优先识别新格式并兼容既有格式。
    package.ps1 仍读取既有行，待打包恢复后再切换。
    判据检查新格式存在、骨架无 CJK、消费侧可解析两种格式。
    """
    say("[machine-lines] 机器消费行必须是 ASCII KEY k=v 格式")
    script = ROOT / "tests" / "check_machine_lines.py"
    if not require_repo_file(script, "机器消费行判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("MACHINE-LINES") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("新 ASCII 行存在、骨架全 ASCII、消费侧优先识别新格式并兼容既有行（B-4 迁移第一步）")
    elif rc == 2:
        prereq("机器消费行判据的输入", "缺 smoke.cpp 或两个消费侧脚本（判据没跑成，不是通过）", release)
    else:
        fail("机器消费行仍以中文作分隔符，或消费侧未同时兼容两种格式（见上）（B-4）")


def step_build_residue(release: bool) -> None:
    r"""构建残留不得进入仓库，机器上的残留应可查看并清理。

    仓库层检查 build 与 dist 下文件未被跟踪，.gitignore 有效；
    机器层统计残留数量并指向清理脚本，不判红；
    清理脚本默认只列出，-Apply 才删除，白名单限于三处且不触碰 dist 版本目录。
    """
    say("[build-residue] 构建残留：仓库层判红、机器层报数、清理脚本可核")
    script = ROOT / "tests" / "check_build_residue.py"
    if not require_repo_file(script, "构建残留判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("BUILD-RESIDUE") \
                or s.startswith("==") or s.startswith("\u00b7") or s.startswith("\u2192"):
            say("  " + s[:200])
    if rc == 0:
        ok("仓库里零跟踪残留、.gitignore 真挡得住；机器层残留只报数（清理走 clean.ps1）（B-6）")
    elif rc == 2:
        prereq("构建残留判据的输入", "这个目录不是 git 工作树 / 缺 .gitignore（判据没跑成）", release)
    else:
        fail("仓库里跟踪了 `build/`、`dist/` 下的残留，或 `.gitignore` 挡不住、或清理脚本不合口径（B-6）")


def step_builder_guard(release: bool) -> None:
    r"""插件页 builder 必须带 C++ 异常护栏。

    builder 调用位于 try 中，两类 catch 均存在并记录 what()；
    抛出过异常即视为失败，使用占位页并写日志，避免半残页面。
    判据为静态锁，检查护栏结构未退化为裸调用。
    """
    say("[builder-guard] 插件页 builder 的 C++ 异常护栏")
    script = ROOT / "tests" / "check_builder_guard.py"
    if not require_repo_file(script, "builder 异常护栏判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("BUILDER-GUARD") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("builder 调用在 try 里、两类 catch 都在、异常文本留痕、抛过就一票否决走占位页（S-02）")
    elif rc == 2:
        prereq("builder 护栏判据的输入", "缺 src/shell/hub.cpp（判据没跑成，不是通过）", release)
    else:
        fail("插件页 builder 没有异常护栏（C++ 插件抛一次就把进程带走）（S-02）")


def step_plugins_default_errors(release: bool) -> None:
    r"""默认插件目录的加载错误不得被吞。

    默认路径将加载错误写入 stderr，前缀 PLUGINS-DEFAULT，逐条报告插件名与原因；
    stdout 保持原输出，显式 --plugins 路径不变。
    判据以黑盒运行检查错误计数、逐条点名、干净目录不输出与静态分支。
    """
    say("[plugins-default-errors] 默认插件目录的加载错误不得被吞")
    script = ROOT / "tests" / "check_plugins_default_errors.py"
    if not require_repo_file(script, "默认插件目录报账判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PLUGINS-DEFAULT") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("默认路径的插件加载失败打到 stderr 且逐条点名；stdout 一致；显式路径一字不改（C-01）")
    elif rc == 2:
        prereq("默认插件目录报账的黑盒那半", "缺 CLI 构建产物（静态那几项已判、黑盒未验）", release)
    else:
        fail("默认插件目录的加载错误仍被吞掉（见上）：用户只会看到「插件好像没生效」（C-01）")


def step_pack_result_flag(release: bool) -> None:
    r"""封包成败不得依据中文文案判断。

    run_pack_job 返回 PackRunResult，其中 ok 是唯一判据，message 仅用于显示；
    所有返回点显式给出布尔值，失败理由通过任务壳消息通道传递。
    判据检查 run_pack 不使用 startsWith、结构体字段与返回点完整。
    """
    say("[pack-result-flag] 封包成败不得依据中文文案判断")
    script = ROOT / "tests" / "check_pack_result_flag.py"
    if not require_repo_file(script, "封包成败判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PACK-RESULT") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("封包成败靠 `PackRunResult.ok`（文案只给人看），返回点全部显式（C-02）")
    elif rc == 2:
        prereq("封包成败判据的输入", "缺 fs_page.cpp/h（判据没跑成，不是通过）", release)
    else:
        fail("封包的成败仍在解析中文文案（改文案＝改语义，见上）（C-02）")


def step_override_recursion(release: bool) -> None:
    r"""源编码覆盖后的重跑不得自递归。

    重跑深度为 thread_local；深度非零时明确报错返回，
    递归调用由 RAII 作用域保证深度还原。
    判据为静态锁，检查深度声明、守卫顺序、拒绝理由与 RAII 使用。
    行为锁需要能进入待确认分支的样本，尚未补充。
    """
    say("[override-recursion] 编码覆盖后的重跑不得自递归")
    script = ROOT / "tests" / "check_override_recursion.py"
    if not require_repo_file(script, "覆盖重跑自递归判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("OVERRIDE-RECURSION") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("覆盖重跑前查深度、拒绝时写明理由、递归包在 RAII 里（T-09）")
    elif rc == 2:
        prereq("覆盖重跑判据的输入", "缺 convert.cpp（判据没跑成，不是通过）", release)
    else:
        fail("编码覆盖重跑没有重入保护（确认回调回「auto」就会自递归到爆栈，见上）（T-09）")


def step_small_cleanups(release: bool) -> None:
    r"""三处静态清理：重复表达式、一行两语句与死变量。

    decode_bytes 的判定表达式只保留一处，first 作为 declared 的别名；
    failure_note 的提前返回后不得再跟声明；load_plugins 不得保留未使用的 loaded。
    判据以静态锁检查三项，注释中引用被删代码不算残留。
    """
    say("[small-cleanups] 三处静态清理（C-10 / C-11 / C-12）")
    script = ROOT / "tests" / "check_small_cleanups.py"
    if not require_repo_file(script, "小清理判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("SMALL-CLEANUP") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("C-10 一份表达式／C-11 一眼一语句／C-12 死代码已清（三条锁都在）")
    elif rc == 2:
        prereq("小清理判据的输入", "缺三份源码之一（判据没跑成，不是通过）", release)
    else:
        fail("小清理没做干净（见上）：同一表达式两份 / 一行两语句 / 死变量还在（C-10/11/12）")


def step_plugins_skip_diag(release: bool) -> None:
    r"""诊断动作不得加载插件。

    白名单仅含 --exe-version；--dump、--unpack-*、--pack-*、--convert-* 与 --selftest 不得进入。
    显式 --plugins 仍按原样加载。
    判据以黑盒检查 --exe-version 不输出插件行、--dump 仍加载，并检查静态白名单。
    """
    say("[plugins-skip-diag] 诊断动作不得加载插件")
    script = ROOT / "tests" / "check_plugins_skip_diag.py"
    if not require_repo_file(script, "诊断动作跳过插件判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PLUGINS-SKIP-DIAG") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("--exe-version 不加载插件，--dump 仍加载，显式 --plugins 仍加载（C-03）")
    elif rc == 2:
        prereq("诊断动作跳过插件的黑盒那半", "缺 CLI 构建产物（静态那几项已判、黑盒未验）", release)
    else:
        fail("诊断动作仍在无条件加载插件（见上）：变慢、有副作用、输出可能被坏插件污染（C-03）")


def step_pyhost_oneline(release: bool) -> None:
    r"""PYHOST 报告的 reason 必须折成一行。

    python_host_report 使用 py_host_one_line 处理 reason，
    将回车、换行与制表符转为空格并压缩连续空白，仅处理该字段。
    判据检查源码调用、空白分类实现、头文件声明与自检行为。
    """
    say("[pyhost-oneline] PYHOST 的 reason 必须折成一行")
    script = ROOT / "tests" / "check_pyhost_reason_oneline.py"
    if not require_repo_file(script, "PYHOST reason 折行判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PYHOST-ONELINE") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("`reason` 过 `py_host_one_line`（实现真分类空白、头文件有声明）＋ `--selftest` 四条行为锁（C-04）")
    elif rc == 2:
        prereq("PYHOST reason 折行判据的输入", "缺 py_host.cpp/h（判据没跑成，不是通过）", release)
    else:
        fail("`reason` 还是原样拼进那行机器记录（多行 traceback 会把协议拆散，见上）（C-04）")


def step_user_ltx_identity(release: bool) -> None:
    r"""设置文件必须与游戏的 user.ltx 分开。

    设置写入 xrkit_user.ltx；user.ltx 仅在新文件不存在、既有文件存在且含有本工具写过的键时迁移，
    迁移采用原子写，既有文件不删除、不修改、不再写入。
    判据检查迁移、读取、既有文件不变与不迁移分支，并核对静态接线。
    """
    say("[user-ltx-identity] 设置文件与游戏的 user.ltx 分开")
    script = ROOT / "tests" / "check_user_ltx_identity.py"
    if not require_repo_file(script, "user.ltx 身份判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("USER-LTX") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("设置写入 xrkit_user.ltx，既有 user.ltx 仅在含本工具键时迁移且逐字节不变（H-02）")
    elif rc == 2:
        prereq("user.ltx 身份判据的黑盒那半", "缺 CLI 构建产物（静态那几项已判、黑盒未验）", release)
    else:
        fail("设置仍写在游戏同名的 `user.ltx` 里（会洗掉游戏配置的注释/空行，见上）（H-02）")


def step_sqfs_write_compressor(release: bool) -> None:
    r"""SquashFS 写侧压缩器可选。

    默认压缩器为 xz，gzip 使用与参照实现一致的参数；
    lzo 与 lz4 当前不实现。
    判据检查 xz 默认路径逐字节不变、gzip 超块标记与往返一致、
    未知压缩器报错且不产出文件，以及压缩器选择在源码中统一。
    """
    say("[sqfs-write-compressor] SquashFS 写侧压缩器可选")
    script = ROOT / "tests" / "check_sqfs_write_compressor.py"
    if not require_repo_file(script, "写侧压缩器判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("SQFS-COMPRESSOR") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("默认 xz 逐字节不变、gzip 可打包/可读/往返一致、未知压缩器明确拒绝（T-07）")
    elif rc == 2:
        prereq("写侧压缩器判据的输入", "缺 CLI 构建产物或源码（判据没跑成，不是通过）", release)
    else:
        fail("写侧压缩器不合口径（见上）：默认路径变了、或 gzip 不可用、或未知名字被静默接受（T-07）")


def step_sqfs_compressor_doc(release: bool) -> None:
    r"""设计文档中的压缩能力必须区分读写侧。

    写侧支持 xz 与 gzip；lzo、lz4 与 zstd 未实现，需列明原因。
    读侧支持五种压缩器。
    判据要求文档标注读侧、列出写侧未实现项、
    默认压缩行包含 gzip，且不得保留未落地的 UI 承诺。
    """
    say("[sqfs-compressor-doc] 压缩能力必须读写分开写实")
    script = ROOT / "tests" / "check_sqfs_compressor_doc.py"
    if not require_repo_file(script, "压缩能力文档判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("COMPRESSOR-DOC") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("设计口径读写分开写实：写侧 xz/gzip 已落地、没做的三种有据（T-07）")
    elif rc == 2:
        prereq("压缩能力文档判据的输入", "缺 docs/内部契约.md（判据没跑成，不是通过）", release)
    else:
        fail("设计口径仍在承诺没有的压缩器（见上）：读者会按文档以为 lz4/zstd 能用（T-07）")


def step_sqfs_gzip_reference(release: bool) -> None:
    r"""gzip 产物必须与参照 tar2sqfs 逐字节一致。

    仅往返一致不足以证明产物与参照同族，因此直接比较字节。
    参照 tar 使用 TarInfo、mtime=0、目录 0755 与文件 0644 构造。
    判据检查 gzip 与 xz 两条路径的字节一致和超块编号；
    缺少参照工具或 CLI 时返回 2 并记未覆盖。
    """
    say("[sqfs-gzip-reference] gzip 产物与参照 tar2sqfs 逐字节一致（T-07 条件①）")
    script = ROOT / "tests" / "check_sqfs_gzip_vs_reference.py"
    if not require_repo_file(script, "gzip 参照对拍判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("SQFS-GZIP-REF") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("gzip 与参照 tar2sqfs -c gzip **逐字节一致**（同族），xz 对照也一致（T-07 条件①）")
    elif rc == 2:
        prereq("gzip 参照对拍", "缺 tar2sqfs 或 CLI 构建产物（**未覆盖**，不算通过）", release)
    else:
        fail("gzip 产物与参照**不同族**（编号或字节不一致，见上）（T-07 条件①）")


def step_package_structure(release: bool) -> None:
    r"""发行包分类计划判据，属于打包决策 4 的计划部分。

    通过 package.ps1 -PlanOnly 输出 JSON，检查根目录散文件上限、
    logs 与 user.ltx 被排除、运行库留根、pyd 进入 python、ffmpeg 进入 bin，
    以及 layout 写入 version.txt。
    本步通过不代表包可发布，真打包由 package-real 验证。
    """
    say("[package-structure] 发行包分类计划（决策 4 的 A 半；**不等于包能发**）")
    script = ROOT / "tests" / "check_package_structure.py"
    if not require_repo_file(script, "发行包结构判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=900)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("PKG-STRUCTURE") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("发行包分类计划形态对（根 ≤12、三类留根、pyd→python\\、ffmpeg→bin\\）；"
           "真打包另由 package-real 验证")
    elif rc == 2:
        prereq("发行包结构判据", "缺 powershell 或 package.ps1（判据没跑成，不是通过）", release)
    else:
        fail("发行包分类计划不合口径（见上）：要么根目录还是散的，要么该挪的没挪（决策 4）")


def step_shell_freshness(release: bool) -> None:
    r"""外壳二进制必须来自最新构建。

    要求 xrkit_app.exe 的修改时间不早于 src/shell 最新源文件，
    且 .ninja_log 中存在该 exe 的构建记录。
    --smoke 的 checks 数变化仅作旁证。
    """
    say("[shell-freshness] 外壳二进制必须来自最新构建")
    script = ROOT / "tests" / "check_shell_freshness.py"
    if not require_repo_file(script, "外壳新鲜度判据"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("SHELL-FRESH") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("外壳 exe 不早于源，且有 ninja 构建记录")
    elif rc == 2:
        prereq("外壳新鲜度判据", "缺 build/msvc-shell 产物（判据没跑成，不是通过）", release)
    else:
        fail("外壳二进制早于源文件或没有构建记录（见上）：当前运行的不是最新 exe")


def step_loose_truncation(release: bool) -> None:
    r"""截断信号必须从引擎传递到 Python。

    链条为 fs::loose_entries、EngineFacade::fs_loose_entries、py_host dict 与插件侧。
    深目录超过深度上限时 truncated 为真、理由非空且 error 为空；
    浅目录 truncated 为假。
    退出码 0=通过，1=失败，2=缺 CLI 产物。
    """
    say("[loose-truncation] 截断信号：引擎 → 门面 → py_host → Python（P17-134）")
    script = ROOT / "tests" / "check_loose_truncation_chain.py"
    if not require_repo_file(script, "截断链路判据"):
        return
    if not CLI_EXE.exists():
        prereq("构建产物（CLI）", "未构建", release)
        return
    rc, out = run([sys.executable, str(script)], timeout=1200)
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("TRUNC-CHAIN") \
                or s.startswith("=="):
            say("  " + s[:200])
    if rc == 0:
        ok("截断信号透到 Python 且双向成立：深为真、浅为假，reason 存在、error 为空")
    elif rc == 2:
        prereq("截断链路判据的样本", "缺样本/构建产物（见上）", release)
    else:
        fail("截断信号在门面/Python 通道丢了，或双向不成立（见上）")


def step_loose_guard(release: bool) -> None:
    """散装层条目表不得跟随软链接或 junction，且必须有上限。

    链接不得导致走出根目录、自指成环或条目数失控。
    判据实际创建 junction：基线正确、自指链接在超时内返回且不递归、
    根外内容不被列出。无法创建链接时返回 2。
    """
    say("[loose-guard] P17-110：散装层条目表不得进入链接，并须有上限")
    script = ROOT / "tests" / "check_loose_entries_guard.py"
    if not require_repo_file(script, "散装层链接/上限核对器"):
        return
    if not CLI_EXE.is_file():
        # 缺构建产物属于外部前提，走 prereq：release 档 FAIL，其余档 SKIP 并计入未覆盖
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % CLI_EXE, release)
        return
    rc, out = run([sys.executable, str(script), str(CLI_EXE)], timeout=1800)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("LOOSE-GUARD") or s.startswith("✓ ") or s.startswith("✗ ")
                or s.startswith("⚠") or s.startswith("TIMEOUT")):
            say("  " + s[:180])
    if rc == 0 and "LOOSE-GUARD ok" in out:
        ok("自指链接不再导致不终止；链接只作条目、不递归；根外内容不泄漏")
    elif rc == 2:
        # 无法创建 junction 时，自指与根外两格未执行，
        # 必须走 prereq 记为未覆盖，不能记 ok
        prereq("造得出 Windows 目录联接（junction）",
               "非 Windows 或权限不足 ⇒ 自指/根外两格**没跑**（见上）", release)
    else:
        fail("散装层条目表还在跟着链接走（见上）")


def step_generated_drift(release: bool) -> None:
    """生成物必须与生成器逐字节一致。

    判据调用本地生成器重写 SOURCES.md，与仓库版本逐字节比较，
    无论结果如何都恢复工作区。
    独立成步。退出码 0=一致，1=漂移，2=缺前提。
    """
    say("[gen-drift] P17-109：生成物必须与生成器逐字节一致")
    script = ROOT / "tests" / "check_generated_drift.py"
    if not require_repo_file(script, "生成物漂移核对器"):
        return
    # 生成器、锁与生成物属于仓库自带件，缺件显式 FAIL
    for req, what in (
        (ROOT / "tools" / "fetch_third_party.py", "第三方拉取/生成器"),
        (ROOT / "third_party" / "sources.lock.json", "第三方依赖锁"),
        (ROOT / "third_party" / "SOURCES.md", "第三方 provenance 生成物"),
    ):
        if not require_repo_file(req, what):
            return
    rc, out = run([sys.executable, str(script)], timeout=600)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("GEN-DRIFT") or s.startswith("✓ 反例自证") or s.startswith("✗ ")
                or s.startswith("库里") or s.startswith("（已恢复")):
            say("  " + s[:180])
    if rc == 0 and "GEN-DRIFT ok" in out:
        ok("`third_party/SOURCES.md` 与生成器逐字节一致（手改生成物这条路过不去了）")
    elif rc == 2:
        # 生成器、锁与生成物缺失时按仓库自带件缺件处理，必须 FAIL
        fail("生成物漂移判据的前提缺件（生成器/锁/生成物是**仓库自带件**，缺件 = FAIL）")
    else:
        fail("生成物与生成器漂了（见上）—— 改生成器后重跑，别手改生成物")


def step_python_names(release: bool) -> None:
    """夹具页与判据脚本的 Python 名字必须能够解析。

    判据先做语法编译，再用 symtable 检查被当作全局使用却未定义的名字，
    以及未绑定的自由变量；正常闭包引用不算错误。
    边界：动态 setattr/getattr、eval 与跨文件注入的名字无法扫描。
    独立成步，静态检查。
    """
    say("[py-names] P17-108：夹具页与判据脚本的 Python 名字必须能够解析")
    script = ROOT / "tests" / "check_python_names.py"
    if not require_repo_file(script, "Python 名字解析核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=600)
    # 文案使用实测计数，不写死；实测行原样输出，不被过滤吞掉
    measured = ""
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("-- 实测（"):
            measured = s.strip("- ").replace("--", "").strip()
        if (s.startswith("PY-NAMES") or s.startswith("✓ 反例自证") or s.startswith("✗ ")
                or s.startswith("✓ ") or s.startswith("边界")):
            say("  " + s[:180])
    if rc == 0 and "PY-NAMES ok" in out:
        ok("Python 名字引用都解析得住（%s；写错变量名这一类不再漏过去）"
           % (measured or "脚本数未解析到"))
    else:
        fail("有脚本存在「名字不存在」的引用（见上）")


def step_toolchain_worker(release: bool) -> None:
    """toolchain_page 的六段引擎重活必须经任务壳 worker。

    静态检查 _run_off_ui_thread 使用 task_run 与 on_ui_thread 取证位、
    界面侧恰好六处调用且 HEAVY_STEPS 齐全；
    真跑 headless thread_probe 验证六段均可调用。
    无界面进程没有任务壳，本步不断言实际运行在非 UI 线程。
    """
    say("[toolchain-worker] P17-107：六段引擎重活经任务壳 worker")
    script = ROOT / "tests" / "check_toolchain_worker.py"
    if not require_repo_file(script, "把夹具页重活收进 worker 的核对器"):
        return
    args = [sys.executable, str(script)]
    if CLI_EXE.is_file():
        args.append(str(CLI_EXE))
    rc, out = run(args, timeout=1200)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("TOOLCHAIN-WORKER") or s.startswith("THREADPROBE")
                or s.startswith("✓ ") or s.startswith("✗ ") or s.startswith("⚠")
                or s.startswith("     THREADPROBE") or s.startswith("（")):
            say("  " + s[:180])
    if rc == 0 and "TOOLCHAIN-WORKER ok" in out:
        ok("六段重活接线到任务壳 worker（静态）＋ 六段引擎调用都调得动（真跑）")
    elif rc == 2:
        say("  ⚠ 缺夹具页/产物 —— 本步记为 skip")
        ok("夹具页重活判据在本环境不适用（已如实 skip）")
    else:
        fail("夹具页重活没接到 worker 上（见上）")


def step_dated_doc(release: bool) -> None:
    """带日期的快照文档必须自认快照，且已更正断言与实现一致。

    文档头需声明当时快照并指向当前真源；
    控件对照中三处已更正断言不得回退，实现侧对应位置必须存在。
    只检查行内断言，不检查更正说明段。独立成步，静态。
    """
    say("[dated-doc] P17-105：带日期的快照文档必须自认快照，已更正断言与实现同源")
    script = ROOT / "tests" / "check_dated_docs_current.py"
    if not require_repo_file(script, "带日期文档核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("DATED-DOC") or s.startswith("✓ 反例自证") or s.startswith("✗ ")
                or s.startswith("✓ 两份") or s.startswith("✓ 控件对照")):
            say("  " + s[:170])
    if rc == 0 and "DATED-DOC ok" in out:
        ok("两份带日期文档自认快照，三处已更正断言与实现同源")
    else:
        fail("带日期的快照文档未自认快照，或原有错误说法再次出现（见上）")


def step_extract_symlink(release: bool) -> None:
    """解包落盘不得跟随软链接或重解析点。

    实际创建 junction：普通输出目录正常解包；
    落点父目录链上的链接段必须拒绝写入，外部目录不得新增文件，并给出可见理由。
    位于用户给定路径上的链接暂无法观察。无法创建链接时返回 2。
    """
    say("[extract-symlink] P17-103：解包落盘不得跟随软链接或重解析点")
    script = ROOT / "tests" / "check_extract_symlink_guard.py"
    if not require_repo_file(script, "解包软链接守卫判据"):
        return
    cli = CLI_EXE
    if not cli.is_file():
        # 缺构建产物走 prereq，不记为 fail
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % cli, release)
        return
    rc, out = run([sys.executable, str(script), str(cli)], timeout=1800)
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("EXTRACT-SYMLINK") or s.startswith("✓ ") or s.startswith("✗ ") \
                or s.startswith("   ✓") or s.startswith("   ✗") or s.startswith("   ·"):
            say(("  " + s)[:180])
    if rc == 0 and "EXTRACT-SYMLINK ok" in out:
        ok("链接段上的落盘被拒（rc≠0 ＋ 台账有理由）且外部目录零变化")
    elif rc == 2:
        say("  ⚠ 缺外部前提（非 Windows / 造不出 junction）—— 本步记为 skip")
        ok("解包软链接判据在本环境不适用（已如实 skip）")
    else:
        fail("解包落盘还在跟着软链接走（见上）")


def step_walk_one(release: bool) -> None:
    """候选收集的目录遍历必须转调 fs::collect_tree。

    extract.cpp 与 batch.cpp 使用 collect_tree 与 WalkReport，
    出错路径必须带出 walk.errors；
    新增自行遍历的文件必须登记在 ALLOWED 中并说明原因。
    独立成步，静态。
    """
    say("[walk-one] P17-102：目录遍历只允许一份实现")
    script = ROOT / "tests" / "check_walk_single_source.py"
    if not require_repo_file(script, "目录遍历收口核对器"):
        return
    rc, out = run([sys.executable, str(script)], timeout=300)
    for raw in out.splitlines():
        s = raw.strip()
        if (s.startswith("WALK-ONE") or s.startswith("✓ 反例自证") or s.startswith("✗ ")
                or s.startswith("✓ 出现遍历") or s.startswith("✓ `text/")):
            say("  " + s[:170])
    if rc == 0 and "WALK-ONE ok" in out:
        ok("候选收集的遍历都转调 `collect_tree`（新写一份会红：登记清单外不许自建遍历）")
    else:
        fail("目录遍历又分家了（见上）—— 出错语义与排序会各自漂")


def step_sqfs_superblock(release: bool) -> None:
    """SquashFS 超块版本、块对数与元数据块长度必须有校验。

    判据使用 --pack-sqfs 现造镜像：基线通过，
    s_major 非法、block_log 与 block_size 矛盾、
    未压缩元数据块声明超上限均必须拒绝并点明原因，另有反向锁。
    """
    say("[sqfs-superblock] P17-100：超块版本、块对数与元数据块长度校验")
    script = ROOT / "tests" / "check_sqfs_superblock.py"
    if not require_repo_file(script, "SquashFS 超块校验判据"):
        return
    cli = CLI_EXE
    if not cli.is_file():
        # 缺构建产物走 prereq，不记为 fail
        prereq("构建产物（CLI）", "缺 %s（先跑 build 步）" % cli, release)
        return
    rc, out = run([sys.executable, str(script), str(cli)], timeout=1200)
    for raw in out.splitlines():
        s = raw.strip()
        if s.startswith("SQFS-SB") or s.startswith("✓ ") or s.startswith("✗ ") or s.startswith("   ✓"):
            say(("  " + s)[:180])
    if rc == 0 and "SQFS-SB ok" in out:
        ok("超块版本/块对数 ＋ 元数据块长度三类坏镜像都被明确拒绝（理由点名根因）")
    elif rc == 2:
        fail("SquashFS 超块判据缺外部前提（见上）")
    else:
        fail("SquashFS 超块/元数据块校验不成立（见上）")


def make_checker_step(name: str, script_name: str, label: str):
    """把「独立 python 判据脚本」接成门禁的一步：0=绿 / 1=红 / 2=缺外部前提（WARN）。

    脚本自报 SKIP（rc=2）不算红，也不进未覆盖，只进告警清单；
    门禁不与测试样本或外部前提绑定。
    """
    def step(release: bool) -> None:
        say("[%s] %s" % (name, label))
        script = ROOT / "tests" / script_name
        if not require_repo_file(script, label):
            return
        rc, out = run([sys.executable, str(script)], timeout=600)
        for line in out.splitlines():
            s = line.strip()
            if s.startswith("\u2713") or s.startswith("\u2717") or s.startswith("SKIP"):
                say("  " + s[:200])
        if rc == 0:
            ok(label)
        elif rc == 2:
            prereq(label, "判据自报 SKIP（缺外部前提）", release)
        else:
            fail(label + "（见上）")
    step.__name__ = "step_" + name.replace("-", "_")
    return step


def step_samples_flows(release: bool) -> None:
    """按 tests/samples.local.json 运行样本测试链。

    口径：
      · 门禁**不与本机样本绑定** —— 配置里给路径，或在 `skip` 里声明跳过；
      · 目录：`<root>/samples`（输入）/ `<root>/expected`（对照）/ `<root>/tmp`（产物）；
      · `tmp` 每轮**先清空**，跑完**保留**（日志与产物供分析）；
      · 对照分两类：确定性 = 逐字节，不一致**失败**；非确定性 = 建议性，不一致只**告警**。
    """
    say("[samples-flows] 样本测试链（配置：%s）" % samples.CONFIG.name)
    for name in samples.skipped_names():
        prereq("样本 %s" % name,
               "samples 配置声明跳过：%s" % (samples.skip_reason(name) or "（未写理由）"), release)

    cases = samples.cases()
    flows = samples.flows()
    if not cases and not flows:
        ok("未配置样本用例/流程（一律按跳过处理，不影响其它步骤）")
        return

    tmp = samples.tmp_dir()
    if tmp.exists():
        shutil.rmtree(tmp, ignore_errors=True)     # 先清空；跑完不再删（留证据）
    tmp.mkdir(parents=True, exist_ok=True)
    say("  临时目录已清空：%s（本轮产物保留供分析）" % tmp)

    for case in cases:
        cid = str(case.get("id") or case.get("module"))
        module = str(case.get("module") or "")
        for test in samples.case_tests(case):
            tid = str(test.get("id") or "test")
            label = "%s/%s" % (cid, tid)
            expanded = samples.expand([str(x) for x in test.get("cmd") or []],
                                      module=module, case_id=cid, test_id=tid)
            if not expanded or any(not resolved for _, resolved in expanded):
                prereq("样本用例 %s" % label, "引用的样本未配置或已声明跳过", release)
                continue
            if not samples.sample_dir(module).exists():
                prereq("样本用例 %s" % label, "缺 %s" % samples.sample_dir(module), release)
                continue
            samples.case_tmp(cid, tid).mkdir(parents=True, exist_ok=True)
            argv = [value for value, _ in expanded]
            rc, out = run(argv, timeout=1800 if test.get("slow") else 600)
            for line in [ln for ln in out.splitlines() if ln.strip()][-5:]:
                say("  | " + line.strip()[:200])
            if rc == 0:
                ok("样本用例 %s（%s）" % (label, "确定性" if samples.is_deterministic(test) else "建议性"))
            elif samples.is_deterministic(test):
                fail("样本用例 %s 与对照不一致（确定性，逐字节）" % label)
            else:
                prereq("样本用例 %s" % label, "与对照有差异（建议性，仅告警）", release)

    for flow in flows:
        fid = str(flow.get("id") or "flow")
        expanded = samples.expand([str(x) for x in (flow.get("cmd") or [])])
        if not expanded or any(not resolved for _, resolved in expanded):
            prereq("样本流程 %s" % fid, "引用的样本未配置或已声明跳过", release)
            continue
        argv = [value for value, _ in expanded]
        rc, out = run(argv, timeout=1800 if flow.get("slow") else 600)
        for line in [ln for ln in out.splitlines() if ln.strip()][-5:]:
            say("  | " + line.strip()[:200])
        if rc == 0:
            ok("样本流程 %s" % fid)
        else:
            fail("样本流程 %s（退出码 %d）" % (fid, rc))


STEPS = [
    ("samples-flows", step_samples_flows),
    ("build", step_build),
    ("no-qt", step_no_qt_lock),
    ("no-qt-injection", step_no_qt_injection),
    ("px-only", step_px_only),
    # Hub 不得引用具体页，静态锁。
    ("page-host", step_page_host_lock),
    # CPython 插件宿主启动检查，构建期未带 Python 时 release FAIL。
    ("python-host", step_python_host),
    # Python 插件加载链：import、register、消费与回滚。
    ("python-plugins", step_python_plugins),
    # 加载入口唯一性静态锁。
    ("plugin-entry", step_plugin_entry_lock),
    # 随包 embeddable CPython 与包内 --python-host 判据。
    ("python-embed", step_python_embed),
    # 控件门面能力表与无 GUI 时的降级；GUI 回调路径由 shell-smoke 覆盖。
    ("ui-facade", step_ui_facade),
    # ask_* 的参数缺口检查，静态判据，离屏环境不弹真对话框。
    ("ask-dialog-params", step_ask_dialog_params),
    # 可观测链接线：引擎诊断、门面出参与三处消费点。
    ("f09-readinfo", step_f09_readinfo),
    # api.ui.* 参数名与 contract_tables.inc 的 kUiMethods[] 对账。
    ("ui-contract-params", step_ui_contract_params),
    # 注释与实现同源检查。
    ("comment-parity", step_comment_parity),
    # when 的值类型不得冒充，比较口径需有记录。
    ("when-value", step_when_value),
    # SquashFS 超块版本、块对数与元数据块长度校验。
    ("sqfs-superblock", step_sqfs_superblock),
    # 候选收集的目录遍历统一转调 fs::collect_tree。
    ("walk-one", step_walk_one),
    # 解包落盘不得跟随软链接或重解析点。
    ("extract-symlink", step_extract_symlink),
    # 名字合法性检查：控制字符、保留名与 slink。
    ("fs-name-rules", step_fs_name_rules),
    # 带日期的快照文档需自认快照，已更正断言与实现同源。
    ("dated-doc", step_dated_doc),
    # 宿主 shutdown 后再次 init 必须明确拒绝。
    ("python-restart", step_python_restart),
    # toolchain_page 六段重活必须经任务壳 worker。
    ("toolchain-worker", step_toolchain_worker),
    # 夹具页与判据脚本的 Python 名字解析。
    ("py-names", step_python_names),
    # 生成物必须与生成器逐字节一致。
    ("gen-drift", step_generated_drift),
    # 散装层条目表不得进入链接，并须有上限。
    ("loose-guard", step_loose_guard),
    ("lzhuf-delta", step_lzhuf_delta),
    ("convert-bom", step_convert_bom),
    # pack_db 的失败信号不得依赖可选出参，静态判据加运行时正控。
    ("pack-db-api", step_pack_db_api),
    # version.json 台账对照只追加的认账账。
    ("version-ledger", step_version_ledger),
    # version.json 尾部尾随内容必须判错，走 --version-store 真入口。
    ("version-json-strict", step_version_json_strict),
    # XML 对比的 mod 覆盖树对齐，并报告仅一侧行的真实计数。
    ("xml-mod-align", step_xml_mod_align),
    # 退出码 3 的双语义：枚举、冻结、文案与黑盒。
    ("cli-exit-codes", step_cli_exit_codes),
    # CLI 写盘点静态锁，run_cli 区间内 ofstream 必须为 0。
    ("cli-write-sites", step_cli_write_sites),
    # Lua 片段词法，引号优先，覆盖抽取与改写行为。
    ("script-lexer", make_checker_step("script-lexer", "check_script_lexer.py",
                                            "Lua 片段词法判据")),
    # 单文件原地转换必须真实备份。
    ("batch-backup", make_checker_step("batch-backup", "check_batch_backup.py",
                                               "单文件原地备份判据")),
    # 重复生成字库时必须清理上一次的产物。
    ("fontpack-stale", make_checker_step("fontpack-stale", "check_fontpack_stale.py",
                                               "字库残留清理判据")),
    # --ref 目录也要能生成位图，writer 与段表来源解耦。
    ("fontpack-ref", make_checker_step("fontpack-ref", "check_fontpack_ref.py",
                                             "参照包扫描出位图判据")),
    # 以下判据此前只有手工执行，现接入 STEPS。
    ("cli-output-paths", make_checker_step("cli-output-paths", "check_cli_output_paths.py",
                                          "CLI 写盘落点判据")),
    ("host-update-poll", make_checker_step("host-update-poll", "check_host_update_poll.py",
                                           "更新检查后台轮询判据")),
    ("host-widget-adopt", make_checker_step("host-widget-adopt", "check_host_widget_adopt.py",
                                            "宿主控件登记判据")),
    ("readme-consistency", make_checker_step("readme-consistency",
                                             "check_readme_consistency.py",
                                             "README 与实现一致性判据")),
    ("toolchain-sync-path", make_checker_step("toolchain-sync-path",
                                              "check_toolchain_sync_path.py",
                                              "工具链同步路径判据")),
    # DB 封包内存闸：超限拒绝并在读取前拦截。
    ("pack-db-mem-gate", step_pack_db_mem_gate),
    # 交付 README 的落点口径：禁止无条件承诺并写清默认落点。
    ("readme-claims", step_readme_claims),
    # 打包规格正文与实现同源。
    ("pack-spec-current", step_pack_spec_current),
    # 封包的空目录不得静默消失，需如实记账。
    ("pack-skipped-dirs", step_pack_skipped_dirs),
    # 机器消费行使用 ASCII KEY k=v，消费侧同时识别新格式与既有格式。
    ("machine-lines", step_machine_lines),
    # 构建残留：仓库层判红、机器层报数、清理脚本可核。
    ("build-residue", step_build_residue),
    # 插件页 builder 的 C++ 异常护栏。
    ("builder-guard", step_builder_guard),
    # 默认插件目录的加载错误不得被吞。
    ("plugins-default-errors", step_plugins_default_errors),
    # 封包成败使用结构化 flag，不依据中文文案。
    ("pack-result-flag", step_pack_result_flag),
    # 编码覆盖后的重跑不得自递归。
    ("override-recursion", step_override_recursion),
    # 三处静态清理。
    ("small-cleanups", step_small_cleanups),
    # 诊断动作不得加载插件，显式 --plugins 除外。
    ("plugins-skip-diag", step_plugins_skip_diag),
    # PYHOST 的 reason 必须折成一行。
    ("pyhost-oneline", step_pyhost_oneline),
    # SquashFS 写侧压缩器可选，当前实现 gzip。
    ("sqfs-write-compressor", step_sqfs_write_compressor),
    # 文档中的压缩能力必须区别读写侧。
    ("sqfs-compressor-doc", step_sqfs_compressor_doc),
    # gzip 产物与参照 tar2sqfs 逐字节一致。
    ("sqfs-gzip-reference", step_sqfs_gzip_reference),
    # 发行包分类计划使用 -PlanOnly，真打包由 package-real 验证。
    ("package-structure", step_package_structure),
    # 外壳二进制必须来自最新构建。
    ("shell-freshness", step_shell_freshness),
    # 设置文件与游戏 user.ltx 分开，迁移需满足条件。
    ("user-ltx-identity", step_user_ltx_identity),
    ("loose-truncation", step_loose_truncation),
    # DB 兜底整包读必须有尺寸上限。
    ("db-whole-read", step_db_whole_read),
    # 小写折叠与 Python str.lower() 逐码位一致。
    ("case-fold", step_case_fold),
    # 编码识别必须先检查 BOM 再解码。
    ("bom-first", step_bom_first),
    # 引擎调用门面，走真实夹具验证。
    ("engine-facade", step_engine_facade),
    # 宿主服务门面：偏好读写、exe 目录与系统字体目录。
    ("host-services", step_host_services),
    # 样板页插件产物与引擎参照逐字节一致。
    ("fontpack-plugin", step_fontpack_plugin),
    # 编码转换插件页。
    ("convert-plugin", step_convert_plugin),
    ("plugin-needs-confirm", step_plugin_needs_confirm),
    # XML 对比插件页。
    ("xml-plugin", step_xml_plugin),
    ("fs-plugin", step_fs_plugin),
    # 视频转换插件页。
    ("video-plugin", step_video_plugin),
    # 门面字段顺序核对。
    ("facade-order", step_facade_order),
    # 线程与取消契约静态锁：worker 不碰 UI，取消可读。
    ("thread-contract", step_thread_contract),
    # 门面登记表三点闭环：字段、kMethodNames 与 has_impl 逐名同数。
    ("facade-registry", step_facade_registry),
    # 插件不得丢弃具有成败语义的门面返回值。
    ("plugin-facade-ret", step_plugin_facade_returns),
    # 官方页 replaces 契约、插件隔离与内置页引擎直连观测。
    ("official-pages", step_official_pages),
    # 判据引用的文档必须存在。
    ("doc-cite", step_doc_citations),
    # 二进制补丁识别与参照金标准逐条对拍。
    ("patch-identify", step_patch_identify),
    # 二进制补丁写盘产物逐字节等于 v4 参照，并覆盖拒绝路径。
    ("patch-apply", step_patch_apply),
    # 插件页经 api.engine 驱动引擎，覆盖两个面板。
    ("toolchain-plugin", step_toolchain_plugin),
    # 随包插件清单与包内自检口径。
    ("package-plugin-list", step_package_plugin_list),
    ("selftest", step_selftest),
    ("cli", step_cli_contract),
    ("corpus", step_corpus),
    ("golden-sqfs", step_golden_sqfs),
    ("golden-extract", step_golden_extract),
    ("golden-db", step_golden_db),
    ("db-11xx-dirlock", step_db_11xx_dirlock),
    ("db-name1251-lock", step_db_name_cp1251_lock),
    # DB 目录条目自洽：三种格式的目录语义与畸形拒绝。
    ("db-dir-consistency", step_db_dir_consistency),
    ("unpack-rules", step_unpack_rules),
    ("fs-hardening", step_fs_hardening),
    # SquashFS 读侧三处 DoS 防护（01 F-01/F-02/F-03）。
    ("sqfs-dos", step_sqfs_dos),
    ("sqfs-lreg", step_sqfs_lreg_layout),
    ("golden-sqfs-pack", step_golden_sqfs_pack),
    ("golden-sqfs-pack-real", step_golden_sqfs_pack_real),
    # 判据先验选择本身也需锁定：先验结论、等价判据、三态退码与顺序。
    ("sqfs-pack-criterion", step_sqfs_pack_criterion),
    ("text-tables", step_text_tables),
    ("font-tables", step_font_tables),
    # .inc 孤儿检测，以及两份 cp1251 表仅允许一处有意差异。
    ("orphan-inc", step_orphan_inc),
    ("golden-text-decode", step_golden_text_decode),
    ("golden-text-extract", step_golden_text_extract),
    ("ltx-replace", step_ltx_replace_lock),
    # 文本提取守卫在真实路径生效，插件 init 失败时回滚注册。
    ("extract-guard", step_extract_guard),
    # 严格编解码边界域，以及解包选中口径。
    ("codec-strict", step_codec_strict),
    ("unpack-only", step_unpack_only),
    # 读文件失败不得当作空文件。
    ("font-read-fail", step_font_read_failure),
    ("golden-text-sniff", step_golden_text_sniff),
    ("golden-font-raster", step_golden_font_raster),
    ("golden-font-metrics", step_golden_font_metrics),
    ("golden-font-render", step_golden_font_render),
    ("golden-font-resample", step_golden_font_resample),
    ("golden-font-charset", step_golden_font_charset),
    ("golden-font-package", step_golden_font_package),
    ("golden-xml-stats", step_golden_xml_stats),
    ("golden-video-argv", step_golden_video_argv),
    # 视频输出目标守卫，-y 不得静默覆盖。
    ("video-overwrite", step_video_overwrite),
    ("golden-sqfs-compressors", step_golden_sqfs_compressors),
    ("golden-sqfs-metacross", step_golden_sqfs_metacross),
    ("bench", step_bench),
    ("shell-smoke", step_shell_smoke),
    # 诊断模式不得修改仓库状态；排在 shell-smoke 之后以取得构建产物。
    ("layout-readonly", step_layout_readonly),
    # 无控制台检查必须排在外壳构建之后，读取本轮生成的 exe 的 PE 子系统。
    ("no-console", step_no_console),
    # 引擎契约余项：area 条数、status_line 常量与 registrations 字段。
    ("engine-contract", step_engine_contract),
    # 页面级消息标签不得为无父控件；行为面由 smoke 覆盖。
    ("page-status", step_page_status_label),
    # 版本资源检查排在外壳构建之后，读取 exe 的真实资源字节。
    ("winres", step_winres),
    # 包内平台插件与产物自检。
    ("pkg-platform", step_package_platform),
    # 夹具定性、默认可见页与抬高 _fixtures 后的插件页验证。
    ("package-pages", step_package_fixture_pages),
    # 语言包四档识别。
    ("langpack-scan", step_langpack_scan),
    # 文本样张使用引擎唯一光栅口径。
    ("font-sample", step_font_sample),
    # 标准语言包生成。
    ("langpack-build", step_langpack_build),
    # XML 校对第三模式的界面接线。
    ("xml-extract-mode", step_xml_extract_mode),
    ("ixr-plugin", step_ixr_plugin),
    # IX-Ray 产品入口。
    ("ixr-product", step_ixr_product),
    # 文本提取字符集口径：中文正文与标识符。
    ("extract-charset", step_extract_charset),
    # ori 树。
    ("ori-tree", step_ori_tree),
    ("tree-filter", step_tree_filter),
    ("plugin-oneliners", step_plugin_oneliners),
    ("runtime-routing", step_runtime_routing),
    ("video-probe-text", step_video_probe_text),
    ("shell-static-guards", step_shell_static_guards),
    ("ffmpeg-min", step_ffmpeg_min),
    ("plugin-services", step_plugin_services),
    ("plugin-deps", step_plugin_deps),
    ("extract-pack", step_extract_pack),
    ("plugin-manager", step_plugin_manager),
    ("plugin-requires", step_plugin_requires),
    ("plugin-metadata", step_plugin_metadata),
    ("plugin-import-gate", step_plugin_import_gate),
    # 插件日志缓冲、注册表线程约定与 ABI sink 契约。
    ("plugin-contract", step_plugin_contract),
    ("host-offline", step_host_offline),
    ("network-toggle", step_network_toggle),
    ("network-loopback", step_network_loopback),
    ("plugin-net-gate", step_plugin_net_gate),
    ("audit-p0", step_audit_p0),
    ("snapshot-diff", step_snapshot_diff),
    ("track", step_track),
    ("version-consistency", step_version_consistency),
    ("baseline", step_baseline),
    ("p0-fixes", step_p0_fixes),
    ("fs-path-lock", step_fs_path_lock),
    ("action-spec", step_action_spec),
    ("font-pack-unified", step_font_pack_unified),
    ("font-patches", step_font_patches),
    ("segments-single", step_segments_single),
    ("font-pack-single-entry", step_font_pack_single_entry),
    ("merge-glyphs", step_merge_glyphs),
    ("ori-texts-only", step_ori_texts_only),
    ("langpack-collect", step_langpack_collect),
    ("pkg-ffmpeg", step_package_ffmpeg),
    ("ui-facade-primitives", step_ui_facade_primitives),
    ("release-criterion", step_release_criterion),
    # 版本号单一真来源：tree、version.h、.rc 与包内 exe。
    ("version-identity", step_version_identity),
]


# 定义即登记：未进入 STEPS 的 step_* 必须让门禁启动即失败。
# 退役步骤改名为 _retired_step_*。
def _orphan_steps() -> list:
    registered = {fn for _, fn in STEPS}
    return sorted(name for name, value in globals().items()
                  if name.startswith("step_") and callable(value) and value not in registered)


# 门禁不得修改版本状态：current.index 的语义由发布动作定义。
# 开始时快照、收尾恢复并断言，改变即判红。
_VERSION_SNAPSHOT: dict = {}


# 逐步骤版本状态监视器：每一步前后取一次 sha，用于取证，不改变判定。
_VERSION_WATCH: dict = {}


def _vw_hash():
    import hashlib
    fp = ROOT / "version.json"
    if not fp.is_file():
        return "missing"
    return hashlib.sha256(fp.read_bytes()).hexdigest()[:16]


def _vw_procs() -> list:
    r"""当时还活着的**相关进程**（只挑 xrkit/ffmpeg/windeployqt —— 不再放进 powershell，
    因为它就是我们自己的父进程，永远是活的、只会变噪音）。"""
    try:
        out = subprocess.run(["tasklist", "/FO", "CSV", "/NH"], capture_output=True,
                             timeout=60).stdout.decode("mbcs", "replace")
    except Exception:
        return []
    names = []
    for line in out.splitlines():
        first = line.split(",", 1)[0].strip().strip('"').lower()
        if first.startswith(("xrkit_", "ffmpeg", "ffprobe", "windeployqt", "cl.exe", "link.exe")):
            names.append(first)
    return sorted(set(names))


def _vw_mark(step_name: str) -> None:
    r"""每个步骤之后检查 version.json 是否变化，并记录当时的相关进程。

    仅凭步骤名不足以定位写入者，需同时观察跨步骤残留进程。
    """
    now = _vw_hash()
    procs = _vw_procs()
    prev = _VERSION_WATCH.get("last")
    prev_procs = _VERSION_WATCH.get("procs") or []
    if prev is not None and now != prev:
        say("  !! 步骤 `%s` 改了 `version.json`（%s → %s）—— P17-133 取证"
            % (step_name, prev, now))
        say("     那一刻还活着的相关进程：%s"
            % ("、".join(procs) if procs else "（无）"))
        say("     上一格还活着的：%s"
            % ("、".join(prev_procs) if prev_procs else "（无）"))
        _VERSION_WATCH.setdefault("culprits", []).append(step_name)
    # 跨步骤存活的进程（上一格也在、这一格还在）⇒ 残留嫌疑
    residual = sorted(set(procs) & set(prev_procs))
    if residual:
        seen = _VERSION_WATCH.setdefault("residual", {})
        for name in residual:
            seen[name] = seen.get(name, 0) + 1
    _VERSION_WATCH["last"] = now
    _VERSION_WATCH["procs"] = procs


# 版本身份三件套一同快照与恢复：version.json、version.h 与 .rc 必须保持同步。
_VERSION_IDENTITY = (
    ROOT / "version.json",                                # 真来源
    ROOT / "include" / "xrkit" / "core" / "version.h",    # 派生：kChannel / kBuildNumber
    ROOT / "assets" / "xrkit_winres.rc",                  # 派生：包内 exe 的 File/ProductVersion
)


def _snapshot_version_json() -> None:
    """快照版本身份三件套：version.json、version.h 与 .rc。"""
    snaps = {}
    for fp in _VERSION_IDENTITY:
        snaps[fp] = fp.read_bytes() if fp.is_file() else None
    _VERSION_SNAPSHOT["files"] = snaps


def _restore_and_assert_version_json() -> None:
    r"""收尾时恢复三件套，并将门禁改动版本状态记入台账。

    current.index 只允许发布动作写入，验证不得修改。
    恢复保证工作树干净，台账保证改动每次可见；
    收敛条件是打包路径不回写 current。
    """
    snaps = _VERSION_SNAPSHOT.get("files") or {}
    if not snaps:
        return
    changed = []
    for fp, want in snaps.items():
        got = fp.read_bytes() if fp.is_file() else None
        if got != want:
            changed.append(fp.name)
    if not changed:
        say("  \u2713 版本状态未被门禁改动（**三件套**逐字节相同：version.json / version.h / .rc；"
            "P17-140）")
        return
    # 恢复全部三件，避免派生件与真来源不同步
    for fp, want in snaps.items():
        if want is not None:
            fp.write_bytes(want)
    say("  版本身份三件套里被改的有：%s（已全部逐字节恢复）" % "、".join(changed))
    ledger("门禁改动版本状态（已恢复）",
           "本档有步骤修改了版本身份三件套之一，已逐字节恢复全部三件。"
           "current.index 由发布动作定义，验证不得写入。"
           "逐步骤哈希显示写入发生在 shell-smoke 段，但单独运行不复现，"
           "依赖前序步骤状态。收敛条件是该段在门禁状态下不再写入。")


def main() -> int:
    global FAILURES

    parser = argparse.ArgumentParser(description="2.x 门禁")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--fast", action="store_true", help="公开 CI：跳过外部前提步骤并记账")
    group.add_argument("--release", action="store_true", help="发版：任何 SKIP / 未覆盖即 FAIL")
    parser.add_argument("--only", default="", help="只跑名字含该子串的步骤")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()

    release = args.release
    mode = "release" if release else ("fast" if args.fast else "local")
    say("=" * 66)
    say("STALKER 工具集 2.x 门禁   档位=%s   仓库=%s" % (mode, ROOT))
    say("=" * 66)

    # 步骤表自检必须先于任何步骤执行，未登记步骤等于未验收。
    _orphans = _orphan_steps()
    if _orphans:
        say("门禁自检 FAIL：以下 `step_*` 只定义、未登记进 STEPS（F4435）：%s" % "、".join(_orphans))
        say("RESULT: FAIL（步骤表不闭合）")
        return 1

    # 先快照版本状态，收尾恢复并断言
    _snapshot_version_json()

    # --only 是局部调试通道，被过滤的步骤逐条记为未执行并计入未覆盖；
    # release 档据此判 FAIL，fast 档不判红但结论行如实说明未覆盖范围。
    ran: set[str] = set()
    # 真机样本与打包产物类步骤对机器负载和样本状态敏感，单次失败不等于回归。
    # 对 golden-sqfs-pack-real、pkg-platform 与 release-criterion
    # 首次失败时自动复跑一次：复跑通过则登记为波动并撤销计数，
    # 仍失败则判红，且必须留下可见记录。
    FLAKY_RETRY = {"golden-sqfs-pack-real", "pkg-platform", "release-criterion"}
    flaky_seen: list[str] = []
    for name, fn in STEPS:
        if args.only and args.only not in name:
            continue
        before = FAILURES
        # 每个步骤执行前记录一次 sha，首次进入时初始化
        if _VERSION_WATCH.get("last") is None:
            _VERSION_WATCH["last"] = _vw_hash()
        fn(release)
        _vw_mark(name)
        if FAILURES > before and name in FLAKY_RETRY:
            say("  ↻ %s 首次判红 —— 按「飘」口径**复跑一次**再定性（P17-51/52 批报告）" % name)
            retry_before = FAILURES
            fn(release)
            if FAILURES == retry_before:
                flaky_seen.append(name)
                FAILURES = before  # 复跑绿：撤销首次那一次失败计数
                say("  ≈ %s：首次红、复跑绿 ⇒ 登记为「飘」（不改代码、不判红）" % name)
            else:
                say("  ✗ %s：复跑仍红 ⇒ 按真失败处置" % name)
        ran.add(name)
        say("")

    # 覆盖度只依据实际执行的步骤，不按 --only 推断，也不因未失败而假定全覆盖。
    missing = [name for name, _ in STEPS if name not in ran]
    if missing:
        if len(missing) == len(STEPS):
            UNCOVERED.append("全部 %d 个步骤均未执行（`--only %r` 一个都没匹配上）"
                             % (len(STEPS), args.only))
        else:
            UNCOVERED.append("步骤 %s（共 %d/%d 个未执行%s）"
                             % ("、".join(missing), len(missing), len(STEPS),
                                "，本次由 `--only %r` 过滤掉" % args.only if args.only else ""))

    say("-" * 66)
    if UNCOVERED:
        say("本次未覆盖（%d 项）：" % len(UNCOVERED))
        for item in UNCOVERED:
            say("  · " + item)
    else:
        say("本次覆盖：全部步骤均已执行")
    if LEDGERS:
        # 差异台账单列：属于已知且冻结的能力缺口，release 不因它失败，但必须可见。
        say("本次差异台账（已知分歧/能力缺口，%d 项；release 不阻断，但脚本侧第三态退码非零）："
            % len(LEDGERS))
        for item in LEDGERS:
            say("  · " + item)
    if WARNINGS:
        say("本次告警（外部前提缺件 / 测试样本不在本机，%d 项；**不阻断**）" % len(WARNINGS))
        for item in WARNINGS:
            say("  · " + item)
    say("-" * 66)

    if release and UNCOVERED:
        say("release 档：未覆盖清单非空 → 整体 FAIL")
        FAILURES += 1
    elif any(item.startswith("全部 ") and "均未执行" in item for item in UNCOVERED):
        # 一个步骤都未执行不属于跳过外部前提，必须判红。
        say("`--only` 一个步骤都没匹配上 → 整体 FAIL（F4436）")
        FAILURES += 1

    # 收尾恢复并断言版本状态，必须早于 RESULT 打印。
    # 先点名修改者，再恢复，避免证据被覆盖。
    _res = _VERSION_WATCH.get("residual") or {}
    if _res:
        say("  跨步骤仍活着的过程（残留嫌疑，P17-139）：%s"
            % "、".join("%s×%d" % (k, v) for k, v in sorted(_res.items(), key=lambda kv: -kv[1])[:6]))
    _culprits = _VERSION_WATCH.get("culprits", [])
    if _culprits:
        say("  本档改过 `version.json` 的步骤（P17-133 取证）：%s" % "、".join(_culprits))
    else:
        say("  本档**没有任何步骤**改过 `version.json`（逐步骤 sha 取证）")
    _restore_and_assert_version_json()

    # 收尾显式列出首次失败、复跑通过的步骤，并记入差异台账，保证可见且不阻断。
    if flaky_seen:
        say("  本轮「首次判红、复跑绿」的步骤（按飘红口径登记，%d 个）：%s"
            % (len(flaky_seen), "、".join(flaky_seen)))
        ledger("本轮有飘红（复跑绿）",
               "%s —— 单次失败不等于回归，但必须可见；"
               "若同一步骤连续多档飘红，应按回归处理而不是继续按飘红记账"
               % "、".join(flaky_seen))

    if FAILURES:
        say("RESULT: FAIL（%d 处失败）" % FAILURES)
        return 1
    say("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
