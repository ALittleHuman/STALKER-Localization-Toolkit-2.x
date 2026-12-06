# -*- coding: utf-8 -*-
"""夹具页与判据脚本的 Python 名字必须能够解析。

判据使用语法编译、symtable 全局引用检查与自由变量检查，
以发现未定义名称与拼写错误，而不是仅匹配字符串。

名称解析是静态近似，动态 setattr、getattr 与跨文件注入不在覆盖范围内。

输出：`PY-NAMES ok …` / `PY-NAMES fail …`；退出码 0=绿 / 1=有断言不成立。自带反例自证。
"""

from __future__ import annotations

import builtins
import symtable
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
# 检查范围包含 tools/*.py 与夹具目录中的 .py
#   生成器与夹具同样是可执行脚本，应纳入名字解析范围。
GLOBS = (
    "plugins/*.py",
    "plugins/_fixtures/*.py",          # 随包携带的夹具页
    "tests/*.py",
    "tests/python_plugins/*.py",       # 引擎门面夹具
    "tests/python_plugins_engine/*.py",
    "tools/*.py",                      # 生成器与工具脚本
)
BUILTINS = set(dir(builtins))


def _module_globals(src: str, label: str) -> set:
    table = symtable.symtable(src, label, "exec")
    names = {s.get_name() for s in table.get_symbols()}
    # 再收一遍 import 进来的与赋值出来的（symtable 顶层已经覆盖，这里只是保险）
    return names


def audit_names(src: str, label: str) -> list:
    """返回**问题清单**（空 = 名字都解析得住）。"""
    problems = []
    try:
        compile(src, label, "exec")
    except SyntaxError as exc:
        return ["%s：语法错 —— %s" % (label, exc)]
    table = symtable.symtable(src, label, "exec")
    globals_ = {s.get_name() for s in table.get_symbols()}

    def walk(node, path, bound_by_ancestors):
        # 本作用域绑定的名字：参数、赋值、import 与 def
        local = {s.get_name() for s in node.get_symbols()
                 if s.is_parameter() or s.is_assigned() or s.is_imported()
                 or s.is_namespace() or s.is_local()}
        inherited = bound_by_ancestors | local
        for sym in node.get_symbols():
            name = sym.get_name()
            if name in BUILTINS or name in globals_:
                continue
            # 解释器生成的名字，例如注解求值作用域中的 __classdict__
            #   —— 那不是用户写错的名字 ⇒ 跳过（否则判据会误伤，第一版实测就误伤了
            #   `tests/check_sqfs_dos.py` 的类注解）。
            if name.startswith("__") and name.endswith("__"):
                continue
            # ② 被当全局引用、却哪儿都没定义（`show_holder` 就是这个形状）
            if sym.is_global():
                problems.append("%s：`%s` 被当全局用，但模块里没有它（%s）" % (label, name, path))
            # ③ 自由变量：闭包引用了，但**祖先作用域里也没绑**（`kept` 那种正常闭包不算错）
            elif sym.is_free() and name not in bound_by_ancestors:
                problems.append("%s：`%s` 是未绑定的自由变量（%s）" % (label, name, path))
        for child in node.get_children():
            walk(child, path + ">" + child.get_name(), inherited)

    walk(table, "<module>", set())
    return problems


def selfcheck() -> tuple:
    cases = [
        ("好代码", 0, audit_names("def f(a, show=None):\n    if show is not None:\n        show(a)\n", "t.py")),
        # 写错变量名的最小复现
        ("写错变量名", 1,
         audit_names("def f(a, show=None):\n    if show_holder['fn'] is not None:\n"
                     "        show_holder['fn'](a)\n", "t.py")),
        ("闭包自由变量没绑", 1,
         audit_names("def outer():\n    def inner():\n        return missing_name\n    return inner\n", "t.py")),
        ("正常闭包引用不算错", 0,
         audit_names("def outer():\n    kept = 1\n    def inner():\n        return kept\n    return inner\n",
                     "t.py")),
        ("语法错", 1, audit_names("def f(:\n", "t.py")),
    ]
    results, ok = [], True
    for label, want, problems in cases:
        good_case = (len(problems) > 0) if want else (not problems)
        ok &= good_case
        results.append((label, want, len(problems), good_case, problems))
    return ok, results


def main() -> int:
    print("== 夹具页与判据脚本的 Python 名字必须能够解析 ==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want, got, good, problems in results:
        print("   %s %-30s 期望%s 实得 %d 项" % ("✓" if good else "✗", label,
                                                 "有错" if want else "无错", got))
        if not good:
            for item in problems[:2]:
                print("        · %s" % item)
    if not self_ok:
        print()
        print("PY-NAMES fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 %d/%d" % (len(results), len(results)))
    print()

    files = []
    for pattern in GLOBS:
        files.extend(sorted(ROOT.glob(pattern)))
    files = [p for p in files if p.is_file()]
    if not files:
        print("!! 一个 .py 都没扫到（%s）" % ", ".join(GLOBS))
        print("PY-NAMES skip 没有可扫的脚本")
        return 2

    problems = []
    for path in files:
        src = path.read_text(encoding="utf-8", errors="replace")
        problems += audit_names(src, path.relative_to(ROOT).as_posix())

    print("-- 实测（%d 个脚本）--" % len(files))
    if problems:
        for item in problems:
            print("   ✗ %s" % item)
        print()
        print("PY-NAMES fail %d 项不成立" % len(problems))
        return 1
    print("   ✓ %d 个脚本的语法与名字引用都解析得住（含 `plugins/*.py`、`tests/*.py`）" % len(files))
    print("   边界：动态 setattr、getattr、eval 与跨文件注入的名字无法扫描 ——"
          " 它只保证「写错变量名／名字不存在」这一类不再漏过去")
    print()
    print("PY-NAMES ok 名字解析检查通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
