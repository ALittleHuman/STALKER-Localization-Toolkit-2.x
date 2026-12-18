#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""IX-Ray 语言包生成器（外部助手，纯 fonttools）—— v0.3。

v0.3 新增：
  · --langs rus,eng / --all-langs：一次为多个语言各出一份包，需配合 --split-output，
    否则拒绝，避免多语言写入同一目录。

既有口径（`12_规划_语言包识别与分部位字体.md` §五）：
  · 「指定」模式 = 以参照包为基底：只替换字体，其余文件逐字节保留；
  · 只改字体文件本身（名字不变 ⇒ fonts.ltx 不用动）；
  · 字符集 = C++ extract_chars 的 --charset-file（唯一实现；没有它直接拒绝）；
  · 逐槽位字体计划（--plan）；分区（--sizes）；缺字必须入报告（零静默）。

用法：
  python ixrgen.py --pack <整包> --font <CJK> --out <目录> [--langs rus,eng --split-output]
                   [--plan plan.json] [--sizes 14,16] [--text-root DIR]... --charset-file FILE
退出码：0 成功；1 失败；2 外部前提缺（fonttools）。
"""
from __future__ import annotations

import argparse
import json
import re
import shutil
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

try:
    from fontTools.ttLib import TTFont
except Exception:  # pragma: no cover
    print("IXRGEN error reason=缺少 fonttools（pip install fonttools）")
    raise SystemExit(2)


def log(msg: str) -> None:
    print(msg, flush=True)


def parse_ltx(path: Path) -> dict[str, dict]:
    secs: dict[str, dict] = {}
    cur: dict | None = None
    for raw in path.read_text(encoding="utf-8-sig", errors="replace").splitlines():
        s = raw.strip()
        # fonts.ltx 允许行首或行尾注释，; 与 # 都需剥离，否则字体名会带上注释文本。
        for mark in (";", "#"):
            if mark in s:
                s = s.split(mark, 1)[0].strip()
        if not s:
            continue
        if s.startswith("[") and "]" in s:
            head = s[1:s.index("]")]
            cur = {"name": head.split(":", 1)[0].strip(),
                   "base": head.split(":", 1)[1].strip() if ":" in head else "",
                   "kv": {}}
            secs[cur["name"]] = cur
            continue
        if cur is not None and "=" in s:
            k, v = s.split("=", 1)
            cur["kv"][k.strip().lower()] = v.strip()
    return secs


def detect_langs(pack: Path) -> list[str]:
    gd = pack / "gamedata" if (pack / "gamedata").is_dir() else pack
    fonts = gd / "fonts"
    if not fonts.is_dir():
        return []
    return sorted(d.name for d in fonts.iterdir() if d.is_dir())


def _gamedata_root(path: Path) -> Path | None:
    """译文根可能是包根（含 gamedata）或裸 gamedata 根；返回其中 gamedata 容器。"""
    if (path / "gamedata").is_dir():
        return path / "gamedata"
    if (path / "configs").is_dir() or (path / "config").is_dir():
        return path
    if (path / "fonts").is_dir() and (
            (path / "scripts").is_dir() or (path / "textures").is_dir()):
        return path
    return None


def _work_text_base(gd: Path) -> Path | None:
    """work 的文本表目录；标准布局为 configs/text（SoC 为 config/text）。"""
    for name in ("configs", "config"):
        text_dir = gd / name / "text"
        if text_dir.is_dir():
            return text_dir
    return None


def _work_overlay_skip(rel: str) -> bool:
    """work 中由字体/文本生成流程接管的路径，不按原样覆盖。"""
    low = rel.replace("\\", "/").lower()
    if low.startswith(("configs/text/", "config/text/", "fonts/")):
        return True
    return low in {
        "configs/fonts.ltx", "configs/localization.ltx", "configs/engine_external.ltx",
        "config/fonts.ltx", "config/localization.ltx", "config/engine_external.ltx",
    }


def _is_text_rel(rel: str) -> bool:
    low = "/" + rel.replace("\\", "/").lower()
    return "/configs/text/" in low or "/config/text/" in low


def _ref_output_rel(pack: Path, rel: str) -> str:
    """参照包内路径 → 产物包根下路径（裸 gamedata 根参照也要落进 gamedata 容器）。"""
    rel = rel.replace("\\", "/")
    if (pack / "gamedata").is_dir():
        return rel
    if rel.lower().startswith("ixr_addons/"):
        return rel
    return "gamedata/" + rel


def _text_scan_dir(root: Path, lang: str) -> tuple[Path, bool] | None:
    """返回 (文本 XML 扫描目录, 是否强制映射到目标语言目录)。"""
    gd = _gamedata_root(root)
    if gd is not None:
        text_base = _work_text_base(gd)
        if text_base is None:
            return None
        target = text_base / lang
        if target.is_dir() and any(target.rglob("*.xml")):
            return target, True
        return text_base, True
    return (root / lang if (root / lang).is_dir() else root), False


_STANDARD_CYRILLIC = set(range(0x0410, 0x0450)) | {0x0401, 0x0451}


def _report_required(wanted: list[int], require_full: bool) -> list[int]:
    """缺字统计口径：默认忽略 U+0400..U+04FF 里的扩展西里尔，只保留标准俄文。"""
    if require_full:
        return wanted
    return [cp for cp in wanted
            if not (0x0400 <= cp <= 0x04FF and cp not in _STANDARD_CYRILLIC)]


def _extra_fonts_enabled(args) -> bool:
    return not getattr(args, "no_extra_fonts", False) and not getattr(args, "fonts_only", False)


def _text_xml_chars(path: Path) -> set[int]:
    try:
        root = ET.fromstring(path.read_bytes())
    except Exception:
        return set()
    chars: set[int] = set()
    for elem in root.iter():
        if elem.tag.rsplit("}", 1)[-1].lower() != "text":
            continue
        for ch in "".join(elem.itertext()):
            cp = ord(ch)
            if cp > 0x20 and not (0x80 <= cp <= 0x9F):
                chars.add(cp)
    return chars


def _other_language_missing(out: Path, target: str) -> list[tuple[str, int]]:
    gd = _gamedata_root(out) or out
    missing_langs: list[tuple[str, int]] = []
    seen: set[Path] = set()
    for cfg in ("configs", "config"):
        text_root = gd / cfg / "text"
        if not text_root.is_dir() or text_root in seen:
            continue
        seen.add(text_root)
        for lang_dir in sorted(text_root.iterdir()):
            if not lang_dir.is_dir() or lang_dir.name == target:
                continue
            chars: set[int] = set()
            for xml in sorted(lang_dir.rglob("*.xml")):
                chars |= _text_xml_chars(xml)
            if not chars:
                continue
            fonts_dir = gd / "fonts" / lang_dir.name
            fonts = [p for p in fonts_dir.rglob("*")
                     if p.is_file() and p.suffix.lower() in FONT_EXTS] \
                if fonts_dir.is_dir() else []
            if not fonts:
                continue
            covered: set[int] = set()
            for font in fonts:
                try:
                    covered |= set(TTFont(str(font), fontNumber=0, recalcBBoxes=False,
                                          recalcTimestamp=False).getBestCmap() or {})
                except Exception:
                    continue
            missing = chars - covered
            if missing:
                missing_langs.append((lang_dir.name, len(missing)))
    return missing_langs


def _other_language_warnings(out: Path, target: str) -> list[str]:
    return ["其他语言 %s 的字体缺 %d 个字；游戏用该语言仍会空白" % (name, count)
            for name, count in _other_language_missing(out, target)]


def _font_is_relevant(path: Path, root: Path, target_dir: Path, args) -> bool:
    """缺字只统计当前语言字体树 + 会处理的 addon/额外字体，不算其他语言和编辑器字体。"""
    try:
        path.relative_to(target_dir)
        return True
    except ValueError:
        pass
    if not _extra_fonts_enabled(args):
        return False
    try:
        parts = [x.lower() for x in path.relative_to(root).parts]
    except ValueError:
        return False
    if getattr(args, "merge_glyphs", ""):
        return True
    return "ixr_addons" in parts


def _addon_of(rel: str) -> str:
    parts = rel.replace("\\", "/").split("/")
    if parts and parts[0].lower() == "ixr_addons" and len(parts) > 2:
        return parts[1].lower()
    return ""


def _text_tail(rel: str) -> str:
    norm = rel.replace("\\", "/")
    low = norm.lower()
    for marker in ("configs/text/", "config/text/"):
        at = low.find(marker)
        if at >= 0:
            return norm[at:].lower()
    return ""


def merge_text_by_id(ref_text: str, tr_text: str) -> str:
    """结构按参考、内容按译文：参考的 id 全保留，译文同名 id 覆盖。"""
    import re as _re

    entry_re = re.compile(r'<string\s+id="([^"]+)"\s*>(.*?)</string>', re.S)
    tr_map = {}
    tr_order = []
    for m in entry_re.finditer(tr_text):
        if m.group(1) not in tr_map:
            tr_order.append(m.group(1))
        tr_map[m.group(1)] = m.group(2)

    ref_ids = set()
    def _repl(m):
        sid, body = m.group(1), m.group(2)
        ref_ids.add(sid)
        if sid in tr_map:
            return '<string id="%s">%s</string>' % (sid, tr_map[sid])
        return m.group(0)

    merged = entry_re.sub(_repl, ref_text)
    # 译文独有的 id 也要补入，避免参考缺失时静默丢条
    extra = []
    for sid in tr_order:
        if sid in ref_ids:
            continue
        extra.append('<string id="%s">%s</string>' % (sid, tr_map[sid]))
    if extra:
        at = merged.rfind("</string_table>")
        if at < 0:
            merged += "\n".join(extra)
        else:
            merged = merged[:at] + "\n".join(extra) + "\n" + merged[at:]
    return merged


def _halfwidth_fullwidth(cp: int, font, cmap: dict[str, str]) -> bool:
    if not (0xFF01 <= cp <= 0xFF5E):
        return False
    glyph = cmap.get(cp)
    if glyph is None:
        return False
    try:
        return font["hmtx"][glyph][0] * 5 < font["head"].unitsPerEm * 4
    except Exception:
        return False


def merge_into(base_path: Path, cjk_source, cjk_cmap: dict, wanted: list[int]) -> tuple[int, list[int]]:
    dst = TTFont(str(base_path), fontNumber=0)
    if "glyf" not in dst:
        raise RuntimeError("not-glyf")
    dst_cmap = dst.getBestCmap() or {}
    need = [cp for cp in wanted if cp in cjk_cmap and
            (cp not in dst_cmap or _halfwidth_fullwidth(cp, dst, dst_cmap))]
    missing = [cp for cp in wanted if cp not in dst_cmap and cp not in cjk_cmap]
    if need:
        from fontTools.pens.recordingPen import DecomposingRecordingPen
        from fontTools.pens.transformPen import TransformPen
        from fontTools.pens.ttGlyphPen import TTGlyphPen

        scale = dst["head"].unitsPerEm / cjk_source["head"].unitsPerEm
        order = list(dst.getGlyphOrder())
        order_set = set(order)
        glyf = dst["glyf"]
        hmtx = dst["hmtx"]
        glyph_set = cjk_source.getGlyphSet()
        added_map: dict[int, str] = {}
        for cp in need:
            gname = cjk_cmap[cp]
            pen = TTGlyphPen(None)
            rec = DecomposingRecordingPen(glyph_set)
            glyph_set[gname].draw(rec)
            rec.replay(TransformPen(pen, (scale, 0, 0, scale, 0, 0)))
            glyph = pen.glyph()
            newname = "uni%04X" % cp
            while newname in order_set:
                newname += "_"
            glyf.glyphs[newname] = glyph
            order.append(newname)
            order_set.add(newname)
            adv, lsb = cjk_source["hmtx"][gname]
            hmtx.metrics[newname] = (int(round(adv * scale)), int(round(lsb * scale)))
            added_map[cp] = newname
        dst.setGlyphOrder(order)
        dst["maxp"].numGlyphs = len(order)
        # cmap 必须写入映射，只加字形会导致引擎找不到字
        for sub in dst["cmap"].tables:
            if not sub.isUnicode():
                continue
            for cp, glyph_name in added_map.items():
                sub.cmap[cp] = glyph_name
    # 合并只补字形，不修改目标的垂直度量；只同步水平方向必需的 hmtx 计数。
    adv = [int(dst["hmtx"][n][0]) for n in dst.getGlyphOrder() if n in dst["hmtx"].metrics]
    try:
        hhea = dst["hhea"]
        hhea.numberOfHMetrics = len(dst["hmtx"].metrics)
        if adv:
            hhea.advanceWidthMax = max(int(getattr(hhea, "advanceWidthMax", 0)), max(adv))
    except Exception as exc:
        log("IXRGEN warn hhea 水平度量没同步：%r" % (exc,))

    # 关闭 recalcTimestamp 并固定 head.modified，保证产物可复现
    try:
        dst.recalcTimestamp = False
        dst["head"].modified = 3786825600   # 固定时间戳，保证产物可复现
    except Exception as exc:   # 字体没有 head（理论不会）⇒ 如实报，不静默
        log("IXRGEN warn head.modified 没钉住：%r" % (exc,))
    dst.save(str(base_path))
    return len(need), missing


_OWN_OUTS: set[str] = set()   # 本次运行自己清空/建出来的输出目录（多语言复用同一父目录）


def merge_extra_glyphs(target_path: Path, source_ttf: str, wanted: list[int]) -> dict:
    """A-min：把**额外源字体**里 target 缺的字形合并进来（只增不改、复合递归重映射）。

    复用 `merge_glyphs.py`（与独立入口/判据同一份实现），避免第二套合并逻辑。
    """
    import sys as _sys

    here = str(Path(__file__).resolve().parent)
    if here not in _sys.path:
        _sys.path.insert(0, here)
    import merge_glyphs as _mg

    report = _mg.merge(Path(target_path), Path(source_ttf), sorted(set(wanted)),
                       Path(target_path))
    return {"added": report["added"], "missing": report["missing_in_source"],
            "copied": report["copied_glyphs"]}


FONT_EXTS = (".ttf", ".otf", ".ttc")


def _all_fonts(root: Path) -> list[Path]:
    """所有字体容器（不只 ttf）：额外字体目录和 addon 下的 otf/ttc 不能漏。"""
    return sorted(p for p in root.rglob("*") if p.is_file() and p.suffix.lower() in FONT_EXTS)


def build_one(args, lang: str, cjk_source, cjk_cmap) -> dict:
    pack = Path(args.pack)
    out = (Path(args.out) / lang) if args.split_output else Path(args.out)
    gd = pack / "gamedata" if (pack / "gamedata").is_dir() else pack
    fonts_ltx = gd / "configs" / "fonts.ltx"
    if not fonts_ltx.is_file():
        raise SystemExit("IXRGEN error reason=不是字体包（缺 configs/fonts.ltx）：%s" % fonts_ltx)
    fonts_dir = gd / "fonts" / lang
    if not fonts_dir.is_dir():
        return {"lang": lang, "status": "skipped", "reason": "缺 fonts/%s" % lang,
                "added": 0, "missing": 0, "fonts": [], "sections": []}

    sections = parse_ltx(fonts_ltx)
    if getattr(args, "charset_file", ""):
        # 产品路径：字符集由 C++ extract_chars 统一扫描后传进来，这里不再重复扫 XML。
        try:
            wanted = sorted({cp for cp in
                             (int(line.strip(), 16) for line in
                              Path(args.charset_file).read_text(encoding="ascii").splitlines()
                              if line.strip())
                             if cp > 0x20 and not (0x80 <= cp <= 0x9F)})
        except Exception as exc:
            raise SystemExit("IXRGEN error reason=读不到 --charset-file：%s（%r）"
                             % (args.charset_file, exc))
    else:
        # 字符集只有 C++ extract_chars 一份实现。没有 --charset-file 就不出包，
        # 避免 Python 再扫一套 XML 规则（历史上 2935/2974 分叉就是这么来的）。
        raise SystemExit("IXRGEN error reason=缺 --charset-file：字符集必须由 "
                         "xrkit_cli/font-pack 的 extract_chars 提供（不再支持 Python 自扫 XML）")

    require_full = bool(getattr(args, "require_full_cyrillic", False))
    required = _report_required(wanted, require_full)

    # --on-missing fail：写任何输出前按最终覆盖能力预扫，仍有缺字则不出包
    if getattr(args, "on_missing", "warn") == "fail":
        cover = set(cjk_cmap)
        if getattr(args, "merge_glyphs", ""):
            try:
                cover |= set(TTFont(args.merge_glyphs, fontNumber=0).getBestCmap() or {})
            except Exception as exc:  # noqa: BLE001
                log("IXRGEN warn 预扫读不到 --merge-glyphs 源字体：%r" % (exc,))
        lacking = {}
        total = 0
        for one_font in sorted(pack.rglob("*.ttf")):
            if not _font_is_relevant(one_font, pack, fonts_dir, args):
                continue
            try:
                cmap = set(TTFont(str(one_font), fontNumber=0).getBestCmap() or {})
            except Exception:
                continue
            miss = [cp for cp in required if cp not in cmap and cp not in cover]
            if miss:
                lacking[str(one_font.relative_to(pack))] = miss
                total += len(miss)
        if total:
            sample = next(iter(lacking.values()))[:5]
            raise SystemExit(
                "IXRGEN error reason=--on-missing fail：%d 个字体仍缺 %d 个字符（例 %s）；"
                "加 --on-missing warn 可继续（或换字体/--merge-glyphs 补齐）"
                % (len(lacking), total, ", ".join("U+%04X" % cp for cp in sample)))

    plan_sections: dict[str, str] = {}
    plan_sizes: set[int] = set()
    if args.plan:
        plan = json.loads(Path(args.plan).read_text(encoding="utf-8"))
        plan_sections = {str(k): str(v) for k, v in (plan.get("sections") or {}).items()}
        plan_sizes = {int(x) for x in (plan.get("sizes") or [])}
    if args.sizes:
        plan_sizes |= {int(x) for x in args.sizes.split(",") if x.strip()}

    # 复制文本时检查超长且无换行的正文，记录到 _xrkit_long_texts.log
    # ── 按 id 合并的小工具（"结构照参考、内容照译文"）─────────────────────
    STRING_BLOCK = re.compile(
        r'(<string\b[^>]*?\bid\s*=\s*"([^"]+)"[^>]*>)(.*?)(</string>)', re.S)
    TEXT_INNER = re.compile(r"(<text\b[^>]*>)(.*?)(</text>)", re.S)
    XML_DECL = re.compile(r'<\?xml[^>]*encoding\s*=\s*"([^"]+)"', re.I)

    def _decode(data: bytes) -> tuple[str, str]:
        m = XML_DECL.search(data[:200].decode("ascii", "ignore"))
        enc = (m.group(1) if m else "utf-8").lower()
        for cand in (enc, "utf-8", "cp1251"):
            try:
                return data.decode(cand), cand
            except Exception:
                continue
        return data.decode("utf-8", "replace"), "utf-8"

    def _encode_like(merged: str, enc: str) -> tuple[bytes, str]:
        """按参考文件编码写回；目标编码无法表示的字符改为 UTF-8 并同步声明。

        不能直接 encode(enc, "replace")，否则中文会变成问号造成静默损坏。
        返回 (字节, 实际编码)。
        """
        bom = b"\xef\xbb\xbf" if merged.startswith("\ufeff") else b""
        body = merged[1:] if bom else merged
        try:
            return bom + body.encode(enc), enc
        except UnicodeEncodeError:
            pass
        # 改用 UTF-8 时同步修改声明中的 encoding
        if XML_DECL.search(body[:200]):
            body = XML_DECL.sub('<?xml version="1.0" encoding="utf-8"', body, count=1) \
                if False else re.sub(r'(<\?xml[^>]*encoding\s*=\s*")[^"]+(")',
                                     r'\1utf-8\2', body, count=1, flags=re.I)
        else:
            body = '<?xml version="1.0" encoding="utf-8"?>\n' + body
        return bom + body.encode("utf-8"), "utf-8"

    def _normalize_text_xml(path: Path) -> bool:
        """**只对"文本 XML"**（`*/configs/text/**`）：统一成 UTF-8 **无 BOM**。

        文本 XML 统一为 UTF-8 无 BOM：
          · 有 BOM 的去 BOM；
          · 声明的编码不是 utf-8 ⇒ 按原编码解码后写 utf-8，并把声明改成 utf-8；
          · 没有声明 ⇒ 就写 utf-8 字节（不硬加声明，免得改动不需要改的文件）；
          · **非文本 XML / 其它扩展名一律不碰**（逐字节保留）。
        返回 True 表示真的改写过（用于计数）。
        """
        raw = path.read_bytes()
        had_bom = raw.startswith(b"\xef\xbb\xbf")
        body = raw[3:] if had_bom else raw
        text, enc = _decode(body)
        # 声明里的编码名
        m = XML_DECL.search(text[:200])
        decl_enc = (m.group(1) if m else "").lower()
        need_reencode = had_bom or (enc != "utf-8") or (decl_enc not in ("", "utf-8"))
        if not need_reencode:
            return False
        if decl_enc and decl_enc != "utf-8":
            text = re.sub(r'(<\?xml[^>]*encoding\s*=\s*")[^"]+(")',
                          r'\1utf-8\2', text, count=1, flags=re.I)
        path.write_bytes(text.encode("utf-8"))
        return True

    long_texts: list[str] = []
    LONG_LIMIT = 1024   # 超长文本判定上限

    def scan_long(xml: Path) -> None:
        try:
            root = ET.fromstring(xml.read_bytes())
        except Exception:
            return
        for node in root.iter():
            if node.tag not in ("text", "caption"):
                continue
            body = (node.text or "")
            if not body:
                continue
            cp = len(body)
            has_nl = "\n" in body
            if cp > (LONG_LIMIT * 2 if has_nl else LONG_LIMIT):
                sid = ""
                parent = xml.stem
                long_texts.append("%s|%s|%d|%s" % (xml.name, sid or parent, cp,
                                                   body[:180].replace("\n", " ")))

    # rmtree 前必须拦截：输出与输入根重叠、空路径或根目录、已有非空目录。
    # 任一条件命中时拒绝并说明原因，不删除任何内容。
    def _norm(p_: Path) -> Path:
        try:
            return p_.resolve(strict=False)
        except OSError:
            return p_

    # 检查本语言实际写入目录（split-output 时为 <out>/<lang>），而非 args.out 原值
    out_s = str(out)
    if out_s in ("", ".", "..") or out_s.rstrip("\\/") == "":
        return {"status": "error", "error": "拒绝：--out 不能是空、`.` 或根目录（会给错目录做 rmtree）"}
    if len(Path(out_s).parts) == 1 and Path(out_s).drive:
        return {"status": "error", "error": "拒绝：--out 不能是盘符根目录：" + out_s}
    out_abs = _norm(Path(out_s))
    guard_inputs = [("参照包", _norm(pack)), ("中文字体", _norm(Path(args.font)))]
    for i, td in enumerate(args.text_root or []):
        guard_inputs.append(("译文根 #%d" % (i + 1), _norm(Path(td))))
    for label, root_abs in guard_inputs:
        if out_abs == root_abs:
            return {"status": "error",
                    "error": "拒绝：--out 与%s是同一个目录（%s）" % (label, out_abs)}
        if out_abs in root_abs.parents:
            return {"status": "error",
                    "error": "拒绝：--out 是%s的**祖先**（%s 包含 %s）" % (label, out_abs, root_abs)}
        if root_abs in out_abs.parents:
            return {"status": "error",
                    "error": "拒绝：--out 位于%s**内部**（%s 在 %s 下）" % (label, out_abs, root_abs)}
    out_preexisting_files = 0
    if out_abs.exists() and str(out_abs) not in _OWN_OUTS:
        out_preexisting_files = sum(1 for x in out_abs.rglob("*") if x.is_file())
        if out_preexisting_files > 0 and not args.force:
            return {"status": "error",
                    "error": "拒绝：--out 已有 %d 个文件且没给 --force（防止误删用户目录）：%s"
                             % (out_preexisting_files, out_abs)}
    if out_abs.exists():
        shutil.rmtree(out_abs)
    _OWN_OUTS.add(str(out_abs))
    # 产物以译文目录为基础复制，再以原文语言包为结构基准补全缺失文件；
    # 只补本地化相关路径，参考包中的其他内容一律不搬。
    LOCALIZATION_WHITELIST = (
        "gamedata/configs/text/", "gamedata/configs/ui/", "gamedata/fonts/",
        "gamedata/textures/map/", "configs/text/", "fonts/", "textures/map/",
    )
    # ixr_addons 只补本地化子树（文本、UI、字体与两份 ltx），其余内容不搬
    ADDON_LOCALIZATION_PARTS = ("/configs/text/", "/configs/ui/", "/fonts/")
    LOCALIZATION_FILES = ("gamedata/configs/fonts.ltx", "gamedata/configs/localization.ltx",
                          "configs/fonts.ltx", "configs/localization.ltx")

    def _is_localization(rel: str) -> bool:
        r = "/" + rel.replace("\\", "/").lower()
        if r.lstrip("/") in LOCALIZATION_FILES:
            return True
        if any(r.lstrip("/").startswith(w) for w in LOCALIZATION_WHITELIST):
            return True
        if r.startswith("/ixr_addons/"):
            return (any(part in r for part in ADDON_LOCALIZATION_PARTS) or
                    r.endswith("/configs/fonts.ltx") or r.endswith("/configs/localization.ltx"))
        return False

    text_dirs = [Path(x) for x in (args.text_root or []) if Path(x).is_dir()]
    translation_given = bool(text_dirs)
    if not text_dirs:
        log("IXRGEN warn 没有给译文（--text-root /「文本 XML」）⇒ 只能按原文语言包出包，"
            "这不是汉化包")
    out.mkdir(parents=True, exist_ok=True)
    # ① 译文：文本表映射到目标语言目录；work 里其余内容保持相对结构落进 gamedata。
    text_copied = 0
    rewritten_copied = 0
    text_reencoded = 0            # 规范化成 UTF-8 无 BOM 的文本 XML 数
    tr_rels: set[str] = set()
    if text_dirs and not args.no_texts:
        dst_texts = out / "gamedata" / "configs" / "text" / lang
        dst_texts.mkdir(parents=True, exist_ok=True)
        for root in text_dirs:
            gd = _gamedata_root(root)
            if gd is not None:
                # work 结构里除文本表、字体与字体配置外都按相对路径带进 gamedata。
                # 文本提取会忽略部分内容，脚本/gameplay 等文件本身必须随包保留。
                for src in sorted(gd.rglob("*")):
                    if not src.is_file():
                        continue
                    rel = src.relative_to(gd).as_posix()
                    if _work_overlay_skip(rel):
                        continue
                    target = out / "gamedata" / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(src, target)
                    rewritten_copied += 1
                    tr_rels.add(target.relative_to(out).as_posix().lower())
            scan = _text_scan_dir(root, lang)
            if scan is None:
                continue
            base, force_text_dir = scan
            for xml in sorted(base.rglob("*.xml")):
                # 保留相对路径，避免不同来源的同名文本 XML 挤进同一目录
                rel_from_root = xml.relative_to(root).as_posix()
                low_rel = rel_from_root.lower()
                if force_text_dir:
                    target = dst_texts / xml.name
                else:
                    target = (out / rel_from_root
                              if low_rel.startswith(("gamedata/", "ixr_addons/"))
                              else (dst_texts / xml.name))
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(xml, target)
                if _normalize_text_xml(target):
                    text_reencoded += 1
                tr_rels.add(target.relative_to(out).as_posix().lower())
                text_copied += 1
                scan_long(xml)
        log("IXRGEN 译文：%d 个文本 XML + %d 个随包文件（保持 work 相对结构；%d 个规范化成 UTF-8 无 BOM）"
            % (text_copied, rewritten_copied, text_reencoded))

    # ② 结构基准＝原文语言包；只补本地化路径里**译文缺**的文件
    supplemented: list[str] = []
    ref_skipped: list[str] = []
    # 译文按**文件名**索引：参考结构里有个 text 槽位、译文里也有同名 XML ⇒
    # 往那个槽位里放**译文内容**（结构按参考、内容按译文；不是拿原文顶上去）。
    tr_by_name: dict[str, Path] = {}
    tr_by_key: dict[tuple[str, str], Path] = {}
    tr_by_name_addon: dict[tuple[str, str], Path] = {}
    tr_flat_names: set[str] = set()
    if text_dirs and not args.no_texts:
        for root in text_dirs:
            scan = _text_scan_dir(root, lang)
            if scan is None:
                continue
            base, _force_text_dir = scan
            for xml in sorted(base.rglob("*.xml")):
                tr_by_name.setdefault(xml.name, xml)
                rel_from_root = xml.relative_to(root).as_posix()
                low = rel_from_root.lower()
                addon = _addon_of(rel_from_root)
                if "configs/text/" in low:
                    tail = _text_tail(rel_from_root)
                else:
                    tail = "configs/text/%s/%s" % (lang, xml.name.lower())
                tr_by_key.setdefault((addon, tail), xml)
                tr_by_name_addon.setdefault((addon, xml.name.lower()), xml)
                if not low.startswith(("gamedata/", "ixr_addons/")):
                    tr_flat_names.add(xml.name.lower())
    ref_files = [x for x in pack.rglob("*") if x.is_file()]
    for src in ref_files:
        rel = str(src.relative_to(pack)).replace("\\", "/")
        if not _is_localization(rel):
            ref_skipped.append(rel)
            continue
        dst_rel = _ref_output_rel(pack, rel)
        if dst_rel.lower() in tr_rels:
            continue
        dst = out / dst_rel
        if dst.is_file():
            continue                      # 译文里已经有（同路径）⇒ 不覆盖内容
        dst.parent.mkdir(parents=True, exist_ok=True)
        is_text = _is_text_rel(rel)
        tr_same = None
        if is_text:
            key = (_addon_of(rel), _text_tail(rel))
            tr_same = tr_by_key.get(key)
            if tr_same is None and key[0] == "":
                tr_same = tr_by_key.get(("", key[1]))
            if tr_same is None:
                # 兜底匹配仅限同一 addon 段，避免不同路径的同名文件互相填充
                tr_same = tr_by_name_addon.get((key[0], src.name.lower()))
            if tr_same is None and src.name.lower() in tr_flat_names:
                # 译文根是"裸 text 目录"（没有 gamedata/ixr_addons 前缀）⇒ 按文件名合理
                tr_same = tr_by_name.get(src.name)
        if is_text and tr_same is not None:
            # 结构按参考、内容按译文逐 ID 合并，译文缺少的 id 保留
            def _read_any(path: Path) -> str:
                raw = path.read_bytes()
                for enc in ("utf-8-sig", "windows-1251", "gbk"):
                    try:
                        return raw.decode(enc)
                    except UnicodeDecodeError:
                        continue
                return raw.decode("utf-8", errors="replace")
            merged = merge_text_by_id(_read_any(src), _read_any(tr_same))
            # 写 UTF-8 字节前先把 XML 声明改为 utf-8，避免后续按声明二次解码成乱码
            merged = re.sub(r'(<\?xml[^>]*encoding\s*=\s*")([^"]+)(")',
                            r"\1utf-8\3", merged, count=1)
            dst.write_bytes(merged.encode("utf-8"))
        else:
            shutil.copy2(tr_same if tr_same is not None else src, dst)
        # 补全的文本 XML 同样规范为 UTF-8 无 BOM
        if _is_text_rel(rel):
            if _normalize_text_xml(dst):
                text_reencoded += 1
        supplemented.append(rel)
    # 参考包里有、但不是本地化路径的文件：整包当参考时**如实报**，绝不静默
    if ref_skipped:
        looks_like_game = any(r.lower().endswith((".db0", ".db", ".db9", ".sqfs")) or
                              r.lower().startswith(("bin/", "appdata/")) for r in ref_skipped)
        log("IXRGEN 参考里另有 %d 个非本地化文件未补%s"
            % (len(ref_skipped),
               "（参考看起来是**整个游戏** ⇒ 只补本地化相关目录）" if looks_like_game else ""))
        for r in ref_skipped[:5]:
            log("IXRGEN note 跳过：" + r)
    log("IXRGEN 补全：%d 个文件（原文有、译文缺，只限本地化路径）" % len(supplemented))
    if long_texts:
        log("IXRGEN warn 超长无换行文本 %d 段（上限 %d 字）" % (len(long_texts), LONG_LIMIT))
        for line in long_texts[:5]:
            log("IXRGEN warn " + line)
        long_log_path = out.parent / (out.name + ".long_texts.log")
        try:
            long_log_path.write_text(
                "long_texts=%d limit=%d\n" % (len(long_texts), LONG_LIMIT) +
                "\n".join(long_texts) + "\n", encoding="utf-8")
            log("IXRGEN warn log=%s" % long_log_path)
        except OSError as exc:
            log("IXRGEN warn 长文本日志写不出去：%r" % (exc,))
    for r in supplemented[:10]:
        log("IXRGEN note 补：" + r)
    report_unmatched = len(supplemented)
    report_unused = len(ref_skipped)
    text_merged_ids = text_copied
    text_missing_ids = len(supplemented)
    out_gd = out / "gamedata"
    out_fonts = out_gd / "fonts" / lang

    by_name: dict[str, list[str]] = {}
    font_for_name: dict[str, Path] = {}
    skipped_sections: list[dict] = []
    for sec_name, sec in sections.items():
        name = sec["kv"].get("name", "")
        if not name:
            continue
        if plan_sizes:
            size = int(sec["kv"].get("size") or 0)
            if size and size not in plan_sizes:
                skipped_sections.append({"name": sec_name,
                                         "reason": "size %d not in partition" % size})
                continue
        by_name.setdefault(name, []).append(sec_name)
        chosen = plan_sections.get(sec_name, "")
        if chosen:
            font_for_name[name] = Path(chosen)

    report = {"lang": lang, "pack": str(pack), "out": str(out), "sections": [],
              "fonts": [], "missing": 0, "charset": len(wanted),
              "added": 0, "skipped_sections": skipped_sections,
              "plan_sections": plan_sections, "sizes": sorted(plan_sizes),
              "texts": locals().get("text_copied", 0),
              "rewritten": locals().get("rewritten_copied", 0),
              "text_reencoded": locals().get("text_reencoded", 0),
              "copied": len([x for x in out.rglob("*") if x.is_file()]),
              "translation": locals().get("text_copied", 0) > 0,
              "supplemented": locals().get("report_unmatched", 0),
              "ref_files_skipped": locals().get("report_unused", 0),
              "long_texts": len(long_texts), "status": "ok"}

    for name in sorted(by_name):
        path = None
        if name.lower().endswith(FONT_EXTS):
            candidate = out_fonts / name
            if candidate.is_file():
                path = candidate
        if path is None:
            for ext in FONT_EXTS:
                candidate = out_fonts / (name + ext)
                if candidate.is_file():
                    path = candidate
                    break
        if path is None:
            report["sections"].append({"name": name, "status": "missing-file"})
            continue
        src = font_for_name.get(name)
        if src is not None and not src.is_file():
            log("IXRGEN warn 计划里的字体不存在：%s（段 %s 回退为 --font）" % (src, by_name[name][0]))
            src = None
        use_src = Path(src) if src is not None else Path(args.font)
        if use_src != Path(args.font):
            one = TTFont(str(use_src), fontNumber=0)
            cmap = one.getBestCmap() or {}
        else:
            one, cmap = cjk_source, cjk_cmap
        try:
            added, missing = merge_into(path, one, cmap, wanted)
        except RuntimeError:
            log("IXRGEN warn %s 不是 glyf 轮廓（CFF 暂不支持），跳过" % path.name)
            report["sections"].append({"name": name, "status": "not-glyf"})
            continue
        report["added"] += added
        report["missing"] += len(missing)
        report["fonts"].append({"name": path.name, "added": added, "missing": len(missing),
                                "missing_list": ["U+%04X" % cp for cp in missing[:20]]})
        if getattr(args, "merge_glyphs", ""):
            try:
                extra = merge_extra_glyphs(path, args.merge_glyphs, wanted)
                report["added"] += extra["added"]
                report["merge_glyphs"] = report.get("merge_glyphs", 0) + extra["added"]
            except SystemExit as exc:
                log("IXRGEN error reason=--merge-glyphs 失败：%s" % (exc,))
                raise
            except Exception as exc:  # noqa: BLE001
                log("IXRGEN error reason=--merge-glyphs 失败（%s）：%s" % (path.name, exc))
                raise
        for sec_name in by_name[name]:
            report["sections"].append({"name": sec_name, "font": name, "status": "ok"})

    # 产物中所有 ttf 都要补字形，包括 ixr_addons 自带的字体；
    # 已按 fonts.ltx 处理的不重复，CFF 轮廓跳过并记账。
    # 被 fonts.ltx **任何**段引用过的字体都算"受管"（哪怕分区把它跳过了）——
    # 否则分区用例里 letterica（size=16 被跳过）会被额外字体那一遍偷偷合并。
    all_names = {str(sec["kv"].get("name", "")) for sec in sections.values()}
    all_names |= set(by_name)
    other_needs_merge = {name for name, _ in _other_language_missing(out, lang)}
    processed: set[str] = set()
    for n in all_names:
        if not n:
            continue
        if n.lower().endswith(FONT_EXTS):
            processed.add(str(out_fonts / n))
        for ext in FONT_EXTS:
            processed.add(str(out_fonts / (n + ext)))
    extra_fonts = 0
    if not args.no_extra_fonts and not args.fonts_only:
        def _skip_extra(path_: Path) -> bool:
            """别把汉字灌进**别的语言**的字体树 / 编辑器字体（体积翻倍且没意义）。
            addon 里的 ttf 一律照收（那才是用户问的"额外字体"）。"""
            # 显式提供 --merge-glyphs 时所有 ttf 都要补字形，不再按语言跳过
            if getattr(args, "merge_glyphs", ""):
                return False
            parts = [x.lower() for x in path_.relative_to(out).parts]
            if "ixr_addons" in parts:
                return False
            if "fonts" in parts:
                idx = parts.index("fonts")
                if idx + 1 < len(parts):
                    sub = parts[idx + 1]
                    if sub in ("editors",):
                        return True
                    if sub != lang.lower() and sub not in other_needs_merge:
                        return True
            return False

        for path in _all_fonts(out):
            if str(path) in processed:
                continue
            if _skip_extra(path):
                continue
            try:
                added, missing = merge_into(path, cjk_source, cjk_cmap, wanted)
            except RuntimeError:
                report["sections"].append({"name": str(path.relative_to(out)),
                                           "status": "not-glyf"})
                continue
            extra_fonts += 1
            report["added"] += added
            report["missing"] += len(missing)
            if getattr(args, "merge_glyphs", ""):
                extra = merge_extra_glyphs(path, args.merge_glyphs, wanted)
                report["added"] += extra["added"]
                report["merge_glyphs"] = report.get("merge_glyphs", 0) + extra["added"]
            report["fonts"].append({"name": str(path.relative_to(out)), "added": added,
                                    "missing": len(missing),
                                    "missing_list": ["U+%04X" % cp for cp in missing[:20]]})
        if extra_fonts:
            log("IXRGEN 额外字体：%d 个（addon 里的 ttf）也补了字形" % extra_fonts)
    report["extra_fonts"] = extra_fonts

    # 对产物中每个 ttf 复扫最终 cmap，按最终文件统计缺字
    added_by_name = {}
    for entry in report["fonts"]:
        one = str(entry.get("name", ""))
        added_by_name[one] = int(entry.get("added", 0))
        added_by_name[one.split("/")[-1]] = int(entry.get("added", 0))
    final_fonts = []
    total_missing = 0
    missing_union: set[int] = set()
    for path in _all_fonts(out):
        if not _font_is_relevant(path, out, out_fonts, args):
            continue
        try:
            cmap = TTFont(str(path), fontNumber=0, recalcBBoxes=False,
                          recalcTimestamp=False).getBestCmap() or {}
        except Exception as exc:  # noqa: BLE001
            log("IXRGEN warn 复扫字体失败（%s）：%r" % (path.name, exc))
            continue
        miss = [cp for cp in required if cp not in cmap]
        rel = path.relative_to(out).as_posix()
        final_fonts.append({"name": rel, "added": added_by_name.get(rel, added_by_name.get(path.name, 0)),
                            "missing": len(miss),
                            "missing_list": ["U+%04X" % cp for cp in miss[:20]]})
        total_missing += len(miss)
        missing_union.update(miss)
    report["fonts"] = final_fonts
    # 面向用户的缺字数按**码位去重**统计；per-font 总和单独保留。
    report["missing"] = len(missing_union)
    report["missing_total"] = total_missing
    report["missing_cps"] = ["U+%04X" % cp for cp in sorted(missing_union)]
    report["fonts_scanned"] = len(final_fonts)
    warnings = _other_language_warnings(out, lang)
    if warnings:
        report["warnings"] = warnings
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description="IX-Ray 语言包生成（fonttools 外部助手）")
    ap.add_argument("--pack", required=True)
    ap.add_argument("--on-missing", choices=("fail", "warn"), default="warn",
                    help="缺字策略：fail=不出包（默认由 --font-pack 传入）；warn=继续")
    ap.add_argument("--require-full-cyrillic", action="store_true",
                    help="缺字统计也要求 U+0400..U+04FF 的扩展西里尔（默认只要求常用俄文）")
    ap.add_argument("--force", action="store_true",
                    help="允许覆盖已有非空输出目录（默认拒绝，防止误删用户目录）")
    ap.add_argument("--no-extra-fonts", action="store_true",
                    help="不处理 addon 里自带的 ttf（默认会一并补字形）")
    ap.add_argument("--no-texts", action="store_true",
                    help="只产字体，不把「文本 XML」写进产物（默认会写，汉化包必须带文本）")
    ap.add_argument("--fonts-only", action="store_true",
                    help="只产字体（不照抄参照包）；默认是整包照镜子＋换字体/文本")
    ap.add_argument("--full-pack", action="store_true",
                    help="兼容参数，等同默认：整包为基底")
    ap.add_argument("--font", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--lang", default="", help="只处理这一个语言（默认：包里的 primary lang）")
    ap.add_argument("--langs", default="", help="多个语言（逗号分隔；需 --split-output）")
    ap.add_argument("--all-langs", action="store_true", help="包里有几个语言就出几份")
    ap.add_argument("--split-output", action="store_true",
                    help="多语言时输出到 <out>/<lang>/")
    ap.add_argument("--text-root", action="append", default=[])
    ap.add_argument("--charset-file", default="",
                    help="C++ extract_chars 导出的码位表（产品路径；给了就不再扫 XML）")
    ap.add_argument("--plan", default="")
    ap.add_argument("--sizes", default="")
    ap.add_argument("--merge-glyphs", default="",
                    help="额外源字体：把 target 缺的字形按字形级合并（只增不改）")
    args = ap.parse_args()

    pack = Path(args.pack)
    font = Path(args.font)
    if not pack.is_dir():
        log("IXRGEN error reason=参照包不存在：%s" % pack)
        return 1
    if not font.is_file():
        log("IXRGEN error reason=中文字体不存在：%s" % font)
        return 1
    gd = pack / "gamedata" if (pack / "gamedata").is_dir() else pack
    if not (gd / "configs" / "fonts.ltx").is_file():
        log("IXRGEN error reason=不是字体包（缺 configs/fonts.ltx）：%s"
            % (gd / "configs" / "fonts.ltx"))
        return 1

    langs: list[str] = []
    if args.all_langs:
        langs = detect_langs(pack)
    elif args.langs:
        langs = [s.strip() for s in args.langs.split(",") if s.strip()]
    elif args.lang:
        langs = [args.lang]
    elif (pack / "_xrkit_profile.json").is_file():
        # 产物带有 _xrkit_profile.json 时以其语言为准，该文件由 --ori-tree 扫描生成
        try:
            prof = json.loads((pack / "_xrkit_profile.json").read_text(encoding="utf-8"))
            langs = [prof["lang"]]
            log("IXRGEN profile：采用产物内 profile 的语言 %s（证据 %s）"
                % (prof["lang"], prof.get("lang_source", "?")))
        except Exception as exc:
            log("IXRGEN warn profile 读不出来，回落到自扫：%r" % (exc,))
            langs = []
    if not langs:
        # 不静默回退 rus：优先 localization.ltx，其次唯一的 text/<lang> 目录；
        # 两者都没有则留空，由后续错误提示用户选择。
        lang = ""
        loc = gd / "configs" / "localization.ltx"
        if loc.is_file():
            sec = parse_ltx(loc).get("string_table", {})
            if sec and sec["kv"].get("language"):
                lang = sec["kv"]["language"]
        if not lang:
            text_root = gd / "configs" / "text"
            names = sorted(p.name for p in text_root.glob("*") if p.is_dir()) \
                if text_root.is_dir() else []
            if len(names) == 1:
                lang = names[0]
        langs = [lang] if lang else []
    if not langs:
        log("IXRGEN error reason=包内没有可识别的语言目录（fonts/<lang>）")
        return 1
    if len(langs) > 1 and not args.split_output:
        log("IXRGEN error reason=多语言必须加 --split-output（否则会互相覆盖）")
        return 1

    cjk_source = TTFont(str(font), fontNumber=0)
    cjk_cmap = cjk_source.getBestCmap() or {}
    reports = []
    for lang in langs:
        rep = build_one(args, lang, cjk_source, cjk_cmap)
        reports.append(rep)
        log("IXRGEN 语言 %s：字形 +%d，缺字 %d，状态 %s"
            % (lang, rep.get("added", 0), rep.get("missing", 0), rep.get("status")))
        for warning in rep.get("warnings", []):
            log("IXRGEN 警告（%s）：%s" % (lang, warning))
    total = {"langs": langs, "reports": reports,
             "added": sum(r.get("added", 0) for r in reports),
             "missing": sum(r.get("missing", 0) for r in reports)}
    log("IXRGEN " + json.dumps(total, ensure_ascii=False))
    # 报告含 error 时返回非零；缺字仍返回 0，但状态标记为 ok_with_missing
    if any(r.get("status") == "error" for r in reports):
        return 1
    for r in reports:
        if r.get("missing", 0) > 0 and r.get("status") == "ok":
            r["status"] = "ok_with_missing"
    return 0


if __name__ == "__main__":
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    raise SystemExit(main())
