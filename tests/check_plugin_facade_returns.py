# -*- coding: utf-8 -*-
"""插件不得丢弃具有成败语义的门面调用返回值。

从 widget_facade.h 的 UiFacade 读取返回类型，扫描 plugins/*.py 中
ui.<name>(...) 的裸语句：void 与 UiHandle 可以丢弃，
其余返回类型必须使用返回值。不设允许丢弃白名单。

输出与退出码
------------
    `PLUGIN-RET ok 丢弃的只有 void/UiHandle（n 处）`
    `PLUGIN-RET fail <n> 处丢弃了非 void 返回值（见上）`
退出码：`0`=绿；`1`=有断言不成立。

自带反例自证（`selfcheck()`）
-----------------------------
合成五种片段：void 裸调用（绿）/ UiHandle 裸调用（绿）/ bool 裸调用（红）/
bool 放进 `if`（绿）/ 名字不在门面里（红）。
"""

import re
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

sys.path.insert(0, str(Path(__file__).resolve().parent))

import _facade_tables as ft  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent

# 裸语句形式：整行（可有缩进）就是一个 `ui.xxx(` / `self.ui.xxx(` 调用
BARE_CALL = re.compile(r"^\s*(?:self\.)?ui\.(\w+)\(")

# 唯一一条名字别名：Python 可见名映射到结构体字段名
_ALIAS = {"log": "log_append"}

# 丢掉返回值属于正常的返回类型（控件构造句柄 / 纯动作）
_DISCARDABLE = {"void", "UiHandle"}


def bare_calls(source: str):
    """返回 [(行号, 方法名)] —— 返回值被丢掉的裸调用。"""
    out = []
    for index, line in enumerate(source.splitlines(), start=1):
        code = line.split("#", 1)[0]
        match = BARE_CALL.match(code)
        if match:
            out.append((index, match.group(1)))
    return out


def audit(source: str, returns: dict[str, str]):
    """返回 (问题列表, 可丢弃的裸调用数)。"""
    problems = []
    ok_count = 0
    for line_no, name in bare_calls(source):
        field = _ALIAS.get(name, name)
        ret = returns.get(field)
        if ret is None:
            problems.append("第 %d 行：`ui.%s(` 在 `UiFacade` 里找不到对应字段"
                            "（名字对不上？别名表也查过了）" % (line_no, name))
            continue
        if ret.replace(" ", "") in _DISCARDABLE:
            ok_count += 1
            continue
        problems.append("第 %d 行：`ui.%s(` 丢弃了返回类型 `%s` 的返回值 —— "
                        "这次调用成没成会**静默**（失败必须可见）"
                        % (line_no, name, ret))
    return problems, ok_count


# ── 反例自证 ────────────────────────────────────────────────────────────
_SYN_RETURNS = {"set_text": "void", "label": "UiHandle", "copy_text": "bool",
                "get_text": "std::string"}


def selfcheck():
    cases = [
        ("void 裸调用", "def f(ui):\n    ui.set_text(w, 'x')\n", False),
        ("UiHandle 裸调用（控件构造）", "def f(ui):\n    ui.label(None, 'x')\n", False),
        ("bool 裸调用（丢成败位）", "def f(ui):\n    ui.copy_text('x')\n", True),
        ("bool 放进 if", "def f(ui):\n    if ui.copy_text('x'):\n        pass\n", False),
        ("名字不在门面里", "def f(ui):\n    ui.not_a_facade_method(1)\n", True),
    ]
    results, ok = [], True
    for label, source, want_red in cases:
        problems, _ok = audit(source, _SYN_RETURNS)
        got_red = bool(problems)
        good = got_red == want_red
        ok &= good
        results.append((label, want_red, got_red, good, problems))
    return ok, results


def main() -> int:
    print("== 插件不得丢弃「成没成」型门面返回值的核对器 ==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want_red, got_red, good, problems in results:
        print("   %s %-28s 期望=%s 实得=%s"
              % ("✓" if good else "✗", label, "红" if want_red else "绿",
                 "红" if got_red else "绿"))
        if not good:
            for p in problems:
                print("        · %s" % p)
    if not self_ok:
        print()
        print("PLUGIN-RET fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 5/5")
    print()

    header = ROOT / "include" / "xrkit" / "engine" / "plugin" / "widget_facade.h"
    if not header.exists():
        print("PLUGIN-RET fail 仓库自带文件缺失：%s" % header)
        return 1
    returns = ft.struct_function_returns(header.read_text(encoding="utf-8"), "UiFacade")
    if not returns:
        print("PLUGIN-RET fail 一个字段都没解析到（解析器与源码脱节）")
        return 1

    plugin_dir = ROOT / "plugins"
    files = sorted(plugin_dir.glob("*.py"))
    if not files:
        print("PLUGIN-RET fail %s 下没有 .py（集合为空不算通过）" % plugin_dir)
        return 1

    discardable = sum(1 for v in returns.values()
                      if v.replace(" ", "") in _DISCARDABLE)
    print("-- 逐插件核对（门面字段 %d 个：可丢弃 %d / 必须看返回值 %d；别名 %d 条）--"
          % (len(returns), discardable, len(returns) - discardable, len(_ALIAS)))
    all_problems = 0
    total_ok = 0
    for path in files:
        problems, ok_count = audit(path.read_text(encoding="utf-8"), returns)
        total_ok += ok_count
        if problems:
            print("   ✗ %s" % path.name)
            for p in problems:
                print("        %s" % p)
            all_problems += len(problems)
        else:
            print("   ✓ %-20s 丢弃的只有 void/UiHandle（%d 处）" % (path.name, ok_count))
    print()
    if all_problems:
        print("PLUGIN-RET fail %d 处丢弃了「成没成」型返回值" % all_problems)
        return 1
    print("PLUGIN-RET ok 丢弃的只有 void/UiHandle（%d 处，%d 个插件）" % (total_ok, len(files)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
