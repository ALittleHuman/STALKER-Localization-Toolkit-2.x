# -*- coding: utf-8 -*-
"""--extract-pack 为 CLI 与 GUI 共用的提取编排。

覆盖：
  · 根 `scripts/` + `configs/scripts/` + `configs/gameplay/` 三个分支一次跑完；
  · 文本表合并、无文本文件不复制；
  · 语言包复制可选；
  · 空成果（目录名合法但无可提取文本）⇒ 非 0，不许 `ok files=0`。

退出码：0=全绿 / 1=断言不成立 / 2=缺 CLI。
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLI = Path(os.environ.get("XRKIT_CLI", str(ROOT / "build" / "msvc-release" / "tools" /
                                         "cli" / "xrkit_cli.exe")))
PROBLEMS: list[str] = []
CASES = 0


def want(cond: bool, label: str, detail: str = "") -> bool:
    global CASES
    CASES += 1
    if cond:
        print("   \u2713 " + label)
        return True
    print("   \u2717 " + label + (("（%s）" % detail) if detail else ""))
    PROBLEMS.append(label + (("（%s）" % detail) if detail else ""))
    return False


def run(argv: list[str]) -> tuple[int, str]:
    proc = subprocess.run([str(CLI)] + argv, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT)
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


def main() -> int:
    print("== --extract-pack：CLI/GUI 共用的提取编排 ==")
    if not CLI.is_file():
        print("!! 缺 CLI：%s" % CLI)
        print("EXTRACT-PACK: SKIP (cli-missing)")
        return 2
    work = Path(tempfile.mkdtemp(prefix="xrkit_extract_pack_"))
    try:
        src = work / "src"
        cfg = src / "gamedata" / "configs"
        (cfg / "text" / "rus").mkdir(parents=True)
        (cfg / "gameplay").mkdir(parents=True)
        (cfg / "scripts").mkdir(parents=True)
        (src / "gamedata" / "scripts").mkdir(parents=True)
        (cfg / "localization.ltx").write_text("[string_table]\nlanguage = rus\n",
                                               encoding="utf-8")
        (cfg / "text" / "rus" / "a.xml").write_text(
            "<?xml version='1.0' encoding='utf-8'?><string_table>"
            "<string id=\"a\"><text>源文本</text></string></string_table>",
            encoding="utf-8")
        (cfg / "gameplay" / "g.xml").write_text(
            "<?xml version='1.0' encoding='utf-8'?><string_table>"
            "<string id=\"g\"><text>玩法文本</text></string></string_table>",
            encoding="utf-8")
        (src / "gamedata" / "scripts" / "x.script").write_text(
            'local t = "脚本文本"\n', encoding="utf-8")
        (cfg / "scripts" / "no_text.ltx").write_text(
            "[logic]\nactive = ph_idle@open\n", encoding="utf-8")

        out = work / "out"
        rc, text = run(["--extract-pack", str(src), str(out)])
        want(rc == 0, "extract-pack 退出码 0", "rc=%d\n%s" % (rc, text[-500:]))
        okline = [ln for ln in text.splitlines() if ln.startswith("EXTRACTPACK ok ")]
        want(bool(okline), "有 EXTRACTPACK ok 收尾行", text[-300:])
        line = okline[0] if okline else ""
        want("files=2" in line and "strings=2" in line,
             "根 scripts + gameplay 各 1 个改写；configs/scripts 无文本跳过", line)
        want("notext=1" in line, "无文本 .ltx 计入 notext", line)
        want((out / "gamedata" / "scripts" / "x.script").is_file(),
             "根 scripts 产物落到 gamedata/scripts")
        want((out / "gamedata" / "configs" / "gameplay" / "g.xml").is_file(),
             "gameplay 产物落到 gamedata/configs/gameplay")
        want(not (out / "gamedata" / "configs" / "scripts" / "no_text.ltx").exists(),
             "无文本 configs/scripts 文件不复制")
        texts = out / "gamedata" / "configs" / "text" / "rus"
        want((texts / "gs_scripts_texts.xml").is_file(),
             "根 scripts 文本表在 rus 目录")
        want((texts / "gs_gameplay_texts.xml").is_file(),
             "gameplay 文本表在 rus 目录")

        # 只抽硬编码文本：不复制语言包、不写改写产物
        out2 = work / "out2"
        rc2, text2 = run(["--extract-pack", str(src), str(out2),
                          "--no-language-pack", "--no-rewritten"])
        want(rc2 == 0, "只抽硬编码：退出码 0", text2[-300:])
        want(not (out2 / "gamedata" / "configs" / "text" / "rus" / "a.xml").exists(),
             "只抽硬编码：不复制源语言包 XML")
        want(not (out2 / "gamedata" / "scripts" / "x.script").exists(),
             "只抽硬编码：不写改写脚本")
        want((out2 / "gamedata" / "configs" / "text" / "rus" /
              "gs_scripts_texts.xml").is_file(),
             "只抽硬编码：文本表仍生成")

        # 目录名合法但无文本 ⇒ 非 0
        empty = work / "empty" / "configs" / "scripts"
        empty.mkdir(parents=True)
        (empty.parent / "text" / "rus").mkdir(parents=True)
        (empty.parent / "text" / "rus" / "empty.xml").write_text(
            "<?xml version='1.0' encoding='utf-8'?><string_table></string_table>",
            encoding="utf-8")
        (empty / "only.ltx").write_text("[logic]\n", encoding="utf-8")
        rc3, text3 = run(["--extract-pack", str(work / "empty"), str(work / "out3")])
        want(rc3 != 0 and "未找到可提取的源文件/文本" in text3,
             "空成果返回非 0 并说明原因", text3[-300:])

        # addons 根：由嵌套目录结构发现，不要求顶层 gamedata/configs。
        addons = work / "addons"
        mod_a = addons / "mod-a" / "gamedata"
        (mod_a / "scripts").mkdir(parents=True)
        (mod_a / "configs" / "text" / "rus").mkdir(parents=True)
        (mod_a / "scripts" / "a.script").write_text(
            'local t = "addon hardcode"\n', encoding="utf-8")
        (mod_a / "configs" / "scripts").mkdir(parents=True)
        (mod_a / "configs" / "scripts" / "extra.ltx").write_text(
            'title = "附加配置文本"\n', encoding="utf-8")
        (mod_a / "configs" / "ui").mkdir(parents=True)
        (mod_a / "configs" / "ui" / "hud.xml").write_text(
            '<window><text>addon ui text</text></window>', encoding="utf-8")
        (mod_a / "configs" / "text" / "rus" / "a.xml").write_text(
            '<string_table><string id="a"><text>附加语言包</text></string></string_table>',
            encoding="utf-8")
        mod_b = addons / "mod-b" / "nested" / "gamedata" / "configs" / "text" / "rus"
        mod_b.mkdir(parents=True)
        (mod_b / "b.xml").write_text(
            '<string_table><string id="b"><text>嵌套文本</text></string></string_table>',
            encoding="utf-8")
        backup = addons / "!BACKUP" / "gamedata" / "configs" / "text" / "rus"
        backup.mkdir(parents=True)
        (backup / "backup.xml").write_text(
            '<string_table><string id="old"><text>备份文本</text></string></string_table>',
            encoding="utf-8")

        out4 = work / "out4"
        rc4, text4 = run(["--extract-pack", str(addons), str(out4)])
        want(rc4 == 0, "addons 根：退出码 0", text4[-500:])
        want((out4 / "mod-a" / "gamedata" / "scripts" / "a.script").is_file(),
             "addons 根：嵌套 scripts 产物保留相对路径")
        want((out4 / "mod-a" / "gamedata" / "configs" / "text" / "rus" /
              "gs_scripts_texts.xml").is_file(),
             "addons 根：硬编码文本表落在对应语言目录")
        merged = (out4 / "mod-a" / "gamedata" / "configs" / "text" / "rus" /
                  "gs_scripts_texts.xml").read_text(encoding="utf-8")
        want("addon hardcode" in merged and "附加配置文本" in merged,
             "addons 根：同一 mod 的根 scripts 与 configs/scripts 合并")
        want((out4 / "mod-a" / "gamedata" / "configs" / "ui" / "hud.xml").is_file() and
             "addon ui text" in (out4 / "mod-a" / "gamedata" / "configs" / "text" / "rus" /
                                  "gs_gameplay_texts.xml").read_text(encoding="utf-8"),
             "addons 根：ui 子树提取并保留路径")
        want((out4 / "mod-b" / "nested" / "gamedata" / "configs" / "text" / "rus" /
              "b.xml").is_file(),
             "addons 根：嵌套语言包逐路径复制")
        want(not (out4 / "!BACKUP").exists(),
             "addons 根：JSGME 备份目录不作为语言包复制")

        out5 = work / "out5"
        rc5, text5 = run(["--extract-pack", str(addons), str(out5), "--no-rewritten"])
        want(rc5 == 0, "addons 根：--no-rewritten 退出码 0", text5[-500:])
        want(not (out5 / "mod-a" / "gamedata" / "scripts" / "a.script").exists(),
             "addons 根：--no-rewritten 不写改写脚本")
        want((out5 / "mod-a" / "gamedata" / "configs" / "text" / "rus" /
              "gs_scripts_texts.xml").is_file(),
             "addons 根：--no-rewritten 仍写文本表")

        # XML 按内容区分文本表、配置和脚本/占位符；只提取硬编码正文。
        xml_case = work / "xml_case"
        gp = xml_case / "gamedata" / "configs" / "gameplay"
        gp.mkdir(parents=True)
        ui = xml_case / "gamedata" / "configs" / "ui"
        ui.mkdir(parents=True)
        text_dir = xml_case / "gamedata" / "configs" / "text" / "rus"
        text_dir.mkdir(parents=True)
        original_text = (
            '<string_table><string id="keep"><text>原文保持</text></string></string_table>'
        ).encode("utf-8")
        (text_dir / "keep.xml").write_bytes(original_text)
        (gp / "table.xml").write_text(
            '<string_table>'
            '<string id="a"><text>Привет мир</text></string>'
            '<string id="b"><text>%s</text></string>'
            '<string id="c"><text>a = b</text></string>'
            '<string id="d"><text>OK</text></string>'
            '</string_table>', encoding="utf-8")
        (gp / "config.xml").write_text(
            '<config>'
            '<name>bar_barmen_name</name>'
            '<text>%s</text>'
            '<text>game.translate_string("x")</text>'
            '<text>Doctor.</text>'
            '<text>Привет мир</text>'
            '</config>', encoding="utf-8")
        (gp / "wrapper.xml").write_text(
            '<xml><text>Hardcoded in wrapper</text><name>some_name_id</name></xml>',
            encoding="utf-8")
        (ui / "hud.xml").write_text(
            '<window><text>UI hardcoded</text><name>st_ui_id</name>'
            '<hint>%s</hint></window>', encoding="utf-8")
        out6 = work / "out6"
        rc6, text6 = run(["--extract-pack", str(xml_case), str(out6), "--no-language-pack"])
        want(rc6 == 0, "XML 筛选：退出码 0", text6[-500:])
        xml_out = out6 / "gamedata" / "configs" / "text" / "rus" / "gs_gameplay_texts.xml"
        body = xml_out.read_text(encoding="utf-8") if xml_out.is_file() else ""
        want("Привет мир" in body and "Doctor." in body and "Hardcoded in wrapper" in body,
             "XML 筛选：硬编码正文保留（含非 string_table 与 xml 根）")
        want("a = b" in body, "XML 筛选：string_table 的正文按文本表保留")
        want("<text>OK</text>" in body, "XML 筛选：文本表 ASCII 短词保留")
        want("UI hardcoded" in body, "ui：硬编码正文提取")
        want("bar_barmen_name" not in body and "some_name_id" not in body,
             "XML 筛选：文本引用 ID 不提取")
        want("st_ui_id" not in body, "ui：文本引用 ID 不提取")
        want("%s" not in body and "translate_string" not in body,
             "XML 筛选：占位符与脚本表达式不提取")

        out8 = work / "out8"
        rc8, text8 = run(["--extract-pack", str(xml_case), str(out8)])
        want(rc8 == 0, "text 原样复制：退出码 0", text8[-300:])
        copied_text = out8 / "gamedata" / "configs" / "text" / "rus" / "keep.xml"
        want(copied_text.is_file() and copied_text.read_bytes() == original_text,
             "text：内容直接复制，不做改写")

        eng_addons = work / "addons_eng"
        eng_gp = eng_addons / "mod-e" / "gamedata"
        (eng_gp / "scripts").mkdir(parents=True)
        (eng_gp / "configs" / "text" / "eng").mkdir(parents=True)
        (eng_gp / "scripts" / "e.script").write_text(
            'local t = "english hardcode"\n', encoding="utf-8")
        out7 = work / "out7"
        rc7, text7 = run(["--extract-pack", str(eng_addons), str(out7),
                          "--no-language-pack"])
        want(rc7 == 0, "addons 根：英文包退出码 0", text7[-300:])
        want((out7 / "mod-e" / "gamedata" / "configs" / "text" / "eng" /
              "gs_scripts_texts.xml").is_file(),
             "addons 根：未指定语言时按源语言目录推断")
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("")
    if PROBLEMS:
        print("EXTRACT-PACK fail %d 项不成立：" % len(PROBLEMS))
        for item in PROBLEMS:
            print("   · " + item)
        return 1
    print("EXTRACT-PACK ok %d 项（三源编排、无文本跳过、语言包可选、空成果非 0）" % CASES)
    return 0


if __name__ == "__main__":
    sys.exit(main())
