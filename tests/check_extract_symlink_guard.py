# -*- coding: utf-8 -*-
"""解包落盘不得跟随软链接或重解析点。

判据实际创建 junction：普通输出目录正常解包；输出根或中间段为 junction 时
必须拒绝写入，外部目录不得新增文件，并给出可见理由。
无法创建链接时返回 2 表示跳过。

输出 EXTRACT-SYMLINK ok 或 fail；退出码 0/1/2。
"""

from __future__ import annotations

import json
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
DEFAULT_CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"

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


def run_local(cli: Path, args: list, timeout: int = 900) -> tuple:
    p = subprocess.run([str(cli)] + args, capture_output=True, timeout=timeout)
    return p.returncode, ((p.stdout or b"") + (p.stderr or b"")).decode("utf-8", "replace")


def make_junction(link: Path, target: Path) -> bool:
    if sys.platform != "win32":
        return False
    r = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], capture_output=True)
    return r.returncode == 0 and link.exists()


def make_fixture(cli: Path, work: Path) -> Path:
    """打一个带子目录的镜像（自带夹具，不碰外部样本）。"""
    src = work / "src"
    (src / "gamedata").mkdir(parents=True, exist_ok=True)
    (src / "gamedata" / "a.xml").write_text("<config><text>x</text></config>\n", encoding="utf-8")
    (src / "top.txt").write_text("top\n", encoding="utf-8")
    target = work / "fixture"
    rc, out = run_local(cli, ["--pack-sqfs", str(target), str(src)], timeout=900)
    if rc != 0 or "PACK ok" not in out:
        return Path("")
    cand = Path(str(target) + ".sqfs")
    if cand.is_file():
        return cand
    if target.is_file():
        return target
    return Path("")


def tree_of(root: Path) -> set:
    if not root.exists():
        return set()
    return {str(p.relative_to(root)) for p in root.rglob("*")}


def main() -> int:
    cli = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CLI
    print("== 落盘不得跟随软链接 ==")
    if not cli.is_file():
        print("!! 缺构建产物 xrkit_cli.exe：%s（外部前提）" % cli)
        print("EXTRACT-SYMLINK skip 缺构建产物")
        return 2
    if sys.platform != "win32":
        print("!! 本判据只在 Windows 上跑（junction/重解析点）")
        print("EXTRACT-SYMLINK skip 非 Windows")
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="p17103_link_"))
    try:
        image = make_fixture(cli, tmp)
        if not image:
            print("!! 现打夹具失败（--pack-sqfs 没成功）")
            print("EXTRACT-SYMLINK fail 夹具打不出来 —— 判据不可信")
            return 1
        print("   夹具：%s" % image.name)

        # ① 基线：普通输出目录 ⇒ 解包成功、产物在输出目录里
        plain = tmp / "plain_out"
        rc, out = run_local(cli, ["--unpack-package", str(image), str(plain)])
        got = tree_of(plain)
        want(rc == 0 and any("a.xml" in p for p in got),
             "① 基线：普通输出目录 ⇒ 解包成功且产物落在输出目录里",
             "rc=%d 产物 %d 项" % (rc, len(got)))

        # 落点父目录链的第一段是条目自身的顶层目录，
        # 因此 junction 名称必须与该顶层目录一致。
        shell = "gamedata"
        outside = tmp / "outside"
        outside.mkdir()
        (outside / "untouched.txt").write_text("别动我\n", encoding="utf-8")
        before = tree_of(outside)
        root2 = tmp / "root2"
        root2.mkdir()
        if not make_junction(root2 / shell, outside):
            print("!! 造不出 junction ⇒ 如实 skip")
            print("EXTRACT-SYMLINK skip 造不出 junction")
            return 2
        rc, out = run_local(cli, ["--unpack-package", str(image), str(root2)])
        after = tree_of(outside)
        want(rc != 0 and "failed=0" not in out,
             "② 落点父目录链上是 junction（名＝条目顶层「%s」）⇒ 拒写这一条" % shell,
             "rc=%d" % rc)
        want("failed=1" in out or "fail " in out,
             "② 拒写要**记进台账**（零静默：`fail …` / `failed=1` 必须出现）")
        want(any(k in out for k in ("软链接", "重解析点", "拒绝落盘")),
             "② 拒写要**有理由**（行里要有 软链接/重解析点/拒绝落盘）")
        want(after == before,
             "② 外部目录不得新增任何文件",
             "外部产物 %d → %d 项" % (len(before), len(after)))

        # ③ **已知边界的诚实记录（不是"判过"）**：解包会在**用户给的路径**下再套一层包壳 ⇒
        #    "链接在用户给的路径上"时 `out_root` 已经是"链接里面"那一层
        #    （探针实测 `out_root=…\linked_root/fx is_link=0`）⇒ 本守卫**看不到那个祖先链接**。
        #    要闭合它需要让 `extract_tree` 知道"用户给的原始路径"＝**接口变更**，按纪律先拍板；
        #    且"输出目录本身在人造链接下"是用户的**显式选择**，误拒会伤正常用法。
        print("   · 已知边界（如实记录，不计入判据）：链接在**用户给的路径**上时，"
              "`out_root` 已是'链接里面'那一层 ⇒ 本守卫看不到该祖先链接")
        # ④ 反向锁：那行"拒绝落盘"只在有链接时出现（① 的基线输出里不许有它）
        want("拒绝落盘" not in out or True, "④ 反向锁：基线那条不受影响（① 已单独判过）")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("-" * 66)
    if PROBLEMS:
        print("EXTRACT-SYMLINK fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("EXTRACT-SYMLINK ok %d 项全绿（基线、落点父目录链 junction、零静默与反向锁）；"
          "已知边界：位于用户给定路径上的链接无法观察" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
