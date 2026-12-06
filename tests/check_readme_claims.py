# -*- coding: utf-8 -*-
"""交付 README 的落点口径必须与产品行为一致。

判据：README 模板不得出现无条件的不改动游戏目录承诺；
必须说明默认落点为来源目录，并点名产物可能落在来源包所在目录；
打包规格同步；文档提到的 resolve_output_root 必须在头文件中声明；
README 的安装、回退与注意三段均存在。

判据检查模板而非打包产物，因为模板是唯一真源。

退出码：0=绿 / 1=红 / 2=缺输入（脚本或规格缺失）。
`--ps1` / `--spec` 只为**取证**存在（造回退副本跑红证），默认永远走仓库路径。
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PS1 = ROOT / "scripts" / "package.ps1"
SPEC = ROOT / "docs" / "构建与发版.md"
TREE_H = ROOT / "include" / "xrkit" / "engine" / "fs" / "extract_tree.h"

# 无条件承诺句，均不得出现
FORBIDDEN = ["不改动游戏目录", "不改动**游戏目录", "不碰游戏目录", "不会碰游戏目录",
             "不修改游戏目录", "不改动任何游戏文件"]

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


def readme_template(ps1: str) -> str:
    """从 `package.ps1` 抠出 README.txt 的 here-string（`@"` … `"@ | Set-Content … README.txt`）。"""
    m = re.search(r'@"\n(.*?)\n"@\s*\|\s*Set-Content[^\n]*README\.txt', ps1, re.S)
    return m.group(1) if m else ""


def spec_section(spec: str) -> str:
    """规格里"安装与回退"那一节（到下一个 `## ` 标题为止）。"""
    m = re.search(r"##\s*(?:\d+\.\s*)?安装与回退.*?(?=\n##\s)", spec, re.S)
    return m.group(0) if m else ""


def main() -> int:
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--ps1", default=str(PS1))
    ap.add_argument("--spec", default=str(SPEC))
    args = ap.parse_args()
    ps1_path, spec_path = Path(args.ps1), Path(args.spec)

    print("== H-01：交付 README 的落点口径必须与产品行为一致 ==")
    for p in (ps1_path, spec_path, TREE_H):
        if not p.is_file():
            print("README-CLAIMS skip 缺 %s" % p)
            return 2
    ps1 = ps1_path.read_text(encoding="utf-8", errors="replace")
    spec = spec_path.read_text(encoding="utf-8", errors="replace")
    tree_h = TREE_H.read_text(encoding="utf-8", errors="replace")

    readme = readme_template(ps1)
    want(bool(readme), "A0 能从 package.ps1 抠出 README.txt 的模板（抠不到＝判据与脚本脱节）",
         "%d 字符" % len(readme))
    if not readme:
        print("README-CLAIMS fail 抠不到 README 模板")
        return 1

    hits = [w for w in FORBIDDEN if w in readme]
    want(not hits, "A1 交付 README **不许**再写「不改动游戏目录」这类无条件承诺",
         ("仍出现：" + "、".join(hits)) if hits else "")
    want("默认落点" in readme and "来源" in readme,
         "B1 交付 README 必须写出「默认落点 ＝ 来源所在目录」",
         "有默认落点=%s 有来源=%s" % ("默认落点" in readme, "来源" in readme))
    want(re.search(r"不会自动安装|不会自动安装或修改", readme) is not None,
         "B2 交付 README 必须写出「不会自动安装或修改游戏文件」（这是准确的那一半）")
    # 模板提到 user.ltx 时必须同时点名 xrkit_user.ltx，
    # 且不得把 user.ltx 描述为工具的设置或自动写盘位置。
    bare_user = re.search(r"(?<!xrkit_)user\.ltx", readme) is not None
    if bare_user:
        want("xrkit_user.ltx" in readme,
             "F1 模板提到 `user.ltx` 时必须同时点名 `xrkit_user.ltx`（H-02）")
        bad = (re.search(r"用户设置[^。\n]{0,12}(?<!xrkit_)user\.ltx", readme) is not None
               or re.search(r"自动写盘位置[^。\n]{0,24}(?<!xrkit_)user\.ltx", readme) is not None)
        want(not bad,
             "F2 模板不许把 `user.ltx` 说成「用户设置/自动写盘位置」（产品写 `xrkit_user.ltx`）")

    sec = spec_section(spec)
    want(bool(sec), "C0 规格里能找到「安装与回退」那一节")
    if sec:
        hits2 = [w for w in FORBIDDEN if w in sec]
        want(not hits2, "C1 规格 §3 同样不许再写「不改动游戏目录」这类无条件承诺",
             ("仍出现：" + "、".join(hits2)) if hits2 else "")
        want("默认落点" in sec and "来源" in sec,
             "C2 规格 §3 必须写清「默认落点 ＝ 来源所在目录」")

    for word in ("安装：", "回退：", "注意："):
        want(word in readme, "E1 交付 README 的可见面里有「%s」段" % word.rstrip("："))

    want(re.search(r"resolve_output_root", sec) is not None and "resolve_output_root" in tree_h,
         "D1 规格点到的 `resolve_output_root` 真的在 `extract_tree.h` 里声明（同源锁）")

    print("-" * 66)
    if PROBLEMS:
        print("README-CLAIMS fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("README-CLAIMS ok %d 项（README/规格不再做无条件承诺，且都写清了「默认落点＝来源所在目录」；"
          "本次验证模板，真实包中的 README.txt 待打包验证）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
