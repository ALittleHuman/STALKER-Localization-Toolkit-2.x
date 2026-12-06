# -*- coding: utf-8 -*-
r"""三处静态清理锁。

C-10：decode_bytes 中重复表达式只允许出现一次，first 必须是 declared 的别名。
C-11：failure_note 中一行不得包含两条语句。
C-12：load_plugins 中不得存在未使用的 loaded 变量。

退出码 0=通过，1=失败，2=缺输入。
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
SNIFF = ROOT / "src" / "engine" / "text" / "sniff.cpp"
EXTRACT = ROOT / "src" / "engine" / "fs" / "extract_tree.cpp"
HUB = ROOT / "src" / "shell" / "hub.cpp"

EXPR = "had_utf8_bom ? std::string(kUtf8) : decided.encoding"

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


def main() -> int:
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--sniff-src", default=str(SNIFF))
    ap.add_argument("--extract-src", default=str(EXTRACT))
    ap.add_argument("--hub-src", default=str(HUB))
    args = ap.parse_args()
    paths = {"sniff": Path(args.sniff_src), "extract": Path(args.extract_src),
             "hub": Path(args.hub_src)}

    print("== C-10 / C-11 / C-12：三处小清理 ==")
    for name, p in paths.items():
        if not p.is_file():
            print("SMALL-CLEANUP skip 缺 %s（%s）" % (p, name))
            return 2
    sniff = paths["sniff"].read_text(encoding="utf-8", errors="replace")
    extract = paths["extract"].read_text(encoding="utf-8", errors="replace")
    hub = paths["hub"].read_text(encoding="utf-8", errors="replace")

    # ── C-10 ──────────────────────────────────────────────────────────
    n = sniff.count(EXPR)
    want(n == 1, "C-10.1 decode_bytes 的判定表达式只出现一次",
         "实测 %d 处" % n)
    want("const std::string& first = declared;" in sniff,
         "C-10.2 `first` 是 `declared` 的**别名**（引用），不再是第二份拷贝")

    # ── C-11 ──────────────────────────────────────────────────────────
    bad = [l.strip() for l in extract.splitlines()
           if "if (failures.empty()) return std::string();" in l and l.strip().count(";") > 1]
    want(not bad, "C-11 `failure_note()` 里不再有「一条语句半」（`;` 后面还跟着代码）",
         bad[:1])
    want(extract.count("const uint64_t total = files_written + failures.size();") == 1,
         "C-11.2 那条声明还在（只是拆成了独立的一行）")

    # ── C-12 ──────────────────────────────────────────────────────────
    # 注释中引用的已删除代码不算残留
    code_lines = [l for l in hub.splitlines() if not l.lstrip().startswith("//")]
    hub_code = "\n".join(code_lines)
    want("int loaded = 0;" not in hub_code, "C-12.1 死变量 `int loaded = 0;` 已删（注释里引用不算）")
    want("++loaded;" not in hub_code, "C-12.2 只增不读的 `++loaded;` 也已删")
    want("plugin_errors_ = registry_.registration_errors();" in hub,
         "C-12.3 那段真正的活还在（删的是死代码，不是功能）")

    print("-" * 66)
    if PROBLEMS:
        print("SMALL-CLEANUP fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("SMALL-CLEANUP ok %d 项（C-10 一份表达式／C-11 一眼一语句／C-12 死代码已清）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
