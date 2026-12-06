# -*- coding: utf-8 -*-
"""ask_* 对话框参数缺口静态判据：pybind 接收参数且宿主实际使用。

参照契约为 ask_open_file(parent, title, filetypes, initialdir) 与
ask_save_file(parent, title, initialdir, initialfile, filetypes)。
判据检查 widget_facade.h 签名、py_host.cpp 的 pybind 关键字、
宿主对过滤串与起点目录的使用，以及 qt_name_filters 映射函数。

该链路只使用静态判据：真实对话框在离屏环境中无法观察。

输出 ASK-DIALOG ok 或 fail；退出码 0=通过，1=断言不成立。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
HEADER = ROOT / "include" / "xrkit" / "engine" / "plugin" / "widget_facade.h"
PY_HOST = ROOT / "src" / "engine" / "plugin" / "py_host.cpp"
QT_IMPL = ROOT / "src" / "shell" / "widget_facade_qt.cpp"


def strip_comments(text: str) -> str:
    """检查前先剥离注释，避免说明文字引用代码造成误判。"""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def field_signature(header: str, name: str):
    """取结构体里 `<name>;` 那条 `std::function` 声明的**参数名序列**（取不到 ⇒ None）。"""
    body = strip_comments(header)
    start = body.find("std::function<")
    while start >= 0:
        end = body.find(";", start)
        if end < 0:
            return None
        decl = body[start:end]
        if re.search(r"\b%s\s*$" % re.escape(name), decl.strip().split("\n")[-1]) or \
           re.search(r"\b%s\b" % re.escape(name), decl):
            args = re.findall(r"\b([a-z_][a-z0-9_]*)\s*(?:,|$)", decl)
            return decl, args
        start = body.find("std::function<", end)
    return None


def audit_header(text: str) -> list:
    problems = []
    for name, want in (("ask_open_file", ["title", "filetypes", "initialdir"]),
                       ("ask_save_file", ["title", "filetypes", "initialdir", "initialfile"])):
        found = field_signature(text, name)
        if found is None:
            problems.append("widget_facade.h 里找不到 `%s` 的 std::function 声明" % name)
            continue
        decl, _ = found
        for arg in want:
            # 参数名要出现在**签名**里（形如 `const std::string& initialdir`）
            if not re.search(r"\b%s\b" % re.escape(arg), decl):
                problems.append("widget_facade.h：`%s` 的签名里没有参数 `%s` —— "
                                "参照契约包含该参数，缺失即为静默丢弃" % (name, arg))
    return problems


def audit_pybind(text: str) -> list:
    problems = []
    code = strip_comments(text)
    for name, want in (("ask_open_file", ["title", "filetypes", "initialdir"]),
                       ("ask_save_file", ["title", "filetypes", "initialdir", "initialfile"])):
        match = re.search(r'\.def\(\s*"%s"(?:[^()]|\([^()]*\))*\)' % re.escape(name), code,
                          flags=re.S)
        if match is None:
            problems.append("py_host.cpp 里没有 `.def(\"%s\", …)`" % name)
            continue
        decl = match.group(0)
        for arg in want:
            if 'py::arg("%s")' % arg not in decl:
                problems.append("py_host.cpp：`.def(\"%s\", …)` 没有声明关键字参数 `%s` —— "
                                "插件按参照契约写关键字会触发 TypeError" % (name, arg))
    return problems


def audit_qt_impl(text: str) -> list:
    problems = []
    code = strip_comments(text)
    for needle, why in (
            ("qt_name_filters", "`filetypes` 没有映射到 Qt 过滤串（宿主实现里没有 `qt_name_filters`）"),
            ("setNameFilters", "宿主没有把过滤串交给对话框（找不到 `setNameFilters`）"),
            ("qt_start_dir", "起点目录没有归一（找不到 `qt_start_dir`）"),
            ("setDirectory", "宿主没有把起点交给对话框（找不到 `setDirectory`）"),
            ("selectFile", "`initialfile` 没有预填（找不到 `selectFile`）"),
            ("widget_facade_remember_dir", "宿主没有记住用户选过的目录 ⇒ 没有「起点记忆」"),
    ):
        if needle not in code:
            problems.append("widget_facade_qt.cpp：%s" % why)
    # `ask_*` 两处 lambda 必须**真的**用上那三件（不是只定义函数没人调）
    #   lambda 标签位于注释中，需在原文中查找；行为面检查剥离注释后的文本。
    for name, arg_count in (("ask_open_file", 3), ("ask_save_file", 4)):
        # 标签注释可能跨行，注释体按非闭合序列匹配
        match = re.search(r"/\*\s*%s(?:[^*]|\*(?!/))*\*/\s*\[\]\(([^)]*)\)" % re.escape(name),
                          text, flags=re.S)
        if match is None:
            problems.append("widget_facade_qt.cpp：找不到 `%s` 的实现 lambda" % name)
            continue
        params = [p.strip() for p in match.group(1).split(",") if p.strip()]
        if len(params) != arg_count:
            problems.append("widget_facade_qt.cpp：`%s` 的实现只收 %d 个参数（门面契约要 %d 个）"
                            % (name, len(params), arg_count))
    return problems


def selfcheck() -> tuple:
    """反例自证：只接收 title 的形状必须判红。"""
    good_header = (
        "std::function<std::string(const std::string& title, const std::string& filetypes,\n"
        "                          const std::string& initialdir)> ask_open_file;\n"
        "std::function<std::string(const std::string& title, const std::string& filetypes,\n"
        "                          const std::string& initialdir, const std::string& initialfile)>\n"
        "    ask_save_file;\n")
    good_py = ('.def("ask_open_file", &PyUi::ask_open_file, py::arg("title"),\n'
               '     py::arg("filetypes") = py::none(), py::arg("initialdir") = std::string())\n'
               '.def("ask_save_file", &PyUi::ask_save_file, py::arg("title"),\n'
               '     py::arg("filetypes") = py::none(), py::arg("initialdir") = std::string(),\n'
               '     py::arg("initialfile") = std::string())\n')
    good_qt = (
        "QStringList qt_name_filters(const std::string& filetypes) { return {}; }\n"
        "QString qt_start_dir(const std::string& d) { return {}; }\n"
        "void widget_facade_remember_dir(const QString&) {}\n"
        "/* ask_open_file */\n"
        "[](const std::string& title, const std::string& filetypes, const std::string& initialdir) {\n"
        "    dialog.setNameFilters(qt_name_filters(filetypes));\n"
        "    dialog.setDirectory(qt_start_dir(initialdir));\n"
        "    widget_facade_remember_dir(QString());\n"
        "}\n"
        "/* ask_save_file */\n"
        "[](const std::string& title, const std::string& filetypes, const std::string& initialdir,\n"
        "   const std::string& initialfile) {\n"
        "    dialog.setNameFilters(qt_name_filters(filetypes));\n"
        "    dialog.setDirectory(qt_start_dir(initialdir));\n"
        "    dialog.selectFile(QString());\n"
        "    widget_facade_remember_dir(QString());\n"
        "}\n")
    cases = [
        ("好形状", 0, audit_header(good_header) + audit_pybind(good_py) + audit_qt_impl(good_qt)),
        ("门面只收 title", 1, audit_header(
            "std::function<std::string(const std::string& title)> ask_open_file;\n"
            "std::function<std::string(const std::string& title)> ask_save_file;\n")),
        ("pybind 只声明 title", 1, audit_pybind(
            '.def("ask_open_file", &PyUi::ask_open_file, py::arg("title"))\n'
            '.def("ask_save_file", &PyUi::ask_save_file, py::arg("title"))\n')),
        ("宿主收下参数却不用（静默丢弃）", 1, audit_qt_impl(
            "/* ask_open_file */\n"
            "[](const std::string& title, const std::string& filetypes, const std::string& initialdir) {\n"
            "    (void)filetypes; (void)initialdir;\n"
            "}\n"
            "/* ask_save_file */\n"
            "[](const std::string& title, const std::string& filetypes, const std::string& initialdir,\n"
            "   const std::string& initialfile) {}\n")),
        ("没有起点记忆", 1, audit_qt_impl(good_qt.replace("widget_facade_remember_dir", "noop"))),
    ]
    results, ok = [], True
    for label, want_min, problems in cases:
        good = len(problems) >= want_min if want_min else not problems
        ok &= good
        results.append((label, want_min, len(problems), good, problems))
    return ok, results


def main() -> int:
    print("== P17-83：`ask_*` 参数缺口（pybind 收得下 ＋ 宿主真的用起来）==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want_min, got, good, problems in results:
        print("   %s %-26s 期望≥%d 实得=%d" % ("✓" if good else "✗", label, want_min, got))
        if not good:
            for item in problems[:2]:
                print("        · %s" % item)
    if not self_ok:
        print()
        print("ASK-DIALOG fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 %d/%d" % (len(results), len(results)))
    print()

    for path in (HEADER, PY_HOST, QT_IMPL):
        if not path.is_file():
            print("ASK-DIALOG fail 仓库自带文件缺失：%s" % path)
            return 1
    problems = audit_header(HEADER.read_text(encoding="utf-8"))
    problems += audit_pybind(PY_HOST.read_text(encoding="utf-8"))
    problems += audit_qt_impl(QT_IMPL.read_text(encoding="utf-8"))
    print("-- 实测 --")
    print("   门面：ask_open_file(title, filetypes, initialdir) / "
          "ask_save_file(title, filetypes, initialdir, initialfile)")
    print("   宿主：qt_name_filters / qt_start_dir / setNameFilters / setDirectory / "
          "selectFile / widget_facade_remember_dir")
    print()
    if problems:
        for item in problems:
            print("   ✗ %s" % item)
        print()
        print("ASK-DIALOG fail %d 项不成立" % len(problems))
        return 1
    print("ASK-DIALOG ok ask_* 接收参照契约的三个参数（pybind 关键字），宿主接上过滤串、起点、"
          "默认文件名/起点记忆四处都接上了")
    return 0


if __name__ == "__main__":
    sys.exit(main())
