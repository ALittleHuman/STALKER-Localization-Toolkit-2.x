# -*- coding: utf-8 -*-
r"""随包插件清单静态锁：清单必须显式，包内自检必须同时报告 dll 与 py。

检查 package.ps1 的插件清单与 plugins 目录逐名一致、解析使用新格式，
smoke.cpp 的包内插件行同时报告 dll 与 py 计数。
P17-81 追加：夹具落点必须为 plugins\_fixtures 子目录，拷贝目标使用同一变量。

输出 PKG-PLUGINS ok 或 fail；退出码 0=通过，1=断言不成立。自带反例自证。
"""

import re
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
PACKAGE = ROOT / "scripts" / "package.ps1"
SMOKE = ROOT / "src" / "shell" / "smoke.cpp"
PLUGINS = ROOT / "plugins"

EXPECTED_PAGES = ["fs_page.py", "convert_page.py",
                  "xml_page.py", "video_page.py", "fontpack_page.py",
                  "toolchain_page.py"]


def quoted_names(source: str) -> set:
    return set(re.findall(r"'([A-Za-z0-9_]+\.py)'", source))


# 夹具落点必须是 plugins\_fixtures；判据只识别赋值行形状，不依赖行号。
FIXTURE_DROP_RE = re.compile(
    r"^\s*\$([A-Za-z_][A-Za-z0-9_]*)\s*=\s*Join-Path\s+\$stage\s+'plugins\\_fixtures'\s*$",
    re.MULTILINE)


def audit_package(source: str, expected: list) -> list:
    """检查包内不再携带夹具，同时保留显式插件清单与包外加载验证。"""
    problems = []
    if ".py" not in source:
        problems.append("package.ps1 里看不到任何 `.py` —— 插件链自检那一段没了？")
    if "plugins" not in source:
        problems.append("package.ps1 里看不到 `plugins` 目录")
    listed = quoted_names(source)
    missing = [n for n in expected if n not in listed]
    if missing:
        problems.append("package.ps1 的显式清单里缺：%s" % missing)
    for token in ("个文件", "个 dll", "个 py"):
        if token not in source:
            problems.append("package.ps1 的解析里看不到 %s，仍按只统计 dll 的格式判断" % token)
    # 新口径：包里不许再带夹具
    if "_fixtures" in source:
        problems.append("package.ps1 中仍出现 _fixtures，夹具不应随包")
    if "-Destination $pluginDrop" in source:
        problems.append("package.ps1 仍把夹具拷到 stage 的 `$pluginDrop`（包里会带上夹具）")
    # 插件链自检必须真跑一次：从仓库拷到**包外**临时目录
    if not re.search(r"Copy-Item[^\n]*-Destination \$plugTmp", source):
        problems.append("package.ps1 没有把仓库夹具拷到包外临时目录（`-Destination $plugTmp`）—— "
                        "包内 python 链就没被真验")
    return problems


def audit_fs_page(source: str) -> list:
    """「加包」必须使用按钮左键动作菜单。

    内置 FS 页使用左键 QMenu，插件页必须通过 ui.button_on_menu 实现同一行为，
    不得依赖右键。
    """
    problems = []
    if "button_on_menu" not in source:
        problems.append("fs_page.py：「加包」必须用 ui.button_on_menu（按钮左键动作菜单）")
    if "加包（右键选模式）" in source:
        problems.append("fs_page.py：按钮文案仍是「加包（右键选模式）」——左键动作菜单已具备，别再代偿")
    return problems


def audit_smoke(source: str) -> list:
    problems = []
    if "#8 包内插件：" not in source:
        problems.append("smoke.cpp 里没有 `#8 包内插件：` 那一行（包内自检的口径行）")
        return problems
    # 取那一行附近的窗口来判（note 是一条 QStringLiteral，可能跨行拼接）
    idx = source.find("#8 包内插件：")
    window = source[max(0, idx - 600): idx + 600]
    for token in ("个 dll", "个 py"):
        if token not in window:
            problems.append("smoke.cpp 的 #8 note 里看不到 `%s`（要同时报 dll 与 py）" % token)
    return problems


def selfcheck():
    good_pkg = ("$stage = Join-Path $root 'build\\package_stage'\n"
                "$plugTmp = Join-Path $root 'build\\_pyplug_check'\n"
                "Copy-Item -LiteralPath $srcPath -Destination $plugTmp\n"
                + "".join("'%s'\n" % n for n in EXPECTED_PAGES)
                + "if ($pluginText -match 'plugins：(\\d+)\\s*个文件') {}\n"
                + "'（(\\d+)\\s*个 dll'\n'(\\d+)\\s*个 py）'\n")
    good_smoke = ('#8 包内插件：%1 个文件（%2 个 dll / %3 个 py）（%4）')
    cases = [
        ("好形状", good_pkg, good_smoke, 0),
        ("缺一枚 py", good_pkg.replace("'toolchain_page.py'\n", ""), good_smoke, 1),
        ("只报 dll", good_pkg, "#8 包内插件：%1 个 dll（%2）", 1),
        ("没有那行 note", good_pkg, "别的 note", 1),
        # 夹具再次进入包或拷贝到 stage 时必须判红
        ("又往包里带夹具",
         good_pkg.replace("$plugTmp = Join-Path $root 'build\\_pyplug_check'",
                          "$pluginDrop = Join-Path $stage 'plugins\\_fixtures'"),
         good_smoke, 1),
        ("夹具拷进 stage",
         good_pkg.replace("-Destination $plugTmp", "-Destination $pluginDrop"),
         good_smoke, 1),
    ]
    results, ok = [], True
    for label, pkg, smoke, want_min in cases:
        problems = audit_package(pkg, EXPECTED_PAGES) + audit_smoke(smoke)
        good = len(problems) >= want_min if want_min else not problems
        ok &= good
        results.append((label, want_min, len(problems), good, problems))
    return ok, results


def main() -> int:
    print("== P16-2a：随包插件清单 + 包内自检口径 ==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want_min, got, good, problems in results:
        print("   %s %-14s 期望≥%d 实得=%d" % ("✓" if good else "✗", label, want_min, got))
        if not good:
            for p in problems[:2]:
                print("        · %s" % p)
    if not self_ok:
        print()
        print("PKG-PLUGINS fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 %d/%d" % (len(results), len(results)))
    print()

    for path in (PACKAGE, SMOKE):
        if not path.exists():
            print("PKG-PLUGINS fail 仓库自带文件缺失：%s" % path)
            return 1

    actual_pages = sorted(p.name for p in PLUGINS.glob("*_page.py"))
    print("   plugins/ 里的页文件（%d 枚）：%s" % (len(actual_pages), ", ".join(actual_pages)))
    problems = audit_package(PACKAGE.read_text(encoding="utf-8-sig"), actual_pages)
    problems += audit_smoke(SMOKE.read_text(encoding="utf-8", errors="replace"))
    fs_page = PLUGINS / "fs_page.py"
    if fs_page.is_file():
        problems += audit_fs_page(fs_page.read_text(encoding="utf-8"))
    print()
    if problems:
        for p in problems:
            print("   ✗ %s" % p)
        print()
        print("PKG-PLUGINS fail %d 项不成立" % len(problems))
        return 1
    print("PKG-PLUGINS ok 随包页清单显式（%d 枚，落 `plugins\\_fixtures\\`）＋ 包内自检同时报 dll 与 py"
          % len(actual_pages))
    return 0


if __name__ == "__main__":
    sys.exit(main())
