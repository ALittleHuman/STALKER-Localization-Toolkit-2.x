# -*- coding: utf-8 -*-
"""小写折叠必须与 Python str.lower() 逐码位一致。

折叠表由 tools/gen_case_fold_table.py 从本机 CPython 导出，
不再模仿 Windows LCMapStringEx。

判据：生成表与磁盘逐字节一致；0x20..0x2FFFF 逐码位与 Python 比较；
并以反例确认 Windows API 与 Python 确实存在分歧。

退出码：0=绿 / 1=红 / 2=缺前提（没有 CLI 或没有生成器）。
"""

from __future__ import annotations

import ctypes
import subprocess
import sys
from ctypes import wintypes
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
GENERATOR = ROOT / "tools" / "gen_case_fold_table.py"
TABLE = ROOT / "include" / "xrkit" / "core" / "case_fold_table.inc"
LO, HI = 0x20, 0x30000          # 上界与生成器同口径（打开区间）
BATCH = 2000

PROBLEMS: list = []
SKIPPED: list = []     # 本平台未验证的格，不得算作通过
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


def windows_lower(ch: str) -> str:
    """Windows invariant 小写，仅用于反例自证。"""
    if sys.platform != "win32":
        return ch
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.LCMapStringEx.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.LPCWSTR, ctypes.c_int,
                                  wintypes.LPWSTR, ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_ssize_t]
    k32.LCMapStringEx.restype = ctypes.c_int
    buf = ctypes.create_unicode_buffer(16)
    n = k32.LCMapStringEx(None, 0x00000100, ch, len(ch), buf, len(buf), None, None, 0)
    return buf[:n] if n > 0 else ch


def probe(cli: Path, chars: list) -> dict:
    """把一批码位喂给探针，返回 {cp: 折叠结果}。

    探针按行读取并折叠，每个码位一行，输入为 chr(cp) 加换行。
    """
    payload = "".join(ch + "\n" for ch in chars)
    proc = subprocess.run([str(cli), "--case-fold-probe"], input=payload.encode("utf-8"),
                          capture_output=True, timeout=600)
    text = proc.stdout.decode("utf-8", "replace")
    out = {}
    for line in text.splitlines():
        parts = line.split(" ")
        # 口径：`FOLD <原文 hex> <case_fold_lower hex> <path_lower hex>`
        if len(parts) == 4 and parts[0] == "FOLD":
            src = bytes.fromhex(parts[1]).decode("utf-8", "replace")
            out[src] = (bytes.fromhex(parts[2]).decode("utf-8", "replace"),
                        bytes.fromhex(parts[3]).decode("utf-8", "replace"))
    return out


def main() -> int:
    cli = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CLI
    print("== 小写折叠与 Python str.lower() 逐码位一致 ==")
    if not cli.is_file():
        print("!! 缺构建产物：%s" % cli)
        print("CASE-FOLD skip 缺 CLI")
        return 2
    if not GENERATOR.is_file() or not TABLE.is_file():
        print("!! 缺生成器或表")
        print("CASE-FOLD skip 缺生成器/表")
        return 2

    # ① 表没漂（真跑生成器）
    proc = subprocess.run([sys.executable, str(GENERATOR), "--check"],
                          capture_output=True, timeout=1800)
    out = ((proc.stdout or b"") + (proc.stderr or b"")).decode("utf-8", "replace").strip()
    want(proc.returncode == 0 and "CASE-FOLD-TABLE ok" in out,
         "① 表与 CPython 导出结果逐字节一致（生成物由生成器说了算）", out.splitlines()[-1][:120])

    # ② 逐码位一致（穷尽）
    cps = [cp for cp in range(LO, HI) if not (0xD800 <= cp <= 0xDFFF)]
    bad_table = []
    bad_path = []
    checked = 0
    for start in range(0, len(cps), BATCH):
        chunk = cps[start:start + BATCH]
        chars = [chr(cp) for cp in chunk]
        keep = [(cp, ch) for cp, ch in zip(chunk, chars) if ch not in ("\n", "\r")]
        got = probe(cli, [ch for _, ch in keep])
        for cp, ch in keep:
            checked += 1
            want_low = ch.lower()
            have = got.get(ch)
            if have is None:
                bad_table.append((cp, "<探针没返回>", want_low))
                continue
            folded, as_path = have
            if folded != want_low:
                bad_table.append((cp, folded, want_low))
            # 排序键实际使用的函数为 path_lower
            if as_path != want_low:
                bad_path.append((cp, as_path, want_low))
    want(not bad_table,
         "② 穷尽 0x%X..0x%X 共 %d 个码位：`case_fold_lower` == Python `str.lower()`" % (LO, HI, checked),
         ("%d 个不一致，例如 %s" % (len(bad_table),
                                  "; ".join("U+%04X C++=%r py=%r" % m for m in bad_table[:3])))
         if bad_table else "%d 个码位全部一致" % checked)
    want(not bad_path,
         "②-b **排序键在用的 `path_lower`** 也与之逐码位一致（只考表查找 = 假绿）",
         ("%d 个不一致，例如 %s" % (len(bad_path),
                                  "; ".join("U+%04X path=%r py=%r" % m for m in bad_path[:3])))
         if bad_path else "%d 个码位全部一致" % checked)

    # 反例自证：Windows 上必须找到至少两例分歧；其它平台记为跳过，不计入通过。
    if sys.platform != "win32":
        print("   ⚠ ③ 反例自证：本机非 Windows ⇒ **如实 SKIP**（Windows API 那条路量不到）")
        print("      （这不是通过：本格在本平台**没有**被验证，别把它读成绿的）")
        SKIPPED.append("③ 反例自证（Windows API 差异）")
    else:
        diverged = []
        for cp in (0x0130, 0x01C5, 0x0524, 0x03F4):
            ch = chr(cp)
            if windows_lower(ch) != ch.lower():
                diverged.append("U+%04X" % cp)
        want(len(diverged) >= 2,
             "③ 反例自证：Windows API 与 Python 确实存在分歧",
             "分歧样例 " + ",".join(diverged) if diverged else "（Windows 上竟找不到分歧 ⇒ 这条锁空转）")
        # 此处不增加 CASES：want() 已经计数，重复累加会双重计数

    print("-" * 66)
    if PROBLEMS:
        print("CASE-FOLD fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    if SKIPPED:
        print("CASE-FOLD ok %d 项（生成表未漂移，逐码位与 str.lower() 一致）——"
              "本平台跳过 %d 项：%s" % (CASES, len(SKIPPED), "、".join(SKIPPED)))
        return 0
    print("CASE-FOLD ok %d 项（生成表未漂移，逐码位与 str.lower() 一致，反例自证通过）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
