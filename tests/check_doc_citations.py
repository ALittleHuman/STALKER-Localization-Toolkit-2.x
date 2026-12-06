# -*- coding: utf-8 -*-
"""判据引用的文档必须存在。

扫描 tests、tools 与 plugins 目录下 Python 文件中的 docs/*.md 引用，
逐个检查对应文件是否存在，缺失即判红并报告位置。
不要求每份文档都被引用；注释与 docstring 中的引用同样计入。

输出 DOC-CITE ok 或 fail；退出码 0/1，并带反例自证。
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
SCAN_DIRS = ("tests", "tools", "plugins")
DOC_REF_RE = re.compile(r"docs[/\\]([0-9A-Za-z\u4e00-\u9fff_\-\.\(\)（）]+?\.md)")


def collect_refs(source: str):
    """返回 [(行号, 文档名)]。"""
    out = []
    for index, line in enumerate(source.splitlines(), start=1):
        for name in DOC_REF_RE.findall(line):
            out.append((index, name))
    return out


def audit(source: str, docs_dir: Path, exists_fn=None):
    """返回 (问题清单, 引用总数)。"""
    exists_fn = exists_fn or (lambda n: (docs_dir / n).exists())
    problems = []
    refs = collect_refs(source)
    for line_no, name in refs:
        if not exists_fn(name):
            problems.append("第 %d 行引用了 `docs/%s`，但这份文档**不存在**" % (line_no, name))
    return problems, len(refs)


def selfcheck():
    def fake_exists(name):
        return name == "2.0.0-存在.md"

    cases = [
        ("引用存在", "见 `docs/2.0.0-存在.md` §一。", 0),
        ("引用不存在", "见 `docs/2.0.0-不存在.md` §一。", 1),
        ("两条引用各一处", "docs/2.0.0-存在.md 与 docs/2.0.0-不存在.md", 1),
        ("没有引用", "这条锁不看文档。", 0),
    ]
    results, ok = [], True
    for label, source, want in cases:
        problems, _n = audit(source, Path("."), fake_exists)
        good = len(problems) == want
        ok &= good
        results.append((label, want, len(problems), good, problems))
    return ok, results


def main() -> int:
    print("== 判据引用的文档必须存在 ==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want, got, good, problems in results:
        print("   %s %-16s 期望=%d 实得=%d" % ("✓" if good else "✗", label, want, got))
        if not good:
            for p in problems[:2]:
                print("        · %s" % p)
    if not self_ok:
        print()
        print("DOC-CITE fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 %d/%d" % (len(results), len(results)))
    print()

    docs_dir = ROOT / "docs"
    if not docs_dir.is_dir():
        print("DOC-CITE fail 仓库自带目录缺失：%s" % docs_dir)
        return 1

    files = []
    for sub in SCAN_DIRS:
        files += sorted((ROOT / sub).glob("*.py"))
    # 仅排除本文件，其反例自证包含合成引用，扫描自身必然误报
    files = [p for p in files if p.resolve() != Path(__file__).resolve()]
    if not files:
        print("DOC-CITE fail 一个待扫文件都没有（集合为空不算通过）")
        return 1

    all_problems, total = [], 0
    for path in files:
        problems, n = audit(path.read_text(encoding="utf-8"), docs_dir)
        total += n
        for p in problems:
            all_problems.append("%s:%s" % (path.relative_to(ROOT), p))
    print("-- 实测：扫 %d 个文件，共 %d 处 `docs/*.md` 引用 --" % (len(files), total))
    print()
    if all_problems:
        for p in all_problems:
            print("   ✗ %s" % p)
        print()
        print("DOC-CITE fail %d 处引用了不存在的文档" % len(all_problems))
        return 1
    print("DOC-CITE ok %d 处引用全部存在（%d 个文件）" % (total, len(files)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
