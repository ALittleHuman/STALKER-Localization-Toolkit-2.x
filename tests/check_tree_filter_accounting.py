# -*- coding: utf-8 -*-
"""P-684、P-767 与 P-768 的静态锚点锁。

这些修复没有可靠的外部可观测量，因此检查源码锚点，而非行为证据。
红线：xml_page.cpp 必须读取 report.errors；run_extract 必须将遍历错误作为失败返回；
apply_filter_to 不得保留 parent_visible 形参；++hits_ 必须带 needle 非空守卫。
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PROBLEMS = []


def ok(msg):
    print("  \u2713 " + msg)


def fail(msg):
    print("  \u2717 " + msg)
    PROBLEMS.append(msg)


def main() -> int:
    print("== 树/提取：P-684 / P-767 / P-768 红锁 ==")
    xml_page = (ROOT / "src" / "shell" / "pages" / "xml_page.cpp").read_text(encoding="utf-8", errors="replace")
    facade_cpp = (ROOT / "src" / "shell" / "facade_tree.cpp").read_text(encoding="utf-8", errors="replace")
    facade_h = (ROOT / "src" / "shell" / "facade_tree.h").read_text(encoding="utf-8", errors="replace")

    if "report.errors" in xml_page:
        ok("P-684：xml_page 读了 WalkReport.errors")
    else:
        fail("P-684：`WalkReport` 仍构造完就扔（遍历错误静默）")
    if "walk_errors" in xml_page and "无法判定空侧" in xml_page:
        ok("P-684：run_extract 把遍历错误当失败（不再误判空侧）")
    else:
        fail("P-684：run_extract 没把遍历错误当失败")
    if "parent_visible" not in facade_cpp and "parent_visible" not in facade_h:
        ok("P-767：死参数 parent_visible 已清掉")
    else:
        fail("P-767：`parent_visible` 死参数还在")
    if "self_match && !needle.isEmpty()" in facade_cpp:
        ok("P-768：命中计数在源头排除空串（不再先累加再清零）")
    else:
        fail("P-768：`++hits_` 仍无空串守卫")

    if PROBLEMS:
        print("TREE-FILTER: FAIL（%d 处）" % len(PROBLEMS))
        return 1
    print("TREE-FILTER: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
