#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""像素口径门禁：设计稿像素必须经过 px()，尺寸与间距调用中不得出现非零裸数字。

裸字面量按 96 DPI 定死，在高 DPI 屏上不会缩放。
放行数字 0、带理由的白名单以及整文件豁免的测试夹具；
未被命中的白名单条目本身也会判红。

输出（供门禁抓取）：`PX-ONLY ok` / `PX-ONLY fail <详情>`；退出码 0/1。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

CALLS = (
    "setFixedHeight|setMinimumHeight|setMaximumHeight|setFixedWidth|setMinimumWidth"
    "|setMaximumWidth|setSpacing|setContentsMargins|resize"
)
# 先按括号配对抓取整个调用，再在实参区间查找非零裸数字并屏蔽 px() 调用

PX_CALL = re.compile(r"\b(?:%s)\s*\(" % CALLS)
# shell 侧存在非限定 px() 与 xrkit::core::px() 两种写法，两种都要识别
PX_ANY = re.compile(r"\bpx\s*\(")
BARE_NUM = re.compile(r"\b[1-9]\d*\b")


class Unbalanced(ValueError):
    """判据撞上括号不配平的调用 —— **不许静默截断**，要当场红（见 `_match_paren`）。"""


def _match_paren(text: str, i: int) -> int:
    """从 `text[i]`（必须是 `(`）配对到它的右括号下标。

    必须完整配对到外层右括号，不能在内层 px() 的右括号处提前结束。
    括号不配平时抛出 Unbalanced，由调用方判红并指名文件。
    """
    depth = 0
    j = i
    in_str = None
    in_chr = False
    while j < len(text):
        c = text[j]
        if in_str is not None:
            if c == "\\":
                j += 2
                continue
            if c == in_str:
                in_str = None
        elif in_chr:
            if c == "\\":
                j += 2
                continue
            if c == "'":
                in_chr = False
        elif c == '"':
            in_str = c
        elif c == "'":
            in_chr = True
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return j
            if depth < 0:
                raise Unbalanced("下标 %d 处的 `)` 无对应 `(`" % j)
        j += 1
    raise Unbalanced("从下标 %d 起的 `(` 找不到配对的 `)`" % i)


def _px_spans(text: str) -> list:
    """全文里所有 `px(...)` 表达式的 `(起, 止)` 区间。"""
    out = []
    for m in PX_ANY.finditer(text):
        out.append((m.start(), _match_paren(text, m.end() - 1)))
    return out


def bare_in_args(args: str) -> list:
    """实参区间里"没过 px() 包裹的非零裸数字"。

    按区间屏蔽 px() 调用，仅将数字替换为空格以保持括号位置不变。
    """
    masked = list(args)
    for a, b in _px_spans(args):
        for k in range(a, b + 1):
            if masked[k].isdigit():
                masked[k] = " "
    return BARE_NUM.findall("".join(masked))


def _call_spans(text: str) -> list:
    """返回每个 CALLS 调用的 `(调用起点, 开括号后首字节, 该调用的匹配右括号下标)`。"""
    out = []
    for m in PX_CALL.finditer(text):
        begin = m.end()                  # 开括号之后
        out.append((m.start(), begin, _match_paren(text, begin - 1)))
    return out


# 自证样本：先验证判据会判红，覆盖判据自身形态。
#   BARE = "本该红"：全部来自真代码里的形态（含上一批漏掉的"第一个实参是 0"整类、
#          以及 `px(...)` 出现在**外层调用的实参里**时必须仍然能判红）。
#   WRAPPED = "本该绿"：合规写法，尤其 `px(1180)`/`px(8)` 这种**内层括号**的陷阱形态
#          （上一批正是被它整片误杀：7 处合规调用被判红）。
SELFCHECK_BARE = [
    "setContentsMargins(0, 12, 12, 0)",     # 第一个实参为 0 的形态
    "setContentsMargins(12, 0, 0, 0)",
    "resize(0, 100)",                       # 第一个实参为 0
    "setFixedHeight(30)",
    "setSpacing(0, 8)",
    "setContentsMargins(px(8), px(4), 12, px(4))",       # 裸值在第 3 个实参
    "setMinimumWidth(core::px(width) * 16)",             # 裸值在 px() 之后的表达式里
    "resize(px(1180) + 40, px(760))",                    # 裸值在 px() 参与的算式里
]
SELFCHECK_WRAPPED = [
    "setContentsMargins(xrkit::core::px(0), xrkit::core::px(12), "
    "xrkit::core::px(12), xrkit::core::px(0))",
    "setSpacing(0)",
    "resize(xrkit::core::px(1180), xrkit::core::px(760));",
    "resize(px(1180), px(760));",                        # 非限定 px()（hub.cpp 的真实形态）
    "log_panel_layout->setContentsMargins(px(8), px(4), px(8), px(4));",
    "setSpacing(px(6))",
    "setSpacing(px(0, 8))",                              # px() 里带逗号（括号配平的另一处陷阱）
    "setContentsMargins(xrkit::core::px(xrkit::core::px(8)), xrkit::core::px(4), "
    "xrkit::core::px(4), xrkit::core::px(4))",
    "setMinimumHeight(xrkit::core::px(28))",
]
# 不配平 ⇒ 必须抛（不许静默截断出错误的实参区间）
SELFCHECK_UNBALANCED = [
    "resize(px(1180)",
]


def bare_args(snippet: str) -> list:
    """一段活代码里"没过 px() 的非零裸数字"实参（供判据与自证共用）。"""
    hits = []
    for _, begin, end in _call_spans(snippet):
        for n in bare_in_args(snippet[begin:end]):
            hits.append(n)
    return hits


def selfcheck() -> list:
    """判据自身的形态自证：漏一类、误杀一类、或静默容忍不配平，都要在这里先红。"""
    bad = []
    for s in SELFCHECK_BARE:
        if not bare_args(s):
            bad.append("漏判：" + s)
    for s in SELFCHECK_WRAPPED:
        if bare_args(s):
            bad.append("误判（px() 包裹/零值不该红）：%s ⇒ %s" % (s, bare_args(s)))
    for s in SELFCHECK_UNBALANCED:
        try:
            bare_args(s)
        except Unbalanced:
            continue
        bad.append("不配平的调用没被拒绝（判据会截出错区间）：" + s)
    return bad


# 白名单（每条都必须写明理由；**降级要可见**，不许静默跳过）
ALLOW = {
    # 1 逻辑像素的布局技巧（宽度不参与布局撑开），不是设计稿像素
    ("src/shell/log_box.cpp", "setMinimumWidth(1)"),
}
# 整文件豁免：**测试夹具** —— 里面的画布尺寸是"刻意的固定逻辑像素"（测不变量，不测外观），
# 过 px() 反而会让"测什么"随屏幕变。
ALLOW_FILES = {"src/shell/smoke.cpp"}
#
# 存量违规表 KNOWN_BARE：每条记录文件、行号与调用形态，并要求命中次数精确匹配。
# 计数不符、位置变化或多次命中都会判红并输出可见提示。
KNOWN_BARE = {
    # 两处存量违规的行号需随文件改动同步更新
    ("src/shell/plugin_ui.cpp", 90, "setMinimumHeight(core::px(height) * 16)"):
        # `ui_text()`：16 行文本高度是**设计稿像素乘数**（16 逻辑像素/行），恒不随界面缩放 ⇒
        # 高 DPI 下这块多行框会明显偏矮。待改为 `core::px(height * 16)`（或 `core::px(16) * height`）。
        (1, "16 逻辑像素/行的行高乘数没过 px() —— 高 DPI 下多行框偏矮；待那一批收口"),
    ("src/shell/plugin_ui.cpp", 177, "setMinimumHeight(core::px(height) * 16)"):
        # `ui_text_view()`：同一形状的第二处（只读多行视图）。
        (1, "同上的只读多行视图（同一形状的第二处）"),
}


def active_code(text: str) -> str:
    """只留活代码：去掉整行注释与行尾 `//` 注释（与 run_ci 的静态锁同一口径）。"""
    out = []
    for line in text.splitlines():
        s = line.split("//", 1)[0]
        out.append(s)
    return "\n".join(out)


def scan() -> tuple:
    """返回 `(offenders, 命中的白名单条目集合, 存量违规的命中次数表)`。

    白名单与存量表都**必须真的命中**（见 `main()`）：注册了却匹配不上的豁免 = 假绿。
    """
    offenders = []
    allow_hits = set()
    debt_hits = {}
    files = sorted((ROOT / "src" / "shell").rglob("*.cpp")) + [ROOT / "tools" / "build_gui" / "main.cpp"]
    for src in files:
        text = active_code(src.read_text(encoding="utf-8", errors="replace"))
        rel = str(src.relative_to(ROOT)).replace("\\", "/")
        if rel in ALLOW_FILES:
            continue
        try:
            spans = _call_spans(text)
        except Unbalanced as exc:
            # 判据撞上不配平（源码里真有语法错）⇒ 明确红并指名文件，**不静默跳过这个文件**
            offenders.append("%s: 判据无法配对括号（%s）" % (rel, exc))
            continue
        for start, begin, end in spans:
            if not bare_in_args(text[begin:end]):
                continue
            # 摘要 = 整个调用（单行化）——白名单按"调用形态"匹配，
            # 不再依赖"违规数字恰好在第一个实参位置"。
            snippet = " ".join(text[start:end + 1].split())
            hit = next((k for k in ALLOW if k[0] == rel and k[1] in snippet), None)
            if hit is not None:
                allow_hits.add(hit)
                continue
            line_no = text.count("\n", 0, start) + 1        # 摘要所在行（active_code 不改行数）
            debt = (rel, line_no, snippet)
            if debt in KNOWN_BARE:
                debt_hits[debt] = debt_hits.get(debt, 0) + 1
                continue
            offenders.append("%s:%d: %s" % (rel, line_no, snippet))
    return offenders, allow_hits, debt_hits


def main() -> int:
    # 先运行判据自身的形态自证，自证不通过则直接判红
    broken = selfcheck()
    if broken:
        print("PX-ONLY fail 判据自证不过（%d 处）：" % len(broken))
        for b in broken:
            print("           " + b)
        return 1
    offenders, allow_hits, debt_hits = scan()
    # 白名单条目零命中说明豁免已失效，必须判红
    # 输出使用 ASCII 记号，避免 GBK 控制台编码错误
    dead_allow = sorted(ALLOW - allow_hits)
    if dead_allow:
        print("PX-ONLY fail %d 条白名单条目零命中（失效的豁免许可 = 假绿）：" % len(dead_allow))
        for k in dead_allow:
            print("           %s: %s" % k)
        return 1
    # 存量违规表的命中次数必须精确匹配，少了或多了都判红
    debt_bad = []
    for key, (want, why) in KNOWN_BARE.items():
        got = debt_hits.get(key, 0)
        if got != want:
            debt_bad.append("%s:%d 「%s」期望命中 %d 次，实得 %d 次 —— %s"
                            % (key[0], key[1], key[2], want, got, why))
    if debt_bad:
        print("PX-ONLY fail %d 条存量违规登记与实际不符（豁免许可必须精确对得上）：" % len(debt_bad))
        for b in debt_bad:
            print("           " + b)
        return 1
    if offenders:
        print("PX-ONLY fail %d 处尺寸/间距没过 px()：" % len(offenders))
        for o in offenders[:8]:
            print("           " + o)
        return 1
    # 存量违规**逐条可见**（不静默放过）
    for key in sorted(KNOWN_BARE):
        print("PX-ONLY debt %s:%d %s —— %s" % (key[0], key[1], key[2], KNOWN_BARE[key][1]))
    total_debt = sum(n for n, _ in KNOWN_BARE.values())
    print("PX-ONLY ok 尺寸/间距一律过 px()（判据自证 %d 红 + %d 绿 + %d 不配平；"
          "白名单 %d 条；存量待改 %d 处）"
          % (len(SELFCHECK_BARE), len(SELFCHECK_WRAPPED), len(SELFCHECK_UNBALANCED),
             len(ALLOW), total_debt))
    return 0


if __name__ == "__main__":
    sys.exit(main())
