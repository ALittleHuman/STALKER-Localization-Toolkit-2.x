# -*- coding: utf-8 -*-
r"""诊断动作不得加载插件。

白名单仅包含完全不访问注册表的动作，当前为 --exe-version。
--dump、--list、--unpack-*、--pack-*、--convert-* 与 --selftest 不得进入白名单；
用户显式指定 --plugins 时仍按原样加载。

断言使用黑盒运行：--exe-version 不输出 PLUGINS-DEFAULT，
--dump 仍加载插件，静态白名单仅含 --exe-version。

退出码：0=绿 / 1=红 / 2=缺输入（CLI 产物或源码）。
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
CLIDIR = ROOT / "build" / "msvc-release" / "tools" / "cli"
CLI = CLIDIR / "xrkit_cli.exe"
SRC = ROOT / "tools" / "cli" / "main.cpp"
RUNTIME = ["python3.dll", "python314.dll"]

PROBLEMS: list = []
CASES = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    if cond:
        print("   \u2713 " + label + (("\uff08%s\uff09" % detail) if detail else ""))
        return True
    print("   \u2717 " + label + (("\uff08%s\uff09" % detail) if detail else ""))
    PROBLEMS.append(label + (("\uff08%s\uff09" % detail) if detail else ""))
    return False


def run(box: Path, args: list, timeout: int = 300) -> tuple:
    try:
        proc = subprocess.run([str(box / "xrkit_cli.exe")] + args, capture_output=True,
                              timeout=timeout, cwd=str(box))
    except (OSError, subprocess.SubprocessError) as exc:
        return None, "", "RUN-ERROR: %s" % exc
    return (proc.returncode,
            (proc.stdout or b"").decode("utf-8", "replace"),
            (proc.stderr or b"").decode("utf-8", "replace"))


def main() -> int:
    print("== C-03：诊断动作不该加载插件（白名单：--exe-version）==")
    if not CLI.is_file():
        print("PLUGINS-SKIP-DIAG skip 缺 CLI 构建产物")
        return 2
    if not SRC.is_file():
        print("PLUGINS-SKIP-DIAG skip 缺 tools/cli/main.cpp")
        return 2

    # ── 静态锁先判（它不该被黑盒的失败带走）──────────────────────────
    src = SRC.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"const bool skip_plugins = ([^;]+);", src)
    want(m is not None, "C0 源码里有 `skip_plugins` 的判定式")
    if m:
        expr = m.group(1)
        want('action == "--exe-version"' in expr,
             "C1 白名单里**有** `--exe-version`（诊断动作跳过加载）", expr.strip()[:90])
        strays = [a for a in re.findall(r'action == "(--[a-z0-9\-]+)"', expr)
                  if a != "--exe-version"]
        want(not strays, "C2 白名单里**只有** `--exe-version`（每多收一个都要重新论证它不碰注册表）",
             ("多收：" + ",".join(strays)) if strays else "")
        want("plugins_given" in expr, "C3 显式 --plugins 时仍加载插件")
    want("!skip_plugins && (plugins_given || dir_exists)" in src,
         "C4 加载那一支真的用上了 `skip_plugins`（不是只声明）")

    tmp = tempfile.mkdtemp(prefix="c03_")
    try:
        box = Path(tmp)
        try:
            for name in ["xrkit_cli.exe"] + RUNTIME:
                shutil.copy2(CLIDIR / name, box / name)
        except OSError as exc:
            print("PLUGINS-SKIP-DIAG skip 拷贝 CLI 副本失败（%s）" % exc)
            return 2
        plugged = box / "plugins"
        plugged.mkdir()
        (plugged / "bogus_plugin.py").write_text(
        "def register(api):\n"
        "    raise RuntimeError('夹具：故意失败的插件')\n",
        encoding="utf-8")   # C ABI 退役后，加载失败只可能来自 .py

        rc, out, err = run(box, ["--exe-version", str(box / "xrkit_cli.exe")])
        want("PLUGINS-DEFAULT" not in err,
             "A `--exe-version` ⇒ stderr **没有** `PLUGINS-DEFAULT`（＝没去加载插件）",
             [l.strip() for l in err.splitlines() if "PLUGINS" in l][:1] or "干净")
        want("PLUGINS" not in out, "A2 同一次运行 stdout 也没有 `PLUGINS`（口径不变）")
        want(rc == 0, "A3 `--exe-version` 仍然正常退出（没把功能弄坏）", "rc=%s" % rc)

        rc2, out2, err2 = run(box, ["--dump", str(box / "nope.db")])
        want("PLUGINS-DEFAULT" in err2,
             "B 对照：`--dump`（要插件的那条路）**仍然加载**插件",
             [l.strip() for l in err2.splitlines() if "PLUGINS-DEFAULT" in l][:1] or "没有 —— 白名单关过头了")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("-" * 66)
    if PROBLEMS:
        print("PLUGINS-SKIP-DIAG fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("PLUGINS-SKIP-DIAG ok %d 项（--exe-version 不加载插件；--dump 仍加载；"
          "显式 --plugins 仍加载）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
