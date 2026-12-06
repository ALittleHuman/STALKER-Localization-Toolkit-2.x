# -*- coding: utf-8 -*-
"""禁止从窄字符串直接构造 fs::path。

fs::path(std::string) 按 ACP 解释，中文路径会失败，必须使用 path_from_utf8。
检查 src 与 tools/cli 中的此类写法；参数本身为 filesystem::path 的场景除外。
"""
from __future__ import annotations

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCAN_DIRS = [ROOT / "src", ROOT / "tools" / "cli"]
# 逐条列出"曾经咬过人"的形态；新增窄构造时把它加进来（而不是放宽判据）
BANNED = (
    "fs::path(operands[",
    "std::filesystem::path(operands[",
    "fs::path(dir)",
    "fs::path(log_path)",
    "std::filesystem::path(dir)",
    "std::filesystem::path(log_path)",
    "fs::path(argv",
    "std::filesystem::path(argv",
)
PROBLEMS = []


def ok(m):
    print("  \u2713 " + m)


def fail(m):
    print("  \u2717 " + m)
    PROBLEMS.append(m)


def main() -> int:
    print("== 静态锁：fs::path(窄字符串) 绝迹（必须 path_from_utf8） ==")
    hits = []
    scanned = 0
    for base in SCAN_DIRS:
        for f in base.rglob("*"):
            if f.suffix not in (".cpp", ".h", ".hpp"):
                continue
            scanned += 1
            text = f.read_text(encoding="utf-8", errors="replace")
            for bad in BANNED:
                if bad in text:
                    hits.append("%s（%s）" % (f.relative_to(ROOT), bad))
    (ok if scanned > 50 else fail)("扫描了 %d 个源文件" % scanned)
    if hits:
        for h in hits[:10]:
            fail("窄构造残留：" + h)
    else:
        ok("没有 fs::path(窄字符串) 的残留")
    uses = 0
    for base in SCAN_DIRS:
        for f in base.rglob("*"):
            if f.suffix not in (".cpp", ".h", ".hpp"):
                continue
            uses += f.read_text(encoding="utf-8", errors="replace").count("path_from_utf8(")
    # 使用下界而非精确计数，避免正常增删导致长期失败
    (ok if uses >= 200 else fail)(
        "`path_from_utf8(` 仍在广泛使用（%d 处，下界 200）—— 不是把调用点删了糊弄" % uses)
    if PROBLEMS:
        print("FS-PATH-LOCK: FAIL（%d 处）" % len(PROBLEMS))
        return 1
    print("FS-PATH-LOCK: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
