#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""黄金语料（golden corpus）清单：收集与校验。

引擎判据要求与参照实现逐字节对齐，因此基准必须可复现。
将真机样本的大小、sha256 与用途记录进 manifest.json，供门禁校验基准未变化。

用法：
    python tests/collect_golden.py            # 校验（默认）
    python tests/collect_golden.py --write    # 首次收集 / 有意更新基准
    python tests/collect_golden.py --list     # 只列清单不校验
"""

from __future__ import annotations

import argparse
import hashlib
import os
import json
import sys
import time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "tests" / "golden" / "manifest.json"

# 真机样本根
NLC = samples.find_alias("mod.nlc_root")
# 样本采用多根解析，并允许 XRKIT_SAMPLES 环境变量整体覆盖
SAMPLE_ROOTS = list(samples.ROOTS)   # 根只在工作区 samples.local.json / XRKIT_SAMPLES


def _find_rel(rel: str) -> Path:
    """在样本根里找 `rel`（先到先用）；找不到就返回第一个根下的路径（让报错点名它）。"""
    for root in SAMPLE_ROOTS:
        cand = root / rel
        if cand.exists():
            return cand
    return SAMPLE_ROOTS[0] / rel


GS = samples.find_alias("mod.golden_root")
SOC = samples.find_alias("sample.soc_source")

# 语料选择原则：覆盖每一类**解析路径**，而不是把硬盘上的包全抄一遍。
CORPUS = [
    {"id": "enc-xrengine", "path": NLC / "bin_x64" / "xrEngine.exe",
     "why": "引擎补丁目标（原版）；与 xrEngine_patched.exe 逐字节对拍是最硬判据"},
    {"id": "enc-xrengine-patched",
     "path": samples.find_alias("tool.ghidra_xrengine_patched"),
     "why": "已确认正确的补丁结果：与它逐字节对拍是最硬判据"},
    {"id": "enc-sq-base", "path": NLC / "gamedata.sq_base",
     "why": "NLC 加密包（ZZZZ 头 + XOR 流密码）：通用解密挂钩 + 解密后按 hsqs 处理"},
    {"id": "enc-sqzy-patch", "path": NLC / "gamedata.sqzy_patch",
     "why": "明文 SquashFS 大包（1065 项那一族）；同名文件合并语义的现场来源"},
    {"id": "enc-sq-meshes", "path": NLC / "gamedata.sq_meshes",
     "why": "明文 SquashFS（4104 项）；列路径 0.07s 那族"},
    {"id": "enc-sq-sounds", "path": NLC / "gamedata.sq_sounds",
     "why": "明文 SquashFS（较小）"},
    {"id": "enc-sq-levels", "path": NLC / "gamedata.sq_levels",
     "why": "明文 SquashFS（3209 项）"},
    {"id": "enc-sq-textures", "path": NLC / "gamedata.sq_textures",
     "why": "明文 SquashFS 最大包（19641 项）：虚拟化与吞吐压测基准"},
    {"id": "enc-sqz-autumn", "path": NLC / "Текстурные дополнения" / "gamedata.sqz_autumn",
     "why": "带西里尔目录名的样本（路径/编码口径）"},
    {"id": "enc-sqz-wasteland", "path": NLC / "Текстурные дополнения" / "gamedata.sqz_wasteland",
     "why": "同上，第二个样本"},
    {"id": "gs-db-base", "path": GS / "gamedata.db_base",
     "why": "DB 六格式（Golden Sphere 家族）：xdb/2947/2945/2215/11xx 的现场来源"},
    {"id": "soc-db0", "path": SOC / "gamedata.db0",
     "why": "SoC 原版 DB 家族，.db0 后缀对应该只判前缀的口径"},
]


def sha256_of(path: Path) -> tuple[str, int]:
    h = hashlib.sha256()
    size = 0
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(8 << 20)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
    return h.hexdigest(), size


def load_manifest() -> dict:
    if MANIFEST.exists():
        return json.loads(MANIFEST.read_text(encoding="utf-8"))
    return {"entries": []}


def main() -> int:
    parser = argparse.ArgumentParser(description="黄金语料收集/校验")
    parser.add_argument("--write", action="store_true", help="收集并写 manifest")
    parser.add_argument("--list", action="store_true", help="只列清单")
    parser.add_argument("--only", default="", help="只处理 id 含该子串的条目（写模式下只更新这几条）")
    args = parser.parse_args()

    selected = [it for it in CORPUS if not args.only or args.only in it["id"]]
    old = {e["id"]: e for e in load_manifest().get("entries", [])}

    if args.list:
        for item in selected:
            mark = "存在" if item["path"].exists() else "缺失"
            print("%-24s %-4s %s" % (item["id"], mark, item["path"]))
        return 0

    if args.write:
        # 只更新选中的条目，其余原样保留 —— 否则补一条就要把十几 GB 重算一遍
        entries = [] if args.only == "" and not old else [e for e in old.values()
                                                          if e["id"] not in {i["id"] for i in selected}]
        for item in selected:
            path = item["path"]
            if not path.exists():
                print("  --  %-22s 缺失，跳过写入" % item["id"])
                continue
            t0 = time.time()
            digest, size = sha256_of(path)
            entries.append({
                "id": item["id"],
                "path": str(path),
                "why": item["why"],
                "size_bytes": size,
                "sha256": digest,
                "mtime": int(path.stat().st_mtime),
            })
            print("  ok  %-22s %12d B  %s  (%.1fs)" % (item["id"], size, digest[:16], time.time() - t0))
        entries.sort(key=lambda e: e["id"])
        MANIFEST.parent.mkdir(parents=True, exist_ok=True)
        MANIFEST.write_text(
            json.dumps({"note": "黄金语料基准；由 tests/collect_golden.py --write 生成",
                        "entries": entries}, indent=2, ensure_ascii=False) + "\n",
            encoding="utf-8")
        print("已写 %s（%d 条）" % (MANIFEST.relative_to(ROOT), len(entries)))
        return 0

    # 校验模式
    if not MANIFEST.exists():
        print("CORPUS: FAIL 缺少清单 %s（先跑 --write）" % MANIFEST.relative_to(ROOT))
        return 1

    # 先断言 manifest 非空、条目 id 属于 CORPUS，再进行逐条比对，避免空表产生假绿
    entries = load_manifest().get("entries", [])
    if not entries:
        print("CORPUS: FAIL manifest 是空表（%s）—— 空集合上的「0 差异」不是「完全一致」，"
              "先跑 --write 收集样本" % MANIFEST.relative_to(ROOT))
        return 1
    corpus_ids = {it["id"] for it in CORPUS}
    unknown = sorted({e.get("id", "<无 id>") for e in entries} - corpus_ids)
    if unknown:
        print("CORPUS: FAIL manifest 里有 %d 条不在 CORPUS 清单里的条目：%s —— "
              "基准表与语料定义已经不同源" % (len(unknown), "、".join(unknown)))
        return 1

    # 样本位置以 CORPUS 为准，manifest 只保存哈希基线；
    # CORPUS 无该 id 时才退回 manifest 路径。
    corpus_path = {it["id"]: it["path"] for it in CORPUS}
    missing = changed = ok = 0
    for entry in entries:
        path = Path(corpus_path.get(entry["id"], entry["path"]))
        if not path.exists():
            print("  --  %-22s 样本缺失：%s" % (entry["id"], path))
            missing += 1
            continue
        digest, size = sha256_of(path)
        if size != entry["size_bytes"] or digest != entry["sha256"]:
            print("  !!  %-22s 与基准不符（大小 %d→%d，sha %s→%s）"
                  % (entry["id"], entry["size_bytes"], size,
                     entry["sha256"][:12], digest[:12]))
            changed += 1
            continue
        print("  ok  %-22s %s" % (entry["id"], digest[:16]))
        ok += 1

    print("CORPUS: ok=%d missing=%d changed=%d" % (ok, missing, changed))
    if changed:
        print("CORPUS: FAIL（基准变了 —— 要么恢复样本，要么确认后 --write 重记）")
        return 1
    if missing:
        print("CORPUS: PARTIAL（样本缺失按外部前提处理，由门禁按档位判定）")
        return 2
    # 此处 ok 与条目数一致表示确实逐条比对过（前置断言已排除空表）
    if ok != len(entries):
        print("CORPUS: FAIL 计数不自洽（ok=%d，manifest=%d 条）" % (ok, len(entries)))
        return 1
    print("CORPUS: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
