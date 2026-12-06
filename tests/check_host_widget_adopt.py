# -*- coding: utf-8 -*-
"""宿主容器必须登记门面句柄，禁止在 hub.cpp 中直接 new QWidget。

容器须由 make_host_widget() 创建，工厂必须实际调用 adopt_host_widget，
避免地址复用导致活容器被误判为已销毁。
判据覆盖页容器与面板容器，并用反例自证。

退出码 0=通过，1=失败，2=缺输入。
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HUB = ROOT / "src" / "shell" / "hub.cpp"
FACADE = ROOT / "src" / "shell" / "widget_facade_qt.cpp"

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

BARE_NEW = re.compile(r"\bcontainer\s*=\s*new\s+QWidget\b")
FACTORY = re.compile(r"\bcontainer\s*=\s*make_host_widget\s*\(\s*\)")
PROBLEMS: list[str] = []
CASES = 0


def want(ok: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    print("   %s %s%s" % ("\u2713" if ok else "\u2717", label, ("（%s）" % detail) if detail else ""))
    if not ok:
        PROBLEMS.append(label)
    return ok


def strip_comments(text: str) -> str:
    """注释中的示例代码不参与检查。"""
    out, i, n = [], 0, len(text)
    in_line = in_block = False
    while i < n:
        ch = text[i]
        if in_line:
            if ch == "\n":
                in_line = False
                out.append(ch)
            else:
                out.append(" ")
            i += 1
            continue
        if in_block:
            if text.startswith("*/", i):
                in_block = False
                out.append("  ")
                i += 2
                continue
            out.append("\n" if ch == "\n" else " ")
            i += 1
            continue
        if text.startswith("//", i):
            in_line = True
            out.append("  ")
            i += 2
            continue
        if text.startswith("/*", i):
            in_block = True
            out.append("  ")
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def audit(hub_src: str, facade_src: str) -> list:
    problems = []
    hub = strip_comments(hub_src)
    bare = BARE_NEW.findall(hub)
    if bare:
        problems.append("hub.cpp 里还有 %d 处 `container = new QWidget`（必须走 make_host_widget）" % len(bare))
    made = FACTORY.findall(hub)
    if len(made) != 2:
        problems.append("hub.cpp 里 make_host_widget() 应恰好 2 处（页容器 + 面板容器），实得 %d" % len(made))
    facade = strip_comments(facade_src)
    m = re.search(r"QWidget\*\s*make_host_widget\s*\(\s*\)\s*\{(.*?)\n\}", facade, re.S)
    if m is None:
        problems.append("widget_facade_qt.cpp 里找不到 make_host_widget() 的定义")
    elif "adopt_host_widget(" not in m.group(1):
        problems.append("make_host_widget() 没有调用 adopt_host_widget，工厂为空壳")
    return problems


def selfcheck() -> bool:
    good_hub = """
auto* container = make_host_widget();
auto* container2 = make_host_widget();          // 名字不同也算一处 -> 见下方说明
// 注释里写 container = new QWidget; 不算
"""
    # 上面第二行名字不是 container ⇒ 只有 1 处命中；用正规样本
    good_hub = """
auto* container = make_host_widget();
...
auto* container = make_host_widget();
// 注释：直接 new 容器的写法
"""
    bad_hub = """
auto* container = new QWidget;
auto* container = make_host_widget();
"""
    good_facade = """
QWidget* make_host_widget() {
    auto* widget = new QWidget;
    adopt_host_widget(widget);
    return widget;
}
"""
    bad_facade = """
QWidget* make_host_widget() {
    auto* widget = new QWidget;
    return widget;
}
"""
    r1 = audit(good_hub, good_facade)
    r2 = audit(bad_hub, good_facade)
    r3 = audit(good_hub, bad_facade)
    ok = (not r1) and r2 and r3
    print("   %s 自检：干净样本绿 / 裸 new 红 / 空壳工厂红"
          % ("\u2713" if ok else "\u2717"))
    return ok


def main() -> int:
    print("== 宿主容器必须登记句柄 ==")
    if not HUB.is_file() or not FACADE.is_file():
        print("HOST-WIDGET-ADOPT skip 缺输入：%s / %s" % (HUB, FACADE))
        return 2
    if not selfcheck():
        print("HOST-WIDGET-ADOPT fail 反例自证不通过（本锁自己不可信）")
        return 1
    problems = audit(HUB.read_text(encoding="utf-8", errors="replace"),
                     FACADE.read_text(encoding="utf-8", errors="replace"))
    if problems:
        for item in problems:
            print("   \u2717 %s" % item)
        print("HOST-WIDGET-ADOPT fail %d 项不成立" % len(problems))
        return 1
    print("HOST-WIDGET-ADOPT ok hub.cpp 的两种根容器都走 make_host_widget()（＝登记句柄）；"
          "工厂本体真的调了 adopt_host_widget")
    return 0


if __name__ == "__main__":
    sys.exit(main())
