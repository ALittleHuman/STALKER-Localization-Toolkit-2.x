# -*- coding: utf-8 -*-
"""toolchain_page.py 的六段引擎重活必须经任务壳 worker。

静态接线检查：_run_off_ui_thread 调用 api.ui.task_run，worker 内调用
api.ui.on_ui_thread，界面侧恰好六处调用。
引擎可调用性通过无界面 thread_probe 验证。

无界面进程没有任务壳，task_probe 会报告 worker=unavailable；
运行期 worker 证据需在真实 Hub 中通过 marker 获取，本判据不作此声称。

输出 TOOLCHAIN-WORKER ok 或 fail；退出码 0=通过，1=断言不成立，2=外部前提缺失。
"""

from __future__ import annotations

import ast
import json
import subprocess
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
PAGE = ROOT / "plugins" / "toolchain_page.py"
DEFAULT_CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
HEAVY = ("identify", "apply", "font_pack", "pipeline", "install", "restore")

PROBLEMS: list = []
CASES = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    if cond:
        print("   ✓ %s%s" % (label, ("（%s）" % detail) if detail else ""))
        return True
    PROBLEMS.append("%s%s" % (label, ("（%s）" % detail) if detail else ""))
    print("   ✗ %s%s" % (label, ("（%s）" % detail) if detail else ""))
    return False


def _calls(node: ast.AST, dotted: str) -> int:
    """数 `a.b.c(...)` 形状的调用（严格按属性链比对，不靠子串）。"""
    n = 0
    for sub in ast.walk(node):
        if isinstance(sub, ast.Call) and isinstance(sub.func, ast.Attribute):
            parts = []
            cur = sub.func
            while isinstance(cur, ast.Attribute):
                parts.append(cur.attr)
                cur = cur.value
            if isinstance(cur, ast.Name):
                parts.append(cur.id)
            if ".".join(reversed(parts)) == dotted:
                n += 1
    return n


def static_audit(source: str) -> list:
    problems = []
    tree = ast.parse(source)
    helper = None
    for node in ast.walk(tree):
        if isinstance(node, ast.FunctionDef) and node.name == "_run_off_ui_thread":
            helper = node
            break
    if helper is None:
        return ["找不到 `_run_off_ui_thread`（六段重活没有再经任务壳）"]
    if _calls(helper, "api.ui.task_run") == 0:
        problems.append("`_run_off_ui_thread` 里没有 `api.ui.task_run(` —— 那就不在 worker 上跑")
    if _calls(helper, "api.ui.on_ui_thread") == 0:
        problems.append("`_run_off_ui_thread` 里没有 `api.ui.on_ui_thread()` 取证位")
    # 界面侧恰好 6 处（六段重活各一处）
    total = 0
    for node in ast.walk(tree):
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) \
                and node.func.id == "_run_off_ui_thread":
            total += 1
    if total != 6:
        problems.append("界面侧 `_run_off_ui_thread(...)` 调用 %d 处（期望 6 处 ＝ 六段重活）" % total)
    # `HEAVY_STEPS` 的六段名字必须齐（取证入口按同一张表跑）
    names = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign) and any(
                isinstance(t, ast.Name) and t.id == "HEAVY_STEPS" for t in node.targets):
            if isinstance(node.value, ast.Tuple):
                for elt in node.value.elts:
                    if isinstance(elt, ast.Tuple) and elt.elts and isinstance(elt.elts[0], ast.Constant):
                        names.add(elt.elts[0].value)
    missing = [n for n in HEAVY if n not in names]
    if missing:
        problems.append("`HEAVY_STEPS` 缺段：%s" % ", ".join(missing))
    return problems


def runtime_probe(cli: Path) -> tuple:
    payload = json.dumps({"action": "thread_probe"})
    p = subprocess.run([str(cli), "--py-plugin-call", str(ROOT / "plugins"),
                        "--plugin", "toolchain_page.py", payload],
                       capture_output=True, timeout=900)
    text = ((p.stdout or b"") + (p.stderr or b"")).decode("utf-8", "replace")
    lines = []
    for raw in text.splitlines():
        if "PYPLUGINCALL plugin=" in raw and " result=" in raw:
            try:
                obj = json.loads(raw.split(" result=", 1)[1])
                lines = obj.get("lines", []) or []
            except ValueError:
                lines = []
    return p.returncode, text, lines


def main() -> int:
    cli = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CLI
    print("== toolchain_page 六段重活经任务壳 worker ==")
    if not PAGE.is_file():
        print("!! 缺夹具页：%s" % PAGE)
        print("TOOLCHAIN-WORKER skip 缺夹具页")
        return 2
    source = PAGE.read_text(encoding="utf-8", errors="replace")

    print("-- ① 静态接线（AST）--")
    for item in static_audit(source):
        want(False, item)
    if not PROBLEMS:
        want(True, "`_run_off_ui_thread` 里有 `task_run` ＋ `on_ui_thread` 取证位")
        want(True, "界面侧恰好 6 处调用（六段重活各一处）")
        want(True, "`HEAVY_STEPS` 六段齐全")

    # 无任务壳同步路的回归锁：必须实际执行，AST 字符串检查无法发现未定义名称。
    print("-- ①-b 无任务壳同步路（实际执行）--")
    sync_script = ROOT / "tests" / "check_toolchain_sync_path.py"
    if not sync_script.is_file():
        want(False, "缺同步路回归锁脚本", str(sync_script))
    else:
        p = subprocess.run([sys.executable, str(sync_script)], capture_output=True, timeout=300)
        text = ((p.stdout or b"") + (p.stderr or b"")).decode("utf-8", "replace")
        line = [l for l in text.splitlines() if l.startswith("SYNC-PATH")]
        want(p.returncode == 0 and line and "ok" in line[-1],
             "无任务壳那条路不再 NameError（结果如实落回调）",
             (line[-1][:120] if line else text.strip().splitlines()[-1][:120] if text.strip() else "无输出"))
        for l in text.splitlines():
            if "NameError" in l:
                print("     " + l.strip()[:150])

    print("-- ② 引擎可调用性（真跑 thread_probe）--")
    if not cli.is_file():
        # 缺少构建产物时判红，不得当作通过
        want(False, "缺构建产物 ⇒ 这一半**没跑**（不许当绿）", str(cli))
    else:
        rc, text, lines = runtime_probe(cli)
        if rc != 0 or not lines:
            want(False, "thread_probe 没跑成", "rc=%d" % rc)
        else:
            for line in lines:
                if line.startswith("THREADPROBE"):
                    print("     " + line[:150])
            ok_steps = [l for l in lines if "called=ok" in l]
            want(len(ok_steps) >= 6,
                 "六段引擎调用都调得动（主线程那侧）", "called=ok %d 条" % len(ok_steps))
            # 边界必须打印出来
            if any("worker=unavailable" in l for l in lines):
                print("   ⚠ 边界：无界面进程没有任务壳，"
                      "无法取得运行期 worker 证据")
                print("     （`_run_off_ui_thread` 已内置 marker 取证位：设 "
                      "`XRKIT_TOOLCHAIN_MARKER=<文件>` 后点一次按钮，marker 里会出现 "
                      "`on_ui_thread=False`）")

    print("-" * 66)
    if PROBLEMS:
        print("TOOLCHAIN-WORKER fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("TOOLCHAIN-WORKER ok %d 项（静态接线正确，六段引擎调用可用；"
          "运行期 worker 证据不在本判据范围内）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
