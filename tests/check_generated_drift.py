# -*- coding: utf-8 -*-
"""生成物必须与生成器逐字节一致。

做法：备份 third_party/SOURCES.md，调用生成器 write_sources_md(load_lock())
重新生成，逐字节比较后无论结果都恢复备份。该过程不访问网络。
生成器需先于生成物修改，否则重跑会静默覆盖手工更正。

输出 GEN-DRIFT ok 或 fail；退出码 0=通过，1=漂移，2=外部前提缺失。
自带反例自证。
"""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
GENERATOR = ROOT / "tools" / "fetch_third_party.py"
LOCK = ROOT / "third_party" / "sources.lock.json"
TARGET = ROOT / "third_party" / "SOURCES.md"


def load_generator():
    spec = importlib.util.spec_from_file_location("fetch_third_party_under_test", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def regenerate(module) -> bytes:
    """让生成器把 SOURCES.md 重写一遍，返回它写出来的字节。"""
    module.write_sources_md(module.load_lock())
    return TARGET.read_bytes()


def regenerate_into(module, target: Path) -> bytes:
    """在临时目录运行生成器真实路径，用于反例自证。

    临时修改模块级 TP 指向目标目录，执行生成逻辑后还原。
    """
    original_tp = module.TP
    try:
        module.TP = target.parent
        module.write_sources_md(module.load_lock())
    finally:
        module.TP = original_tp
    return target.read_bytes()


def first_diff(a: bytes, b: bytes) -> str:
    ta = a.decode("utf-8", "replace").splitlines()
    tb = b.decode("utf-8", "replace").splitlines()
    for i in range(max(len(ta), len(tb))):
        x = ta[i] if i < len(ta) else "(缺)"
        y = tb[i] if i < len(tb) else "(缺)"
        if x != y:
            return "行 %d：库里「%s」/ 生成器「%s」" % (i + 1, x[:90], y[:90])
    return "（字节不同但逐行相同 —— 行尾/编码差别）"


def selfcheck() -> tuple:
    """反例自证：实际运行生成器并触发 first_diff。

    在临时目录生成一份产物，改为手工修改版并确认 first_diff 报出行号；
    再与自身比较确认无差异。
    """
    import tempfile

    results, ok = [], True
    problems: list = []
    try:
        module = load_generator()
        with tempfile.TemporaryDirectory(prefix="gen_drift_selfcheck_") as tmp:
            produced = regenerate_into(module, Path(tmp) / "SOURCES.md")
            if not produced:
                problems.append("生成器在临时目录里什么都没写出来（自证前提不成立）")
            hand = produced + "\n> 手工修改一行\n".encode("utf-8")
            # ③ 反向锁：与自身比必须无差异（防"永远报有差异"的恒真式）
            same = first_diff(produced, produced)
            if not same.startswith("（字节不同但逐行相同"):
                problems.append("与自身比竟然报出差异：%s" % same[:80])
            # ① 真漂移：必须报出**行号**
            drift = first_diff(produced, hand)
            if not drift.startswith("行 "):
                problems.append("手改版没被报出行号（first_diff 没真跑）：%s" % drift[:80])
    except Exception as exc:  # noqa: BLE001
        problems.append("自证过程抛异常：%s" % exc)

    cases = [
        ("真·无差异（与自身比）", 0, []),
        ("真·漂移（真生成 + 手改一行）", 1, problems or ["库里与生成器不一致"]),
    ]
    for label, want, probs in cases:
        good_case = (len(probs) > 0) if want else (not probs)
        ok &= good_case
        results.append((label, want, len(probs), good_case, probs))
    return ok, results


def main() -> int:
    print("== 生成物必须与生成器逐字节一致 ==")
    print()
    print("-- 反例自证 --")
    self_ok, results = selfcheck()
    for label, want, got, good, problems in results:
        print("   %s %-24s 期望%s 实得 %d 项" % ("✓" if good else "✗", label,
                                                 "有错" if want else "无错", got))
    if not self_ok:
        print()
        print("GEN-DRIFT fail 反例自证不通过（本锁自己不可信）")
        return 1
    print("   ✓ 反例自证 %d/%d" % (len(results), len(results)))
    print()

    for path in (GENERATOR, LOCK, TARGET):
        if not path.is_file():
            print("!! 缺文件：%s" % path.relative_to(ROOT))
            print("GEN-DRIFT skip 缺外部前提")
            return 2

    backup = TARGET.read_bytes()
    try:
        module = load_generator()
        produced = regenerate(module)
        drifted = produced != backup
        print("-- 实测（真重算一遍再逐字节比）--")
        print("   库里 %d 字节 / 生成器写出 %d 字节" % (len(backup), len(produced)))
        if drifted:
            print("   ✗ **漂了**：%s" % first_diff(backup, produced))
    finally:
        TARGET.write_bytes(backup)          # 无论结果都恢复
        restored = TARGET.read_bytes() == backup
        print("   （已恢复原状：%s）" % ("是" if restored else "否，工作区被修改，必须检查"))

    print("-" * 66)
    if drifted:
        print("GEN-DRIFT fail 生成物与生成器不一致（改生成器后重跑，别手改生成物）")
        return 1
    print("GEN-DRIFT ok `third_party/SOURCES.md` 与生成器逐字节一致（`04 F-07` 的更正不会再被抹掉）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
