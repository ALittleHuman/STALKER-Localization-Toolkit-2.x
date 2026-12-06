#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P17-112：从本机 CPython 导出 Unicode 小写映射表。

路径排序键需要与 Python 的 Unicode 小写映射一致。使用 Windows LCMapStringEx
在全域复核时存在单字符与多字符分歧，且 Unicode 版本不同步，因此改为
从本机 CPython 导出表，与编码表生成器采用同一做法。

产出的表口径
------------
只记**值不等于自身**的码位（`chr(cp).lower() != chr(cp)`），按码位升序：
  · `SINGLE`：结果是**单个**字符 ⇒ `(cp, lower_cp)`；
  · `MULTI` ：结果是**多个**字符 ⇒ `(cp, "折叠后的 UTF-8 字节")`（只有 `U+0130` 这种极少数）。
用游程压缩成区间：同一段"连续码位、结果也连续"的合并成一条。

用法：
    python tools/gen_case_fold_table.py             # 生成（写 include/xrkit/core/case_fold_table.inc）
    python tools/gen_case_fold_table.py --check     # 只校验：生成结果与磁盘上那份**逐字节**比（门禁用）
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TARGET = ROOT / "include" / "xrkit" / "core" / "case_fold_table.inc"
MAX_CP = 0x30000


def collect() -> tuple:
    """返回 (singles, multis)：singles = [(cp, low_cp)]；multis = [(cp, str)]。"""
    singles, multis = [], []
    for cp in range(0x00, MAX_CP):
        if 0xD800 <= cp <= 0xDFFF:          # 代理区：不是合法码位
            continue
        ch = chr(cp)
        low = ch.lower()
        if low == ch:
            continue
        if len(low) == 1:
            singles.append((cp, ord(low)))
        else:
            multis.append((cp, low))
    return singles, multis


def compress(singles: list) -> list:
    """把 (cp, low) 里"连续上升且两侧都连续"的段压成 (cp0, low0, count)。"""
    runs = []
    for cp, low in singles:
        if runs and runs[-1][0] + runs[-1][2] == cp and runs[-1][1] + runs[-1][2] == low:
            cp0, low0, n = runs[-1]
            runs[-1] = (cp0, low0, n + 1)
        else:
            runs.append((cp, low, 1))
    return runs


def _unicode_version() -> str:
    import unicodedata
    return unicodedata.unidata_version


def context_sensitive_codepoints() -> list:
    """枚举上下文相关的小写映射码位。

    本表是逐码位映射，无法复现 str.lower() 中依赖邻域的规则。
    把这些码位当场穷举出来，使已知缺口有界，并随生成器每次运行重新统计。

    做法：把每个码位放入不同邻域折小写，只观察它自身的映射结果；
    结果不止一种即判定为上下文相关。
    """
    def lower_in_context(before: str, ch: str, after: str):
        got = (before + ch + after).lower()
        led, tail = before.lower(), after.lower()
        if not got.startswith(led) or not got.endswith(tail) or len(got) < len(led) + len(tail):
            return None                      # 邻域自身也变了 ⇒ 这一格不能用
        return got[len(led):len(got) - len(tail)]

    out = []
    for cp in range(0x00, MAX_CP):
        if 0xD800 <= cp <= 0xDFFF:
            continue
        ch = chr(cp)
        variants = set()
        for before, after in (("Α", "Α"), ("Α", "."), ("a", "a"), ("a", "."), ("", "a"), ("a", "")):
            got = lower_in_context(before, ch, after)
            if got is not None:
                variants.add(got)
        if len(variants) > 1:
            out.append((cp, ch, sorted(variants)))
    return out


def render_v2() -> bytes:
    """最终形态：区间表 ＋ 多字符例外表（两个平行数组，都是 plain C 数组）。"""
    singles, multis = collect()
    runs = compress(singles)
    ctx = context_sensitive_codepoints()
    out = []
    out.append("// 本文件由 tools/gen_case_fold_table.py 生成，请勿手改。")
    out.append("// 来源：本机 CPython 的 str.lower()（Unicode %s）。"
               % _unicode_version())
    out.append("// 口径：逐码位映射，与 str.lower() 一致，上下文相关规则除外"
               "（见下方 KNOWN_DIVERGENCE）。")
    out.append("// 生成：python tools/gen_case_fold_table.py")
    out.append("// 校验：python tools/gen_case_fold_table.py --check")
    out.append("//")
    out.append("// 未使用 Windows LCMapStringEx 模仿 Python，因为两边 Unicode 版本和口径不同。")
    out.append("//")
    out.append("// ══ KNOWN_DIVERGENCE（已知分歧台账，每次生成都会重新统计）══════")
    out.append("// 类别：上下文相关的小写映射。")
    out.append("// 本表为逐码位映射，无法复现此类规则；以下是穷举出的全部成员：")
    if ctx:
        for cp, ch, variants in ctx:
            out.append("//   · U+%04X %s → 随上下文 %s（本表恒取 %s）"
                       % (cp, ch, "／".join(repr(v) for v in variants), repr(ch.lower())))
    else:
        out.append("//   · （本次穷举**一个都没有** —— 那本表就无此类缺口）")
    out.append("// 症状：'ΟΔΟΣ'.lower() 末位为 ς，而本表恒给 σ。")
    out.append("// 有界声明：上下文相关码位共 %d 个（Unicode %s）。"
               % (len(ctx), _unicode_version()))
    out.append("// 触发条件：语料出现希腊文，或对拍时出现 ς。")
    out.append("// 触发前不补：当前素材以西里尔和中文为主，无需通用上下文感知实现。")
    out.append("// ══════════════════════════════════════════════════════════════════════")
    out.append("#pragma once")
    out.append("")
    out.append("// (first_cp, lower_first_cp, count)：count 个连续码位映射到同样连续的小写段")
    out.append("static const unsigned int kCaseFoldRuns[][3] = {")
    for cp0, low0, n in runs:
        out.append("    {0x%04Xu, 0x%04Xu, %du}," % (cp0, low0, n))
    out.append("};")
    out.append("static const unsigned int kCaseFoldRunCount = %du;" % len(runs))
    out.append("")
    out.append("// 折成**多字符**的例外（码位 → UTF-8 字节）：count=%d" % len(multis))
    out.append("static const unsigned int kCaseFoldMultiCp[] = {")
    out.append("    " + ", ".join("0x%04Xu" % cp for cp, _ in multis) if multis else "    0u")
    out.append("};")
    out.append("static const char* const kCaseFoldMultiUtf8[] = {")
    for _, low in multis:
        out.append('    "%s",' % "".join("\\x%02X" % b for b in low.encode("utf-8")))
    if not multis:
        out.append('    "",')
    out.append("};")
    out.append("static const unsigned int kCaseFoldMultiCount = %du;" % len(multis))
    out.append("")
    return ("\n".join(out) + "\n").encode("utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description="导出 Unicode 小写映射表（跟 CPython 走）")
    parser.add_argument("--check", action="store_true", help="只校验：与磁盘上那份逐字节比")
    args = parser.parse_args()

    produced = render_v2()
    if args.check:
        if not TARGET.is_file():
            print("!! 表不存在：%s" % TARGET)
            return 1
        on_disk = TARGET.read_bytes()
        if on_disk == produced:
            print("CASE-FOLD-TABLE ok 表与 CPython 导出结果逐字节一致（%d 字节）" % len(on_disk))
            return 0
        a = on_disk.decode("utf-8", "replace").splitlines()
        b = produced.decode("utf-8", "replace").splitlines()
        for i in range(max(len(a), len(b))):
            x = a[i] if i < len(a) else "(缺)"
            y = b[i] if i < len(b) else "(缺)"
            if x != y:
                print("CASE-FOLD-TABLE fail 首个差异 行%d：库里「%s」/ 生成「%s」"
                      % (i + 1, x[:90], y[:90]))
                break
        return 1

    TARGET.parent.mkdir(parents=True, exist_ok=True)
    TARGET.write_bytes(produced)          # 使用 bytes 写入并保持 LF
    print("已写 %s（%d 字节）" % (TARGET.relative_to(ROOT), len(produced)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
