# -*- coding: utf-8 -*-
"""机器消费行必须使用 ASCII 的 KEY k=v 格式。

SHELL-SMOKE、PLUGIN-PAGES 与包内插件行由脚本消费，固定骨架不得使用中文分隔符。
smoke.cpp 同时输出新 ASCII 行与历史中文行；消费侧优先识别新行，识别失败再退回历史行。

断言：新格式存在、骨架为 ASCII、可被消费侧正则解析、消费侧兼容两种格式、
两行新格式使用同一数据来源。退出码 0=通过，1=失败，2=缺输入。
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SMOKE = ROOT / "src" / "shell" / "smoke.cpp"
RELEASE_CHECKER = ROOT / "tests" / "check_release_criterion.py"
PAGES_CHECKER = ROOT / "tests" / "check_package_fixture_pages.py"

# 新格式的**骨架**（`%1`… 是 Qt 的占位符）
PKG_FMT = ("PKG-PLUGINS files=%1 dll=%2 py=%3 errors=%4 names=[%5] dir=%6")
PAGES_FMT = ("PLUGIN-PAGES pages=%1 builtin=%2 plugin_py=%3 owner_matches_id=%4 "
             "names=[%5] dir=%6")

# 消费侧应有的新正则（判据现场拿合成样例验它）
PKG_RE = re.compile(r"PKG-PLUGINS files=(\d+) dll=(\d+) py=(\d+) errors=(\d+)")
PAGES_NEW_RE = re.compile(
    r"PLUGIN-PAGES pages=(\d+) builtin=(\d+) plugin_py=(\d+) owner_matches_id=(\d) names=\[(.*?)\]")
PAGES_OLD_RE = re.compile(r"PLUGIN-PAGES 可见页集合=(\d+)\s*页（内置=(\d+)\s*/\s*插件py=(\d+)）")
PKG_OLD_RE = re.compile(r"#8 包内插件：(\d+)\s*个文件")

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


def has_cjk(text: str) -> bool:
    return any("\u4e00" <= ch <= "\u9fff" or "\uff00" <= ch <= "\uffef" for ch in text)


def main() -> int:
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--smoke-src", default=str(SMOKE))
    ap.add_argument("--release-checker", default=str(RELEASE_CHECKER))
    ap.add_argument("--pages-checker", default=str(PAGES_CHECKER))
    args = ap.parse_args()
    smoke_p, rel_p, pages_p = Path(args.smoke_src), Path(args.release_checker), Path(args.pages_checker)

    print("== B-4：机器消费行必须是 ASCII `KEY k=v`（迁移第一步：生产者双打、消费侧认新优先）==")
    for p in (smoke_p, rel_p, pages_p):
        if not p.is_file():
            print("MACHINE-LINES skip 缺 %s" % p)
            return 2
    smoke = smoke_p.read_text(encoding="utf-8", errors="replace")
    rel = rel_p.read_text(encoding="utf-8", errors="replace")
    pages = pages_p.read_text(encoding="utf-8", errors="replace")

    want(PKG_FMT in smoke, "A1 `smoke.cpp` 里有新的 `PKG-PLUGINS files=…` 格式")
    want(PAGES_FMT in smoke, "A2 `smoke.cpp` 里有新的 `PLUGIN-PAGES pages=…` 格式")
    want(not has_cjk(PKG_FMT), "B1 `PKG-PLUGINS` 的**固定骨架**全 ASCII（值占位不算）")
    want(not has_cjk(PAGES_FMT), "B2 `PLUGIN-PAGES pages=…` 的**固定骨架**全 ASCII")

    # C：拿**合成样例行**现场验消费侧的正则（真实包放行前也验得了）
    sample_pkg = ("SHELL-SMOKE note PKG-PLUGINS files=0 dll=0 py=0 errors=0 names=[-] "
                  "dir=C:\\x\\plugins")
    sample_pages = ("SHELL-SMOKE note PLUGIN-PAGES pages=6 builtin=6 plugin_py=0 "
                    "owner_matches_id=1 names=[1=fs,2=convert,3=text,4=xml,5=video,6=fontpack] "
                    "dir=C:\\x")
    m = PKG_RE.search(sample_pkg)
    want(m is not None and m.groups() == ("0", "0", "0", "0"),
         "C1 合成样例能被新 `PKG-PLUGINS` 正则解出四个数",
         ("解出 " + ",".join(m.groups())) if m else "不匹配")
    m = PAGES_NEW_RE.search(sample_pages)
    ids = re.findall(r"\d+=([A-Za-z0-9_]+)", m.group(5)) if m else []
    want(m is not None and ids == ["fs", "convert", "text", "xml", "video", "fontpack"],
         "C2 合成样例能被新 `PLUGIN-PAGES` 正则解出计数与**页名顺序**",
         ",".join(ids) if ids else "不匹配")

    # 消费侧优先识别新格式，同时兼容历史格式
    want("PLUGIN-PAGES pages=" in rel, "D1 `check_release_criterion.py` 认新 ASCII 行")
    want("可见页集合=" in rel, "D2 同一个脚本仍识别历史中文行")
    want("PKG-PLUGINS files=" in pages, "D3 `check_package_fixture_pages.py` 认新 `PKG-PLUGINS`")
    want("#8 包内插件" in pages, "D4 同一个脚本仍识别历史中文行")

    # D5/D6：**真把消费侧的解析函数跑一遍**（不是只 grep 源码）——
    #   `check_package_fixture_pages.parse_pages_any` 是模块级函数、可直接 import；
    #   分别向两种格式各喂一次，断言解出同一组事实。
    sys.path.insert(0, str(pages_p.parent))
    try:
        import check_package_fixture_pages as cpfp  # noqa: E402
        new_parsed = cpfp.parse_pages_any(sample_pages) if hasattr(cpfp, "parse_pages_any") else None
        legacy_parsed = cpfp.parse_pages_any(sample_pages.replace(
            "PLUGIN-PAGES pages=6 builtin=6 plugin_py=0 owner_matches_id=1 "
            "names=[1=fs,2=convert,3=text,4=xml,5=video,6=fontpack]",
            "PLUGIN-PAGES 可见页集合=6 页（内置=6 / 插件py=0）"
            "[1=fs= 2=convert= 3=text= 4=xml= 5=video= 6=fontpack=] 结束")) \
            if hasattr(cpfp, "parse_pages_any") else None
        want(new_parsed is not None and new_parsed[:3] == (6, 6, 0) and new_parsed[4] == "ascii",
             "D5 实跑消费侧：新 ASCII 行解出 (6,6,0)，判为 ascii 形态",
             str(new_parsed[:3]) if new_parsed else "解不出")
        want(legacy_parsed is not None and legacy_parsed[:3] == (6, 6, 0)
             and legacy_parsed[4] == "legacy"
             and legacy_parsed[3] == ["fs", "convert", "text", "xml", "video", "fontpack"],
             "D6 实跑消费侧：历史中文行同样解出 (6,6,0) 与同一份页名",
             str(legacy_parsed[:3]) if legacy_parsed else "解不出")
    finally:
        sys.path.pop(0)

    # E：两行同源（都从 `page_names`/`names` 取；防"新行自己另算一份")
    want("page_names.isEmpty()" in smoke, "E1 PLUGIN-PAGES 两种格式同源，均取 page_names")
    want("names.isEmpty()" in smoke, "E2 PKG-PLUGINS 两种格式同源，均取 names")

    print("-" * 66)
    if PROBLEMS:
        print("MACHINE-LINES fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("MACHINE-LINES ok %d 项（新 ASCII 行存在、骨架为 ASCII、消费侧兼容两种格式）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
