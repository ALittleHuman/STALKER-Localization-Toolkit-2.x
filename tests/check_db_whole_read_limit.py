# -*- coding: utf-8 -*-
"""DB 兜底整包读必须限制尺寸。

判据使用稀疏文件：逻辑尺寸大、实际占用小。
超限时必须拒绝整包读取，非零退出，并在理由中同时说明文件大小与上限，
且必须在超时内返回。未超限的小文件保持原有行为。
内部读取状态由 DbReadInfo.whole_read_refused 承载，本判据仅断言拒绝可见。

退出码：0=绿 / 1=红 / 2=缺前提。
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
LIMIT = 1024 * 1024            # 判据把上限压到 1 MiB
BIG_BYTES = 64 * 1024 * 1024   # 稀疏文件的逻辑大小
TIMEOUT_S = 60

PROBLEMS: list = []
CASES = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    if cond:
        print("   ✓ %s%s" % (label, ("（%s）" % detail) if detail else ""))
        return True
    PROBLEMS.append("%s%s" % (label, ("（%s）" % detail) if detail else ""))
    print("   ✗ %s%s" % (label, ("（%s）" % detail) if detail else ""))
    return False


def dump(cli: Path, path: Path, limit: int | None) -> tuple:
    env = dict(os.environ)
    if limit is None:
        env.pop("XRKIT_DB_WHOLE_READ_LIMIT", None)
    else:
        env["XRKIT_DB_WHOLE_READ_LIMIT"] = str(limit)
    try:
        proc = subprocess.run([str(cli), "--dump", str(path)],
                              capture_output=True, timeout=TIMEOUT_S, env=env)
    except subprocess.TimeoutExpired:
        return (None, "TIMEOUT", True)
    text = ((proc.stdout or b"") + (proc.stderr or b"")).decode("utf-8", "replace")
    return (proc.returncode, text, False)


def main() -> int:
    cli = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CLI
    print("== DB 兜底整包读必须有尺寸上限 ==")
    if not cli.is_file():
        print("!! 缺构建产物：%s" % cli)
        print("DB-WHOLE-READ skip 缺 CLI")
        return 2

    with tempfile.TemporaryDirectory(prefix="db_whole_") as tmp:
        big = Path(tmp) / "big.db"
        with open(big, "wb") as handle:
            handle.write(b"NOT-A-DB-AT-ALL" * 4)
            handle.seek(BIG_BYTES)          # 稀疏文件：逻辑 64 MiB，实际占用很小
            handle.write(b"\x00")
        size = big.stat().st_size

        # ① 超上限 ⇒ 拒绝
        rc, text, timed_out = dump(cli, big, LIMIT)
        want(not timed_out, "① 超上限时在超时内返回",
             "TIMEOUT(%ds)" % TIMEOUT_S if timed_out else "")
        want(rc is not None and rc != 0, "① 超上限必须**非零退出**（不许看着成功）", "rc=%s" % rc)
        want(str(size) in text, "① 理由里要写出**文件多大**", "期望含 %d" % size)
        want(str(LIMIT) in text, "① 理由里要写出**上限多少**", "期望含 %d" % LIMIT)
        want(("整包读" in text) or ("超过" in text), "① 理由要看得懂（点名整包读/超限）")
        print("     原始行：%s" % (text.strip().splitlines()[0][:150] if text.strip() else "(无输出)"))

        # 未超上限时保持原有行为，小 DB 仍应给出结论
        small = Path(tmp) / "small.db"
        small.write_bytes(b"NOT-A-DB-AT-ALL" * 4)
        rc2, text2, timed_out2 = dump(cli, small, None)
        want(not timed_out2 and rc2 is not None,
             "② 小文件走同一条路仍能返回（改了没把正常路径弄坏）", "rc=%s" % rc2)
        want("超过整包读上限" not in text2,
             "② 小文件**不该**被判超限（上限没有误伤）")
        print("     原始行：%s" % (text2.strip().splitlines()[0][:150] if text2.strip() else "(无输出)"))

        # 覆盖值必须有界，不能通过环境变量关闭闸门。
        # -1 与超过默认值的输入都应保持默认上限，并用大于默认上限的稀疏文件验证拦截。
        huge = Path(tmp) / "huge.db"
        with open(huge, "wb") as handle:
            handle.write(b"NOT-A-DB-AT-ALL")
            handle.seek(600 * 1024 * 1024)      # 稀疏文件，逻辑 600 MiB 超过默认上限
            handle.write(b"\x00")
        huge_size = huge.stat().st_size
        for label, override in (("覆盖值 `-1`（回绕）", "-1"),
                                ("覆盖值远超默认上限", "999999999999")):
            rc3, text3, timed_out3 = dump(cli, huge, override)
            want(not timed_out3, "③ %s 时仍在超时内返回" % label,
                 "TIMEOUT(%ds)" % TIMEOUT_S if timed_out3 else "")
            want(rc3 is not None and rc3 != 0,
                 "③ %s **不许**把闸门关掉（必须仍然拒绝）" % label, "rc=%s" % rc3)
            # 覆盖值被拒后按默认上限判断，理由应点名超限
            want("超过整包读上限" in text3,
                 "③ %s 被拒用默认上限（%d 字节 > 默认）⇒ 理由点名超限" % (label, huge_size),
                 (text3.strip().splitlines()[0][:110] if text3.strip() else "(无输出)"))
        print("     （③ 对照：回绕值或超大值若生效，600 MiB 文件会被整包读入）")

    print("   ⚠ 判据边界：--dump 走 list_db_seek，仅断言拒绝发生且理由可见，"
          "不据此断言 package_entries 内部是否读取。理由的消费点为界面与 Python 宿主。")

    print("-" * 66)
    if PROBLEMS:
        print("DB-WHOLE-READ fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("DB-WHOLE-READ ok %d 项（超限拒绝、理由含尺寸与上限、正常路径不受影响）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
