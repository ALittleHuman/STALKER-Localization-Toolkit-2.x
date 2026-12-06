# -*- coding: utf-8 -*-
"""XML 目录对比：mod 覆盖树对齐与仅一侧文件的真实计数。

--align-mod-dirs 将两侧剥离到已知根后按 key 配对，每个 mod 各出一行；
仅一侧的行仍标记 only_one_side，但需读出存在一侧的行数与 ID 数。
判据使用现造语料，覆盖不对齐、对齐与真实计数三种情况。

退出码 0=通过，1=失败，2=缺 CLI。
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

problems: list[str] = []

TEMPLATE = (
    '<?xml version="1.0" encoding="utf-8" ?>\n<string_table>\n{body}</string_table>\n'
)


def xml(ids: list[str]) -> str:
    body = "".join('  <string id="%s"><text>v</text></string>\n' % i for i in ids)
    return TEMPLATE.format(body=body)


def check(ok: bool, label: str, detail: str = "") -> None:
    print(("  ✓ " if ok else "  ✗ ") + label)
    if not ok:
        if detail:
            print("      " + detail)
        problems.append(label)


def run(args: list[str]) -> tuple[int, str]:
    proc = subprocess.run([str(CLI)] + args, cwd=str(ROOT), stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, timeout=300)
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


def rows_of(out: str) -> list[dict]:
    rows = []
    for line in out.splitlines():
        if not line.startswith("XMLDIRS row "):
            continue
        row = {}
        for token in line.split("XMLDIRS row ", 1)[1].split(" "):
            if "=" in token:
                key, value = token.split("=", 1)
                row[key] = value
        rows.append(row)
    return rows


def main() -> int:
    print("== XML 目录对比：mod 覆盖树对齐 + 仅一侧行的真实计数 ==")
    if not CLI.is_file():
        print("XML-MOD-ALIGN skip 缺 build/msvc-release 的 xrkit_cli.exe")
        return 2
    tmp = Path(tempfile.mkdtemp(prefix="xmlalign_", dir=str(ROOT / "build")))
    try:
        a = tmp / "A" / "configs" / "text" / "rus"
        b1 = tmp / "B" / "mod1" / "configs" / "text" / "rus"
        b2 = tmp / "B" / "mod2" / "configs" / "text" / "rus"
        for d in (a, b1, b2):
            d.mkdir(parents=True, exist_ok=True)
        (a / "a.xml").write_text(xml(["i1", "i2", "i3"]), encoding="utf-8")
        (b1 / "a.xml").write_text(xml(["i1", "i2", "i3"]), encoding="utf-8")
        (b2 / "a.xml").write_text(xml(["i1", "i2", "i3", "i4"]), encoding="utf-8")
        (b1 / "only.xml").write_text(xml(["x1"]), encoding="utf-8")

        rc, out = run(["--xml-compare-dirs", str(tmp / "A"), str(tmp / "B")])
        plain = rows_of(out)
        check(rc == 0 and len(plain) == 4,
              "① 不对齐：4 行（A/a.xml、B/mod1/a.xml、B/mod2/a.xml、B/mod1/only.xml 各算一个）",
              "rc=%d 行数=%d" % (rc, len(plain)))
        check(all(r.get("kind") in ("only_a", "only_b") for r in plain),
              "① 不对齐时全部判为仅一侧",
              "；".join(r.get("kind", "?") for r in plain))

        rc2, out2 = run(["--xml-compare-dirs", str(tmp / "A"), str(tmp / "B"), "--align-mod-dirs"])
        align = rows_of(out2)
        by_rel = {r.get("rel", ""): r for r in align}
        check(rc2 == 0 and len(align) == 3, "② 对齐：3 行（mod1/a、mod2/a、mod1/only）",
              "rc=%d 行数=%d rel=%s" % (rc2, len(align), sorted(by_rel)))
        m1 = by_rel.get("mod1/configs/text/rus/a.xml")
        m2 = by_rel.get("mod2/configs/text/rus/a.xml")
        only = by_rel.get("mod1/configs/text/rus/only.xml")
        check(m1 is not None and m1.get("kind") == "same",
              "② mod1/a.xml 与 A 的 a.xml 配成一对且内容一致",
              str(m1))
        check(m2 is not None and m2.get("kind") == "diff",
              "② `mod2/a.xml` 配成一对且**不一致**（id 多一个）", str(m2))
        check(not any(r.get("kind") == "only_a" for r in align),
              "② A 的 a.xml 不再被判「仅一侧」", "；".join(f"{r.get('rel')}={r.get('kind')}" for r in align))
        check(only is not None and only.get("kind") == "only_b",
              "② 只在 B 的文件仍是「仅一侧」", str(only))
        # 仅一侧的行必须报告真实 ID 计数
        check(only is not None and int(only.get("ids_b", "0")) == 1,
              "③ 仅 B 的行应报告 ids_b=1", str(only))

        # 注释中包含 -- 的 XML 不得被整份判为 untrusted
        da = tmp / "D" / "configs" / "text" / "rus"
        db = tmp / "E" / "configs" / "text" / "rus"
        da.mkdir(parents=True)
        db.mkdir(parents=True)
        dash = ('<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
                '<!-- ---------------------------- -->\n'
                '  <string id="d1"><text>v1</text></string>\n'
                '  <string id="d2"><text>v2</text></string>\n'
                '</string_table>\n')
        (da / "dash.xml").write_text(dash, encoding="utf-8")
        (db / "dash.xml").write_text(dash, encoding="utf-8")
        rc3, out3 = run(["--xml-compare-dirs", str(tmp / "D"), str(tmp / "E")])
        dash_rows = [r for r in rows_of(out3) if r.get("rel", "").endswith("dash.xml")]
        drow = dash_rows[0] if dash_rows else None
        check(rc3 == 0 and drow is not None and drow.get("kind") == "same",
              "④ 注释含 -- 的 XML 照常比较（不是 untrusted/整份丢弃）", str(drow))
        check(drow is not None and drow.get("untrusted") == "0" and
              int(drow.get("ids_a", "0")) == 2 and int(drow.get("ids_b", "0")) == 2,
              "④ 注释含 --：untrusted=0、ids_a=ids_b=2", str(drow))

        # 结构校验并入行数与 ID 统计：行数一致但缺失声明或根标签时
        # 必须结构异常且不一致
        fa = tmp / "F" / "configs" / "text" / "rus"
        fb = tmp / "G" / "configs" / "text" / "rus"
        fa.mkdir(parents=True)
        fb.mkdir(parents=True)
        full = ('<?xml version="1.0" encoding="utf-8"?>\n<string_table>\n'
                '  <string id="s1"><text>one</text></string>\n'
                '  <string id="s2"><text>two</text></string>\n'
                '</string_table>\n')
        broken = ('  <string id="s1"><text>one</text></string>\n'
                  '  <string id="s2"><text>two</text></string>\n')
        (fa / "root.xml").write_text(full, encoding="utf-8")
        (fb / "root.xml").write_text(broken, encoding="utf-8")
        rc4, out4 = run(["--xml-compare-dirs", str(tmp / "F"), str(tmp / "G"),
                         "--mode", "stats"])
        srows = [r for r in rows_of(out4) if r.get("rel", "").endswith("root.xml")]
        srow = srows[0] if srows else None
        check(rc4 == 0 and srow is not None and srow.get("kind") == "diff" and
              srow.get("structure") == "1" and srow.get("consistent") == "0",
              "⑤ 删声明/根：行数/ID 模式直接报 structure=1、consistent=0", str(srow))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if problems:
        print("XML-MOD-ALIGN fail %d 项不成立：" % len(problems))
        for item in problems:
            print("  · " + item)
        return 1
    print("XML-MOD-ALIGN ok mod 覆盖树能按根对齐配对（每个 mod 一行）＋ 仅一侧行给出真实 ID 数")
    return 0


if __name__ == "__main__":
    sys.exit(main())
