# -*- coding: utf-8 -*-
"""P17-134 判据用的探针插件：问引擎要散装条目表，把**截断信号**带回来。

fs_page 的 collect_entries 是产品侧消费点；
本探针在无 GUI 与无插件页时走同一条链验证截断信号：
Python 到 py_host dict，再到 EngineFacade::fs_loose_entries 与 fs::loose_entries。
"""
PLUGIN_API = 1
PLUGIN_INFO = {"name": "截断链路探针（判据用）", "version": "1.0"}


def register(api):
    """加载链要求导出 `register(api)`；本插件是**探针**（判据走 headless），不注册界面。"""
    return None


def headless(api, args):
    got = api.engine.fs_loose_entries(args["root"])
    if got is None:
        return {"available": False}
    return {
        "available": True,
        "count": len(got["entries"]),
        "error": got.get("error", ""),
        # 两个键必须来自 py_host 的 dict，缺失表示信号在门面或 Python 侧丢失
        "has_key": "truncated" in got,
        "truncated": bool(got.get("truncated", False)),
        "reason": got.get("truncated_reason", ""),
    }
