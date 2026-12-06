#!/usr/bin/env python
# -*- coding: utf-8 -*-
r"""解包落点与报数口径的真机回归锁。

落点不保留包名壳，所有包的输出路径等于输出根。
报数使用最终产物口径；--dump 保持包内记录数，二者分工见 CLI 注释。
反向锁通过 --only 指向不存在条目，利用 plan 行断言落点而无需实际解包。

输出 UNPACK-LOCK ok 或 fail；退出码 0=通过，1=断言不成立，2=真机样本缺失。
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"

# 真机样本通过 tests/samples.py 的多根解析定位，缺件按外部前提处理
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402

GAMES = samples.ROOTS[0]
# 源码仅使用通用别名，真机路径由 samples.local.json 或 XRKIT_SAMPLES_CONFIG 提供
MULTI_AI = samples.find_alias("unpack.vessel_ai")
MAPS_DIR = samples.find_alias("unpack.iwp_maps")
MAPS_FAKE_START = MAPS_DIR / "fake_start.db"
MAPS_JUPITER = MAPS_DIR / "jupiter.db"
GS_LEVELS = samples.find_alias("unpack.golden_levels")

# 真机查证过的固定数字，口径变化会立即不匹配
MULTI_README_BYTES = 8148
MULTI_FILES = 25
MULTI_BYTES = 22308
FAKE_START_ENTRIES = 15       # 产物口径（去重后）
FAKE_START_RECORDS = 29       # 包内记录数（与 --dump 同口径）
FAKE_START_FILES = 13
FAKE_START_DIRS = 2
FAKE_START_BYTES = 2225844
FAKE_START_DUPS = 13


def run_cli(argv):
    proc = subprocess.run([str(CLI)] + [str(a) for a in argv],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return proc.returncode, proc.stdout.decode("utf-8", errors="replace")


def plan_target(text):
    """从 `plan … target=<T> entries=<n> records=<m>` 行里取 (target, entries, records)。"""
    for line in text.splitlines():
        if not line.startswith("UNPACK-PKG plan "):
            continue
        body = line[len("UNPACK-PKG plan "):]
        m = re.match(r"image=(?P<img>.*) target=(?P<target>.*) entries=(?P<e>\d+) records=(?P<r>\d+)$",
                     body)
        if m:
            return m.group("target"), int(m.group("e")), int(m.group("r"))
    return None, None, None


def summary_ok(text):
    """从 `UNPACK-PKG ok …` 行里取 key=value。"""
    for line in text.splitlines():
        if line.startswith("UNPACK-PKG ok "):
            out = {}
            for part in line[len("UNPACK-PKG ok "):].split():
                k, _, v = part.partition("=")
                if k and v.isdigit():
                    out[k] = int(v)
            return out
    return None


def norm_path(p):
    return os.path.normcase(os.path.normpath(str(p).replace("/", os.sep)))


def long_path(p):
    """Windows：把 8.3 短名（ADMINI~1）换成长期名；非 Windows/失败原样返回。"""
    try:
        import ctypes
        buf = ctypes.create_unicode_buffer(32768)
        n = ctypes.windll.kernel32.GetLongPathNameW(str(p), buf, 32768)
        return buf.value if n else str(p)
    except Exception:  # noqa: BLE001
        return str(p)


def same_path(a, b):
    """同一路径判定：优先 samefile（Windows 8.3 短名与长名是同一目录，
    只做字符串 normpath 会误判）；不存在时用长期名比较。"""
    try:
        return os.path.samefile(str(a), str(b))
    except OSError:
        return norm_path(long_path(a)) == norm_path(long_path(b))


def disk_stats(root):
    files = 0
    nbytes = 0
    for dirpath, _dirnames, filenames in os.walk(root):
        for name in filenames:
            files += 1
            nbytes += os.path.getsize(os.path.join(dirpath, name))
    return files, nbytes


PROBLEMS = []


def want(cond, label, detail=""):
    if cond:
        print("  ✓ " + label)
    else:
        print("  ✗ " + label + (" —— " + detail if detail else ""))
        PROBLEMS.append(label)


def check_vessel(tmp):
    """判红锁②（落点）：多根包 `configs\\ai.db` ⇒ `<根>/ai/alife` 有、`<根>/ai/ai` **没有**。"""
    out = tmp / "vessel"
    rc, text = run_cli(["--unpack-package", MULTI_AI, out])
    target, entries, records = plan_target(text)
    ok_line = summary_ok(text)
    want(rc == 0, "多根包 ai.db 解包退出码 0", "exit=%d\n%s" % (rc, text.strip()[:300]))
    want(norm_path(target) == norm_path(out),
         "落点＝输出根**不叠第二层壳**（target=%s）" % target)
    want((out / "ai" / "alife").is_dir(), "产物有 <根>/ai/alife/")
    want(not (out / "ai" / "ai").exists(), "产物**没有** <根>/ai/ai/（改前的现场）")
    readme = out / "readme.md"
    want(readme.is_file() and readme.stat().st_size == MULTI_README_BYTES,
         "根级 readme.md 落对了（%s B，期望 %d）" % (readme.stat().st_size if readme.is_file() else "-",
                                                 MULTI_README_BYTES))
    disk_files, disk_bytes = disk_stats(out)
    want(ok_line is not None and ok_line.get("files") == disk_files == MULTI_FILES,
         "报数 files==盘上真实（报 %s / 盘 %d / 期望 %d）"
         % ((ok_line or {}).get("files"), disk_files, MULTI_FILES))
    want(ok_line is not None and ok_line.get("bytes") == disk_bytes == MULTI_BYTES,
         "报数 bytes==盘上真实（报 %s / 盘 %d / 期望 %d）"
         % ((ok_line or {}).get("bytes"), disk_bytes, MULTI_BYTES))
    print("    多根包 ai.db：entries=%s records=%s files=%s bytes=%s（盘上 %d 文件 / %d B）"
          % (entries, records, (ok_line or {}).get("files"), (ok_line or {}).get("bytes"),
             disk_files, disk_bytes))


def check_fake_start(tmp):
    """判红锁③（报数）：`maps\\fake_start.db` 报数 == 盘上真实（13 个文件 / 2,225,844 B）。"""
    out = tmp / "fake_start"
    rc, text = run_cli(["--unpack-package", MAPS_FAKE_START, out])
    target, entries, records = plan_target(text)
    ok_line = summary_ok(text)
    disk_files, disk_bytes = disk_stats(out)
    want(rc == 0, "地图包 fake_start.db 解包退出码 0", "exit=%d\n%s" % (rc, text.strip()[:300]))
    want(entries == FAKE_START_ENTRIES and records == FAKE_START_RECORDS,
         "计划行两个口径分开报（entries=%s 期望 %d / records=%s 期望 %d）"
         % (entries, FAKE_START_ENTRIES, records, FAKE_START_RECORDS))
    want(norm_path(target) == norm_path(out),
         "落点＝输出根（**不叠包名壳**，与解包内核参照一致；target=%s）" % target)
    want(ok_line is not None and ok_line.get("files") == disk_files == FAKE_START_FILES,
         "报数 files==盘上真实文件数（报 %s / 盘 %d / 期望 %d）"
         % ((ok_line or {}).get("files"), disk_files, FAKE_START_FILES))
    want(ok_line is not None and ok_line.get("bytes") == disk_bytes == FAKE_START_BYTES,
         "报数 bytes==盘上真实字节（报 %s / 盘 %d / 期望 %d）"
         % ((ok_line or {}).get("bytes"), disk_bytes, FAKE_START_BYTES))
    want(ok_line is not None and ok_line.get("dirs") == FAKE_START_DIRS,
         "报数 dirs 也是产物口径（报 %s / 期望 %d）"
         % ((ok_line or {}).get("dirs"), FAKE_START_DIRS))
    want(ok_line is not None and ok_line.get("dups") == FAKE_START_DUPS,
         "重复记录如实报出（dups=%s / 期望 %d）"
         % ((ok_line or {}).get("dups"), FAKE_START_DUPS))
    # 协议层**不去重**：`--dump` 必须仍然报包内记录数（29），这是分工的另一半
    rc_dump, dump_text = run_cli(["--dump", MAPS_FAKE_START])
    dump_line = [ln for ln in dump_text.splitlines() if ln.startswith("DUMP ok")]
    want(rc_dump == 0 and dump_line and " entries=%d" % FAKE_START_RECORDS in dump_line[0],
         "`--dump` 保持**忠实报包内记录数**（协议层不去重）", dump_line[0] if dump_line else "")
    print("    fake_start.db：entries=%s records=%s files=%s dirs=%s bytes=%s dups=%s"
          "（盘上 %d 文件 / %d B）"
          % (entries, records, (ok_line or {}).get("files"), (ok_line or {}).get("dirs"),
             (ok_line or {}).get("bytes"), (ok_line or {}).get("dups"), disk_files, disk_bytes))


def check_reverse(tmp):
    """反向锁：**所有**包（含条目顶段与包名无关的）落点都必须＝输出根（壳不保留）。

    落点必须等于输出根，不叠加包名壳，与参照解包行为一致。
    """
    phantom = tmp / "phantom_only.txt"
    phantom.write_text("__no_such_entry__\n", encoding="utf-8")
    out = tmp / "reverse"
    out.mkdir(parents=True, exist_ok=True)   # 让 samefile 能判"短名/长名同一目录"
    for pkg, shell in ((GS_LEVELS, "gamedata"), (MAPS_JUPITER, "jupiter")):
        rc, text = run_cli(["--unpack-package", pkg, out, "--only", phantom])
        target, entries, records = plan_target(text)
        ok_line = summary_ok(text)
        want(same_path(target, out),
             "%s ⇒ 落点＝输出根（**不**叠 <根>/%s；target=%s out=%s）"
             % (pkg.name, shell, target, out))
        # --only 未命中任何条目时必须明确拒绝并返回 1
        want(rc == 1 and "一条都没命中" in text,
             "%s ⇒ 不存在的 --only ⇒ 明确拒绝（rc=%s）" % (pkg.name, rc))
        # 反向锁只看计划 ⇒ 一个文件都不许落盘（`--only` 只给了包内不存在的条目）
        want(ok_line is not None and ok_line.get("done") == 0 and ok_line.get("files") == 0,
             "%s ⇒ 只看计划、不落盘（done=%s files=%s）"
             % (pkg.name, (ok_line or {}).get("done"), (ok_line or {}).get("files")))
        print("    %s：entries=%s records=%s target=%s" % (pkg.name, entries, records, target))


def main():
    parser = argparse.ArgumentParser(description="真机解包落点/报数判红锁")
    parser.add_argument("--cli", default="", help="覆盖 CLI 路径（默认 build/msvc-release 那份）")
    args = parser.parse_args()

    global CLI
    if args.cli:
        CLI = Path(args.cli)
    if not CLI.exists():
        print("!! 找不到 CLI：%s" % CLI)
        return 2

    required = [MULTI_AI, MAPS_FAKE_START, MAPS_JUPITER, GS_LEVELS]
    missing = [str(p) for p in required if not p.is_file()]
    if missing:
        print("!! 缺真机样本（外部前提，按档位判定）：")
        for m in missing:
            print("         " + m)
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="xrkit_unpack_lock_"))
    try:
        print("[①落点] 多根包 `configs\\ai.db`（裸壳项 + 一条根级 readme.md + 一堆 ai/…）")
        check_vessel(tmp)
        print("[②报数] 地图包 `maps\\fake_start.db`（包内条目表每条登记两遍）")
        check_fake_start(tmp)
        print("[③反向] 所有包（含顶段与包名无关的）落点都必须＝输出根（壳不保留）")
        check_reverse(tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if PROBLEMS:
        print("UNPACK-LOCK fail %d 项不成立：" % len(PROBLEMS))
        for p in PROBLEMS:
            print("           " + p)
        return 1
    print("UNPACK-LOCK ok 落点（一律输出根、不叠包名壳；多根包 无 ai/ai）与报数"
          "（fake_start 报数==盘上真实、--dump 仍报记录数）全绿")
    return 0


if __name__ == "__main__":
    sys.exit(main())
