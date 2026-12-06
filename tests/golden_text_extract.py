#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""文本提取层黄金语料：整棵产物树逐字节对拍。

比较双方产出的改写源文件树与汇总文本 XML，按相对路径逐个比 sha256。
逐字节比较可发现编码写回、换行转换、XML 规范化与切行造成的差异。

    python tests/golden_text_extract.py --write    # 从参照实现生成基线
    python tests/golden_text_extract.py            # 运行 --extract-text 对拍
    python tests/golden_text_extract.py --id synth # 只跑指定夹具
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
CLI = ROOT / "build" / "msvc-release" / "tools" / "cli" / "xrkit_cli.exe"
BASELINE = HERE / "golden" / "text_extract.json"
WORK = ROOT / "build" / "golden_text_extract"
# 参照路径通过样本别名解析，不在源码中写死
sys.path.insert(0, str(Path(__file__).resolve().parent))
import samples  # noqa: E402

TOOLKIT_1X = samples.find_alias("toolkit.1x")

# 真语料：gameplay 全取；scripts 取 `gamedata\scripts`（468 个 .script，实测 446 个能提到文本）
# 不使用 gamedata\config\scripts：其中绝大多数是纯 logic 的 .ltx，无法提取文本
REAL_GAMEPLAY = samples.find_alias("text.real_gameplay")
REAL_SCRIPTS = samples.find_alias("text.real_scripts")
SCRIPT_SAMPLE = 60

FIXED_TS = 1700000000
PREFIX = "gstest"
ID_PREFIX = "sgtat_%s_{abbr}_%d" % (PREFIX, FIXED_TS)

RUS = "Привет, сталкер!"


# ── 合成夹具 ──────────────────────────────────────────────────────────
def synth_gameplay(root: Path) -> None:
    root.mkdir(parents=True, exist_ok=True)
    (root / "a.xml").write_bytes(
        ('<?xml version="1.0" encoding="windows-1251"?>\n'
         "<config>\n"
         "  <text>Привет, сталкер!</text>\n"
         "  <bio>Описание персонажа</bio>\n"
         "  <title>Название</title>\n"
         "  <name>Имя</name>\n"
         "</config>\n").encode("cp1251"))
    # 属性分支：hint / name；len>2 才收（"ok" 两项长度不足 ⇒ 必须被丢掉）
    (root / "b.xml").write_text(
        '<string_table>\n'
        '  <string id="s1"><text hint="Подсказка" name=\'Имя два\'/></string>\n'
        '  <string id="s2"><text hint="ok" name="ab"/></string>\n'
        "</string_table>\n", encoding="cp1251")
    # 多根 + 实体 + 注释 + 非法实体
    (root / "c.xml").write_text(
        "<a><text>Текст &amp; ещё</text></a>\n"
        "<b><text>Плохой & amp; и &foo; тут</text></b>\n"
        "<!-- комментарий --><c><text>После комментария</text></c>\n", encoding="cp1251")
    # 全是 ID 形态：仍要产出（正文规范化后原样写回），但一条都不提
    (root / "d.xml").write_text(
        '<config><text>some_string_id</text><text>другой</text></config>\n', encoding="cp1251")
    # UTF-8 BOM + 中文
    (root / "e.xml").write_bytes(
        b"\xef\xbb\xbf" + '<config><text>你好，潜行者</text></config>\n'.encode("utf-8"))
    sub = root / "sub"
    sub.mkdir(exist_ok=True)
    (sub / "f.xml").write_text("<config><text>Вложенный файл</text></config>\n", encoding="cp1251")
    # 超长正文（>1000 字符）→ 走切行分支
    (root / "g.xml").write_text("<config><text>%s</text></config>\n" % ("Длинный текст. " * 200),
                                encoding="cp1251")
    # 正文长度为 1000 整数倍的夹具：整倍时不得产生空尾块。
    # 字符串含标点与西里尔字母以避开 ID 判定，末尾不是空格以免规范化后长度变化。
    exact1000 = ("Текст для проверки. " * 50)[:-1] + "."
    exact2000 = ("Текст для проверки. " * 100)[:-1] + "."
    assert len(exact1000) == 1000 and len(exact2000) == 2000
    (root / "k_exact1000.xml").write_text("<config><text>%s</text></config>\n" % exact1000,
                                          encoding="cp1251")
    # 再来一个恰 2000 码位的（跨两个整块，确认只有**末尾**那一段不许是空串）
    (root / "l_exact2000.xml").write_text("<config><text>%s</text></config>\n" % exact2000,
                                          encoding="cp1251")
    # 大小写折叠次序夹具：ASCII 折与 Unicode 折会得到不同顺序。
    # 参照实现使用 str.lower()，因此 а 排在 Б 之前，该次序写入基线。
    (root / "Б.xml").write_text("<config><text>Заглавная Бэ</text></config>\n", encoding="cp1251")
    (root / "а.xml").write_text("<config><text>Строчная а</text></config>\n", encoding="cp1251")
    # 需要转义的字符
    (root / "h.xml").write_text(
        '<config><text>Кавычки "двойные" и \'одинарные\' &amp; амперсанд</text></config>\n',
        encoding="cp1251")
    # 排除项：translated_ / text/ / 本工具自己的产物
    (root / "translated_x").mkdir(exist_ok=True)
    (root / "translated_x" / "i.xml").write_text("<config><text>Не должно попасть</text></config>\n",
                                                 encoding="cp1251")
    (root / "text").mkdir(exist_ok=True)
    (root / "text" / "j.xml").write_text("<config><text>Тоже не должно</text></config>\n",
                                         encoding="cp1251")
    (root / ("%s_gameplay_texts.xml" % PREFIX)).write_text(
        '<string_table><string id="x"><text>Свой продукт</text></string></string_table>\n',
        encoding="cp1251")


def synth_scripts(root: Path) -> None:
    root.mkdir(parents=True, exist_ok=True)
    (root / "a.script").write_text(
        'local s = "Привет, сталкер!"\n'
        "local t = 'Одинарные кавычки'\n"
        'local u = "С экранированием \\"внутри\\" текста"\n',
        encoding="cp1251")
    (root / "b.script").write_text(
        'local msg = "message строка"\n'
        'local txt = "text строка"\n'
        'local tex = "texture не текст"\n'
        'local nws = "news строка"\n'
        'local ex = "exec команда"\n'
        'local sc = "script файл"\n'
        'local st = "set свойство"\n'
        'local rn = "return значение"\n'
        "-- local cmt = \"комментарий не считается\"\n"
        'local eq = "a = b"\n'
        'local at = "user@host"\n'
        'local tm = "12:30"\n'
        'local ld = "load ~~~~"\n'
        'local idn = "some_identifier"\n',
        encoding="cp1251")
    (root / "c.script").write_text('local s = "Строка_с_подчёркиванием"\n', encoding="cp1251")
    # .ltx：三种键 + 引号/裸值 + {=...} 标记 + 逗号拆条 + 无法安全定位的那一条
    (root / "d.ltx").write_text(
        "[wpn_akm]\n"
        'inv_name = "АКМ"\n'
        "inv_name_short = 'АКМС'\n"
        "description = Нож\n"
        'title = "Название", "Второе"\n'
        "descr = {=показ}Часть1, Часть2\n"
        "; descr = Не должно попасть\n"
        "inv_name_empty =\n"
        "не_то = Без равно в ключе\n",
        encoding="cp1251")
    (root / "e.ltx").write_text('inv_name = \'Сломанная"\n', encoding="cp1251")


def _kept_count(f: Path) -> int:
    """按参照规则计算该文件可提取的文本条数，用于挑选有内容的样本。"""
    from apps.text_extract_app import (_does_text_look_like_id, _does_text_look_like_script,
                                      _ltx_source_literal, _parse_ltx, _parse_script)
    is_ltx = f.suffix.lower() == ".ltx"
    try:
        wt, cands = (_parse_ltx(str(f), quiet=True) if is_ltx
                     else _parse_script(str(f), quiet=True))
    except Exception:  # noqa: BLE001
        return 0
    n = 0
    for c in sorted(cands):
        if is_ltx:
            if not c.strip() or _does_text_look_like_id(c) or _does_text_look_like_script(c):
                continue
            if _ltx_source_literal(wt, c) is None:
                continue
        else:
            if len(c) < 2:
                continue
            inner = c[1:-1]
            if _does_text_look_like_id(inner) or _does_text_look_like_script(inner):
                continue
        n += 1
    return n


def stage_real_scripts() -> Path:
    """真 scripts 树取样：先收"有货"的文件（能提到 ≥1 条），再补几个"没货"的。

    只按前 N 个文件抽会因为前 120 个恰好一条都提不到，测不到提取路径（实测踩过）。
    """
    if str(TOOLKIT_1X) not in sys.path:
        sys.path.insert(0, str(TOOLKIT_1X))
    stage = WORK / "stage" / "scripts"
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    files = sorted(list(REAL_SCRIPTS.rglob("*.script")) + list(REAL_SCRIPTS.rglob("*.ltx")))
    picked: list[Path] = []
    empty: list[Path] = []
    for f in files:
        if len(picked) < SCRIPT_SAMPLE and _kept_count(f) > 0:
            picked.append(f)
        elif len(empty) < 10:
            empty.append(f)
        if len(picked) >= SCRIPT_SAMPLE and len(empty) >= 10:
            break
    for f in picked + empty:
        rel = f.relative_to(REAL_SCRIPTS)
        dst = stage / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(f, dst)
    print("  [取样] 有货 %d 个 + 没货 %d 个（共扫 %d 个文件）"
          % (len(picked), len(empty), len(files)))
    return stage


FIXTURES: list[tuple[str, str]] = []  # (id, kind)


def prepare() -> list[tuple[str, str, Path]]:
    """→ [(id, kind, 源目录)]"""
    WORK.mkdir(parents=True, exist_ok=True)
    out: list[tuple[str, str, Path]] = []
    gp = WORK / "synth" / "gameplay"
    if gp.exists():
        shutil.rmtree(gp)
    synth_gameplay(gp)
    out.append(("synth-gameplay", "gameplay", gp))
    sc = WORK / "synth" / "scripts"
    if sc.exists():
        shutil.rmtree(sc)
    synth_scripts(sc)
    out.append(("synth-scripts", "scripts", sc))
    if REAL_GAMEPLAY.is_dir():
        out.append(("real-gameplay", "gameplay", REAL_GAMEPLAY))
    if REAL_SCRIPTS.is_dir():
        out.append(("real-scripts", "scripts", stage_real_scripts()))
    return out


def tree_hashes(root: Path) -> dict[str, dict]:
    out: dict[str, dict] = {}
    if not root.exists():
        return out
    for p in sorted(root.rglob("*")):
        if not p.is_file():
            continue
        rel = str(p.relative_to(root)).replace("\\", "/")
        data = p.read_bytes()
        out[rel] = {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    return out


def run_1x(kind: str, src: Path, out_dir: Path) -> dict:
    if str(TOOLKIT_1X) not in sys.path:
        sys.path.insert(0, str(TOOLKIT_1X))
    from apps.text_extract_app import (_extract_gameplay, _extract_scripts,  # noqa: PLC0415
                                       _generate_text_xml)

    if out_dir.exists():
        shutil.rmtree(out_dir)
    sub = out_dir / kind
    sub.mkdir(parents=True)
    id_prefix = ID_PREFIX.format(abbr="gp" if kind == "gameplay" else "sc")
    counts: dict = {}
    if kind == "gameplay":
        texts = _extract_gameplay(str(src), str(sub), id_prefix, verbose=False, counts_out=counts)
    else:
        texts = _extract_scripts(str(src), str(sub), id_prefix, verbose=False, counts_out=counts)
    if texts:
        _generate_text_xml(str(out_dir / ("%s_%s_texts.xml" % (PREFIX, kind))), texts)
    return {"files": counts.get("files", 0), "strings": len(texts), "chars": counts.get("chars", 0)}


def run_2x(kind: str, src: Path, out_dir: Path) -> dict:
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)
    id_prefix = ID_PREFIX.format(abbr="gp" if kind == "gameplay" else "sc")
    argv = [str(CLI), "--extract-text", str(src), str(out_dir), "--prefix", PREFIX,
            "--id-prefix", id_prefix]
    proc = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    text = proc.stdout.decode("utf-8", errors="replace").strip()
    if proc.returncode != 0:
        raise RuntimeError(text[:300])
    line = [ln for ln in text.splitlines() if ln.startswith("TEXT ok")]
    if not line:
        raise RuntimeError("找不到 TEXT ok 收尾行：%s" % text[:200])
    fields = dict(kv.split("=", 1) for kv in line[-1].split()[2:])
    return {"files": int(fields["files"]), "strings": int(fields["strings"]),
            "chars": int(fields["chars"]), "skipped": int(fields["skipped"]),
            "tail": line[-1]}


def diff_trees(exp: dict, got: dict) -> list[str]:
    problems: list[str] = []
    for rel in sorted(set(exp) | set(got)):
        if rel not in got:
            problems.append("缺文件 %s（基线 %d 字节）" % (rel, exp[rel]["size"]))
        elif rel not in exp:
            problems.append("多文件 %s（%d 字节）" % (rel, got[rel]["size"]))
        elif exp[rel] != got[rel]:
            problems.append("内容不同 %s（基线 %d 字节 / 候选 %d 字节）"
                            % (rel, exp[rel]["size"], got[rel]["size"]))
    return problems



CJK_RE = re.compile(r"[\u3400-\u9fff\uf900-\ufaff]")
TRANS_RE = re.compile(r'game\.translate_string\("([^"]+)"\)')


def _texts_of(path: Path) -> set:
    body = path.read_text(encoding="utf-8", errors="replace")
    return {m.group(1) for m in re.finditer(r"<text>(.*?)</text>", body, re.S)}


def _ids_of(path: Path) -> set:
    body = path.read_text(encoding="utf-8", errors="replace")
    return set(TRANS_RE.findall(body))


def superset_ok(ref_dir: Path, ours_dir: Path) -> tuple:
    """检查参照产物是否为本实现的子集。

    基线文本必须全部存在；多出的文本必须包含 CJK 字符；
    改写文件中基线引用的 id 必须能对应到文本。返回 (ok, 说明)。
    """
    ref_files = {p.relative_to(ref_dir).as_posix(): p for p in ref_dir.rglob("*") if p.is_file()}
    ours_files = {p.relative_to(ours_dir).as_posix(): p for p in ours_dir.rglob("*") if p.is_file()}
    missing = [rel for rel in ref_files if rel not in ours_files]
    if missing:
        return False, "缺文件 %d 个：%s" % (len(missing), missing[:3])
    ref_texts, ours_texts = set(), set()
    for rel, path in ref_files.items():
        # 只比对**文本表**（`*texts.xml`）：被改写的源文件里 `<text>` 已经换成 id，
        # 混进来会把 id 当成"文本"，判据就自己骗自己了。
        if path.suffix.lower() == ".xml" and "texts" in path.name.lower():
            ref_texts |= _texts_of(path)
            ours_texts |= _texts_of(ours_files[rel])
    not_covered = ref_texts - ours_texts
    if not_covered:
        return False, "参照基线有 %d 条文本未抽到（例 %r）" % (
            len(not_covered), sorted(not_covered)[:2])
    extra = ours_texts - ref_texts
    bad_extra = [x for x in extra if not CJK_RE.search(x)]
    if bad_extra:
        return False, "多出 %d 条**非中文**文本（乱抽？例 %r）" % (len(bad_extra), bad_extra[:2])
    # 改写文件只比"有没有改写"（`translate_string` 出现），不比 id 编号：
    # 口径增量会让 id 整体平移（多一条中文，后面的编号全变），拿它当契约必假红。
    for rel, path in ref_files.items():
        if path.suffix.lower() not in (".script", ".ltx"):
            continue
        if _ids_of(path) and not _ids_of(ours_files[rel]):
            return False, "改写文件 %s 里没有 translate_string（改写链断了）" % rel
    return True, "参照基线是子集，多出 %d 条中文（口径增量）" % len(extra)

def main() -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        pass

    parser = argparse.ArgumentParser(description="文本提取层逐字节对拍")
    parser.add_argument("--write", action="store_true", help="从参照实现生成基线")
    parser.add_argument("--write-ours", action="store_true",
                        help="从本实现生成基线（仅用于有意偏离参照的夹具）")
    parser.add_argument("--reason", default="",
                        help="--write-ours 必填：为什么用本实现覆盖基线")
    parser.add_argument("--id", default="", help="只跑 id 含该子串的夹具")
    args = parser.parse_args()

    if not CLI.exists():
        print("!! 找不到 %s（先跑 python tests/run_ci.py --only build）" % CLI)
        print("GOLDEN-TEXT-EXTRACT: SKIP (cli-missing)")
        return 2

    fixtures = [(i, k, p) for i, k, p in prepare() if not args.id or args.id in i]
    if not fixtures:
        print("!! 没有夹具（真语料不可达且合成夹具也没建成？）")
        print("GOLDEN-TEXT-EXTRACT: SKIP (no-fixtures)")
        return 2

    if args.write or args.write_ours:
        if args.write_ours and not args.reason.strip():
            print("!! --write-ours 必须同时给 --reason，禁止无理由用本实现覆盖基线")
            return 3
        # --write 只更新本次跑到的夹具，其余条目保留；否则 --write --id synth
        #   会把真语料条目从基线里抹掉（实测踩过）。
        records: list[dict] = []
        if BASELINE.exists():
            old = json.loads(BASELINE.read_text(encoding="utf-8"))
            written = {f[0] for f in fixtures}
            records = [e for e in old.get("entries", []) if e["id"] not in written]
        for fixture_id, kind, src in fixtures:
            out = WORK / fixture_id / ("ours" if args.write_ours else "ref")
            stats = run_2x(kind, src, out) if args.write_ours else run_1x(kind, src, out)
            records.append({"id": fixture_id, "kind": kind, "source": str(src),
                            "stats": stats, "tree": tree_hashes(out)})
            print("[%s] 基线(%s)：files=%d strings=%d chars=%d，产物 %d 个文件"
                  % (fixture_id, "2.x" if args.write_ours else "参照", stats["files"],
                     stats["strings"], stats["chars"], len(records[-1]["tree"])))
        records.sort(key=lambda e: e["id"])
        BASELINE.parent.mkdir(parents=True, exist_ok=True)
        note = ("基线由参照实现的 _extract_gameplay 与 _extract_scripts 生成"
                if not args.write_ours else
                "基线由 2.x 生成：" + args.reason.strip())
        BASELINE.write_bytes((json.dumps(
            {"note": note, "id_prefix": ID_PREFIX, "entries": records},
            indent=1, ensure_ascii=False) + "\n").encode("utf-8"))
        print("已写基线 %d 条 → %s" % (len(records), BASELINE.relative_to(ROOT)))
        print("GOLDEN-TEXT-EXTRACT: PASS (write)")
        return 0

    if not BASELINE.exists():
        print("!! 缺基线（先跑 --write）")
        print("GOLDEN-TEXT-EXTRACT: FAIL (no-baseline)")
        return 1

    base = {e["id"]: e for e in json.loads(BASELINE.read_text(encoding="utf-8"))["entries"]}
    failures = 0
    compared = 0
    for fixture_id, kind, src in fixtures:
        exp = base.get(fixture_id)
        if exp is None:
            print("  !! 基线里没有 %s（夹具变了？重跑 --write）" % fixture_id)
            failures += 1
            continue
        print("[%s]" % fixture_id)
        try:
            stats = run_2x(kind, src, WORK / fixture_id / "ours")
        except Exception as exc:  # noqa: BLE001
            print("  ✗ %s" % exc)
            failures += 1
            continue
        got = tree_hashes(WORK / fixture_id / "ours")
        problems = diff_trees(exp["tree"], got)
        if problems:
            # 中文正文也计入正文，因此改用「参照基线是本实现子集」的判据
            ok_super, why = superset_ok(WORK / fixture_id / "ref", WORK / fixture_id / "ours")
            if ok_super:
                print("  ok 口径增量：%s" % why)
            else:
                failures += 1
                print("  ✗ 产物树不一致 %d 处（基线 %d 个文件 / 候选 %d 个）：%s"
                      % (len(problems), len(exp["tree"]), len(got), why))
                for p in problems[:10]:
                    print("      %s" % p)
        else:
            print("  ✓ 产物树逐字节一致（%d 个文件）" % len(got))
        # 子集模式下候选统计必须不少于基线
        base_stats = (exp["stats"]["strings"], exp["stats"]["chars"])
        got_stats = (stats["strings"], stats["chars"])
        allowance = bool(problems) and ok_super
        if allowance:
            if got_stats[0] >= base_stats[0] and got_stats[1] >= base_stats[1]:
                print("  ok 统计：基线 strings=%d chars=%d ⊆ 候选 strings=%d chars=%d"
                      % (base_stats + got_stats))
            else:
                failures += 1
                print("  ✗ 统计缩水：基线 strings=%d chars=%d / 候选 strings=%d chars=%d"
                      % (base_stats + got_stats))
        elif got_stats != base_stats:
            failures += 1
            print("  ✗ 统计不一致：基线 strings=%d chars=%d / 候选 strings=%d chars=%d"
                  % (base_stats + got_stats))
        else:
            print("  ok strings=%d chars=%d %s" % (stats["strings"], stats["chars"], stats["tail"]))

        # 同一份源运行两次必须逐字节相同，候选遍历必须稳定排序
        # 这条对拍只在候选数 >1 时有意义（一个候选的话排不排序都一样）。
        try:
            run_2x(kind, src, WORK / fixture_id / "again")
            second = tree_hashes(WORK / fixture_id / "again")
        except Exception as exc:  # noqa: BLE001
            failures += 1
            print("  ✗ 第二次运行失败：%s" % exc)
        else:
            repeat = diff_trees(got, second)
            if repeat:
                failures += 1
                print("  ✗ 7.2 两次运行产物不同 %d 处（候选遍历没排序 / 有随机性）"
                      % len(repeat))
                for p in repeat[:6]:
                    print("      %s" % p)
            else:
                print("  ✓ 7.2 两次运行逐字节相同（%d 个文件）" % len(second))
        compared += 1

    print("")
    print("GOLDEN-TEXT-EXTRACT: %s (compared=%d failed=%d)"
          % ("FAIL" if failures else "PASS", compared, failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
