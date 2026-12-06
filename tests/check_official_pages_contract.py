# -*- coding: utf-8 -*-
"""官方六页插件契约的静态判据。

判据：六枚插件逐枚声明 replaces 并覆盖全部内置页；插件页 id 不得与
被覆盖的内置页相同；plugins/*.py 不得导入 xrkit 模块或其他插件。
内置页直连引擎头的计数表转为信息性观测，只打印增量，不设阈值；
仅当基线记录的文件在源码中完全缺失时判红。

输出：`OFFICIAL-PAGES ok …` / `OFFICIAL-PAGES fail …`；退出码 0=绿 / 1=有断言不成立。
自带反例自证（`selfcheck()`）：①②③ 三条判据各自喂一个反例必须报红，一份干净样本必须报绿。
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

# 观测基线：内置六页直连引擎头的逐文件计数，仅用于打印增量，不判红。
# 仅当表中文件在源码里完全缺失时判红。
ENGINE_INCLUDE_BASELINE = {
    "page_base.h": 1,
    "fs_page.h": 3,
    "convert_page.h": 3,
        "xml_page.h": 2,
    "video_page.h": 2,
    "fontpack_page.h": 2,
    "fs_page.cpp": 1,
    "convert_page.cpp": 2,
    "xml_page.cpp": 3,
    "fontpack_page.cpp": 2,
}

_INCLUDE_RE = re.compile(r'#\s*include\s+"(xrkit/engine/[^"]*)"')
_BUILTIN_ID_RE = re.compile(r'\{\s*"([a-z]+)"\s*,')
_REGISTER_TOOL_RE = re.compile(r'register_tool\(\s*"([^"]+)"\s*,\s*[^,]+,\s*\d+\s*,\s*"([^"]*)"')
_IMPORT_RE = re.compile(r"^\s*(?:import|from)\s+([\w\.]+)")


def builtin_ids(factory_source: str) -> list[str]:
    """`page_factory.cpp` 的 `kBuiltinPages[]` 里的内置页 id（按声明顺序）。"""
    start = factory_source.find("kBuiltinPages[]")
    if start < 0:
        return []
    seg = factory_source[start:]
    end = seg.find("};")
    if end >= 0:
        seg = seg[:end]
    return _BUILTIN_ID_RE.findall(seg)


def plugin_registrations(plugin_source: str):
    """返回 [(插件页 id, replaces)]。"""
    return _REGISTER_TOOL_RE.findall(plugin_source)


def audit_pages(plugin_sources: dict, builtins: list[str]):
    """① ② ③ 的核对。plugin_sources: {文件名: 源码}。返回问题清单。"""
    problems = []
    if not builtins:
        problems.append("没从 `page_factory.cpp` 解析到任何内置页 id（解析器与源码脱节）")
        return problems
    if not plugin_sources:
        problems.append("`plugins/` 下没有 .py（集合为空不算通过）")
        return problems

    covered: dict[str, list[str]] = {}
    # 官方页为文件名 <内置页>_page.py 的六枚，必须覆盖内置页；
    # 新增页不强制 replaces，但使用 replaces 时必须指向真实内置页。
    official = {b + "_page.py": b for b in builtins}
    for name, source in sorted(plugin_sources.items()):
        regs = plugin_registrations(source)
        if not regs:
            problems.append("%s：没有 `api.register_tool(...)`（插件页都要注册；新增页也一样）"
                            % name)
            continue
        want = official.get(name)
        for page_id, replaces in regs:
            if not replaces:
                if want is not None:
                    problems.append("%s：官方页 `register_tool(\"%s\", …)` **没给 replaces** —— "
                                    "官方页覆盖内置页必须有显式声明（禁止静默顶掉）"
                                    % (name, page_id))
                continue
            if replaces not in builtins:
                problems.append("%s：replaces=\"%s\" 不是内置页 id（合法：%s）"
                                % (name, replaces, ", ".join(builtins)))
                continue
            if page_id == replaces:
                problems.append("%s：插件页 id 与内置页 id 都是 \"%s\" —— 覆盖要新 id"
                                % (name, page_id))
            covered.setdefault(replaces, []).append(name)

    for builtin in builtins:
        who = covered.get(builtin, [])
        if not who:
            problems.append("内置页 \"%s\" **没有任何插件页覆盖它**（六页对等尚未成立）" % builtin)
        elif len(who) > 1:
            problems.append("内置页 \"%s\" 被多个插件覆盖：%s（一个内置页只许一个覆盖者）"
                            % (builtin, ", ".join(who)))

    # ③ 插件间不许互串 / 不许直接 import 引擎绑定模块
    stems = {p[:-3] for p in plugin_sources}
    for name, source in sorted(plugin_sources.items()):
        for line_no, line in enumerate(source.splitlines(), start=1):
            match = _IMPORT_RE.match(line)
            if not match:
                continue
            module = match.group(1).split(".")[0]
            if module.startswith("xrkit"):
                problems.append("%s:%d：不许 import 引擎绑定模块（`%s`）—— 一律经 api 面"
                                % (name, line_no, module))
            elif module in stems and module + ".py" != name:
                problems.append("%s:%d：不许 import 别的插件（`%s`）—— 插件模块不进 sys.modules，"
                                "插件间一律经宿主" % (name, line_no, module))
    return problems


def audit_ratchet(pages_dir: Path):
    """统计内置页直连引擎头的计数并返回问题清单。

    只观测增量，不因数量增减判红；仅当基线文件在源码中缺失时判红。
    """
    problems = []
    counts = {}
    for path in sorted(list(pages_dir.glob("*.h")) + list(pages_dir.glob("*.cpp"))):
        hits = _INCLUDE_RE.findall(path.read_text(encoding="utf-8"))
        counts[path.name] = len(hits)
    for name, want in sorted(ENGINE_INCLUDE_BASELINE.items()):
        if not (pages_dir / name).is_file():
            problems.append("%s：观测基线表里记着它，但源码目录里**没有这个文件** —— "
                            "表与源码脱节（不是耦合面变小）" % name)
    return problems, counts


# ── 反例自证 ────────────────────────────────────────────────────────────
_SYN_FACTORY = 'constexpr PageInfo kBuiltinPages[] = {\n    {"fs", "FS", "", 0},\n    {"xml", "XML", "", 1},\n};'


def selfcheck():
    cases = []
    builtins = builtin_ids(_SYN_FACTORY)
    ok_src = {
        "fs_page.py": 'api.register_tool("fs_py", build, 0, "fs", "sub", "title")',
        "xml_page.py": 'api.register_tool("xml_py", build, 0, "xml", "sub", "title")',
    }
    cases.append(("好形状（两枚覆盖齐、无 import）", ok_src, 0))

    no_repl = dict(ok_src)
    no_repl["fs_page.py"] = 'api.register_tool("fs_py", build, 0, "", "sub", "title")'
    cases.append(("缺 replaces", no_repl, 1))

    dup = dict(ok_src)
    dup["xml_page.py"] = 'api.register_tool("xml_py", build, 0, "fs", "sub", "title")'
    cases.append(("两枚指向同一内置页 + 漏一个", dup, 2))

    same_id = dict(ok_src)
    same_id["fs_page.py"] = 'api.register_tool("fs", build, 0, "fs", "sub", "title")'
    cases.append(("插件页 id 与内置 id 相同", same_id, 1))

    bad_import = dict(ok_src)
    bad_import["fs_page.py"] = ('import xrkit\n'
                                'api.register_tool("fs_py", build, 0, "fs", "sub", "title")')
    cases.append(("import 引擎绑定模块", bad_import, 1))

    cross_import = dict(ok_src)
    cross_import["fs_page.py"] = ('import xml_page\n'
                                  'api.register_tool("fs_py", build, 0, "fs", "sub", "title")')
    cases.append(("插件间互 import", cross_import, 1))

    results, ok = [], True
    for label, sources, want_min in cases:
        problems = audit_pages(sources, builtins)
        good = len(problems) >= want_min if want_min else not problems
        ok &= good
        results.append((label, want_min, len(problems), good, problems))
    return ok, results


def main() -> int:
    print("== 官方六页「是不是插件」静态判据 ==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want_min, got, good, problems in results:
        print("   %s %-30s 期望≥%d 实得=%d" % ("✓" if good else "✗", label, want_min, got))
        if not good:
            for p in problems[:3]:
                print("        · %s" % p)
    if not self_ok:
        print()
        print("OFFICIAL-PAGES fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 %d/%d" % (len(results), len(results)))
    print()

    factory = ROOT / "src" / "shell" / "pages" / "page_factory.cpp"
    if not factory.exists():
        print("OFFICIAL-PAGES fail 仓库自带文件缺失：%s" % factory)
        return 1
    builtins = builtin_ids(factory.read_text(encoding="utf-8"))

    plugin_dir = ROOT / "plugins"
    plugin_sources = {p.name: p.read_text(encoding="utf-8")
                      for p in sorted(plugin_dir.glob("*.py"))}
    problems = audit_pages(plugin_sources, builtins)
    ratchet_problems, counts = audit_ratchet(ROOT / "src" / "shell" / "pages")
    problems += ratchet_problems

    print("-- 实测 --")
    print("   内置页 id（%d 个）：%s" % (len(builtins), ", ".join(builtins)))
    print("   插件页（%d 枚）：%s" % (len(plugin_sources), ", ".join(sorted(plugin_sources))))
    # 信息性计数：打印逐文件数量、基线与增量，不判红、无阈值
    baseline_total = sum(ENGINE_INCLUDE_BASELINE.values())
    info_lines = []
    for name, got in sorted(counts.items()):
        want = ENGINE_INCLUDE_BASELINE.get(name, 0)
        info_lines.append("   观测 %-22s %d（基线 %d，Δ=%+d）" % (name, got, want, got - want))
    for line in info_lines:
        print(line)
    live_total = sum(counts.get(name, 0) for name in ENGINE_INCLUDE_BASELINE)
    print("   INFO 直连引擎头 %d 处（基线 %d，Δ=%+d）—— 信息项，不判红、无阈值；"
          "该计数反映产品与引擎内部耦合面的大小"
          % (live_total, baseline_total, live_total - baseline_total))
    print()
    if problems:
        for p in problems:
            print("   ✗ %s" % p)
        print()
        print("OFFICIAL-PAGES fail %d 项不成立" % len(problems))
        return 1
    print("OFFICIAL-PAGES ok 六枚插件逐枚显式 replaces 覆盖六个内置页；"
          "引擎直连 %d 处（基线 %d，Δ=%+d）为**信息项**（棘轮随甲作废）"
          % (live_total, baseline_total, live_total - baseline_total))
    return 0


if __name__ == "__main__":
    sys.exit(main())
