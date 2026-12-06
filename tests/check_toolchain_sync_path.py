# -*- coding: utf-8 -*-
"""无任务壳时同步执行路径的回归锁。

以假 api 令 task_panel 返回 None，实际调用该路径并断言：
返回 False、heavy 只调用一次、结果回调已执行。
该判据真实执行代码，可发现仅靠 AST 字符串检查遗漏的未定义名称。

退出码 0=通过，1=失败，2=缺前提。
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
PAGE = ROOT / "plugins" / "toolchain_page.py"


class FakeUi:
    """只实现这条路会碰到的方法；`task_panel` 返回 None ＝ **模拟无任务壳**。"""

    def on_ui_thread(self) -> bool:
        return True

    def task_panel(self, parent, with_cancel):
        return None

    def task_on_message(self, panel, handler) -> bool:
        return False

    def task_run(self, panel, title, worker) -> bool:
        return False


class FakeApi:
    def __init__(self) -> None:
        self.ui = FakeUi()


def main() -> int:
    print("== 无任务壳同步执行路径的回归锁 ==")
    if not PAGE.is_file():
        print("!! 缺夹具页：%s" % PAGE)
        print("SYNC-PATH skip 缺夹具页")
        return 2
    spec = importlib.util.spec_from_file_location("toolchain_page_under_test", PAGE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)

    shown: list = []
    calls: list = []
    try:
        rc = module._run_off_ui_thread(
            FakeApi(), None, "回归锁",
            lambda text: shown.append(text),
            lambda message: (calls.append(1), "结果文本")[1])
    except NameError as exc:
        print("   ✗ 那条路抛 NameError：%s" % exc)
        print("SYNC-PATH fail 无任务壳的同步执行路径再次崩溃")
        return 1

    ok = (rc is False and len(calls) == 1 and shown == ["结果文本"])
    print("   %s rc=%s heavy 调用=%d show 收到=%r"
          % ("✓" if ok else "✗", rc, len(calls), shown))
    if not ok:
        print("SYNC-PATH fail 无壳那条路的结果没如实落回调")
        return 1
    print("SYNC-PATH ok 无任务壳那条路不再 NameError，且结果如实落回调")
    return 0


if __name__ == "__main__":
    sys.exit(main())
