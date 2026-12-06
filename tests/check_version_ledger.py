# -*- coding: utf-8 -*-
r"""version.json 台账对照判据。

tests/version_ledger.md 为只追加台账，记录占位 commit、幽灵 artifacts 与断号。
version.json 中出现台账未登记的占位、幽灵或断号时判红；
台账每行必须带理由且不得重复键。
台账中存在但现状已无对应异常时仅打印，不判红。

退出码 0=通过，1=失败，2=缺输入。
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VJ = ROOT / "version.json"
LEDGER = ROOT / "tests" / "version_ledger.md"

SHA = re.compile(r"^[0-9a-f]{7,40}$")
# `- \`<键>\` — <理由>`：键在反引号里，理由在破折号之后
LEDGER_LINE = re.compile(r"^-\s+`([^`]+)`\s+\u2014\s+(.+?)\s*$")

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


def anomalies(doc: dict):
    """从 version.json 里算出现状：占位键 / 幽灵路径 / 断号。"""
    tree = doc.get("tree") or {}
    placeholders, ghosts, seen = [], [], set()
    for ver, marks in tree.items():
        for mark, idxs in (marks or {}).items():
            for idx, rec in (idxs or {}).items():
                if not isinstance(rec, dict):
                    continue
                key = "%s %s.%s" % (ver, mark, idx)
                try:
                    seen.add(int(idx))
                except ValueError:
                    pass
                if not SHA.match(str(rec.get("commit", ""))):
                    placeholders.append(key)
                for a in rec.get("artifacts") or []:
                    a = str(a)
                    if a.startswith("missing:"):
                        continue  # 新口径已显式认账的，不算幽灵
                    if not (ROOT / a.replace("\\", "/")).exists():
                        ghosts.append(a)
    top = max(seen) if seen else 0
    gaps = [i for i in range(1, top + 1) if i not in seen]
    return placeholders, ghosts, gaps, top


def read_ledger(path: Path):
    """→ (keys 有序去重列表, 重复键, 理由过短的行)。"""
    keys, dups, thin = [], [], []
    seen = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        m = LEDGER_LINE.match(line.strip())
        if not m:
            continue
        key, reason = m.group(1).strip(), m.group(2).strip()
        if key in seen:
            dups.append(key)
        else:
            seen.add(key)
            keys.append(key)
        if len(reason) < 6:
            thin.append("%s（理由只有 %r）" % (key, reason))
    return keys, dups, thin


def main() -> int:
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--version-json", default=str(VJ))
    ap.add_argument("--ledger", default=str(LEDGER))
    args = ap.parse_args()
    vj = Path(args.version_json)
    lg = Path(args.ledger)

    print("== 版本台账可核（B-5）：占位/幽灵/断号必须**在认账账上** ==")
    if not vj.is_file():
        print("VERSION-LEDGER skip 缺 %s" % vj)
        return 2
    if not lg.is_file():
        print("VERSION-LEDGER skip 缺账本 %s" % lg)
        return 2

    doc = json.loads(vj.read_text(encoding="utf-8"))
    placeholders, ghosts, gaps, top = anomalies(doc)
    keys, dups, thin = read_ledger(lg)
    keyset = set(keys)
    print("   现状：占位 %d / 幽灵 %d（不同路径 %d）/ 断号 %d（1..%d）" %
          (len(placeholders), len(ghosts), len(set(ghosts)), len(gaps), top))
    print("   账上：%d 条（%s）" % (len(keys), lg.name))

    unlisted_ph = [k for k in placeholders if k not in keyset]
    unlisted_gh = [a for a in dict.fromkeys(ghosts) if a not in keyset]
    unlisted_gap = [i for i in gaps if ("gap:%d" % i) not in keyset]

    want(not unlisted_ph, "A 每个占位 commit 都在账上（要么是真提交号，要么认账）",
         ("未认账 %d 条：%s" % (len(unlisted_ph), unlisted_ph[:3])) if unlisted_ph else
         "占位 %d 条全在账上" % len(placeholders))
    want(not unlisted_gh, "B 每条幽灵 artifacts 路径都在账上（按路径认账）",
         ("未认账 %d 条：%s" % (len(unlisted_gh), unlisted_gh[:2])) if unlisted_gh else
         "幽灵 %d 条全在账上" % len(set(ghosts)))
    want(not unlisted_gap, "C 每个断号都有 `gap:<序号>` 认账（不补号）",
         ("未认账：%s" % unlisted_gap[:8]) if unlisted_gap else ("断号 %s 均已认账" % gaps))
    want(not thin, "D 账上每一条都带**理由**（不是一串裸键）",
         ("%d 行理由过短：%s" % (len(thin), thin[:2])) if thin else "")
    want(not dups, "E 账上没有重复键（同一件事只记一遍）",
         ("重复：%s" % dups[:5]) if dups else "")

    # F：信息性 —— 账上有、现状已无（只追加的必然结果，不判红）
    live = set(placeholders) | set(dict.fromkeys(ghosts)) | {"gap:%d" % i for i in gaps}
    stale = [k for k in keys if k not in live]
    if stale:
        print("   \u00b7 F 账上 %d 条已不对应任何异常（只追加，**不删**；仅信息）：%s" %
              (len(stale), ", ".join(stale[:6]) + ("…" if len(stale) > 6 else "")))

    print("-" * 66)
    if PROBLEMS:
        print("VERSION-LEDGER fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("VERSION-LEDGER ok %d 项（占位/幽灵/断号逐条对得上账，且每条都有理由）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
