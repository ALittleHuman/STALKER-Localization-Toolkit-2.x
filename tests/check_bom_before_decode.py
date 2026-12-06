# -*- coding: utf-8 -*-
"""编码识别必须先检查 BOM，再决定解码。

端到端验证 --sniff 对 UTF-16LE、UTF-16BE、UTF-32LE、UTF-8 BOM
与无 BOM 的 cp1251 输入，核对结论行与产物。
宽 BOM 需先长后短匹配，无 BOM 时仍走原判定链。

退出码 0=通过，1=失败，2=缺 CLI。
"""

from __future__ import annotations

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

# 语料：西里尔（STALKER 的正主）+ 拉丁 + 标点 —— 用 cp1251 出乱码时一眼能看出
SAMPLE = "Привет, Сталкер! 0123"
EXPECT_UTF8 = SAMPLE.encode("utf-8")

CASES = (
    ("① UTF-16LE+BOM", b"\xff\xfe" + SAMPLE.encode("utf-16-le"), "utf-16"),
    ("② UTF-16BE+BOM", b"\xfe\xff" + SAMPLE.encode("utf-16-be"), "utf-16"),
    ("③ UTF-32LE+BOM", b"\xff\xfe\x00\x00" + SAMPLE.encode("utf-32-le"), "utf-32"),
    ("④ UTF-8+BOM", b"\xef\xbb\xbf" + SAMPLE.encode("utf-8"), "utf-8"),
    ("⑤ 无BOM cp1251", SAMPLE.encode("cp1251"), "windows-1251"),
)

PROBLEMS: list = []
COUNT = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global COUNT
    COUNT += 1
    if cond:
        print("   ✓ %s%s" % (label, ("（%s）" % detail) if detail else ""))
        return True
    PROBLEMS.append("%s%s" % (label, ("（%s）" % detail) if detail else ""))
    print("   ✗ %s%s" % (label, ("（%s）" % detail) if detail else ""))
    return False


def main() -> int:
    cli = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CLI
    print("== 编码识别必须先检查 BOM，再决定解码 ==")
    if not cli.is_file():
        print("!! 缺构建产物：%s" % cli)
        print("BOM-FIRST skip 缺 CLI")
        return 2

    with tempfile.TemporaryDirectory(prefix="bom_first_") as tmp:
        for label, data, expect_enc in CASES:
            src = Path(tmp) / "in.txt"
            dst = Path(tmp) / "out.txt"
            src.write_bytes(data)
            if dst.exists():
                dst.unlink()
            proc = subprocess.run([str(cli), "--sniff", str(src), str(dst)],
                                  capture_output=True, timeout=180)
            text = ((proc.stdout or b"") + (proc.stderr or b"")).decode("utf-8", "replace")
            head = next((l for l in text.splitlines() if l.startswith("SNIFF ")), "(无 SNIFF 行)")

            want(proc.returncode == 0, "%s 退出码 0" % label, head[:100])
            want(("enc=%s " % expect_enc) in head or head.endswith("enc=%s" % expect_enc),
                 "%s 结论编码 = %s" % (label, expect_enc), head[:100])
            want(("used=%s " % expect_enc) in head,
                 "%s **实际使用**的编码也是 %s（结论≠实使用就是要抓的病）" % (label, expect_enc))

            got = dst.read_bytes() if dst.exists() else b""
            want(got == EXPECT_UTF8,
                 "%s 产物 == 正确 UTF-8 文本（不是乱码）" % label,
                 ("产物 %r" % got[:24]) if got != EXPECT_UTF8 else "%d 字节" % len(got))
            if expect_enc == "utf-8":
                want(not got.startswith(b"\xef\xbb\xbf"),
                     "④ 产物**不带** BOM（口径：输出侧一律不带）")

    # ③ 验证先长后短：FF FE 00 00 必须识别为 UTF-32LE，而非 UTF-16LE 加 NUL

    print("-" * 66)
    if PROBLEMS:
        print("BOM-FIRST fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("  · " + item)
        return 1
    print("BOM-FIRST ok %d 项（五种字节端到端：宽 BOM 优先、UTF-32 不误判为 UTF-16、"
          "UTF-8 BOM 剥离且产物无 BOM、无 BOM 仍走原判定链）" % COUNT)
    return 0


if __name__ == "__main__":
    sys.exit(main())
