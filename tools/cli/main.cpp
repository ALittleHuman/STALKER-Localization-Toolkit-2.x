// xrkit_cli —— 引擎命令行外壳。
//
// 设计口径：
//   引擎判据通过黑盒命令行驱动，覆盖启动、冻结态和大包场景；黄金语料差分、
//   性能基线和真启动锁都从外部调用。
//
// 退出码是判据的一部分：
//   0 = 通过；1 = 有失败；2 = 显式跳过（未实现）；3 = 什么都没做
//       （用法错误，或写盘守卫/待确认拒绝：输出已存在、需要显式指定源编码，理由在该动作那一行）。
//   2 不能与 0 混同，门禁必须把 2 记入「本次未覆盖」。
//   3 的双语义由 tests/check_cli_exit_codes.py 枚举并钉住。

#include "xrkit/engine/font/xml_bytes.h"
#include "xrkit/core/check.h"
#include "xrkit/core/log.h"
#include "xrkit/core/case_fold.h"
#include "xrkit/core/path.h"
#include "xrkit/core/atomic_write.h"
#include "build_cmd.h"
#include "version_store_check.h"
#include "xrkit/core/build_version.h"
#include "xrkit/core/sha256.h"
#include "xrkit/core/theme.h"
#include "xrkit/core/version.h"
#include "xrkit/core/plugin_update.h"
#include "xrkit/core/http.h"
#include "xrkit/core/runtime.h"
#include "xrkit/engine/engine.h"
#include "xrkit/engine/fs/db.h"
#include "xrkit/engine/fs/extract_tree.h"
// 链接和 junction 判断与解包路径共用同一份实现
#include "xrkit/engine/fs/link_check.h"
#include "xrkit/engine/text/case_fold.h"
#include "xrkit/engine/fs/lzhuf.h"
#include "xrkit/engine/fs/overlay.h"
#include "xrkit/engine/plugin/loader.h"
#include "xrkit/engine/plugin/py_host.h"
#include "xrkit/engine/plugin/registry.h"
#include "xrkit/engine/fs/squashfs.h"
#include "xrkit/engine/font/charset.h"
#include "xrkit/engine/font/glyph.h"
#include "xrkit/engine/font/metrics.h"
#include "xrkit/engine/font/ixr.h"
#include "xrkit/engine/font/langpack.h"
#include "xrkit/engine/font/distribution.h"
#include "xrkit/engine/font/render.h"
#include "xrkit/engine/font/resample.h"
#include "xrkit/engine/text/batch.h"
#include "xrkit/engine/text/convert.h"
#include "xrkit/engine/text/encoding.h"
#include "xrkit/engine/text/extract.h"
#include "xrkit/engine/text/extract_pack.h"
#include "xrkit/engine/text/langpack.h"
#include "xrkit/engine/text/ori.h"
#include "xrkit/engine/text/sniff.h"
#include "xrkit/engine/third_party_probe.h"
#include "xrkit/engine/video/ffmpeg.h"
#include "xrkit/engine/video/probe_text.h"
#include "xrkit/engine/video/transcode.h"
#include "xrkit/engine/xml/compare.h"
#include "xrkit/engine/font/xml_bytes.h"
#include "xrkit/engine/xml/dirdiff.h"
#include "xrkit/engine/patch/patch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <regex>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

constexpr int kExitOk = 0;
[[maybe_unused]] constexpr int kExitFail = 1;
// 2 = "没出错，但结论不是正常路径"：`--bench` 未实现；`--sniff` **低置信**（纯猜/无证据）。
constexpr int kExitSkip = 2;
constexpr int kExitUsage = 3;

// Windows 上 char** argv 按 ANSI 代码页转换，西里尔和中文路径会被破坏。
// 因此入口使用 wmain，内部统一 UTF-8，进出路径显式转换。
std::filesystem::path path_from_utf8(const std::string& s) {
    return xrkit::core::path_from_utf8(s);
}

std::string path_to_utf8(const std::filesystem::path& p) {
    return xrkit::core::path_to_utf8(p);
}

std::vector<uint8_t> read_all(const std::string& path) {
    std::ifstream in(path_from_utf8(path), std::ios::binary);
    if (!in) return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

std::vector<uint8_t> read_all_path(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

// 按魔数判容器：hsqs（小端）/ sqsh（大端）= SquashFS，其余按 DB 处理
bool is_squashfs_head(const std::string& path) {
    std::ifstream in(path_from_utf8(path), std::ios::binary);
    if (!in) return false;
    char head[4] = {};
    in.read(head, 4);
    if (in.gcount() != 4) return false;
    return std::memcmp(head, "hsqs", 4) == 0 || std::memcmp(head, "sqsh", 4) == 0;
}

// 空目录统计：收集阶段只收文件，空目录不会进包，需报数避免静默丢失。
// 需要打包目录时使用显式 --pack-dirs；entries 中的 rel 使用 '/' 分隔。
int count_empty_dirs(const std::vector<std::pair<std::string, bool>>& entries) {
    std::set<std::string> with_files;
    for (const auto& item : entries) {
        if (item.second) continue;   // 目录
        for (size_t pos = item.first.rfind('/'); pos != std::string::npos;) {
            with_files.insert(item.first.substr(0, pos));
            if (pos == 0) break;
            pos = item.first.rfind('/', pos - 1);
        }
    }
    int empty = 0;
    for (const auto& item : entries) {
        if (item.second && with_files.count(item.first) == 0) ++empty;
    }
    return empty;
}

// ═══ 动作规格表（单一真源：--help / --help <动作> / --actions --json 都从它渲染）═══
struct ActionSpec {
    const char* name;
    const char* summary;
    const char* args;
    const char* reads;
    const char* writes;
    const char* exits;
    const char* tech;
    const char* caps;
    const char* example;
    const char* related;
};

const ActionSpec kActionSpecs[] = {
    {"--snapshot", "文件级 manifest（追更第一步）",
     "<根目录> <out.json>", "根目录（只读）", "out.json",
     "0=成功｜1=出错｜3=用法错误",
     "rel/kind/size/mtime/sha256 + JSGME 行序；无时间戳 ⇒ 两次跑逐字节一致",
     "全文件类型；不做文本解析",
     "xrkit_cli --snapshot old/ old.json", "--diff-snapshot, --track"},
    {"--diff-snapshot", "只比 manifest（追更第二步）",
     "<原.json> <新.json>", "两份 json（只读）", "无（只打印）",
     "0=成功（有变化也 0）｜1=出错｜3=用法错误",
     "added/removed/modified/jsgme_changed/changed；不读文件内容",
     "文件级；文本变化看 --track",
     "xrkit_cli --diff-snapshot old.json new.json", "--snapshot, --track"},
    {"--track", "追更新：文件级预筛 + 条目级文本对比",
     "<baseline_dir> <current_dir> <out_dir> [--baseline baseline.json] [--rehash]",
     "baseline_dir（只读）· current_dir（只读）· baseline.json（可选，只复用已有 sha）",
     "out_dir/report.json · out_dir/changed/*.tsv",
     "0=成功（有变化也 0）｜1=出错｜3=用法错误",
     "复用 engine::xml::compare_text（text 口径，不另造 diff）；XML 永远现算；--baseline 的 size+mtime 双条件+root 指纹；--rehash 忽略缓存",
     "仅 .xml 有条目级；.ltx/.script/.txt 只到文件级（运行时打 caps 行）",
     "xrkit_cli --track old/ new/ out/ --baseline old.json",
     "--snapshot, --diff-snapshot, --xml-compare-dirs"},
    {"--xml-compare-dirs", "XML 目录对比（逐行/CSV/详情）",
     "<目录A> <目录B> [--mode stats|text] [--enc-a X] [--enc-b Y]",
     "两个目录（只读）", "无（只打印）",
     "0=成功｜1=出错｜3=用法错误",
     "默认 stats 只比 ID 集合与文件数；找文本改动必须 --mode text",
     "只比 .xml；其它类型不在扫描范围",
     "xrkit_cli --xml-compare-dirs old/ new/ --mode text",
     "--track, --extract-text"},
    {"--font-size-patch", "IX-Ray 矢量字号补丁（只改 fonts.ltx 的 size）",
     "<参照包> <offset> <输出目录>",
     "参照包（只读）", "输出目录", "0=成功｜1=出错｜3=用法错误",
     "只改显式 `size = N`；继承段跟随父段；TTF 是矢量，不重烘",
     "仅 IX-Ray 矢量 fonts.ltx；位图字号补丁走 --font-pack --patch-offsets",
     "xrkit_cli --font-size-patch <参照包> -3 <输出目录>", "--font-pack"},
    {"--font-pack", "汉化包生成主入口（按段表来源选 writer）",
     "--ref <参照包|builtin> --text-root <译文根|包根> [--font <TTF>] --out <目录> [--game SoC|ClS|CoP] [--lang rus] [--langs rus] [--on-missing fail|warn] [--font-weight 700] [--require-full-cyrillic] [--merge-glyphs <源TTF>] [--patch-offsets 3,-1] [--jsgme --jsgme-name <名>]（`--jsgme-category` 已废弃：JSGME 只认 MODS 下一层）",
     "参照包（--ref 目录时，只读）· 译文根（只读）· 字体（只读）", "输出目录",
     "0=成功｜1=出错｜3=用法错误",
     "--ref 目录 ⇒ 扫描参照 fonts.ltx（source=ref，矢量 writer）；--ref builtin ⇒ 内置模板（source=builtin，位图 writer）；缺字策略 --on-missing；--text-root 可用包根/gamedata/configs/text/<lang> 或文本目录；",
     "IXR 必须给参照包（无内置模板）；SoC/ClS/CoP 可用 builtin；--merge-glyphs 仅矢量有效（位图传了报错）；--font 省略时自动找 NotoSansSC-VF/微软雅黑",
     "推荐：xrkit_cli --font-pack --ref builtin --text-root <包根> --out <更新目录> --langs rus --jsgme --jsgme-name 汉化 --patch-offsets 7（省略 --font 自动找 NotoSansSC，默认粗体 wght=700）",
     "--langpack-scan, --font-sample"},
    {"--extract-pack", "提取编排：根 scripts + configs/scripts + gameplay（CLI/GUI 同一份）",
     "<源根> <输出根> [--no-language-pack] [--no-rewritten]",
     "源根（只读）", "输出根", "0=成功｜1=出错｜3=用法错误",
     "语言包收集/文本表合并/无文本跳过都由引擎统一实现；空成果退 1",
     "源根需含 configs|config；单目录低层入口仍是 --extract-text（也接受游戏根/addons 根）",
     "xrkit_cli --extract-text <游戏根|addons根> out/",
     "--extract-text, --langpack-build"},
    {"--extract-text", "把译文树的文本抽成对照表",
     "<源目录> <输出目录> [--prefix p] [--id-prefix p] [--clean]",
     "源目录（只读）", "输出目录",
     "0=成功｜1=出错｜3=用法错误",
     "容器/散装都走同一套扫描；输入可为 scripts/gameplay 本身，或游戏根/addons 根（递归找子树、保留相对路径）",
     "文本 XML；非文本 XML 不处理",
     "xrkit_cli --extract-text <游戏根|addons根> out/",
     "--langpack-scan"},
    {"--langpack-scan", "认出语言包的语言槽与资源",
     "<汉化包或目录>", "包/目录（只读）", "无（只打印）",
     "0=成功｜1=出错｜3=用法错误",
     "识别 gamedata/configs/text/<lang> 槽位与字体/贴图资源",
     "不解包、不改文件",
     "xrkit_cli --langpack-scan 汉化包/",
     "--extract-text"},
};

static const char* const kRecipes =
    "【追更新】（全程只读源；产物落临时目录）\n"
    "  1) --snapshot <原根> baseline.json\n"
    "  2) --snapshot <新根> new.json\n"
    "  3) --diff-snapshot baseline.json new.json         ← 先看哪些文件变了\n"
    "  4) --track <原根> <新根> out --baseline baseline.json ← 再看每个文件哪几条文本变了\n"
    "  5) --langpack-scan <汉化包>                       ← 认语言槽/资源\n"
    "  6) --xml-compare-dirs <原> <新> --mode text       ← 双原校对（必须 text）\n"
    "\n"
    "【坑位】\n"
    "  · 路径含中文/西里尔：当前版本已修；早期版本会报\"不是目录\"\n"
    "  · --only 清单：每行一个**包内路径**（正斜杠、大小写敏感）；UTF-8 BOM 会剥，`\\` 会转 `/`，\n"
    "    前导 `./` 会去掉；空清单 = 拒绝（不等于全部）。最稳妥：直接复制 `--dump` 输出的路径。\n"
    "  · 编码名：用 windows-1251，不是 cp1251\n"
    "  · --track 默认只做 .xml 的条目级；.ltx/.script/.txt 只报文件级\n"
    "  · 不做 --strip-prefix：--pack-layout 已覆盖\"剥前缀再摆盘\"；不提供第二条路径\n"
    "  · 追更的页面等价入口：文本工具页的「XML 对比」——模式要切「ID 文本对比」（默认 stats 不比文本）\n";

const ActionSpec* find_action_spec(const std::string& name) {
    for (const ActionSpec& s : kActionSpecs) {
        if (name == s.name) return &s;
    }
    return nullptr;
}

std::string json_escape_basic(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}

void print_actions_json() {
    std::cout << "{\"schema\":1,\"actions\":[";
    bool first = true;
    for (const ActionSpec& s : kActionSpecs) {
        if (!first) std::cout << ",";
        first = false;
        std::cout << "{\"name\":\"" << json_escape_basic(s.name)
                  << "\",\"summary\":\"" << json_escape_basic(s.summary)
                  << "\",\"args\":\"" << json_escape_basic(s.args)
                  << "\",\"reads\":\"" << json_escape_basic(s.reads)
                  << "\",\"writes\":\"" << json_escape_basic(s.writes)
                  << "\",\"exit\":\"" << json_escape_basic(s.exits)
                  << "\",\"tech\":\"" << json_escape_basic(s.tech)
                  << "\",\"caps\":\"" << json_escape_basic(s.caps)
                  << "\",\"example\":\"" << json_escape_basic(s.example)
                  << "\",\"related\":\"" << json_escape_basic(s.related) << "\"}";
    }
    std::cout << "],\"schema_note\":\"spec 逐步扩：未列出的动作仍可直接用，但还没有结构元数据\"}\n";
}

void print_action_detail(const ActionSpec& s) {
    std::cout << s.name << " " << s.args << "\n"
              << "  做什么   " << s.summary << "\n"
              << "  读       " << s.reads << "\n"
              << "  写       " << s.writes << "\n"
              << "  退出码   " << s.exits << "\n"
              << "  技术特性 " << s.tech << "\n"
              << "  能力边界 " << s.caps << "\n"
              << "  示例     " << s.example << "\n"
              << "  相关     " << s.related << "\n";
}
void print_usage() {
    std::cout
        << kRecipes << "\n" << "xrkit_cli —— STALKER 汉化工具集 2.0 引擎命令行\n"
           "\n"
           "用法: xrkit_cli <动作> [选项]\n"
           "\n"
           "动作:\n"
           "  --selftest      跑内置自检（ASCII 收尾行: SELFTEST pass=N fail=M）\n"
           "  --bench         跑性能基线（未实现时输出 BENCH skip ... 并返回 2）\n"
           "  --themecheck    检查主题令牌（两套模式 × 颜色/字体/px/user.ltx 语义；ASCII 收尾行）\n"
           "  --dump <文件> [DB格式]   导出解析结果（SquashFS 条目表 或 DB 条目表 TSV）\n"
           "  --extract <源> <内部路径> <输出> [DB格式]   提取单个文件（进程内解压）；输出已存在时拒绝，加 [--force] 覆盖\n"
           "  --unpack-tree <镜像> <输出根> [--only <清单文件>] [--verify-readback]\n"
           "                                              整树导出（**原样摊开**：条目直接落在输出根下；\n"
           "                                              只认 SquashFS；安全路径 + 原子写；空清单＝拒绝）\n"
           "                                              --verify-readback：写后校验回到**读回逐字节复核**\n"
           "                                              （默认是「边写边算哈希」＝一遍 I/O，不读回；\n"
           "                                              那条路少一次读盘，真机 14.9k 文件上省 ≈ 18 s）\n"
           "  --unpack-package <包|目录> [输出根] [--only <清单文件>] [DB格式]\n"
           "        （**输出根可省**：省略 ⇒ 与 GUI 同一条引擎规则 —— 第一个源所在目录；没有源 ⇒ 当前目录）\n"
           "                                              **与 GUI「解包」等价**：任何包类型（SquashFS +\n"
           "                                              DB 六格式）或一个目录（递归找包）；落点＝包名去扩\n"
           "                                              展名、磁盘父目录不进产物、包内已自带同名壳不叠一层\n"
           "                                              （与 GUI 共用同一份落点实现）\n"
           "  --pack-db <输出> <格式> <输入目录>          按目录打包 DB（逐字节对拍用；输出已存在时拒绝，加 [--force] 覆盖；重名默认只警告，加 [--strict] 拒绝）\n"
           "  --pack-sqfs <输出> <输入目录> [--pack-dirs] [--compressor <xz|gzip>]\n"
        "      自写 SquashFS 封包（**默认 xz**，与参照实现逐字节一致；gzip 需显式指定）。\n"
        "      其余压缩器（lzo/lz4/zstd）未实现 —— 明确拒绝，不静默回落。\n"
           "  --decode-text <输入> <输出> [--force]      六编码链解码（把正文写成 UTF-8；对拍用）。\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "  --codec-lossy <decode|encode> <编码> <输入> <输出> [--force]\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "                                              有损编解码（Python errors=replace；对拍用）\n"
           "  --codec-lossy <decode|encode> <编码> <输入> strict <输出>\n"
           "                                              严格语义（decode_strict / encode_strict；判据用）\n"
           "  --codec-encode-table                        big5/shift_jis/euc-kr 反向编码表整表导出（对拍用）\n"
           "  --decl-fix <输入> <目标编码> <输出> [--force]\n"
           "                                              XML 声明规范化（对拍用）。\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "  --sniff <输入> <输出> [--encoding <手动指定>] [--force]\n"
           "                                              判定链（六步）判定 + 解码（对拍用）；\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "  --ui-scale-probe                            读 user.ltx 的 [theme] scale（只读；判据用）\n"
           "  --extract-text <源目录> <输出目录> [--prefix p] [--id-prefix p] [--lang rus] [--clean]\n"
           "                                              文本提取（scripts/gameplay 本身，或游戏根/addons 根；根模式保留相对树，\n"
           "                                              文本表落在 gamedata/configs/text/<lang>/）\n"
           "  --text-plan <源目录> <输出目录>              文本提取的请求守卫（7.1 文件夹名 / 7.5 覆盖源目录）\n"
           "                                              目录里只放坏 init 夹具 DLL，按 owner 逐容器断言零残留）\n"
           "  --status-line [--module-subset <a,b,c>]    引擎状态行（模块计数**从模块表算出来**，不是常量自报）。\n"
           "                                              --module-subset 把「当前用到的模块集」收窄（诊断用；\n"
           "                                              给空串 ⇒ 一块都不生效，判据据此证明那一串会跟着变）\n"
           "  --video-plan                                视频转码 argv + 摘要（PLAN/PLANSUM；对拍用）\n"
           "  --video-probe <ffprobe-json 文件>           视频参数解析（对拍用）\n"
           "  --video-encoders <ffmpeg -encoders 输出>    可用编码器解析（对拍用）\n"
           "  --video-output-check <源> <参考OGM|-> <输出>  输出目标守卫（argv 恒带 -y：输出=源/参考\n"
           "                                              或已存在时必须能判出来，不许静默覆盖）\n"
           "  --glyph-dump <字体> <字号> <输出> [字符集文件]  导出 FreeType 栅格（与 Pillow 对拍）\n"
           "  --font-metrics <输出>                       导出字库几何/宽度表（对拍用）\n"
           "  --font-render <字体> <字号> <x2> <fmt> <字符集文件> <输出前缀> [--force]\n"
           "                                              DDS+ini 两个产物已存在时**拒绝覆盖**，\n"
           "                                              确认要覆盖请加 --force\n"
           "                                              渲染一个字号的 DDS + ini（逐字节对拍）\n"
           "  --resample-dump <输入raw> <源宽> <源高> <目标宽> <目标高> <输出raw> [--force]\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "                                              Pillow LANCZOS 重采样（与 Pillow 对拍）\n"
           "  --extract-chars <xml目录> [输出文件] [--no-full-cyrillic] [--force]\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "                                              字符集提取（每行一个十六进制码位）\n"
           "  --convert-batch <源> <输出目录> <源编码> <目标编码> [--ext .xml] [--no-recursive]\n"
           "                  [--backup] [--exclude <模式>]\n"
           "                  批量编码转换（与内置 convert 页同一个引擎实现；判据对拍用它）\n"
           "  --font-pack --ref <参照包|builtin> --text-root <译文根|包根> [--font <TTF>] --out <目录>\n"
           "                     [--font-weight 700]  可变字体 wght 轴（100..900；静态字体忽略）\n"
           "                     [--game SoC|ClS|CoP] [--langs rus] [--suffix s] [--offset n]\n"
           "                     [--only-size 11,14] [--on-missing fail|warn] [--require-full-cyrillic]\n"
           "                     [--patch-offsets 7]  base=标准字号；每个 offset 生成一个只含 DDS/INI 的补丁\n"
           "                     [--merge-glyphs <源TTF>]  仅矢量路径：把源字体缺的字形合并进 target（只增不改）\n"
           "                     [--force] [--jsgme] [--jsgme-name <名>]\n"
           "                     推荐（默认字体 + JSGME + 字号补丁）：\n"
           "                       --text-root <包根> --langs rus --jsgme --jsgme-name 汉化 --patch-offsets 7\n"
           "                     --text-root 会自动识别包根/gamedata/configs/text/<lang>/文本目录；\n"
           "                     包根模式会把 scripts/ 和 configs/gameplay/ 一并带进成品。\n"
           "                     --jsgme + --patch-offsets 现在可同用：base 与“字号+N”各是一个 MOD。\n"
           "                     JSGME 成品：<out>/MODS/<名>/{gamedata,...} + <out>/JSGME.exe/.lng\n"
           "  --font-size-patch <参照包> <offset> <输出目录>\n"
           "                                              只改 fonts.ltx 的 size（IX-Ray 矢量）\n"
           "  --extract-pack <源根> <输出根> [--no-language-pack] [--no-rewritten]\n"
           "                                              提取编排：根 scripts + configs/scripts + gameplay\n"
            "  --langpack-collect <松散树> <输出根> [--lang rus,eng] [--overwrite]\n"
           "                                              从已解包树收敛语言包（结构规则扫描；默认所有语言）\n"
           "  --langpack-build <文本目录> <提取产物|-> <输出根> [--lang L] [--overwrite] [--pack-layout]\n"
            "                                              选项 pack-layout：产出 gamedata/configs/text/<lang>/ 标准布局\n"
            "                                              装配标准语言包（空表写成 <string_table></string_table>）\n"
           // --build-package 已实现且已登记到帮助动作表。
           //   用法与 run_build_package()、build_cmd.h 契约一致：
           //   <version.json> <版本> <标记> <序号>（版本口径只有 version.json 一处）。
           "  --build-package <version.json> <版本> <标记> <序号>\n"
           "                                              构建 + 打包（GUI 的「构建」按钮走的就是本动作；\n"
           "                                              只此一份实现 —— GUI 只是调它，不自己拼参数）\n"
           "  --plugin-update <plugins> <target> <staged> <key> <transaction> <apply|activate|commit|rollback|recover-ok|recover-fail>\n"
           "                  插件更新事务（插件管理器用）\n"
           "  --http-get <url> [out]\n"
           "                  HTTP 取文本（宿主自检与更新链用；走系统代理/证书）\n"
           "  --http-download <url> <out>\n"
           "                  HTTP 下载到文件（同上）\n"
           "  --python-host   起一次 CPython 插件宿主并打印状态（插件改装 P2；\n"
           "                  `--python-home <目录>` 可显式指定发行包自带的 python/）\n"
           "  --python-restart-probe\n"
           "                  宿主重启探针：起来 → 关掉 → 再起来，断言第二次**明确拒绝**\n"
           "                  （Py_FinalizeEx 之后不支持重启）\n"
           "  --loose-entries <根目录>\n"
           "                  散装层条目表探针（链接只作条目、不递归；有上限）\n"
           "  --case-fold-probe\n"
           "                  小写折叠探针：从 stdin 逐行读，报 `FOLD <原文hex> <表查找hex> <排序键hex>`\n"
           "                  （口径＝本机 CPython `str.lower()`；判据穷尽逐码位对账）\n"
           "  --py-plugins [目录]\n"
           "                  Python 插件加载链：起宿主 → 扫 `*.py` → `register(api)` →\n"
           "                  进注册表 → **真消费一次**（调 fs 工具栏那条命令）→ 逐条报账\n"
           "  --py-plugins-scan [目录]\n"
           "                  **纯静态**清单：ast 解析 `PLUGIN_INFO`（**不 import 插件**），输出\n"
           "                  `PYPLUGINSCAN-JSON` ＋ 禁用清单；独立插件管理器用这条\n"
           "  --ui-facade     控件门面能力表：打印 `xrkit` 模块**实际暴露**的名字（判据与预期表对账，\n"
           "                  多一个即红）＋ 门面可用性（无 GUI 进程里 available=0 且给出理由）\n"
           "  --py-plugin-call [目录] [JSON]\n"
           "                  **无界面**调用插件的非 UI 入口：插件导出 `headless(api, args)`，\n"
           "                  结果以 `PYPLUGINCALL result=<json>` 一行交回（门禁判「产物逐字节\n"
           "                  一致」走这条，因为它不需要界面）\n"
           "  --version       打印版本\n"
           // 帮助动作表补齐已实现动作；判据要求每个 action 名都出现在 --help 中。
           "  --write-version <版本> <标记> <序号>   只写 version.h/.rc（发包驱动用；不打包）\n"
           "  --version-store [--set] [--list] ...\n"
           "                  版本号存储（读/写/列举；只读模式不带 --set）\n"
           "  --exe-version [文件]                        现读 exe 的 VERSIONINFO（判据用）\n  --sha256 <文件>                             算文件 SHA-256（打包链唯一哈希实现）\n"
           "  --lzhuf <decode|encode> <输入> <输出> [--force]\n"
           "                                              LZHUF 编解码（可逆域；对拍用）。\n"
           "                                              输出已存在时**拒绝覆盖**，确认要覆盖请加 --force\n"
           "  --xml-stats <目录> [--mode m]                XML 统计模式（行数/ID；与 Python 口径对拍）\n"
           "  --xml-compare <a.xml> <b.xml> [--mode m]     XML 单文件对比（口径对拍）\n"
           "  --xml-compare-dirs <目录A> <目录B> [--mode m]  XML 目录对比（逐行/CSV/详情）\n"
           "  --snapshot <根目录> <out.json>          追更：文件级 manifest（rel/size/sha256 + JSGME 行序）\n"
           "  --diff-snapshot <原.json> <新.json>      追更：只比 manifest（added/removed/modified）\n"
           "  --track <baseline目录> <current目录> <out目录>  追更：manifest 预筛 + 只对 modified 的 xml 跑文本对比\n"
           "  --xml-text <输入> <输出>                     XML 文本规范化（判据用）\n"
           "  --xml-csv-probe <输入> <输出>                 XML CSV 渲染探针（对拍用）\n"
           "  --patch-identify <exe>                       二进制补丁**判定半**（与金标准逐条对拍）\n"
           "  --patch-apply <输入exe> <补丁> <输出exe> [--force]\n"
           "                                              二进制补丁**写盘半**（产物逐字节 == 参照；\n"
           "                                              输出=输入/已存在未 --force 一律拒绝）\n"
           "  --video-probe-text <stderr文件> [size]  解析 `ffmpeg -i` stderr（降级探测 L1/L2 判据）\n"
           "  --video-ffmpeg-probe [工具目录]    视频 ffmpeg 版本探测（打印 version_major / rejected）\n"
           "  --runtime-paths <工具目录>            依赖路由：[runtime] root / @APP@ 解析结果\n"
           "  --langpack-scan <语言包目录>      只读识别：profile/lang/槽位/资源（IX-Ray 生成器「指定」模式的底座）\n"
           "  --font-sample <字体> <文本> <字号> <out.ppm> [wght]   文本样张（预览用；可变字重可给 100..900）\n"
           "  --ori-tree <源目录> <ori 目录> [--lang L] [--clean]\n"
           "                                   整树复制 + 容器内提取 + ori/<容器>/...（文本提取最终规划）\n"
           "  --version       打印版本\n"
           "  --help, -h      本帮助\n"
           "选项:\n"
           "  --plugins <目录> 插件目录（默认 exe 旁边的 plugins/，与 GUI 同一份口径）。\n"
           "                  装了插件 ⇒ 读包的每个入口都过**同一枚解密闸门**（CLI 的动作路径\n"
           "                  以前从不建注册表 ⇒ 加密包会被当普通包读）；被闸门拒绝时\n"
           "                  打印与 GUI **同一条**理由并非零退出。目录不存在/加载失败只记错，\n"
           "                  不阻塞动作（与 GUI 的启动口径一致）。\n"
           "  --python-home <目录>\n"
           "                  CPython 宿主用哪个 Python home（仅 `--python-host` 用；不给则按\n"
           "                  exe 旁 python/ → 系统安装 的顺序解析，口径只有一处）\n"
           "  --verbose, -v   逐条打印自检结果\n"
           "\n"
           "退出码: 0=通过  1=有失败  2=显式跳过（未实现）  3=什么都没做（用法错误或写盘守卫/待确认拒绝：输出已存在、需要显式指定源编码），理由见该动作那一行\n";
}

// 写盘探针的作用域闸门：只有原子写自校验锁会置位，避免影响其他检查。
bool g_atomic_probe_armed = false;

// WriteProbe::record 记录每次原子写实际使用的档位，顺序即调用顺序。
std::vector<xrkit::core::WriteVerify> g_verify_probe_log;

// 自校验锁自带的探针必须有静态存活期，避免悬垂；verify-readback 注入同理。
xrkit::core::WriteProbe make_atomic_selftest_probe() {
    xrkit::core::WriteProbe probe;
    probe.tamper_temp_file = [](const std::string& path_utf8) -> bool {
        if (!g_atomic_probe_armed) return false;
        std::filesystem::path p = xrkit::core::path_from_utf8(path_utf8);
        std::fstream io(p, std::ios::binary | std::ios::in | std::ios::out);
        if (!io) return false;
        io.seekp(0, std::ios::beg);
        const char bad = '\x5A';
        io.write(&bad, 1);
        return static_cast<bool>(io);
    };
    return probe;
}

void register_core_checks(xrkit::core::CheckRegistry& reg) {
    using xrkit::core::CheckContext;
    using xrkit::core::check;

    reg.add("version: 版本串形态合法", [](CheckContext& ctx) {
        const std::string s = xrkit::core::version_string();
        check(ctx, xrkit::core::version_string_is_well_formed(s), "非法版本串: " + s);
        check(ctx, s.rfind("2.0.0", 0) == 0, "主版本不是 2.0.0: " + s);
    });

    reg.add("version: 构建号与版本可组合", [](CheckContext& ctx) {
        const std::string s = xrkit::core::version_with_build();
        check(ctx, s.find('+') != std::string::npos, "缺少构建号分隔符: " + s);
    });

    reg.add("fs: 合并树大小写同一把尺 + 段名归一（R26/R27）", [](CheckContext& ctx) {
        using xrkit::engine::fs::EntryInfo;
        using xrkit::engine::fs::MergeInput;
        using xrkit::engine::fs::MergeTree;
        // R26：只差大小写的两条，在 Windows 上落盘会互相覆盖 ⇒ 树上必须是一个节点，且计数可见
        MergeInput a;
        a.source = "a.zip";
        a.entries.push_back(EntryInfo("Textures/A.dds", false, 1));
        MergeInput b;
        b.source = "b.zip";
        b.entries.push_back(EntryInfo("textures/a.dds", false, 2));
        MergeTree tree = xrkit::engine::fs::build_tree(a);
        const MergeTree other = xrkit::engine::fs::build_tree(b);
        tree.merge(other, 1);
        check(ctx, tree.find("textures/a.dds") != nullptr && tree.find("Textures/A.dds") != nullptr,
              "R26 大小写不同的同名文件落在同一个节点上");
        check(ctx, tree.case_collision_count() >= 1, "R26 碰撞次数可见（至少 1 次）");
        // R27：段尾的 `.`/空格在 Windows 落盘会被吞掉 ⇒ 建树时就该剥掉
        MergeInput weird;
        weird.source = "c.zip";
        weird.entries.push_back(EntryInfo("a. /f.txt", false, 1));
        MergeInput dotted;
        dotted.source = "d.zip";
        dotted.entries.push_back(EntryInfo("./x/y.txt", false, 2));
        const MergeTree t1 = xrkit::engine::fs::build_tree(weird);
        const MergeTree t2 = xrkit::engine::fs::build_tree(dotted);
        check(ctx, t1.find("a/f.txt") != nullptr, "R27 段尾 `.`/空格已剥掉（a.  → a）");
        check(ctx, t2.find("x/y.txt") != nullptr, "R27 `.` 段被丢弃（./x/y.txt → x/y.txt）");
    });

    reg.add("sqfs: 重名可见（batch-3 / 3b）", [](CheckContext& ctx) {
        // 3b 的口径：读侧**接受**重名（官方不查重），但必须报数；索引 first-wins。
        check(ctx, xrkit::engine::fs::duplicate_key("A\\B/./c/") ==
                       xrkit::engine::fs::duplicate_key("a/b/C"),
              "重名键：分隔符/`.`/尾斜杠归一 + 大小写折叠");
        std::vector<xrkit::engine::fs::Entry> entries;
        xrkit::engine::fs::Entry first;
        first.path = "configs/a.ltx";
        xrkit::engine::fs::Entry second;
        second.path = "configs/A.LTX";
        entries.push_back(first);
        entries.push_back(second);
        std::vector<std::pair<std::string, std::string>> dups;
        xrkit::engine::fs::dedupe_entries(entries, &dups);
        check(ctx, entries.size() == 1 && dups.size() == 1 && entries[0].path == first.path,
              "重名条目 first-wins：只留第一条，重复记一条对照");
        std::vector<xrkit::engine::fs::Entry> mixed;
        xrkit::engine::fs::Entry file_entry;
        file_entry.path = "models/x";
        xrkit::engine::fs::Entry dir_entry;
        dir_entry.path = "models/x";
        dir_entry.is_dir = true;
        mixed.push_back(file_entry);
        mixed.push_back(dir_entry);
        std::vector<std::pair<std::string, std::string>> no_dups;
        xrkit::engine::fs::dedupe_entries(mixed, &no_dups);
        check(ctx, mixed.size() == 2 && no_dups.empty(),
              "文件与目录同名**不算**重名（D3）");
    });

    reg.add("case: 路径/名字同一性用 Unicode 折叠（H3b）", [](CheckContext& ctx) {
        // 使用 Unicode 折叠，保证俄文和中文名称的大小写同一性。
        check(ctx, xrkit::core::case_fold_lower("ПРИВЕТ") == "привет",
              "Unicode 小写折叠基本行为");
        check(ctx, xrkit::core::path_equals("C:/ПУТЬ/Файл.ltx", "c:/путь/файл.LTX"),
              "俄文路径的大小写差异应判为同一路径");
        check(ctx, !xrkit::core::path_equals("C:/путь/a.ltx", "C:/путь/b.ltx"),
              "不同文件名不能判同一");
    });

    reg.add("log: 落盘可用、可关闭、内容真写出", [](CheckContext& ctx) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path p = fs::temp_directory_path(ec) / "xrkit_selftest_log.txt";
        fs::remove(p, ec);

        xrkit::core::set_log_file(p.string());
        check(ctx, xrkit::core::log_file_active(), "日志文件没挂上");
        xrkit::core::log(xrkit::core::Level::Info, "selftest-marker");
        xrkit::core::set_log_file("");
        check(ctx, !xrkit::core::log_file_active(), "日志文件没关掉");

        std::ifstream in(p, std::ios::binary);
        const std::string body((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        check(ctx, body.find("selftest-marker") != std::string::npos,
              "落盘内容里找不到刚写的那行");
        fs::remove(p, ec);
    });

    reg.add("log: 正常退出才重置、崩溃保留", [](CheckContext& ctx) {
        int step = 0;
        try {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path dir = fs::temp_directory_path(ec) / "xrkit_selftest_session";
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        const auto write_marker = [&dir](const std::string& log, const std::string& state) {
            std::ofstream out(dir / ".session", std::ios::binary | std::ios::trunc);
            out << log << "\n" << state << "\n";
            out.flush();
        };
        const auto make_log = [&dir](const char* name) {
            const fs::path p = dir / name;
            std::ofstream out(p, std::ios::binary);
            out << "marker\n";
            return xrkit::core::path_to_utf8(p);
        };

        // A：上一轮正常退出 ⇒ 重置（删掉那份日志）
        step = 1;
        {
            const std::string log = make_log("a.txt");
            write_marker(log, "finished");
            const xrkit::core::SessionSweep sweep =
                xrkit::core::sweep_previous_session(xrkit::core::path_to_utf8(dir));
            check(ctx, !sweep.previous_crashed, "正常退出被当成崩溃");
            check(ctx, !sweep.removed_log.empty() &&
                           !fs::exists(xrkit::core::path_from_utf8(log), ec),
                  "正常退出的上一轮日志没被重置");
        }
        // B：上一轮没走到正常退出 ⇒ 改名保留
        step = 2;
        {
            const std::string log = make_log("b.txt");
            write_marker(log, "started");
            const xrkit::core::SessionSweep sweep =
                xrkit::core::sweep_previous_session(xrkit::core::path_to_utf8(dir));
            check(ctx, sweep.previous_crashed, "崩溃现场没被识别");
            check(ctx, !sweep.kept_log.empty() &&
                           fs::exists(xrkit::core::path_from_utf8(sweep.kept_log), ec),
                  "崩溃现场没被保留");
            check(ctx, !fs::exists(xrkit::core::path_from_utf8(log), ec),
                  "原日志还在（应已改名）");
        }
        // C：mark_started 后 mark_finished ⇒ 下一轮按"正常退出"处理
        step = 3;
        {
            const std::string log = make_log("c.txt");
            xrkit::core::mark_session_started(xrkit::core::path_to_utf8(dir), log);
            xrkit::core::mark_session_finished(xrkit::core::path_to_utf8(dir));
            const xrkit::core::SessionSweep sweep =
                xrkit::core::sweep_previous_session(xrkit::core::path_to_utf8(dir));
            check(ctx, !sweep.previous_crashed, "started→finished 之后仍被判成崩溃");
        }
        fs::remove_all(dir, ec);
        } catch (const std::exception& e) {
            check(ctx, false, "case " + std::to_string(step) + " 抛异常: " + e.what());
        }
    });

    reg.add("check: 注册表按登记顺序执行", [](CheckContext& ctx) {
        static std::string trace;
        trace.clear();
        xrkit::core::CheckRegistry local;
        local.add("甲", [](CheckContext&) { trace += "a"; });
        local.add("乙", [](CheckContext&) { trace += "b"; });
        for (const auto& item : local.items()) item.second(ctx);
        check(ctx, trace == "ab", "执行顺序异常: " + trace);
    });

    reg.add("engine: 五个模块都已实现 ⇒ 就绪状态要如实上报", [](CheckContext& ctx) {
        const bool is_ready = xrkit::engine::ready();
        check(ctx, is_ready,
              "五个模块（fs/font/text/xml/video）都已实现，ready() 必须为真（M0 的恒 false 占位已过时）");
        const std::string line = xrkit::engine::status_line();
        check(ctx, line.rfind("engine id=", 0) == 0, "status_line 形态不符: " + line);
        // 模块计数必须由模块表算出，ready 必须由全部模块可运行推导。
        const int used = xrkit::engine::module_count();
        const int on = xrkit::engine::module_ready_count();
        const int all = xrkit::engine::all_module_count();
        const std::string want = "modules=" + std::to_string(on) + "/" + std::to_string(used);
        check(ctx, line.find(want) != std::string::npos,
              "status_line 的模块计数必须与模块表一致（期望 " + want + "，实得: " + line +
                  "）");
        check(ctx, line.find(std::string("ready=") + (is_ready ? "1" : "0")) != std::string::npos,
              "status_line 的 ready 位必须与 ready() 同源，实得: " + line);
        check(ctx, used == all,
              "默认路径下『当前用到的模块数』必须等于『编译进来的模块总数』（实得 " +
                  std::to_string(used) + " / " + std::to_string(all) +
                  "）—— 不等说明模块表被收窄却没走 set_module_subset");
        // 清单逐名核对：六个模块名必须与 `src/engine/` 的目录一一对应
        // （少一个 = 有人加了模块目录却没进模块表；多一个 = 表里写了不存在的模块）。
        const std::vector<std::string> names = xrkit::engine::module_names();
        const char* expected[] = {"fs", "font", "text", "xml", "video", "plugin"};
        for (const char* name : expected) {
            bool found = false;
            for (const std::string& got : names) {
                if (got == name) found = true;
            }
            check(ctx, found, std::string("模块表里缺 ") + name + "（src/engine/ 下确实有这个模块）");
        }
        check(ctx, names.size() == 6,
              "模块表条数应为 6（fs/font/text/xml/video/plugin），实测 " +
                  std::to_string(names.size()));
    });

    // ⑥6.1/6.2 合并语义：**后者为准**，且 `source` 要跟着切到"引擎实际会读到的那一份"。
    // 这条以前是 first-wins（错的）：`sqzy_patch` 里的同名文件永远输给 `sq_base`。
    reg.add("fs: 合并以后者为准，勾选态跟随原节点（⑥6.1）", [](CheckContext& ctx) {
        namespace efs = xrkit::engine::fs;
        // base 包：a.txt / dir/keep.txt / dir/only_base.txt
        // patch 包：a.txt（同名，应赢）/ dir/keep.txt（同名，应赢）/ dir2/ 目录（类型变化）
        const efs::MergeTree base = efs::build_tree({"sq_base",
                                                     {{"a.txt", false},
                                                      {"dir/keep.txt", false},
                                                      {"dir/only_base.txt", false},
                                                      {"swap", false}}});
        const efs::MergeTree patch = efs::build_tree({"sqzy_patch",
                                                      {{"a.txt", false},
                                                       {"dir/keep.txt", false},
                                                       {"swap/x.txt", false}}});

        efs::MergeTree merged = base;
        // 用户先勾过 base 里的 a.txt 与 dir/keep.txt
        merged.toggle_all(false);
        merged.toggle_dir("a.txt", true);
        merged.toggle_dir("dir/keep.txt", true);
        merged.merge(patch, 1);

        const efs::MergeNode* a = merged.find("a.txt");
        check(ctx, a != nullptr && a->source_index == 1, "同名文件没有以后并入的那份为准");
        // 6.1 的"勾选态跟随原节点"：并进来之后，用户之前勾的还要在
        check(ctx, a != nullptr && a->checked, "合并后丢了原来的勾选态");
        const efs::MergeNode* keep = merged.find("dir/keep.txt");
        check(ctx, keep != nullptr && keep->source_index == 1 && keep->checked,
              "目录下同名文件的胜负/勾选态不对");
        const efs::MergeNode* only_base = merged.find("dir/only_base.txt");
        check(ctx, only_base != nullptr && only_base->source_index == 0,
              "只有 base 有的文件被弄丢了");
        // 类型变化（base 里 swap 是文件，patch 里 swap 是目录）⇒ 以后者为准且其子树可用
        const efs::MergeNode* swap = merged.find("swap");
        check(ctx, swap != nullptr && swap->is_dir, "文件→目录的类型变化没以后者为准");
        check(ctx, merged.find("swap/x.txt") != nullptr, "类型变化后新子树没接上");
        // 同名替换计数 = 2 个同名文件 + 1 个类型变化（base 的 swap 是文件、patch 的是目录）。
        // **类型变化也算一次替换** —— 这正是"后者为准"的含义，不是特例。
        check(ctx, merged.conflict_count() == 3,
              "同名冲突计数不对（应为 3，实测 " + std::to_string(merged.conflict_count()) + "）");
        check(ctx, merged.checked_file_count() == 2,
              "勾选文件计数不对（应为 2，实测 " + std::to_string(merged.checked_file_count()) +
                  "）");
    });

    // ⑥6.2：加载顺序 = 按 basename 小写升序（字典序靠后的包赢）。
    reg.add("fs: 加载序按 basename 小写升序（⑥6.2）", [](CheckContext& ctx) {
        namespace efs = xrkit::engine::fs;
        const std::vector<std::string> paths = {"D:/mods/sq_base", "D:/mods/sqzy_patch",
                                                "D:/mods/SQ_textures"};
        const std::vector<size_t> order = efs::sort_sources_by_basename(paths);
        const std::vector<size_t> want = {0, 2, 1};  // sq_base < sq_textures < sqzy_patch
        check(ctx, order == want, "加载顺序不对（大小写敏感或没排序）");
        // 稳定排序：同名时保持原顺序
        const std::vector<std::string> same = {"a/x", "b/x", "c/x"};
        check(ctx, efs::sort_sources_by_basename(same) == std::vector<size_t>({0, 1, 2}),
              "同名 basename 时没保持稳定顺序");
    });

    // ⑥6.3：selected（DB 栏）与 checked（包内文件）是两套独立状态。
    reg.add("fs: 选中态与勾选态互不影响（⑥6.3）", [](CheckContext& ctx) {
        namespace efs = xrkit::engine::fs;
        efs::MergeTree tree = efs::build_tree({"sq_base",
                                               {{"a.txt", false}, {"b.txt", false}}});
        efs::FsSelection sel;
        sel.select_all({"sq_base", "sqzy_patch"});
        check(ctx, sel.size() == 2, "DB 栏全选没生效");
        // 「全选」不许把包内文件也勾上
        check(ctx, tree.checked_file_count() == 0, "DB 栏全选把包内文件也勾上了（两套状态混了）");
        tree.toggle_all(true);
        check(ctx, tree.checked_file_count() == 2, "包内全选没生效");
        check(ctx, sel.size() == 2, "包内全选动了 DB 栏选中态（两套状态混了）");
        sel.clear();
        check(ctx, tree.checked_file_count() == 2, "清空 DB 栏选中态把包内勾选也清了");
    });

    // ⑥6.13：下拉保存内部键，显示名不能作为取值解析。
    reg.add("fs: 格式下拉用内部键、显示名解析不出来（⑥6.13）", [](CheckContext& ctx) {
        namespace efs = xrkit::engine::fs;
        const std::vector<efs::FsFormatItem>& items = efs::fs_formats();
        // 格式表为 auto + 6 种 DB + SquashFS，共 8 条
        check(ctx, items.size() == 8, "格式表条数不对（auto + 6 种 DB + SquashFS）");
        check(ctx, !items.empty() && items.front().is_auto &&
                       efs::format_key_is_auto(items.front().key),
              "auto 不是格式表第一项（下拉默认值应为 auto）");
        int sqfs_count = 0;
        int auto_count = 0;
        for (const efs::FsFormatItem& item : items) {
            if (item.is_auto) {
                ++auto_count;
                check(ctx, efs::format_key_is_auto(item.key), "auto 键没被认出来");
                // auto ＝**不给格式**：它不是 DB 格式、也不是 SquashFS
                check(ctx, !efs::format_key_to_db(item.key).has_value(),
                      "auto 被当成 DB 格式了");
                check(ctx, !efs::format_key_is_sqfs(item.key), "auto 被当成 SquashFS 了");
                continue;
            }
            if (item.is_sqfs) ++sqfs_count;
            // 内部键必须能解析（sqfs 除外）
            if (item.is_sqfs) {
                check(ctx, efs::format_key_is_sqfs(item.key), "SquashFS 键没被认出来");
                check(ctx, !efs::format_key_to_db(item.key).has_value(),
                      "SquashFS 键被当成 DB 格式了");
            } else {
                check(ctx, efs::format_key_to_db(item.key).has_value(),
                      "内部键解析不出格式: " + item.key);
            }
            // 显示名一律不能作为下拉取值解析
            check(ctx, !efs::format_key_to_db(item.label).has_value(),
                  "显示名被当成下拉取值解析了: " + item.label);
        }
        check(ctx, sqfs_count == 1, "SquashFS 在格式表里不是唯一一条");
        check(ctx, auto_count == 1, "auto 在格式表里不是唯一一条");
        // 历史取值 "sqfs" 继续被识别（老配置/插件条目不能因此失效）
        check(ctx, efs::format_key_is_sqfs("sqfs"), "历史取值 sqfs 不被识别");
    });

    // ⑥6.12：目录条目必须如实带 is_dir。
    // S-06 链接守卫不得 fail-open，探测失败时按链接处理。
    // T-08 编码确认取消必须停止整批，确认器只调用一次。
    // 决策 4：ffmpeg/ffprobe 可位于 bin\，同时保持根目录优先。
    reg.add("video: ffmpeg 定位要认 bin\\ 且根优先（决策 4）", [](CheckContext& ctx) {
        namespace vfs = std::filesystem;
        namespace vd = xrkit::engine::video;
        std::error_code ec;
        const vfs::path root = vfs::temp_directory_path(ec) / "xrkit_d4_ffmpeg";
        vfs::remove_all(root, ec);
        vfs::create_directories(root / "bin", ec);
        {
            std::ofstream f(root / "bin" / "ffmpeg.exe", std::ios::binary);
            f << "x";
        }
        {
            std::ofstream f(root / "bin" / "ffprobe.exe", std::ios::binary);
            f << "x";
        }
        const std::string app_dir = xrkit::core::path_to_utf8(root);
        vd::FfmpegConfig cfg;
        vd::FfmpegPaths r = vd::find_ffmpeg(app_dir, cfg);
        check(ctx, r.found && r.ffmpeg.find("bin") != std::string::npos,
              "D4-1 `bin\ffmpeg.exe` 要被认到（发行包收拢后的落点）");
        check(ctx, r.has_probe && r.ffprobe.find("bin") != std::string::npos,
              "D4-2 `bin\ffprobe.exe` 同上");

        // 根目录也有 ⇒ **根优先**（老包 + 用户手放的 exe 不能被新落点抢走）
        {
            std::ofstream f(root / "ffmpeg.exe", std::ios::binary);
            f << "x";
        }
        vd::FfmpegPaths r2 = vd::find_ffmpeg(app_dir, cfg);
        check(ctx, r2.found && r2.ffmpeg.find("bin") == std::string::npos,
              "D4-3 根目录也有时**根优先**（老包行为不变）");

        // 配了路径 ⇒ 配置优先（8.1 的既有口径不许被这次改动碰坏）
        vfs::remove_all(root / "ffmpeg.exe", ec);
        cfg.path = xrkit::core::path_to_utf8(root / "bin" / "ffprobe.exe");   // 存在即可
        vd::FfmpegPaths r3 = vd::find_ffmpeg(app_dir, cfg);
        check(ctx, r3.ffmpeg_from_config && r3.ffmpeg == cfg.path,
              "D4-4 显式配置仍**优先于**任何自动落点（8.1）");
        vfs::remove_all(root, ec);
    });

    // C-13：运行日志必须包含界面上出现的全部内容，并落盘。
    reg.add("log: 日志块镜像 ＋ 保留 50 份（C-13）", [](CheckContext& ctx) {
        namespace cfs = std::filesystem;
        namespace core = xrkit::core;
        std::error_code ec;
        const cfs::path dir = cfs::temp_directory_path(ec) / "xrkit_c13_selftest";
        cfs::remove_all(dir, ec);
        cfs::create_directories(dir, ec);

        // ① 块镜像：`log_block` 原样落盘（末尾补换行），且**一次**写进去多行
        const std::string log_path = xrkit::core::path_to_utf8(dir / "log_main.txt");
        core::set_log_file(log_path);
        check(ctx, core::log_file_active(), "C-13 运行日志文件能挂上");
        core::log_block("MARKER-UI-1\nMARKER-UI-2");
        core::set_log_file("");   // 关掉再读，确保已 flush 到盘
        std::string text;
        {
            std::ifstream in(xrkit::core::path_from_utf8(log_path), std::ios::binary);
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }   // 必须在此作用域关闭文件，Windows 上打开着的文件无法删除
        check(ctx, text.find("MARKER-UI-1") != std::string::npos &&
                       text.find("MARKER-UI-2") != std::string::npos,
              "C-13 `log_block` 的多行块**原样落盘**（UI 行不再一条都不进文件）");

        // ② 保留 50 份：造 55 份，当前这份即使排最后也必须保留。
        // 独立子目录并为每份设置不同 mtime，避免按目录迭代顺序删除。
        const cfs::path rotdir = dir / "rot";
        cfs::create_directories(rotdir, ec);
        // 不使用 0 作为最早时间；统一使用 now 减去小时数，并在写入后读回校验。
        // 编号越大越新。
        auto stamp_of = [](int i, int total) {
            return cfs::file_time_type::clock::now() - std::chrono::hours(total - i);
        };
        int stamp_bad = 0;
        for (int i = 0; i < 55; ++i) {
            const cfs::path f = rotdir / ("log_20260101_" + std::to_string(100000 + i) + ".txt");
            std::ofstream out(f, std::ios::binary);
            out << "x";
            out.close();
            // 偏移从 1 开始，避免 duration(0) 设置失败
            cfs::last_write_time(f, stamp_of(i, 55), ec);   // i 越大越新
            std::error_code rec;
            const cfs::file_time_type got = cfs::last_write_time(f, rec);
            if (rec || got >= cfs::file_time_type::clock::now() - std::chrono::minutes(30)) ++stamp_bad;
        }
        const cfs::path newest = rotdir / "log_20260101_100054.txt";
        const cfs::path oldest = rotdir / "log_20260101_100000.txt";

        // ── 情形 A：当前这份是**最新**的（在 50 份里）⇒ 恰好删 5 份
        const core::PruneResult a = core::prune_log_files(
            xrkit::core::path_to_utf8(rotdir), 50, xrkit::core::path_to_utf8(newest));
        int remain = 0;
        for (cfs::directory_iterator it(rotdir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file() && it->path().filename().string().rfind("log_", 0) == 0) ++remain;
        }
        check(ctx, stamp_bad == 0,
              "C-13 夹具的 mtime **真的写进去了**（读回不是\"现在\"；写不进就红，不许假绿）");
        check(ctx, a.deleted == 5 && a.failed == 0,
              "C-13 55 份保留 50 ⇒ 删 5 份（deleted=" + std::to_string(a.deleted) +
                  " failed=" + std::to_string(a.failed) + "）");
        check(ctx, remain == 50, "C-13 清完之后剩 50 份（remain=" + std::to_string(remain) + "）");
        check(ctx, cfs::exists(newest), "C-13 当前正在写的那份还在");

        // 情形 B：三份文件加 keep=1，保护最早那份，只删中间那份。
        const cfs::path small = dir / "prot";
        cfs::create_directories(small, ec);
        const char* names[3] = {"log_20260101_000001.txt", "log_20260101_000002.txt",
                                "log_20260101_000003.txt"};
        for (int i = 0; i < 3; ++i) {
            std::ofstream out(small / names[i], std::ios::binary);
            out << "x";
            out.close();
            cfs::last_write_time(small / names[i], stamp_of(i, 3), ec);   // 同样 i 越大越新
        }
        const cfs::path protect = small / names[0];   // 最早
        const core::PruneResult b = core::prune_log_files(
            xrkit::core::path_to_utf8(small), 1, xrkit::core::path_to_utf8(protect));
        check(ctx, cfs::exists(protect),
              "C-13 当前正在写的那份永不删（即使它最早且 keep=1）");
        check(ctx, b.deleted == 1,
              "C-13 三份 keep=1 加保护最早 ⇒ 只删中间那 1 份（deleted=" +
                  std::to_string(b.deleted) + " failed=" + std::to_string(b.failed) + "）");
        int remain_b = 0;
        for (cfs::directory_iterator it(small, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file()) ++remain_b;
        }
        check(ctx, remain_b == 2,
              "C-13 保护 ＋ 最新 ⇒ 剩 2 份（remain=" + std::to_string(remain_b) + "）");
        cfs::remove_all(dir, ec);
    });

    // S-05：解密产物是运行期中间物，使用随机目录和源路径哈希命名，退出与启动时清理。
    reg.add("plugin: 解密临时件随机落点＋可清（S-05）", [](CheckContext& ctx) {
        namespace plug = xrkit::plugin;
        namespace fsys = std::filesystem;
        const std::string dir = plug::decrypt_output_dir();
        const fsys::path dir_path = xrkit::core::path_from_utf8(dir);
        const std::string base = dir_path.filename().string();
        check(ctx, dir_path.parent_path().filename() == "xrkit_decrypted",
              "S-05 落点在 `%TEMP%/xrkit_decrypted/` 下");
        const bool shaped = base.size() > 10 && base.find('-') != std::string::npos &&
                            base.find_first_not_of("0123456789abcdef-") == std::string::npos;
        check(ctx, shaped, "S-05 运行目录名形如 `<pid>-<8位hex 随机>`（不可预测）");
        check(ctx, plug::decrypt_output_dir() == dir, "S-05 同一进程内落点固定（不会每次换）");
        check(ctx, fsys::is_directory(dir_path), "S-05 运行目录真的建出来了");

        const std::string a = plug::decrypt_artifact_name("D:/games/gamedata.db0");
        const std::string b = plug::decrypt_artifact_name("D:/games/other.db0");
        check(ctx, a.find("gamedata") == std::string::npos && a.size() > 12 &&
                       a.rfind(".decrypted") == a.size() - 10,
              "S-05 临时件名＝源路径哈希 ＋ .decrypted（**不带原文件名**）");
        check(ctx, a != b && a == plug::decrypt_artifact_name("D:/games/gamedata.db0"),
              "S-05 哈希稳定且区分不同源");

        // 启动清扫：PID 不存在的残留运行目录必须清掉，当前实例目录不动
        std::error_code ec;
        const fsys::path root = dir_path.parent_path();
        const fsys::path stale = root / "999999999-abcdef01";
        fsys::create_directories(stale, ec);
        std::ofstream(stale / "leftover.decrypted") << "x";
        const int removed = plug::sweep_stale_decrypt_dirs();
        check(ctx, !fsys::exists(stale), "S-05 启动清扫删掉「PID 已不存在」的残留目录");
        check(ctx, fsys::exists(dir_path), "S-05 清扫不碰当前实例正在用的目录");
        check(ctx, removed >= 1, "S-05 清扫要**报数**（零静默）");
    });

    // C-04：PYHOST 一行一条记录，reason 必须折成一行。
    reg.add("plugin: PYHOST 的 reason 必须折成一行（C-04）", [](CheckContext& ctx) {
        namespace plug = xrkit::plugin;
        const std::string multi =
            "init failed:\r\nTraceback (most recent call last):\n  File \"x.py\", line 1\n"
            "ValueError: 坏掉的行\n\tand tab";
        const std::string one = plug::py_host_one_line(multi);
        check(ctx, one.find('\n') == std::string::npos && one.find('\r') == std::string::npos &&
                       one.find('\t') == std::string::npos,
              "C-04 多行 reason ⇒ 折成一行（不含 \\r/\\n/\\t）");
        check(ctx, one.find("Traceback") != std::string::npos &&
                       one.find("ValueError") != std::string::npos,
              "C-04 折行不丢内容（后半截 traceback 还在）");
        check(ctx, one.find("  ") == std::string::npos,
              "C-04 连续空白也压掉（不留下缩进残渣）");
        const std::string line = plug::python_host_report();
        check(ctx, line.find('\n') == std::string::npos && line.find('\r') == std::string::npos,
              "C-04 `python_host_report()` 整行里没有换行（协议可判）");
    });

    reg.add("text: 编码确认取消 ⇒ 停整批（T-08）", [](CheckContext& ctx) {
        namespace fsys = std::filesystem;
        namespace etxt = xrkit::engine::text;
        std::error_code ec;
        const fsys::path root = fsys::temp_directory_path(ec) / "xrkit_selftest_t08";
        fsys::remove_all(root, ec);
        fsys::create_directories(root, ec);
        for (const char* name : {"a.txt", "b.txt", "c.txt"}) {
            std::ofstream(root / name) << "hello\n";
        }
        int calls = 0;
        etxt::set_encoding_confirm([&calls](const etxt::EncodingConfirmRequest&, std::string*) {
            ++calls;
            return etxt::EncodingConfirmOutcome::Cancelled;
        });
        etxt::BatchOptions opt;
        opt.source = xrkit::core::path_to_utf8(root);
        opt.extensions = {".txt"};
        opt.recursive = true;
        opt.backup = false;
        opt.source_encoding = "auto";
        etxt::BatchHooks hooks;
        const etxt::BatchOutcome out = etxt::convert_batch(opt, hooks);
        etxt::set_encoding_confirm(nullptr);   // 夹具收走，别渗到后面的用例
        check(ctx, calls == 1, "T-08 取消一次 ⇒ 确认器只该被调 1 次");
        check(ctx, out.cancelled, "T-08 取消 ⇒ 批次要标 cancelled（不是「失败一个、继续跑」）");
        check(ctx, out.stop_reason.find("取消") != std::string::npos,
              "T-08 stop_reason 要写明「已取消」（零静默，别只说失败 1 个）");
        fsys::remove_all(root, ec);
    });

    reg.add("fs: 链接守卫在 stat 失败时不许 fail-open（S-06）", [](CheckContext& ctx) {
        namespace fsys = std::filesystem;
        namespace efs = xrkit::engine::fs;
        std::error_code ec;
        const fsys::path root = fsys::temp_directory_path(ec) / "xrkit_selftest_linkguard";
        fsys::create_directories(root, ec);
        const std::string root_utf8 = xrkit::core::path_to_utf8(root);
        // ① 反向格：落点**不存在** ⇒ 必须放行（"等会儿要建的普通文件"，不是越界）
        const std::string fresh =
            efs::refuse_if_link_traversed(root_utf8, root_utf8 + "/fresh/leaf.txt");
        check(ctx, fresh.empty(), "S-06 反向格：落点不存在 ⇒ 放行（别把守卫变成误伤）");
        // ② 路径含 Windows 非法字符时探测必须返回 StatFailed
        const std::string bad = root_utf8 + "/bad\"name/leaf.txt";
        const efs::LinkProbe probe = efs::probe_link(xrkit::core::path_from_utf8(bad));
        check(ctx, probe == efs::LinkProbe::StatFailed,
              "S-06 probe_link 三态：非法字符 ⇒ StatFailed");
        const std::string refused = efs::refuse_if_link_traversed(root_utf8, bad);
        check(ctx, !refused.empty(), "S-06 stat 失败 ⇒ 链接守卫必须**拒绝**落盘");
        check(ctx, refused.find("问不出") != std::string::npos,
              "S-06 拒绝理由要点明「问不出」（与「不存在」区分开，零静默）");
        // ③ 正常树仍然放行（守卫没有变成"一律拒绝"）
        fsys::create_directories(root / "ok", ec);
        const std::string ok = efs::refuse_if_link_traversed(root_utf8, root_utf8 + "/ok/leaf.txt");
        check(ctx, ok.empty(), "S-06 正常目录仍放行（守卫没有退化成一律拒绝）");
        fsys::remove_all(root, ec);
    });

    reg.add("fs: 目录条目真走 DIRTYPE（⑥6.12）", [](CheckContext& ctx) {
        namespace fsys = std::filesystem;
        namespace efs = xrkit::engine::fs;
        std::error_code ec;
        const fsys::path dir = fsys::temp_directory_path(ec) / "xrkit_selftest_dirtree";
        fsys::remove_all(dir, ec);
        fsys::create_directories(dir / "sub" / "deep", ec);
        {
            std::ofstream(dir / "top.txt") << "top";
            std::ofstream(dir / "sub" / "mid.txt") << "mid";
            std::ofstream(dir / "sub" / "deep" / "leaf.txt") << "leaf";
        }
        const std::vector<efs::TreeItem> items = efs::collect_tree(dir.string());
        int dirs = 0;
        int files = 0;
        for (const efs::TreeItem& item : items) {
            if (item.is_dir) {
                ++dirs;
            } else {
                ++files;
                check(ctx, !item.source_path.empty() && item.source_path != item.path,
                      "文件条目没带本机路径: " + item.path);
            }
        }
        // sub / sub/deep = 2 个目录；3 个文件
        check(ctx, dirs == 2, "目录条目数不对（实测 " + std::to_string(dirs) + "）");
        check(ctx, files == 3, "文件条目数不对（实测 " + std::to_string(files) + "）");

        // 端到端：把**带 is_dir** 的条目交给 pack_db → 再解回来必须看得见目录条目。
        // 这就是"DIRTYPE 分支真的可达"的判据（不是看代码里有没有分支）。
        std::vector<efs::DbPackItem> pack;
        for (const efs::TreeItem& item : items) {
            efs::DbPackItem p;
            p.path = item.path;
            p.is_dir = item.is_dir;
            if (!item.is_dir) {
                std::ifstream in(xrkit::core::path_from_utf8(item.source_path), std::ios::binary);
                p.data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            pack.push_back(std::move(p));
        }
        for (efs::DbFormat fmt : {efs::DbFormat::Xdb, efs::DbFormat::Ru2947}) {
            const std::vector<uint8_t> bytes = efs::pack_db(pack, fmt);
            check(ctx, !bytes.empty(), std::string("pack_db 没产出: ") + efs::db_format_key(fmt));
            const efs::DbList back = efs::unpack_db(bytes, fmt);
            check(ctx, back.ok, std::string("回读失败: ") + back.error);
            int back_dirs = 0;
            for (const efs::DbEntry& e : back.entries) {
                if (e.is_dir) ++back_dirs;
            }
            check(ctx, back_dirs == dirs,
                  std::string("回读出来的目录条目数不对（") + efs::db_format_key(fmt) + "，实测 " +
                      std::to_string(back_dirs) + "）");
        }
        fsys::remove_all(dir, ec);
    });
    // 写盘守卫必须带出拒绝理由，断言覆盖理由文本。
    // ⑨ 判定链顺序与边界：用合成字节钉住顺序，覆盖只差一个字符就误判的边界。
    reg.add("text: 判定链顺序与边界（⑨9.2/9.4/9.5/9.6）", [](CheckContext& ctx) {
        namespace txt = xrkit::engine::text;

        // 9.2 第 2 步（多字节检查）必须在第 3 步（手动指定）**之前**：
        // 真多字节 UTF-8 用单字节编码解必乱码 —— 用户的手动指定在"证据不足"时才生效。
        const std::vector<uint8_t> zh = {0xE4, 0xB8, 0xAD, 0xE6, 0x96, 0x87};  // "中文"
        const txt::SniffResult mb = txt::sniff_encoding(zh, "windows-1251");
        check(ctx, mb.step == txt::SniffStep::MultibyteUtf8,
              "真多字节被手动指定抢走了（9.2：多字节必须优先）");

        // 9.2 的反面：`is_multibyte_utf8` 必须要求 max(raw) >= 0x80 ——
        // 纯 ASCII 不算（否则英文 XML 的编码声明永远改不掉）。
        const std::vector<uint8_t> ascii = {'<', 'a', '/', '>'};
        const txt::SniffResult ascii_override = txt::sniff_encoding(ascii, "windows-1251");
        check(ctx, ascii_override.step == txt::SniffStep::Override,
              "纯 ASCII 被当成多字节了（9.2：必须含 ≥0x80）");

        // 9.4 gb18030 必须排在 windows-1251 **之前**：GBK 的"中文"两个字节
        // （D6 D0 CE C4）在 cp1251 下也能"解成功"（都是合法单字节），顺序错了就整篇乱码。
        const std::vector<uint8_t> gbk_zh = {0xD6, 0xD0, 0xCE, 0xC4};
        const txt::DecodeResult chained = txt::decode_text_chain(gbk_zh);
        check(ctx, chained.ok && chained.encoding == std::string(txt::kGb18030),
              "六编码链把 GBK 字节判成了 " + chained.encoding + "（9.4：gb18030 要在 cp1251 前）");

        // 9.3 单字节家族按程序化判定，不维护名单。
        // 全字节样本由统计选中 latin-1，forced 只表示落到兜底。
        std::vector<uint8_t> all_bytes(256);
        for (int i = 0; i < 256; ++i) all_bytes[static_cast<int>(i)] = static_cast<uint8_t>(i);
        const txt::DecodedBytes fallback = txt::decode_bytes(all_bytes);
        check(ctx, fallback.ok && fallback.used_encoding == std::string(txt::kLatin1) &&
                       fallback.chars == 256,
              "任意字节没有落到 latin-1 并解出 256 个码位（9.3）：实得 used=" +
                  fallback.used_encoding + " chars=" + std::to_string(fallback.chars));
        // 零静默：`forced`/`mism` 两个标志必须与"编码名、实际使用"自洽 ——
        // forced 只表示**兜底**（不是"选了 latin-1"），mism 只表示两者分叉。
        check(ctx, fallback.forced == false && fallback.used_mismatch == false,
              "全字节样本的 forced/mism 标志不自洽（9.3/9.9：选中 ≠ 兜底）");

        // 声明与鲁棒判定一起进入置信度系统
        // ① 谎报 windows-1251 的西语（≥2 个高位字节）⇒ 统计**否决声明**且必须可见
        {
            const std::string lie = "<?xml version=\"1.0\" encoding=\"windows-1251\" ?>";
            std::vector<uint8_t> body(lie.begin(), lie.end());
            const std::string spa = "El ca\xF1\xF3n apunta lejos \xA1" "cuidado!";
            body.insert(body.end(), spa.begin(), spa.end());
            const txt::SniffResult r = txt::sniff_encoding(body);
            check(ctx, r.step == txt::SniffStep::Statistic && r.override_decl &&
                           r.encoding == std::string(txt::kWindows1252),
                  "谎报 windows-1251 的西语没被统计否决（9.8）：step=" +
                      std::to_string(static_cast<int>(r.step)) + " enc=" + r.encoding);
        }
        // ② 反向锁：**诚实**声明 windows-1251 + 真西里尔字节 ⇒ 仍按 1251，不许被统计带偏
        {
            const std::string ok_decl = "<?xml version=\"1.0\" encoding=\"windows-1251\" ?>";
            std::vector<uint8_t> body(ok_decl.begin(), ok_decl.end());
            const std::string rus =
                "\xCF\xF0\xE8\xE2\xE5\xF2, \xF1\xF2\xE0\xEB\xEA\xE5\xF0! \xCE\xEF\xE0\xF1\xED\xEE\xF1\xF2\xFC.";
            body.insert(body.end(), rus.begin(), rus.end());
            const txt::SniffResult r = txt::sniff_encoding(body);
            check(ctx, r.step == txt::SniffStep::XmlDeclaration && !r.override_decl &&
                           r.encoding == std::string(txt::kWindows1251),
                  "诚实声明 windows-1251 的真俄文被统计带偏了（9.8 反向锁）：enc=" + r.encoding);
        }
        // ③ 纯猜必须**可见**：无声明、无证据 ⇒ 第 6 步 + low_confidence（零静默）
        {
            const std::vector<uint8_t> guess = {'a', 'b', 'c', 0x01, 0x1B, 'd'};
            const txt::SniffResult r = txt::sniff_encoding(guess);
            check(ctx, r.step == txt::SniffStep::Default && r.low_confidence,
                  "纯猜（第 6 步默认）没有置低置信标记（9.10 零静默）");
            const std::string flags = txt::sniff_flags_label(r);
            check(ctx, flags.find("低置信") != std::string::npos,
                  "低置信的可见标记没给出（9.10）：flags='" + flags + "'");
        }

        // 9.5 XML 声明只看 `raw[:500]`，且**必须被字节证实**
        //（变量别叫 `far`：MSVC 的历史头文件里 `far` 是个空宏，会把 `far.insert(...)`
        //  吃成 `.insert(...)` —— 报一堆莫名其妙的语法错。）
        const std::string decl = "<?xml version=\"1.0\" encoding=\"windows-1251\"?>";
        std::vector<uint8_t> beyond_window(600, 'a');
        beyond_window.insert(beyond_window.end(), decl.begin(), decl.end());
        const txt::SniffResult beyond = txt::sniff_encoding(beyond_window);
        check(ctx, beyond.step != txt::SniffStep::XmlDeclaration,
              "500 字节以外的声明被采信了（9.5：搜索窗口 raw[:500]）");

        // 9.7：有声明不等于声明胜出，标签必须跟随实际判定。
        // 字节为真 UTF-8、声明写 windows-1251 时，多字节检查胜出。
        std::vector<uint8_t> mismatched(decl.begin(), decl.end());  // 声明写 windows-1251
        mismatched.insert(mismatched.end(), zh.begin(), zh.end());  // 字节却是 UTF-8
        const txt::SniffResult winner = txt::sniff_encoding(mismatched);
        check(ctx, winner.step == txt::SniffStep::MultibyteUtf8,
              "含声明的真 UTF-8 没被第 2 步判走（9.2/9.7）");
        const std::string winner_label = txt::sniff_result_label(winner);
        check(ctx, winner_label == "多字节(utf-8)",
              "标签没跟着判定走（9.7）：得到 " + winner_label);
        check(ctx, winner_label.find("声明") == std::string::npos,
              "有声明就被标成 `声明(...)`，与判定结果矛盾：" + winner_label);

        // 反过来：声明**撒谎到字节不成立**（声明 utf-8、字节是 cp1251）时，
        // 第 4 步必须让位（9.5 的"须被字节证实"）。
        const std::string utf8_decl = "<?xml version=\"1.0\" encoding=\"utf-8\"?>";
        std::vector<uint8_t> liar(utf8_decl.begin(), utf8_decl.end());
        liar.insert(liar.end(), {0xEF, 0xE2, 0xE0, 0xEE});  // cp1251，不是合法 UTF-8
        const txt::SniffResult lied = txt::sniff_encoding(liar);
        check(ctx, lied.step != txt::SniffStep::XmlDeclaration,
              "声明撒谎（字节不成立）却被标成 声明 —— 9.5 的「须被字节证实」没生效");
        const std::string label = txt::sniff_result_label(lied);
        check(ctx, label.rfind(txt::sniff_step_label(lied.step), 0) == 0,
              "标签与判定步号不一致（9.7）：" + label);

        // 9.6 宽 BOM **先长后短**：FF FE 00 00 是 UTF-32LE，不能被当成 UTF-16LE
        const std::vector<uint8_t> utf32le = {0xFF, 0xFE, 0x00, 0x00, 'a', 0, 0, 0};
        check(ctx, txt::bom_encoding(utf32le) == std::string(txt::kUtf32),
              "宽 BOM 匹配顺序不对（9.6：先长后短）");
        check(ctx, txt::bom_encoding({0xFF, 0xFE, 'a', 0}) == std::string(txt::kUtf16),
              "UTF-16LE BOM 没认出来");
    });

    // ⑦7.1/7.5 文本提取请求守卫：只认目录名、空输出必拒、输出为源父目录时拒绝。
    reg.add("text: 提取请求守卫（⑦7.1/7.5）", [](CheckContext& ctx) {
        namespace txt = xrkit::engine::text;
        namespace fsys = std::filesystem;
        std::error_code ec;
        const fsys::path root = fsys::temp_directory_path(ec) / "xrkit_selftest_textreq";
        fsys::remove_all(root, ec);
        fsys::create_directories(root / "gameplay" / "config", ec);
        fsys::create_directories(root / "Scripts", ec);   // 大小写不敏感的证据
        // 名字不是 gameplay/scripts 的目录，即使下面有 gameplay 也不认
        fsys::create_directories(root / "config", ec);
        fsys::create_directories(root / "out", ec);

        const std::string gameplay = (root / "gameplay").string();
        const std::string scripts_upper = (root / "Scripts").string();
        const std::string not_a_type = (root / "config").string();

        const auto guard = [](const std::string& src, const std::string& dst) {
            txt::ExtractRequest request;
            request.source_dir = src;
            request.target_dir = dst;
            return txt::validate_request(request);
        };

        // 7.1 大小写不敏感 + 只有这两个名字
        check(ctx, guard(gameplay, (root / "out").string()).empty(),
              "gameplay 目录被判非法");
        check(ctx, guard(scripts_upper, (root / "out").string()).empty(),
              "大小写不敏感失效（Scripts 被判非法）");
        const std::string bad_name = guard(not_a_type, (root / "out").string());
        check(ctx, bad_name.find("不要选它们的上层目录") != std::string::npos,
              "选了上层目录却没给出预期理由：" + bad_name);
        check(ctx, !guard((root / "nope").string(), (root / "out").string()).empty(),
              "不存在的源目录没被拒");

        // 7.5 输出目录必填（文案里必须写明"源目录只读"这条口径）
        const std::string empty_target = guard(gameplay, "");
        check(ctx, empty_target.find("请指定输出目录") != std::string::npos,
              "空输出目录没被拒：" + empty_target);
        check(ctx, empty_target.find("不会被覆盖") != std::string::npos,
              "空输出目录的文案丢了『源目录不会被覆盖』：" + empty_target);

        // 7.5 覆盖判据：输出目录 = 源目录的**父目录** ⇒ 目标子目录就是源目录 ⇒ 拒
        const std::string parent = guard(gameplay, root.string());
        check(ctx, parent.find("会覆盖源目录中的原文件（且不可恢复）") != std::string::npos,
              "输出目录=源目录父目录没被拒：" + parent);
        // 大小写不同也算撞（Windows normcase 语义）：把父目录名改成大写再试
        std::string upper_root = root.parent_path().string() + "\\XRKIT_SELFTEST_TEXTREQ";
        check(ctx, !guard(gameplay, upper_root).empty(),
              "大小写不同的同一路径没被判为撞车（path_equals 语义）");
        // 输出目录等于源目录本身时产物落在 source/gameplay 子目录，不覆盖源文件
        check(ctx, guard(gameplay, gameplay).empty(),
              "输出目录=源目录本身被误拒了");
        fsys::remove_all(root, ec);
    });

    // 编码转换批处理判据：递归层数、跳过计数、备份恢复、统计 CSV 与遍历报错。
    reg.add("text: 编码转换批处理（递归/排除/备份三件/统计 CSV）", [](CheckContext& ctx) {
        namespace fsys = std::filesystem;
        namespace etxt = xrkit::engine::text;
        std::error_code ec;
        const fsys::path root = fsys::temp_directory_path(ec) / "xrkit_selftest_convert_batch";
        fsys::remove_all(root, ec);
        fsys::create_directories(root / "sub" / "deep", ec);
        fsys::create_directories(root / "backup", ec);
        {
            std::ofstream(root / "top.xml") << "<a>1</a>";
            std::ofstream(root / "skip.txt") << "not xml";
            std::ofstream(root / "sub" / "mid.xml") << "<b>2</b>";
            std::ofstream(root / "sub" / "deep" / "leaf.xml") << "<c>3</c>";
            std::ofstream(root / "sub" / "deep" / "temp.xml") << "<d>4</d>";
            // 备份区不参与候选
            std::ofstream(root / "backup" / "old.xml") << "<e>5</e>";
        }

        // ① 递归（默认开）+ ② 台账：层数 3（sub/deep/leaf.xml）⇒ 4 个 xml 候选
        etxt::CollectOptions co;
        co.extensions = {".xml"};
        co.recursive = true;
        etxt::CollectReport rep;
        const auto deep_files = etxt::collect_files(root.string(), co, &rep);
        check(ctx, rep.depth == 3, "递归层数不对（实测 " + std::to_string(rep.depth) + "）");
        check(ctx, rep.selected == 4,
              "递归候选数不对（实测 " + std::to_string(rep.selected) + "，期望 4）");
        check(ctx, rep.skipped_ext >= 1, "后缀不符没记账（skip.txt）");
        check(ctx, rep.skipped_backup >= 1, "备份区里的文件没被跳过记账");
        bool saw_deep = false;
        for (const etxt::CollectedFile& f : deep_files) {
            if (f.rel == "sub/deep/leaf.xml") saw_deep = true;
        }
        // 递归时必须包含深层文件，非递归时不得包含
        check(ctx, saw_deep, "递归没进子目录：结果里找不到 sub/deep/leaf.xml");

        // ② 非递归：只剩顶层 1 个，且被挡掉的计入 skipped_depth（不是静默少几个）
        etxt::CollectOptions flat = co;
        flat.recursive = false;
        etxt::CollectReport rep_flat;
        const auto flat_files = etxt::collect_files(root.string(), flat, &rep_flat);
        check(ctx, rep_flat.selected == 1,
              "非递归候选数不对（实测 " + std::to_string(rep_flat.selected) + "，期望 1）");
        check(ctx, rep_flat.skipped_depth == 3,
              "非递归挡掉的文件数没记账（实测 " + std::to_string(rep_flat.skipped_depth) +
                  "，期望 3）");
        for (const etxt::CollectedFile& f : flat_files) {
            check(ctx, f.rel != "sub/deep/leaf.xml", "非递归模式仍然进了子目录：" + f.rel);
        }

        // ③ 排除模式：文件名 + 相对路径两种写法都要命中；`\` 分隔符写法也认
        check(ctx, etxt::is_excluded("sub/deep/temp.xml", "temp.xml", "*temp*"),
              "文件名通配没命中");
        check(ctx, etxt::is_excluded("sub/deep/temp.xml", "temp.xml", "sub/deep/*"),
              "'/' 相对路径通配没命中");
        check(ctx, etxt::is_excluded("sub/deep/temp.xml", "temp.xml", "sub\\deep\\*"),
              "'\\' 相对路径通配没命中（Windows 习惯写法）");
        check(ctx, !etxt::is_excluded("sub/deep/temp.xml", "temp.xml", "other*"),
              "不该命中的模式命中了");
        etxt::CollectOptions excl = co;
        excl.exclude_patterns = "*temp*";
        etxt::CollectReport rep_excl;
        const auto excl_files = etxt::collect_files(root.string(), excl, &rep_excl);
        check(ctx, rep_excl.selected == 3 && rep_excl.skipped_excluded == 1,
              "排除后计数不对（选中 " + std::to_string(rep_excl.selected) + " / 排除 " +
                  std::to_string(rep_excl.skipped_excluded) + "）");
        check(ctx, rep_excl.excluded.size() == 1, "被排除的项没逐条留痕");

        // ⑥ 遍历不存在的目录必须留下错误
        etxt::CollectReport rep_missing;
        const auto none = etxt::collect_files((root / "nope").string(), co, &rep_missing);
        check(ctx, none.empty() && !rep_missing.errors.empty(),
              "遍历不存在的目录没有报错（静默）");

        // ④ 备份三件：backup → 改坏 → restore 回原样；clear 报数
        const std::string top = (root / "top.xml").string();
        const std::string original = "<a>1</a>";
        const etxt::BackupOutcome b1 = etxt::backup_file(top, root.string(), "backup", ".bak");
        check(ctx, b1.ok && !b1.existed && b1.bytes == original.size(),
              "备份没成功：" + b1.error);
        check(ctx, b1.path.find("backup") != std::string::npos &&
                       b1.path.find(".bak") != std::string::npos,
              "备份落点不对：" + b1.path);
        // 再备份一次 ⇒ 已有备份，跳过（不覆盖）
        const etxt::BackupOutcome b2 = etxt::backup_file(top, root.string(), "backup", ".bak");
        check(ctx, b2.ok && b2.existed, "重复备份没有被判为'已有备份'");

        std::ofstream(top, std::ios::binary | std::ios::trunc) << "<a>WRECKED</a>";
        etxt::BackupTaskOptions bopt;
        bopt.source_root = root.string();
        bopt.extensions = {".xml"};
        int restores_seen = 0;
        etxt::BatchHooks hooks;
        hooks.message = [&](const std::string&) { ++restores_seen; };
        const etxt::BackupTaskResult restored = etxt::restore_backups(bopt, hooks);
        check(ctx, restored.total >= 1 && restored.failed == 0,
              "恢复失败（候选 " + std::to_string(restored.total) + " / 失败 " +
                  std::to_string(restored.failed) + "）");
        {
            std::ifstream in(top, std::ios::binary);
            const std::string back((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            check(ctx, back == original,
                  "恢复后内容不是原样（实测 " + std::to_string(back.size()) + " 字节）");
        }
        check(ctx, restores_seen >= 2, "恢复过程没有逐条留痕（零静默）");

        // 恢复的反面：目标不存在时该条失败并给出理由
        fsys::create_directories(root / "backup" / "sub", ec);
        std::ofstream(root / "backup" / "sub" / "mid.xml.bak", std::ios::binary) << "<b>2</b>";
        fsys::remove(root / "sub" / "mid.xml", ec);
        const etxt::BackupTaskResult restored2 = etxt::restore_backups(bopt, hooks);
        check(ctx, restored2.failed >= 1, "原文件不存在时没报失败（静默跳过）");

        // 清空：真的删掉且报数
        const etxt::BackupTaskResult cleared = etxt::clear_backups(bopt, hooks);
        check(ctx, cleared.total >= 1 && cleared.failed == 0 && cleared.ok == cleared.total,
              "清空备份计数不对（候选 " + std::to_string(cleared.total) + " / 成功 " +
                  std::to_string(cleared.ok) + "）");
        const etxt::BackupTaskResult cleared2 = etxt::clear_backups(bopt, hooks);
        check(ctx, cleared2.total == 0, "清空之后还能列出备份（残留）");

        // 取消：恢复/清空在**文件边界**也要真停（D1 的取消锁在本层的落点）
        std::ofstream(root / "top.xml", std::ios::binary | std::ios::trunc) << "<a>1</a>";
        etxt::backup_file((root / "top.xml").string(), root.string(), "backup", ".bak");
        etxt::BatchHooks cancel_hooks;
        cancel_hooks.should_stop = []() { return true; };
        const etxt::BackupTaskResult cancelled = etxt::clear_backups(bopt, cancel_hooks);
        check(ctx, cancelled.cancelled && cancelled.ok == 0 && cancelled.total >= 1,
              "清空备份没在文件边界响应取消（已删 " + std::to_string(cancelled.ok) + "）");

        // ⑤ 统计 CSV：utf-8-sig（BOM 在最前面）+ 字段逐行同序
        etxt::ConvertStats st;
        st.generated_at = "2026-10" "-06 12:00:00";
        st.source = root.string();
        st.source_enc = "auto";
        st.target_enc = "utf-8";
        st.candidates = 4;
        st.processed = 4;
        st.success = 3;
        st.skipped = 1;
        st.duration = etxt::format_duration(3725.0);
        check(ctx, st.duration == "1:02:05", "耗时格式不是 Python timedelta 口径：" + st.duration);
        check(ctx, etxt::format_duration(90061.0) == "1 day, 1:01:01",
              "跨天耗时格式不对：" + etxt::format_duration(90061.0));
        const fsys::path csv = root / "stats.csv";
        std::string csv_error;
        check(ctx, etxt::write_stats_csv(csv.string(), st, &csv_error),
              "统计 CSV 写失败：" + csv_error);
        {
            std::ifstream in(csv, std::ios::binary);
            const std::string body((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            check(ctx, body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
                           static_cast<unsigned char>(body[1]) == 0xBB &&
                           static_cast<unsigned char>(body[2]) == 0xBF,
                  "统计 CSV 不是 utf-8-sig（缺 BOM）");
            check(ctx, body.find("生成时间,2026-10" "-06 12:00:00\n") != std::string::npos,
                  "统计 CSV 缺'生成时间'那行");
            check(ctx, body.find("输出目录,原地转换\n") != std::string::npos,
                  "统计 CSV 的'原地转换'口径不对");
            check(ctx, body.find("耗时,1:02:05\n") != std::string::npos,
                  "统计 CSV 的耗时那行不对");
            check(ctx, body.find("处理模式,文件夹\n") != std::string::npos,
                  "统计 CSV 的处理模式那行不对");
        }

        // 端到端：真的转换一批 ⇒ **部分失败 ⇒ 退出码非 0**；输出保持相对结构
        {
            const fsys::path src = root / "e2e";
            fsys::create_directories(src / "sub", ec);
            std::ofstream(src / "a.xml") << "<?xml version='1.0' encoding='windows-1251'?>\n<x/>";
            std::ofstream(src / "sub" / "b.xml") << "<?xml version=\"1.0\" encoding=\"gbk\"?>\n<y/>";
            const fsys::path out_dir = root / "e2e_out";
            etxt::BatchOptions bo;
            bo.source = src.string();
            bo.output_dir = out_dir.string();
            bo.extensions = {".xml"};
            bo.target_encoding = "utf-8";
            // P17-87：端到端转换使用显式源编码；auto 会在 needs_confirm 处停下。
            bo.source_encoding = "windows-1251";
            bo.backup = false;
            int messages = 0;
            etxt::BatchHooks bh;
            bh.message = [&](const std::string&) { ++messages; };
            const etxt::BatchOutcome e2e = etxt::convert_batch(bo, bh);
            check(ctx, e2e.exit_code == 0 && e2e.success == 2 && e2e.failed == 0,
                  "端到端转换不为全绿（成功 " + std::to_string(e2e.success) + " / 失败 " +
                      std::to_string(e2e.failed) + " / 退出码 " +
                      std::to_string(e2e.exit_code) + "）");
            // 输出保持**相对结构**（否则不同子目录的同名文件会互相覆盖）
            check(ctx, fsys::exists(out_dir / "sub" / "b.xml"),
                  "输出目录没有保留相对结构（sub/b.xml 不在）");
            check(ctx, messages >= 5, "批处理没有逐条留痕（零静默）");

            // P17-87 反向锁：auto 且无确认器时停下、退码 3、不转换并交出问句与诊断。
            {
                etxt::BatchOptions auto_bo = bo;
                auto_bo.source_encoding = "auto";   // 判定链 ⇒ 必须问
                auto_bo.output_dir = (root / "e2e_auto_out").string();
                const etxt::BatchOutcome ask = etxt::convert_batch(auto_bo, bh);
                check(ctx, ask.needs_confirm && ask.exit_code == 3 && ask.success == 0 &&
                              ask.skipped == 0 && ask.failed == 0 && ask.processed == 0,
                      "auto 判定没有停下等确认（needs_confirm=" +
                          std::to_string(ask.needs_confirm ? 1 : 0) + " 退码=" +
                          std::to_string(ask.exit_code) + " 成功=" + std::to_string(ask.success) +
                          " 已处理=" + std::to_string(ask.processed) + "）");
                check(ctx, !ask.confirm_question.empty() &&
                              ask.confirm_question.find("判定：") != std::string::npos &&
                              ask.confirm_question.find("置信度：") != std::string::npos,
                      "停下时没有把**问句**（含判定与置信度）交出去（零静默）");
                check(ctx, ask.confirm_diagnostics.find("step=") != std::string::npos &&
                              ask.confirm_diagnostics.find("confidence=") != std::string::npos,
                      "停下时没有把**诊断原文**交出去（CLI 报出要原样）");
                check(ctx, !fsys::exists(fsys::path(auto_bo.output_dir) / "a.xml"),
                      "需要确认时**不许**写任何产物（不替用户选）");
            }

            // 短文本遇到声明与统计冲突时先挂起，整批结束后按多数编码回填。
            {
                const fsys::path dsrc = root / "defer_src";
                const fsys::path dout = root / "defer_out";
                fsys::create_directories(dsrc, ec);
                const std::string ru_long =
                    "Привет, сталкер! Это достаточно длинный текст для статистики.";
                std::vector<uint8_t> ru_bytes;
                std::string enc_err;
                check(ctx, xrkit::engine::text::encode_strict(
                               "windows-1251", ru_long, ru_bytes, enc_err),
                      "延迟夹具：长文本 cp1251 编码失败");
                for (const char* name : {"normal_a.xml", "normal_b.xml"}) {
                    std::ofstream f(dsrc / name, std::ios::binary);
                    f << "<string_table><string id='n'><text>";
                    f.write(reinterpret_cast<const char*>(ru_bytes.data()),
                            static_cast<std::streamsize>(ru_bytes.size()));
                    f << "</text></string></string_table>";
                }
                std::vector<uint8_t> short_bytes;
                check(ctx, xrkit::engine::text::encode_strict(
                               "windows-1251", "Опыт", short_bytes, enc_err),
                      "延迟夹具：短文本 cp1251 编码失败");
                {
                    std::ofstream f(dsrc / "short.xml", std::ios::binary);
                    f << "<?xml version='1.0' encoding='windows-1252'?>\n"
                         "<string_table><string id='s'><text>";
                    f.write(reinterpret_cast<const char*>(short_bytes.data()),
                            static_cast<std::streamsize>(short_bytes.size()));
                    f << "</text></string></string_table>";
                }
                etxt::set_encoding_confirm(
                    [](const etxt::EncodingConfirmRequest&, std::string*) {
                        return etxt::EncodingConfirmOutcome::Confirmed;
                    });
                etxt::BatchOptions dbo;
                dbo.source = dsrc.string();
                dbo.output_dir = dout.string();
                dbo.extensions = {".xml"};
                dbo.source_encoding = "auto";
                dbo.target_encoding = "utf-8";
                dbo.backup = false;
                etxt::BatchHooks dbh;
                int dlog = 0;
                dbh.message = [&](const std::string&) { ++dlog; };
                const etxt::BatchOutcome deferred = etxt::convert_batch(dbo, dbh);
                etxt::set_encoding_confirm(nullptr);
                check(ctx, deferred.deferred == 1 &&
                               deferred.deferred_encoding == "windows-1251" &&
                               deferred.success == 3 && deferred.failed == 0,
                      "短文件延迟判定不对（deferred=" + std::to_string(deferred.deferred) +
                          " enc=" + deferred.deferred_encoding + " success=" +
                          std::to_string(deferred.success) + " failed=" +
                          std::to_string(deferred.failed) + "）");
                std::ifstream short_out(dout / "short.xml", std::ios::binary);
                const std::string short_body((std::istreambuf_iterator<char>(short_out)),
                                             std::istreambuf_iterator<char>());
                check(ctx, short_body.find("Опыт") != std::string::npos,
                      "短文件回填后正文不对（未按 1251 解码）");
                check(ctx, dlog >= 6, "延迟判定没有逐条留痕");

                // 没有任何“正常文件”可提供单字节多数 ⇒ 延迟文件仍按 1251（不是 UTF-8）。
                const fsys::path only_src = root / "defer_only_src";
                const fsys::path only_out = root / "defer_only_out";
                fsys::create_directories(only_src, ec);
                {
                    std::ofstream f(only_src / "short.xml", std::ios::binary);
                    f << "<?xml version='1.0' encoding='windows-1252'?>\n"
                         "<string_table><string id='s'><text>";
                    f.write(reinterpret_cast<const char*>(short_bytes.data()),
                            static_cast<std::streamsize>(short_bytes.size()));
                    f << "</text></string></string_table>";
                }
                etxt::BatchOptions only_bo = dbo;
                only_bo.source = only_src.string();
                only_bo.output_dir = only_out.string();
                const etxt::BatchOutcome only_deferred = etxt::convert_batch(only_bo, dbh);
                check(ctx, only_deferred.deferred == 1 &&
                               only_deferred.deferred_encoding == "utf-8" &&
                               only_deferred.success == 1,
                      "无单字节样本时延迟文件没有按“无法确认 ⇒ UTF-8”回填（deferred=" +
                          std::to_string(only_deferred.deferred) + " enc=" +
                          only_deferred.deferred_encoding + " success=" +
                          std::to_string(only_deferred.success) + "）");
            }

            // 反面：源路径不存在 ⇒ 退出码 2 + 报错（不许静默成功）
            bo.source = (root / "e2e_missing").string();
            const etxt::BatchOutcome bad = etxt::convert_batch(bo, bh);
            check(ctx, bad.exit_code == 2 && !bad.collect.errors.empty(),
                  "源路径不可用时没有如实报错");

            // 部分失败必须返回非零退出码；输出目录被文件占用时计入 failed。
            bo.source = src.string();
            bo.output_dir = (root / "e2e_blocker").string();
            {
                std::ofstream blocker(bo.output_dir, std::ios::binary);
                blocker << "not a dir";
            }
            const etxt::BatchOutcome partial = etxt::convert_batch(bo, bh);
            check(ctx, partial.failed > 0 && partial.exit_code == 1,
                  "部分失败没有如实收口（失败 " + std::to_string(partial.failed) + " / 退出码 " +
                      std::to_string(partial.exit_code) + "，期望失败>0 且退出码 1）");
        }
        fsys::remove_all(root, ec);
    });

    // XML 统计模式：行数口径与 Python splitlines 一致，覆盖全部边界字符。
    reg.add("xml: 行数口径与模式声明（⑩10.1/10.6）", [](CheckContext& ctx) {
        namespace exml = xrkit::engine::xml;
        // 10.6：结尾是边界不额外多一行
        check(ctx, exml::split_lines("") == 0, "空串应为 0 行");
        check(ctx, exml::split_lines("a") == 1, "无边界应为 1 行");
        check(ctx, exml::split_lines("a\n") == 1, "结尾 \\n 不该多一行");
        check(ctx, exml::split_lines("a\nb") == 2, "a\\nb 应为 2 行");
        check(ctx, exml::split_lines("a\nb\n") == 2, "结尾 \\n 不该多一行");
        check(ctx, exml::split_lines("a\n\n") == 2, "两个连续换行 = 2 行（空行算一行）");
        check(ctx, exml::split_lines("a\r\nb\r\n") == 2, "CRLF 结尾不该多一行");
        check(ctx, exml::split_lines("a\rb") == 2, "单独的 \\r 也是边界");
        // Python 的完整边界集合
        const std::vector<std::string> exotic = {"a\x0b" "b", "a\x0c" "b", "a\x1c" "b",
                                                 "a\x1d" "b", "a\x1e" "b", "a\xc2\x85" "b",
                                                 "a\xe2\x80\xa8" "b", "a\xe2\x80\xa9" "b"};
        for (const std::string& text : exotic) {
            check(ctx, exml::split_lines(text) == 2,
                  "Python 的边界字符没被认出来（应为 2 行）");
        }

        // 10.1：内置模式表 = 两条，order 10/20，哨兵值唯一
        const std::vector<exml::XmlModeSpec>& modes = exml::builtin_modes();
        check(ctx, modes.size() == 2, "内置模式应为 2 条");
        check(ctx, modes.size() == 2 && modes[0].order == 10 && modes[1].order == 20,
              "内置模式的 order 应为 10 / 20");
        check(ctx, modes.size() == 2 && modes[0].key == "stats" && modes[1].key == "text",
              "内置模式的内部键应为 stats / text");
        for (const exml::XmlModeSpec& mode : modes) {
            check(ctx, mode.plugin == exml::kBuiltinPlugin,
                  "内置模式的哨兵值不统一（⑫12.8）");
            bool has_detail = false;
            for (const exml::XmlColumn& column : mode.columns) {
                if (column.key == "detail") has_detail = true;
            }
            check(ctx, has_detail, "模式声明里必须有 detail 保留列（" + mode.name + "）");
        }
        // 显示名也能查到模式（历史引用），但**取值**用内部键
        check(ctx, exml::find_mode("stats") != nullptr && exml::find_mode("行数/ID 统计") != nullptr,
              "按内部键或显示名都该能查到模式");
        check(ctx, exml::find_mode("没这个模式") == nullptr, "未知模式名应为 nullptr");
    });

    // ⑩10.3：`detail` 列的单行摘要**只按计数拼** —— 完整明细 builder 的调用次数必须为 0。
    // 摘要渲染不得为每行调用 detail_builder，否则行数增大时耗时急剧上升。
    reg.add("xml: 摘要不许偷调完整明细（⑩10.3）", [](CheckContext& ctx) {
        namespace exml = xrkit::engine::xml;
        exml::XmlCompareResult result;
        result.rel = "config/gameplay/x.xml";
        result.lines_a = 100;
        result.lines_b = 101;
        result.ids_a = 50;
        result.ids_b = 50;
        for (int i = 0; i < 1000; ++i) result.only_a.push_back("id_a_" + std::to_string(i));
        for (int i = 0; i < 500; ++i) result.only_b.push_back("id_b_" + std::to_string(i));
        for (int i = 0; i < 200; ++i) {
            result.count_diff.push_back(
                std::array<std::string, 3>{"id_c_" + std::to_string(i), "1", "2"});
        }
        result.consistent = false;

        exml::DetailCallStats stats;
        const std::string summary = exml::inline_detail(result, "A", "B");
        check(ctx, stats.full_detail_calls == 0,
              "摘要路径偷调了完整明细（调用 " + std::to_string(stats.full_detail_calls) + " 次）");
        check(ctx, summary.find("仅 A 有 1000") != std::string::npos &&
                      summary.find("仅 B 有 500") != std::string::npos &&
                      summary.find("次数不同 200") != std::string::npos,
              "摘要没按计数拼：" + summary);

        const std::string full = exml::full_detail(result, "A", "B", &stats);
        check(ctx, stats.full_detail_calls == 1, "完整明细没被计数");
        check(ctx, full.find("id_a_999") != std::string::npos, "完整明细里没有逐条 id");
        // 摘要与完整明细必须**不是**同一个东西（否则就是又把 builder 塞进列里了）
        check(ctx, summary != full, "摘要与完整明细相同（10.3 的判据失效）");
    });

    // 统计模式比较：only_a/only_b/count_diff/consistent 四项判据，行数一致性参与 consistent。
    reg.add("xml: 统计模式比较（only_a/only_b/次数/一致）", [](CheckContext& ctx) {
        namespace exml = xrkit::engine::xml;
        const std::string a =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<string_table>\n"
            "  <string id=\"a\"><text>1</text></string>\n"
            "  <string id=\"b\"><text>2</text></string>\n"
            "  <string id=\"b\"><text>3</text></string>\n"
            "</string_table>\n";
        const std::string b =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<string_table>\n"
            "  <string id=\"a\"><text>1</text></string>\n"
            "  <string id=\"b\"><text>2</text></string>\n"
            "  <string id=\"c\"><text>4</text></string>\n"
            "</string_table>\n";

        const exml::XmlCompareResult diff = exml::compare_stats("x.xml", a, b, "utf-8", "utf-8");
        check(ctx, diff.lines_a == 6 && diff.lines_b == 6,
              "行数不对（A=" + std::to_string(diff.lines_a) + " B=" +
                  std::to_string(diff.lines_b) + "）");
        check(ctx, diff.ids_a == 2 && diff.ids_b == 3,
              "ID 数不对（A=" + std::to_string(diff.ids_a) + " B=" + std::to_string(diff.ids_b) +
                  "）");
        check(ctx, diff.only_b.size() == 1 && diff.only_b[0] == "c", "only_b 不对");
        check(ctx, diff.only_a.empty(), "only_a 应为空");
        check(ctx, diff.count_diff.size() == 1 && diff.count_diff[0][0] == "b" &&
                      diff.count_diff[0][1] == "2" && diff.count_diff[0][2] == "1",
              "次数差异不对");
        check(ctx, !diff.consistent, "有差异却判成一致");

        // 完全相同的两份 ⇒ 一致；且**声明里的 id 不算数**（先剥声明）
        const exml::XmlCompareResult same = exml::compare_stats("x.xml", a, a, "utf-8", "utf-8");
        check(ctx, same.consistent, "同一份文本应判一致");
        check(ctx, same.ids_a == 2, "声明里的 id 被算进 ID 数了");

        // 只在一侧存在
        const exml::XmlCompareResult one = exml::only_one_side("only.xml", "b");
        check(ctx, one.only_one_side && !one.consistent &&
                      exml::inline_detail(one, "A", "B").find("仅 B") != std::string::npos,
              "单侧文件没被标成 only_side / 摘要不对");
    });

    // 文本模式：判空看原始文本、存储用 strip 后的值；解析失败必须告警。
    reg.add("xml: 文本模式取值与告警（⑩10.1/文本模式）", [](CheckContext& ctx) {
        namespace exml = xrkit::engine::xml;
        const std::string text =
            "<r>\n"
            "  <s id=\"a\"><text>hello &amp; bye</text></s>\n"
            "  <s id=\"b\" other=\"1\">own text</s>\n"
            "  <s id=\"ws\">\n\t\t</s>\n"          // 只有空白：仍记一条，值为空串
            "  <s id=\"kid\">pre<text>inner</text></s>\n"  // 优先取 <text>
            "  <s id=\"dup\"><text>first</text></s>\n"
            "  <s id=\"dup\"><text>second</text></s>\n"    // 后者覆盖前者
            "</r>";
        const exml::XmlTextSide side = exml::parse_text_by_id(text, "utf-8");
        check(ctx, side.ok && side.trusted, "正常 XML 应解析成功且可信：" + side.warning);
        check(ctx, side.id_text.count("a") != 0 && side.id_text.at("a") == "hello & bye",
              "实体没解码（&amp; → &）");
        check(ctx, side.id_text.count("b") != 0 && side.id_text.at("b") == "own text",
              "自有文本没取到");
        check(ctx, side.id_text.count("ws") != 0 && side.id_text.at("ws").empty(),
              "只有空白文本的元素被漏掉了（判空必须看原始文本）");
        check(ctx, side.id_text.count("kid") != 0 && side.id_text.at("kid") == "inner",
              "<text> 子元素没优先");
        check(ctx, side.id_text.count("dup") != 0 && side.id_text.at("dup") == "second",
              "重复 id 应后者覆盖前者");

        // 坏 XML：必须 trusted=false 并给出理由
        const exml::XmlTextSide broken =
            exml::parse_text_by_id("<r><s id=\"a\"><text>x</text></s>", "utf-8");
        check(ctx, !broken.trusted && !broken.warning.empty(),
              "标签没闭合却没被判成不可信");
        // 游戏 XML 注释中常见 --，应容错保留正文，不整份判不可信。
        const exml::XmlTextSide bad_comment =
            exml::parse_text_by_id("<!-- a -- b --><r><s id=\"a\"><text>x</text></s></r>", "utf-8");
        check(ctx, bad_comment.ok && bad_comment.trusted &&
                       bad_comment.id_text.count("a") != 0,
              "注释体含 -- 时应容错并保留正文（不再整份判不可信）");

        // 比较：同 id 文本不同 ⇒ text_diff；只在一侧 ⇒ only_*
        const std::string other =
            "<r>\n  <s id=\"a\"><text>hello &amp; bye</text></s>\n"
            "  <s id=\"b\" other=\"1\">own TEXT</s>\n"
            "  <s id=\"ws\">\n\t\t</s>\n"
            "  <s id=\"kid\">pre<text>inner</text></s>\n"
            "  <s id=\"dup\"><text>second</text></s>\n"
            "  <s id=\"extra\"><text>only here</text></s>\n"
            "</r>";
        const exml::XmlCompareResult diff =
            exml::compare_text("x.xml", text, other, "utf-8", "utf-8");
        check(ctx, diff.only_b.size() == 1 && diff.only_b[0] == "extra", "only_b 不对");
        check(ctx, diff.text_diff.size() == 1 && diff.text_diff[0][0] == "b",
              "text_diff 不对（应只有 b）");
        check(ctx, !diff.consistent && diff.ids_a == 5 && diff.ids_b == 6,
              "文本模式统计不对（ids_a=" + std::to_string(diff.ids_a) + " ids_b=" +
                  std::to_string(diff.ids_b) + "）");
        check(ctx, exml::inline_detail(diff, "A", "B").find("文本不同 1") != std::string::npos,
              "摘要里没有文本不同计数");
        exml::DetailCallStats stats;
        const std::string full = exml::full_text_detail(diff, "A", "B", &stats);
        check(ctx, stats.full_detail_calls == 1 && full.find("首个差异@") != std::string::npos &&
                      full.find("only here") != std::string::npos,
              "文本模式完整明细不对");
        // P17-101：首个差异按字符报告，位置为码位下标，内容为完整码位。
        {
            const std::string ca_txt = "一x";
            const std::string cb_txt = "二x";
            exml::XmlCompareResult cdiff =
                exml::compare_text("x.xml", "<r><s id=\"a\"><text>" + ca_txt + "</text></s></r>",
                                   "<r><s id=\"a\"><text>" + cb_txt + "</text></s></r>", "utf-8",
                                   "utf-8");
            const std::string cfull = exml::full_text_detail(cdiff, "A", "B");
            check(ctx, cdiff.text_diff.size() == 1,
                  "P17-101 前提：`一x` 与 `二x` 必须被认成一条 text_diff");
            check(ctx, cfull.find("首个差异@0:") != std::string::npos,
                  "P17-101 首个差异的位置必须是**码位下标**（期望 @1，不是字节偏移）；实测明细=" +
                      cfull.substr(0, 260));
            check(ctx, cfull.find("U+4E00") != std::string::npos &&
                          cfull.find("U+4E8C") != std::string::npos &&
                          cfull.find("U+?") == std::string::npos,
                  "P17-101 首个差异必须报**完整字符**（期望 U+4E00 / U+4E8C，不许 U+?）；实测=" +
                      cfull.substr(0, 260));
        }
    });

    // ⑧8.1/8.2/8.6/8.7 ffmpeg 定位：**只认两处**（配置里存在的文件 / 程序目录），
    // 不搜 PATH；探测惰性且失败也置位；8.x 拒用；只有手动指定的才写 user.ltx。
    reg.add("video: ffmpeg 只认两处、不搜 PATH（⑧8.1/8.2/8.6/8.7）", [](CheckContext& ctx) {
        namespace vid = xrkit::engine::video;
        namespace fsys = std::filesystem;
        std::error_code ec;
        const fsys::path root = fsys::temp_directory_path(ec) / "xrkit_selftest_video";
        fsys::remove_all(root, ec);
        fsys::create_directories(root / "app", ec);
        fsys::create_directories(root / "bogus_in_path", ec);
        {
            std::ofstream(root / "app" / "ffmpeg.exe") << "x";
            std::ofstream(root / "app" / "ffprobe.exe") << "x";
            std::ofstream(root / "manual_ffmpeg.exe") << "x";
            std::ofstream(root / "manual_ffprobe.exe") << "x";
            // 一个**只存在于"别处"**的同名程序：搜 PATH / 到处找都该找不到它
            std::ofstream(root / "bogus_in_path" / "ffmpeg.exe") << "x";
        }

        // ① 程序目录命中（自动找到的**不写盘** —— 8.7）
        const vid::FfmpegPaths local = vid::find_ffmpeg((root / "app").string(), {});
        check(ctx, local.found && local.has_probe && !local.ffmpeg_from_config,
              "程序目录里的 ffmpeg/ffprobe 没被认出来");
        check(ctx, local.ffmpeg.find("app") != std::string::npos,
              "拿到的不是程序目录里那一份：" + local.ffmpeg);

        // ② 配置里的路径**必须存在**才算数；不存在 ⇒ 落回程序目录
        vid::FfmpegConfig ghost;
        ghost.path = (root / "nowhere" / "ffmpeg.exe").string();
        ghost.probe = (root / "nowhere" / "ffprobe.exe").string();
        const vid::FfmpegPaths ghost_hit = vid::find_ffmpeg((root / "app").string(), ghost);
        check(ctx, ghost_hit.ffmpeg.find("app") != std::string::npos,
              "配置里的路径不存在时没有落回程序目录");
        check(ctx, ghost_hit.has_probe, "配置里的 probe 不存在时没有落回程序目录的 ffprobe");

        // ③ **手动优先**，且两侧独立解析（ffmpeg 来自配置、ffprobe 来自程序目录）
        vid::FfmpegConfig manual;
        manual.path = (root / "manual_ffmpeg.exe").string();
        const vid::FfmpegPaths mixed = vid::find_ffmpeg((root / "app").string(), manual);
        check(ctx, mixed.ffmpeg_from_config && mixed.ffmpeg == manual.path,
              "配置里的 ffmpeg 没有优先");
        check(ctx, !mixed.ffprobe_from_config && mixed.ffprobe.find("app") != std::string::npos,
              "两侧没有独立解析（ffprobe 应落回程序目录）");

        // ④ 8.1 的反面：**不搜 PATH** —— 只把程序放在一个别的目录里，必须判没找到
        const vid::FfmpegPaths nowhere =
            vid::find_ffmpeg((root / "bogus_in_path" / "empty_app").string(), {});
        check(ctx, !nowhere.found && nowhere.ffmpeg.empty(),
              "在程序目录之外找到了 ffmpeg（是不是偷偷搜了 PATH？）");

        // ⑤ 8.2 惰性 + 失败也置位：连探两次只算一次，且"没找到"要被记住
        vid::FfmpegLocator locator((root / "bogus_in_path" / "empty_app").string());
        check(ctx, locator.state() == vid::ProbeState::NotProbed,
              "探测之前状态不是 NotProbed（8.5：探测前不许画 ✗）");
        locator.ensure();
        const int after_first = locator.probe_count();
        check(ctx, locator.state() == vid::ProbeState::Missing,
              "找不到时状态应为 Missing");
        locator.ensure();
        check(ctx, after_first == 1 && locator.probe_count() == 1,
              "惰性探测失效（探了 " + std::to_string(locator.probe_count()) + " 次）");

        // ⑥ 8.6 版本守卫：8.x 拒用（theora 对 STALKER OGM 有 bug）
        check(ctx, vid::major_version("ffmpeg version 7.1-essentials_build") == 7,
              "版本号没解析出来（7.1 那串）");
        check(ctx, vid::major_version("ffmpeg version n8.0 Copyright") == 8,
              "版本号没解析出来（n8.0 那串）");
        check(ctx, vid::version_rejected("ffmpeg version 8.0.1") &&
                      !vid::version_rejected("ffmpeg version 7.1"),
              "8.x 守卫不对");
        check(ctx, vid::major_version("不是版本串") == -1,
              "无法识别的版本串应返回 -1");

        // ⑦ 8.7：**只有手动指定的**写进 user.ltx（自动找到的不写盘）。
        //    这里会真的动一下 exe 旁边的 user.ltx —— 先备份、测完原样写回。
        {
            const std::string ltx = xrkit::core::user_ltx_path();
            std::string backup;
            bool had_file = false;
            {
                std::ifstream in(xrkit::core::path_from_utf8(ltx), std::ios::binary);
                if (in) {
                    had_file = true;
                    backup.assign(std::istreambuf_iterator<char>(in),
                                  std::istreambuf_iterator<char>());
                }
            }
            vid::FfmpegLocator locator((root / "app").string());
            locator.ensure();  // 自动找到：**写盘了吗？**（不该写）
            const std::string auto_saved = xrkit::core::load_user_value("ffmpeg", "path");
            check(ctx, auto_saved != locator.paths().ffmpeg,
                  "自动查找到的路径被写进 user.ltx 了（8.7：只有手动指定才写）");

            std::string error;
            const std::string manual_path = (root / "manual_ffmpeg.exe").string();
            check(ctx, locator.set_manual(manual_path, "", error),
                  "手动指定写盘失败：" + error);
            check(ctx, xrkit::core::load_user_value("ffmpeg", "path") == manual_path,
                  "手动指定的路径没写进 user.ltx");
            // 手动优先：手动指定后重新探测必须拿到它
            locator.invalidate();
            check(ctx, locator.ensure().ffmpeg == manual_path,
                  "手动指定没有优先（探测拿到的还是程序目录那份）");
            // 不存在的文件必须拒绝
            check(ctx, !locator.set_manual((root / "nowhere" / "ffmpeg.exe").string(), "", error) &&
                          !error.empty(),
                  "手动指定了不存在的文件却没被拒");

            std::error_code cleanup;
            if (had_file) {
                std::ofstream out(xrkit::core::path_from_utf8(ltx), std::ios::binary | std::ios::trunc);
                out.write(backup.data(), static_cast<std::streamsize>(backup.size()));
            } else {
                fsys::remove(xrkit::core::path_from_utf8(ltx), cleanup);
            }
        }
        fsys::remove_all(root, ec);
    });

    // ⑪11.8 CJK 字形四态判定：真字体上逐态验（本机有 msyh=简体全、hpsimplifiedjpan=日语、
    // arial=无 CJK 三种典型形态）。缺字体时**只是不测**，不假绿也不判红。
    reg.add("font: CJK 字形四态判定（⑪11.8）", [](CheckContext& ctx) {
        namespace fnt = xrkit::engine::font;
        namespace fsys = std::filesystem;
        const auto exists = [](const char* path) {
            std::error_code ec;
            return fsys::is_regular_file(xrkit::core::path_from_utf8(path), ec);
        };
        // 判定失败（路径不存在）必须是 unknown，而不是 missing
        const fnt::CjkFontCheck bogus =
            fnt::classify_cjk_font("no_such_font_file_xyz.ttf", 40);
        check(ctx, bogus.state == fnt::CjkFontState::Unknown,
              "打不开的字体应判 unknown（与缺字形分开）");

        // 测试字体路径可由 XRKIT_TEST_CJK_FONT 覆盖，默认使用系统 msyh.ttc。
        const char* env_msyh = std::getenv("XRKIT_TEST_CJK_FONT");
        const std::string msyh_holder = (env_msyh != nullptr && *env_msyh != '\0')
                                            ? std::string(env_msyh)
                                            : std::string("C:/Windows/Fonts/msyh.ttc");
        const char* msyh = msyh_holder.c_str();
        const char* jpan = "C:/Windows/Fonts/hpsimplifiedjpan-regular.ttf";
        const char* latin = "C:/Windows/Fonts/arial.ttf";

        if (exists(msyh)) {
            const fnt::CjkFontCheck cjk = fnt::classify_cjk_font(msyh, 40);
            check(ctx, cjk.state == fnt::CjkFontState::Ok,
                  std::string("简体字体（msyh）应判 ok，实测 ") + fnt::cjk_state_mark(cjk.state));
            check(ctx, cjk.missing.empty(), "msyh 不该有缺字");
        } else {
            xrkit::core::log(xrkit::core::Level::Warn, "自检缺 msyh.ttf，跳过 11.8 的 ok 分支");
        }
        if (exists(jpan)) {
            // 日语字体按 JIS 收字：没有简体专有形、却有繁体形 ⇒ 必须是 japanese
            const fnt::CjkFontCheck jp = fnt::classify_cjk_font(jpan, 40);
            check(ctx, jp.state == fnt::CjkFontState::Japanese,
                  std::string("日语字体（hpsimplifiedjpan）应判 Japanese，实测 ") +
                      fnt::cjk_state_mark(jp.state));
            check(ctx, !jp.missing.empty() && !jp.fallbacks.empty(),
                  "日语字体应给出「缺哪些字 + 能用繁体顶哪些字」");
        } else {
            xrkit::core::log(xrkit::core::Level::Warn,
                             "自检缺 hpsimplifiedjpan，跳过 11.8 的 japanese 分支");
        }
        if (exists(latin)) {
            // 完全画不出汉字的字体：缺字连繁体也补不出来 ⇒ missing（fail-closed）
            const fnt::CjkFontCheck missing = fnt::classify_cjk_font(latin, 40);
            check(ctx, missing.state == fnt::CjkFontState::Missing,
                  std::string("无 CJK 的字体应判 missing，实测 ") +
                      fnt::cjk_state_mark(missing.state));
            check(ctx, missing.fallbacks.empty(), "无 CJK 的字体不该有可用的繁体替代");
        } else {
            xrkit::core::log(xrkit::core::Level::Warn, "自检缺 arial.ttf，跳过 11.8 的 missing 分支");
        }
        // 样本本身是判据的一部分：必须含简体特有的字（老样本漏了它们才会误判）
        const std::string sample = fnt::cjk_sample();
        check(ctx, sample.find("汉") != std::string::npos &&
                      sample.find("测") != std::string::npos &&
                      sample.find("这") != std::string::npos,
              "判定样本里缺了简体特有的字（会被日文字体蒙混过关）");
    });

    // ⑫ 插件契约表与 api.ui 方法表；C ABI 自检块已移除。


    // ⑫12.1/12.4~12.9 注册表：验证注册点被消费、槽位匹配、排序、when 形态和回调异常。
    reg.add("plugin: 十个注册点与消费端（⑫12.1/12.4~12.9）", [](CheckContext& ctx) {
        namespace plug = xrkit::plugin;
        namespace exml = xrkit::engine::xml;
        plug::Registry reg;

        // ── 1) 解密器 / 2) 格式：两个"能力"注册点 ──
        bool decryptor_used = false;
        check(ctx, reg.register_decryptor("t.dll", [](const std::string& path) {
                  return path.find("zzzz") != std::string::npos;
              },
              [&decryptor_used](const std::string& path, std::string& out) {
                  decryptor_used = path.empty();
                  out = "x";
                  return true;
              }),
              "注册解密器失败");
        check(ctx, reg.find_decryptor("a/zzzz.sq_base") != nullptr &&
                      reg.find_decryptor("a/plain.sqfs") == nullptr,
              "解密器没有被消费端按 check 命中（12.1）");
        // check 抛异常时跳过该解密器
        plug::Registry bad_dec;
        bad_dec.register_decryptor("bad.dll", [](const std::string&) -> bool {
            throw std::runtime_error("boom");
        }, [](const std::string&, std::string&) { return true; });
        check(ctx, bad_dec.find_decryptor("x") == nullptr, "抛异常的 check 没被跳过");

        check(ctx, reg.register_format("t.dll", "myfmt", [](const std::string&) { return true; }),
              "注册格式失败");
        check(ctx, reg.formats().size() == 1 && reg.formats()[0].name == "myfmt",
              "格式没有被消费端看到（12.1）");

        // ── 3) 命令 + 4) 挂载点 ──
        const auto cmd = reg.register_command("t.dll", "export_csv", "导出 CSV", [] {});
        check(ctx, cmd.has_value() && *cmd == "t.dll:export_csv",
              "命令 id 应是 <插件>:<动作名>（12.1）");
        check(ctx, !reg.register_command("t.dll", "bad name!", "x", [] {}).has_value(),
              "非法动作名应被拒");
        check(ctx, !reg.register_command("t.dll", "export_csv", "x", [] {}).has_value(),
              "重复命令应被拒");
        check(ctx, !reg.register_command("t.dll", "ok_name", "x", nullptr).has_value(),
              "空 handler 应被拒");
        check(ctx, !reg.register_menu_item("t.dll", "nope", "toolbar", *cmd),
              "未知 host 应被拒（12.4）");
        check(ctx, !reg.register_menu_item("t.dll", "xml", "sidebar", *cmd),
              "未知 location 应被拒（12.4）");
        check(ctx, reg.registration_errors().size() >= 5,
              "被拒的注册必须留下 registration_errors（不许静默）");
        check(ctx, reg.register_menu_item("t.dll", "xml", "toolbar", *cmd, 10), "挂载点注册失败");
        check(ctx, reg.register_menu_item("t.dll", "xml", "toolbar", "t.dll:missing", 0) == false,
              "挂载点引用未注册命令应被拒");
        check(ctx, reg.menu_items_for("xml", "toolbar").size() == 1 &&
                      reg.menu_items_for("xml", "context").empty() &&
                      reg.menu_items_for("fs", "toolbar").empty(),
              "挂载点是**精确匹配**（不跨槽回退，12.4）");

        // ── 5) 下拉条目 + 6) 新建下拉 ──
        check(ctx, reg.register_option_entry("t.dll", "xml", "filter", "我的筛选"), "条目注册失败");
        check(ctx, reg.register_option_entry("t.dll", "xml", "filter", "我的筛选"),
              "重复条目注册失败");
        check(ctx, !reg.register_option_entry("t.dll", "nope", "filter", "x"), "未知 host 应被拒");
        const std::vector<std::string> entries = reg.option_entries_for("xml", "filter");
        check(ctx, entries.size() == 1 && entries[0] == "我的筛选",
              "下拉条目没被消费或没保序去重（12.5）");
        check(ctx, reg.register_option("t.dll", "我的下拉", {"a", "b"}, [] {}, "fs", "top_bar", {},
                                       5),
              "新建下拉注册失败");
        check(ctx, reg.options_for("fs", "top_bar").size() == 1 &&
                      reg.options_for("fs", "bottom").empty(),
              "新建下拉没被消费（12.1）");

        // ── 7) 面板 ──
        check(ctx, reg.register_panel("t.dll", "我的面板", [](void*) { return nullptr; }, "xml",
                                      "top_bar"),
              "面板注册失败");
        check(ctx, !reg.register_panel("t.dll", "坏面板", nullptr, "xml", "top_bar"),
              "空 builder 应被拒");
        check(ctx, reg.panels_for("xml", "top_bar").size() == 1 &&
                      reg.panels_for("xml", "bottom").empty(),
              "面板没被消费（12.1）");

        // ── 8) Hub 页（工具）──
        check(ctx, reg.register_tool("t.dll", "我的页", [](void*) { return nullptr; }, 1),
              "工具页注册失败");
        check(ctx, !reg.register_tool("t.dll", "坏页", nullptr),
              "空 builder 应被拒");
        check(ctx, reg.tools_sorted().size() == 1 && reg.tools_sorted()[0]->name == "我的页",
              "工具页没被消费（12.1）");

        // ── 9) 比较模式（唯一哨兵 + 内置优先 + order 稳定排序）──
        auto make_mode = [](const std::string& name, const std::string& key, int order) {
            plug::CompareModeReg mode;
            mode.spec.name = name;
            mode.spec.key = key;
            mode.spec.order = order;
            mode.spec.columns = {{"rel", "文件", 100}, {"detail", "差异", 100}};
            mode.compare = [](const std::string& rel, const std::string&, const std::string&,
                              const std::string&, const std::string&) {
                exml::XmlCompareResult r;
                r.rel = rel;
                r.consistent = true;
                return r;
            };
            return mode;
        };
        check(ctx, reg.register_compare_mode("t.dll", make_mode("我的模式", "mine", 30)),
              "比较模式注册失败");
        check(ctx, !reg.register_compare_mode("t.dll", make_mode("", "", 0)),
              "空名字/空键的模式应被拒");
        plug::CompareModeReg no_compare = make_mode("无比较", "nocompare", 0);
        no_compare.compare = nullptr;
        check(ctx, !reg.register_compare_mode("t.dll", no_compare), "缺 compare 的模式应被拒");
        // 内置模式（哨兵由注册表统一）：插件与内置同名时**内置赢**（与注册顺序无关）
        plug::CompareModeReg clashing = make_mode("行数/ID 统计", "plugin_stats", 1);
        check(ctx, reg.register_compare_mode(exml::kBuiltinPlugin, clashing),
              "内置模式注册失败");
        int modes_seen = 0;
        bool builtin_won = false;
        for (const plug::CompareModeReg* mode : reg.compare_modes_for()) {
            if (mode->spec.name == "行数/ID 统计") {
                ++modes_seen;
                builtin_won = mode->spec.plugin == exml::kBuiltinPlugin &&
                              mode->spec.key == "plugin_stats";
            }
        }
        check(ctx, modes_seen == 1 && builtin_won,
              "同名模式下内置没有赢 / 没有去重（12.5/12.8）");
        check(ctx, reg.compare_mode("mine") != nullptr && reg.compare_mode("没有这个") == nullptr,
              "按内部键取模式失败");
        const std::vector<const plug::CompareModeReg*> ordered = reg.compare_modes_for();
        check(ctx, ordered.size() == 2 && ordered[0]->spec.key == "plugin_stats",
              "比较模式没按 order 升序（内置那条 order=1 应在前）");

        // ── 10) scan()：清插件贡献但**不动** compare_modes（12.7）──
        const size_t before = reg.compare_modes_for().size();
        reg.scan_clear();
        check(ctx, reg.command_count() == 0 && reg.formats().empty() &&
                      reg.menu_items_for("xml", "toolbar").empty() &&
                      reg.registration_errors().empty(),
              "scan 没有清掉插件贡献");
        check(ctx, reg.compare_modes_for().size() == before,
              "scan() 把 compare_modes 也清了（12.7：内置与插件共用一张表）");

        // ── 12.6 when 三形态 ──
        plug::WhenSpec always;
        check(ctx, plug::when_ok(always, {}), "空 when 应恒真");
        plug::WhenSpec match;
        match.match.push_back({"mode", std::string("文本")});
        plug::Context hit;
        hit["mode"] = std::string("文本");
        plug::Context miss;
        miss["mode"] = std::string("统计");
        check(ctx, plug::when_ok(match, hit) && !plug::when_ok(match, miss) &&
                      !plug::when_ok(match, {}),
              "dict 形式 when 不满足时判真（缺键应不满足）");
        plug::WhenSpec null_match;
        null_match.match.push_back({"k", plug::ContextValue{}});  // 期望 None
        check(ctx, plug::when_ok(null_match, {}),
              "期望 None 时缺键应命中（Python 的 ctx.get(k) == None 语义）");
        plug::WhenSpec boom;
        boom.predicate = [](const plug::Context&) -> bool { throw std::runtime_error("x"); };
        check(ctx, !plug::when_ok(boom, {}), "when 回调抛异常应判 False");
        plug::WhenSpec pred;
        pred.predicate = [](const plug::Context& c) {
            const auto it = c.find("loaded");
            return it != c.end() && it->second.has_value() && *it->second == "1";
        };
        plug::Context loaded;
        loaded["loaded"] = std::string("1");
        check(ctx, plug::when_ok(pred, loaded) && !plug::when_ok(pred, {}),
              "可调用 when 没生效");

        // ── 12.9 回调抛异常：绝不冒出去，也绝不静默 ──
        plug::Registry throwing;
        throwing.invoke("t.dll", "命令执行", [] { throw std::runtime_error("kaboom"); });
        check(ctx, throwing.registration_errors().size() == 1 &&
                      throwing.registration_errors()[0].message.find("kaboom") != std::string::npos,
              "插件回调抛异常没被捕获记账（12.9）");
    });

    // 视频进度与取消令牌
    reg.add("video: 进度取样与取消令牌", [](CheckContext& ctx) {
        namespace vid = xrkit::engine::video;
        // time= 的第 4 组按厘秒计算，percent 上限 99.5
        const vid::ProgressSample half =
            vid::progress_from_line("frame= 100 time=00:00:05.00 bitrate=1", 10.0);
        check(ctx, half.matched && half.percent > 49.9 && half.percent < 50.1,
              "time=00:00:05.00 / 10s 应为 ~50%");
        const vid::ProgressSample cs =
            vid::progress_from_line("time=00:00:01.50", 10.0);
        check(ctx, cs.matched && cs.percent > 14.9 && cs.percent < 15.1,
              "厘秒要按 /100 算（1.50s / 10s = 15%）");
        const vid::ProgressSample capped =
            vid::progress_from_line("time=01:00:00.00", 10.0);
        check(ctx, capped.matched && capped.percent == 99.5, "超过 100% 要封顶 99.5");
        const vid::ProgressSample none = vid::progress_from_line("frame= 1 fps=0", 10.0);
        check(ctx, !none.matched, "没有 time= 的行不该算进度");
        const vid::ProgressSample nodur = vid::progress_from_line("time=00:00:05.00", 0.0);
        check(ctx, !nodur.matched, "duration<=0 时不算进度");
        // 首处匹配（Python `search` 语义），后面的 time= 不覆盖
        const vid::ProgressSample first =
            vid::progress_from_line("time=00:00:01.00 x time=00:00:09.00", 10.0);
        check(ctx, first.matched && first.percent > 9.9 && first.percent < 10.1,
              "一行里多个 time= 只取第一处（search 语义）");
        vid::CancelToken token;
        check(ctx, !token.cancelled(), "取消令牌初始应为未取消");
        token.cancel();
        check(ctx, token.cancelled(), "cancel() 后应为已取消");
        token.reset();
        check(ctx, !token.cancelled(), "只有 reset() 能清零");
    });

    // XML 声明改写大小写不敏感
    reg.add("font: XML 声明改写（大写声明/大写 ENCODING 也要认）", [](CheckContext& ctx) {
        namespace ef = xrkit::engine::font;
        const std::string upper =
            "<?XML version=\"1.0\" ENCODING=\"windows-1251\"?>\n<root/>";
        const std::string fixed = ef::rewrite_xml_declaration_encoding(upper);
        check(ctx, fixed.find("utf-8") != std::string::npos,
              "大写 XML 声明没被改写成 utf-8（大小写敏感的老毛病）：" + fixed);
        check(ctx, fixed.find("<root/>") != std::string::npos, "声明之外的正文被弄坏了");
        // 小写声明当然也要认（回归）
        const std::string lower = "<?xml version=\"1.0\" encoding='cp1251'?>\n<a/>";
        const std::string fixed2 = ef::rewrite_xml_declaration_encoding(lower);
        check(ctx, fixed2.find("utf-8") != std::string::npos, "小写声明改写失败：" + fixed2);
        // 没有声明 ⇒ 原样返回
        const std::string plain = "<a b=\"1\"/>";
        check(ctx, ef::rewrite_xml_declaration_encoding(plain) == plain, "没有声明时不该动内容");
    });

    // 散装层：真实目录生成与包同形的条目表
    xrkit_cli::register_version_store_check(reg);
    reg.add("fs: 散装层条目收集（与包同形、目录也算、排序确定）", [](CheckContext& ctx) {
        namespace efs = xrkit::engine::fs;
        namespace core = xrkit::core;
        std::error_code ec;
        const std::filesystem::path work = std::filesystem::temp_directory_path(ec) /
                                           "xrkit_selftest_loose";
        std::filesystem::remove_all(work, ec);
        std::filesystem::create_directories(work / "sub", ec);
        std::filesystem::create_directories(work / "empty", ec);
        {
            std::string err;
            check(ctx, core::write_file_atomic(core::path_to_utf8(work / "a.txt"),
                                               std::vector<uint8_t>{'A'}, true, err),
                  "准备散装层样本失败");
            check(ctx, core::write_file_atomic(core::path_to_utf8(work / "sub" / "b.txt"),
                                               std::vector<uint8_t>{'B'}, true, err),
                  "准备子目录样本失败");
        }
        std::string error;
        const auto entries = efs::loose_entries(core::path_to_utf8(work), error);
        check(ctx, error.empty(), "loose_entries 报错：" + error);
        std::vector<std::string> files;
        std::vector<std::string> dirs;
        for (const auto& item : entries) {
            (item.is_dir ? dirs : files).push_back(item.path);
        }
        check(ctx, files.size() == 2 && files[0] == "a.txt" && files[1] == "sub/b.txt",
              "散装层文件条目不对（应为 a.txt 与 sub/b.txt）");
        check(ctx, std::find(dirs.begin(), dirs.end(), std::string("empty")) != dirs.end() &&
                      std::find(dirs.begin(), dirs.end(), std::string("sub")) != dirs.end(),
              "散装层目录条目不对（empty/sub 都要在，空目录也算）");
        check(ctx, std::is_sorted(entries.begin(), entries.end()),
              "散装层条目未按字节序排序（渲染确定性要求）");
        // 不存在的目录 ⇒ 明确报错（不是静默空表）
        const auto missing = efs::loose_entries(core::path_to_utf8(work / "nope"), error);
        check(ctx, !error.empty() && missing.empty(),
              "不存在的散装目录必须报错，不许静默返回空表");
        // P17-110：不跟随软链接或 junction，并设置遍历上限；自指 junction 由独立门禁步骤验证。
        std::filesystem::remove_all(work, ec);
    });

    // 字库字符集剔除日文假名，保留汉字、西里尔和西欧字符
    reg.add("font: 字符集剔掉日文假名（汉字/西里尔保留）", [](CheckContext& ctx) {
        std::set<uint32_t> chars{0x0041,     // A
                                 0x0410,     // А（西里尔）
                                 0x00C9,     // É（西欧）
                                 0x6C49,     // 汉（译文汉字 —— 必须留）
                                 0x3042,     // あ
                                 0x30A2,     // ア
                                 0x31F0,     // ㇰ（片假名扩展）
                                 0xFF76};    // ｶ（半角片假名）
        xrkit::engine::font::strip_japanese_kana(chars);
        check(ctx, chars.count(0x3042) == 0 && chars.count(0x30A2) == 0 &&
                      chars.count(0x31F0) == 0 && chars.count(0xFF76) == 0,
              "日文假名（含扩展/半角）必须被剔掉");
        check(ctx, chars.count(0x0041) == 1 && chars.count(0x0410) == 1 &&
                      chars.count(0x00C9) == 1 && chars.count(0x6C49) == 1,
              "ASCII/西里尔/西欧/译文汉字都不许被误剔");
    });

    // ⑫12.1 decryptor 消费端：加密包解密交给外部插件
    reg.add("plugin: decryptor 消费端（加载 DB 前问插件）", [](CheckContext& ctx) {
        namespace plug = xrkit::plugin;
        namespace core = xrkit::core;
        std::error_code ec;
        const std::filesystem::path work = std::filesystem::temp_directory_path(ec) /
                                           "xrkit_selftest_decrypt";
        std::filesystem::remove_all(work, ec);
        std::filesystem::create_directories(work, ec);
        const std::string dir = core::path_to_utf8(work);
        const std::string enc = dir + "/gamedata.db_enc";
        {
            std::vector<uint8_t> cipher{0xDE, 0xAD, 0xBE, 0xEF};
            std::string err;
            check(ctx, core::write_file_atomic(enc, cipher, true, err), "准备加密样本失败");
        }

        // ① 没有解密器 ⇒ 原样放行（行为与不做这件事一致）
        {
            plug::Registry empty;
            const plug::DecryptGateResult r = plug::gate_db_path(empty, enc, dir);
            check(ctx, r.ok && !r.used_plugin && r.path == enc,
                  "没有解密器时不该改变路径/判定");
        }

        // ② 命中且解密成功 ⇒ 明文落盘、路径换成解密产物
        {
            plug::Registry registry;
            check(ctx,
                  registry.register_decryptor(
                      "nlc.dll", [](const std::string& p) { return p.size() > 4; },
                      [](const std::string&, std::string& out) {
                          out = "DECRYPTED-DB";
                          return true;
                      }),
                  "注册解密器失败");
            const plug::DecryptGateResult r = plug::gate_db_path(registry, enc, dir);
            check(ctx, r.ok && r.used_plugin && r.path != enc && r.path.find(".decrypted") !=
                                                                      std::string::npos,
                  "命中解密器后没换成解密产物");
            if (r.ok && r.used_plugin) {
                std::ifstream in(core::path_from_utf8(r.path), std::ios::binary);
                const std::string got((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
                check(ctx, got == "DECRYPTED-DB", "解密结果内容不对");
            }
        }

        // ③ 命中但解密失败 ⇒ **可见失败**（不许回落）
        {
            plug::Registry registry;
            registry.register_decryptor("bad.dll",
                                        [](const std::string&) { return true; },
                                        [](const std::string&, std::string&) { return false; });
            const plug::DecryptGateResult r = plug::gate_db_path(registry, enc, dir);
            check(ctx, !r.ok && !r.error.empty() && r.path == enc,
                  "解密失败必须 visible（ok=false + 理由），不许静默回落");
        }
        std::filesystem::remove_all(work, ec);
    });

    // 原子写的路径编码安全：使用 ACP 无法表示的韩文路径验证 UTF-8 转换正确。
    reg.add("core: 原子写在非 ACP 路径下必须成功（韩文）", [](CheckContext& ctx) {
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) /
            xrkit::core::path_from_utf8("xrkit_selftest_한글");
        const std::filesystem::path file = dir / xrkit::core::path_from_utf8("파일.txt");
        const std::vector<uint8_t> data{0x41, 0x00, 0x42, 0xFF};
        std::string error;
        const bool ok = xrkit::core::write_file_atomic(xrkit::core::path_to_utf8(file), data,
                                                       /*atomic=*/true, error);
        check(ctx, ok, "非 ACP 字符（韩文）的路径原子写失败：" + error);
        if (ok) {
            std::ifstream in(file, std::ios::binary);
            const std::string got((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
            check(ctx, got.size() == data.size() &&
                          std::memcmp(got.data(), data.data(), data.size()) == 0,
                  "写回内容与输入不一致（非 ACP 路径）");
            std::filesystem::path part = file;
            part += L".part";
            check(ctx, !std::filesystem::exists(part), "原子写留下了 .part");
        }
        std::filesystem::remove(file, ec);
        std::filesystem::remove(dir, ec);
    });
    // 原子写写后校验：边写边算哈希，写完与内存数据比对；用 WriteProbe 注入验证失败路径。
    reg.add("core: 原子写自校验（边写边算哈希 / 读回开关，各自先红后绿）", [](CheckContext& ctx) {
        namespace core = xrkit::core;
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "xrkit_selftest_atomic_verify";
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        // 两条锁各用独立文件，避免读回校验污染另一条断言的产物
        const std::filesystem::path stream_file = dir / "stream.bin";
        const std::filesystem::path readback_file = dir / "readback.bin";
        const auto part_of = [](const std::filesystem::path& p) {
            std::filesystem::path q = p;
            q += L".part";
            return q;
        };
        std::vector<uint8_t> data(4096);
        for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7 + 13);
        const auto read_back = [](const std::filesystem::path& p) {
            std::ifstream in(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        };
        const std::string want(reinterpret_cast<const char*>(data.data()), data.size());

        // 本检查**自带**一份探针（不依赖命令行开关）：这样 `--selftest` 单独跑也照样验。
        // 每次都用**全新**的 `WriteProbe` 覆盖（`set_write_probe` 是进程级的 ⇒ 不覆盖就会把
        // 命令行 `--verify-readback` 装的那一份留在外面）。探针函数的存活期由
        // `make_atomic_selftest_probe()` 的静态量保证（见它的注释）。
        //   Arm::Off        零注入
        //   Arm::TempFile   写完之后动一下 `.part`（只该被**读回**档抓住）
        //   Arm::BadHash    把比对用的期望哈希换掉（只该被**流式自校验**抓住）
        enum class Arm { Off, TempFile, BadHash };
        const auto arm = [](Arm kind) {
            static const xrkit::core::WriteProbe kSelftest = make_atomic_selftest_probe();
            xrkit::core::WriteProbe probe;
            if (kind == Arm::TempFile) {
                probe.tamper_temp_file = kSelftest.tamper_temp_file;
            } else if (kind == Arm::BadHash) {
                // 一个**合法但不同**的哈希值（真值由同一函数算出，这里取它的按位取反，
                // 保证非 0、且几乎不可能与任何真值相同）。
                probe.tamper_expected_hash = ~0xA5A5A5A5A5A5A5A5ULL;
            }
            g_atomic_probe_armed = (kind != Arm::Off);
            xrkit::core::set_write_probe(probe);
        };
        const core::WriteProbe saved = core::set_write_probe(core::WriteProbe{});

        // ── 流式档（默认路径）：绿 → 注入红 → 还原绿 ──
        // ① 正常写：必须绿，且不留 `.part`
        {
            std::string error;
            const bool ok = core::write_file_atomic(core::path_to_utf8(stream_file), data,
                                                    /*atomic=*/true, error,
                                                    core::WriteVerify::Streamed);
            check(ctx, ok, "流式自校验的正常写失败：" + error);
            check(ctx, read_back(stream_file) == want, "流式档写出的内容与输入不一致");
            check(ctx, !std::filesystem::exists(part_of(stream_file)),
                  "流式档正常写之后留下了 .part");
        }
        // ② 注入"期望哈希不对" ⇒ 流式自校验必须红，且不许 rename、要清 `.part`
        std::filesystem::remove(stream_file, ec);   // 先删目标，好断言"没被 rename 出来"
        {
            arm(Arm::BadHash);
            std::string error;
            const bool ok = core::write_file_atomic(core::path_to_utf8(stream_file), data,
                                                    /*atomic=*/true, error,
                                                    core::WriteVerify::Streamed);
            const bool part_left = std::filesystem::exists(part_of(stream_file));
            const bool target_left = std::filesystem::exists(stream_file);
            arm(Arm::Off);
            check(ctx, !ok, "注入「期望哈希不对」竟被判为成功（自校验是永远为真的锁）");
            check(ctx, !error.empty(), "自校验失败却没有理由（零静默：要给逐条原因）");
            check(ctx, !target_left, "自校验失败却还是 rename 出了目标文件");
            check(ctx, !part_left, "自校验失败却留下了 .part");
            check(ctx, error.find("自校验不一致") != std::string::npos,
                  "自校验失败的理由不对：" + error);
        }
        // ③ 撤掉注入 ⇒ 绿：证明②的红来自注入，不是永远为红
        {
            arm(Arm::Off);
            std::string error;
            const bool ok = core::write_file_atomic(core::path_to_utf8(stream_file), data,
                                                    /*atomic=*/true, error,
                                                    core::WriteVerify::Streamed);
            check(ctx, ok, "撤掉注入后还是红（锁有残留状态）：" + error);
            check(ctx, read_back(stream_file) == want, "撤掉注入后内容不对");
        }

        // ── 读回档（开关路径）：注入"改临时文件的一个字节" ⇒ 必须抓住 ──
        std::filesystem::remove(readback_file, ec);
        {
            arm(Arm::TempFile);
            std::string error;
            const bool ok = core::write_file_atomic(core::path_to_utf8(readback_file), data,
                                                    /*atomic=*/true, error,
                                                    core::WriteVerify::Readback);
            const bool part_left = std::filesystem::exists(part_of(readback_file));
            const bool target_left = std::filesystem::exists(readback_file);
            arm(Arm::Off);
            check(ctx, !ok, "读回档没抓住「临时文件被改了一个字节」—— 它没有真在读回");
            check(ctx, !error.empty(), "读回档失败了却没有理由");
            check(ctx, !part_left, "读回档失败却留下了 .part");
            check(ctx, !target_left, "读回档失败却还是 rename 出了目标文件");
        }
        // ⑤ 同一枚文件的**正常**读回档：必须绿、内容逐字节一致（对照：开关本身不改变产物）
        {
            std::string error;
            const bool ok = core::write_file_atomic(core::path_to_utf8(readback_file), data,
                                                    /*atomic=*/true, error,
                                                    core::WriteVerify::Readback);
            check(ctx, ok, "读回档的正常写失败：" + error);
            check(ctx, read_back(readback_file) == want, "读回档写出的内容与输入不一致");
            check(ctx, !std::filesystem::exists(part_of(readback_file)),
                  "读回档正常写之后留下了 .part");
        }

        core::set_write_probe(saved);
        std::filesystem::remove_all(dir, ec);
    });

    // T-03：默认 Streamed 档必须检测落点短写，报错并清理 .part，不承诺断电场景。
    reg.add("core: 写后校验能检测**落点短写**（Streamed 档；不承诺断电）", [](CheckContext& ctx) {
        namespace core = xrkit::core;
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "xrkit_selftest_t03_shortwrite";
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path target = dir / "short.bin";
        std::filesystem::path part = target;
        part += L".part";
        const std::vector<uint8_t> data(4096, 0x7B);

        core::WriteProbe probe;
        probe.truncate_temp_file = [](const std::string& path_utf8) -> bool {
            std::error_code e;
            const std::filesystem::path p = core::path_from_utf8(path_utf8);
            const std::uintmax_t n = std::filesystem::file_size(p, e);
            if (e || n == 0) return false;
            std::filesystem::resize_file(p, n - 1, e);
            return !e;
        };
        const core::WriteProbe saved = core::set_write_probe(probe);
        std::string error;
        const bool ok = core::write_file_atomic(core::path_to_utf8(target), data,
                                                /*atomic=*/true, error,
                                                core::WriteVerify::Streamed);
        const bool part_left = std::filesystem::exists(part);
        const bool target_left = std::filesystem::exists(target);
        core::set_write_probe(saved);

        check(ctx, !ok, "落点短写（临时文件被截 1 字节）竟被 Streamed 档判为**成功** —— 这条锁恒真");
        check(ctx, !error.empty(), "落点短写失败了却没有理由（零静默：要给逐条原因）");
        check(ctx, error.find("自校验") != std::string::npos, "落点短写的理由不对：" + error);
        check(ctx, !target_left, "落点短写还是 rename 出了目标文件");
        check(ctx, !part_left, "落点短写留下了 .part");

        // 反向格：撤掉注入 ⇒ 同一条路必须绿
        std::string error2;
        const bool ok2 = core::write_file_atomic(core::path_to_utf8(target), data,
                                                 /*atomic=*/true, error2,
                                                 core::WriteVerify::Streamed);
        check(ctx, ok2, "撤掉落点短写注入后还是红（锁有残留状态）：" + error2);
        std::filesystem::remove_all(dir, ec);
    });

    // 解包校验档位使用行为型判据：默认 Streamed，--verify-readback 使用 Readback。
    reg.add("core: 解包写后校验档位＝行为型锁（默认 Streamed / --verify-readback Readback）",
            [](CheckContext& ctx) {
                namespace core = xrkit::core;
                namespace efs = xrkit::engine::fs;
                std::error_code ec;
                const std::filesystem::path dir =
                    std::filesystem::temp_directory_path(ec) / "xrkit_selftest_verify_mode";
                std::filesystem::remove_all(dir, ec);
                std::filesystem::create_directories(dir, ec);
                const std::filesystem::path pkg = dir / "xr.db";

                std::vector<efs::DbPackItem> items;
                efs::DbPackItem one;
                one.path = "a.txt";
                one.data = {'A', 'B', 'C'};
                items.push_back(one);
                const std::vector<uint8_t> raw = efs::pack_db(items, efs::DbFormat::Xdb);
                bool wrote = false;
                {
                    std::ofstream out(pkg, std::ios::binary | std::ios::trunc);
                    wrote = static_cast<bool>(out);
                    if (wrote) {
                        out.write(reinterpret_cast<const char*>(raw.data()),
                                  static_cast<std::streamsize>(raw.size()));
                    }
                }
                check(ctx, wrote && std::filesystem::exists(pkg), "行为型锁：夹具包没造出来");

                // 探针逐次回调 ⇒ 记下**每一次**实际用的档位（顺序即调用顺序）。
                //   探针生命周期与 write_file_atomic 的回调签名一致
                auto record = +[](const std::string&, core::WriteVerify mode) {
                    g_verify_probe_log.push_back(mode);
                };
                core::WriteProbe probe;
                probe.record = record;
                g_verify_probe_log.clear();
                const core::WriteProbe saved_probe = core::set_write_probe(probe);

                const auto unpack_with = [&](bool readback, const std::string& out_name) {
                    efs::ExtractTreeOptions options;
                    options.verify_readback = readback;
                    return efs::extract_package(core::path_to_utf8(pkg),
                                                core::path_to_utf8(dir / out_name), options);
                };

                // ① 默认档（用户没给开关）
                const efs::ExtractTreeResult first = unpack_with(false, "out_default");
                const std::vector<core::WriteVerify> after_default = g_verify_probe_log;
                check(ctx, first.ok && first.files_written == 1,
                      "行为型锁：默认档解包没写出 1 个文件（files=" +
                          std::to_string(first.files_written) + " error=" + first.error + "）");
                // ② 读回档（`--verify-readback` 那一档）
                const efs::ExtractTreeResult second = unpack_with(true, "out_readback");
                const std::vector<core::WriteVerify> after_readback = g_verify_probe_log;
                core::set_write_probe(saved_probe);

                // 判据：两次各写一次、各报一次 ⇒ 共 2 条；**第 1 条必须是 Streamed、第 2 条必须是
                // Readback**（顺序与调用顺序一致）。
                check(ctx, after_default.size() == 1,
                      "行为型锁：默认档应当只报一次写档位（实测 " +
                          std::to_string(after_default.size()) + " 次）");
                check(ctx, after_default.size() == 1 &&
                               after_default[0] == core::WriteVerify::Streamed,
                      "行为型锁：**默认档必须走 Streamed**（零额外读盘）—— 实测走了 Readback 或没报");
                check(ctx, after_readback.size() == 2 &&
                               after_readback[1] == core::WriteVerify::Readback,
                      "行为型锁：**--verify-readback 必须走 Readback** —— 实测档位没换");
                check(ctx, second.ok && second.files_written == 1,
                      "行为型锁：读回档解包没写出 1 个文件（error=" + second.error + "）");
                g_verify_probe_log.clear();
                std::filesystem::remove_all(dir, ec);
            });

    // 落点覆盖可见：解包覆盖已有文件时逐条报出路径并计数，默认落点不变。
    reg.add("core: 落点覆盖可见（逐条 + 计数；零静默）", [](CheckContext& ctx) {
        namespace core = xrkit::core;
        namespace efs = xrkit::engine::fs;
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "xrkit_selftest_overwrite";
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path pkg = dir / "ov.db";

        std::vector<efs::DbPackItem> items;
        efs::DbPackItem one;
        one.path = "dir/keep.txt";
        one.data = {'K'};
        items.push_back(one);
        const std::vector<uint8_t> raw = efs::pack_db(items, efs::DbFormat::Xdb);
        bool wrote = false;
        {
            std::ofstream out(pkg, std::ios::binary | std::ios::trunc);
            wrote = static_cast<bool>(out);
            if (wrote) {
                out.write(reinterpret_cast<const char*>(raw.data()),
                          static_cast<std::streamsize>(raw.size()));
            }
        }
        check(ctx, wrote, "覆盖锁：夹具包没造出来");

        // 落点照**引擎**那条规则算（与 GUI/CLI 同一个函数）：不带壳 ⇒ <根>/<包名>
        const std::string target = efs::unpack_target_dir(
            core::path_to_utf8(dir / "out"), core::path_to_utf8(pkg), {"dir/keep.txt"});
        const efs::ExtractTreeResult first = efs::extract_package(
            core::path_to_utf8(pkg), target, efs::ExtractTreeOptions{});
        check(ctx, first.ok && first.files_written == 1,
              "覆盖锁：第一遍解包没成功（error=" + first.error + "）");
        check(ctx, first.overwritten_size() == 0,
              "覆盖锁：**第一遍**不该报覆盖（落点本来是空的）—— 实测 " +
                  std::to_string(first.overwritten_size()) + " 条");
        // 第二遍：落点上已经有那个文件了 ⇒ 必须**逐条**报出来 + 计数非零
        const efs::ExtractTreeResult second = efs::extract_package(
            core::path_to_utf8(pkg), target, efs::ExtractTreeOptions{});
        check(ctx, second.ok && second.files_written == 1,
              "覆盖锁：第二遍解包没成功（error=" + second.error + "）");
        check(ctx, second.overwritten_size() == 1,
              "覆盖锁：第二遍必须报出**恰好 1 条**被覆盖的文件 —— 实测 " +
                  std::to_string(second.overwritten_size()) + " 条（静默覆盖＝红）");
        check(ctx, second.overwritten_size() == 1 && second.overwritten[0] == "dir/keep.txt",
              "覆盖锁：被覆盖的路径要**逐条**报对（期望 dir/keep.txt）");
        std::filesystem::remove_all(dir, ec);
    });

    // ⑫12.1/12.2/12.3 纯 C ABI：**像插件那样**通过函数表把 10 个注册点全跑一遍，
    // 插件注册、加载失败不阻塞启动、命令 id 生命周期等 C ABI 自检块已移除。


    // ⑥6.7 路径越界判据：归档条目名视为不可信输入，拒绝时必须给出理由。
    reg.add("fs: 路径越界拒因逐条生效（⑥6.7；含 F-1 的尾随空格/点与段内冒号）", [](CheckContext& ctx) {
        namespace efs = xrkit::engine::fs;
        const std::string root = "C:/xrkit_out_root";

        struct Reject {
            const char* rel;
            const char* why;
        };
        const Reject rejects[] = {
            {"", "空"},
            {"/etc/passwd", "绝对路径"},
            {"//server/share/x", "UNC"},
            {"C:/windows/system32/x", "盘符"},
            {"../x", "上级"},
            {"a/../../x", "深层上级"},
            {"a/b/../../../x", "三段上级"},
            {"a/D:/b", "盘符相对（靠兜底复核拦）"},
            // F-1：拦截 .. 时需考虑 Windows 会剥掉组件末尾空格和点
            {".. /x", "尾随空格绕过 `..`"},
            {".. ./x", "尾随空格+点绕过 `..`"},
            {"a/.. /b", "中段尾随空格绕过 `..`"},
            {".. /", "尾随空格的 `..`（末尾空段）"},
            {".. .", "整条就是带尾随点的 `..`"},
            {".../x", "剥掉尾随点后为空的分段"},
            {"   /x", "全空格分段"},
            {"ok.txt:evil", "段内冒号（NTFS 数据流 ADS）"},
            {"a/b:c", "中段冒号（NTFS 数据流 ADS）"},
        };
        for (const Reject& r : rejects) {
            const efs::OutPathResult got = efs::safe_out_path(root, r.rel);
            check(ctx, !got.ok, std::string("应拒而被接受：") + r.why + " [" + r.rel + "]");
            check(ctx, got.ok || !got.reason.empty(),
                  std::string("拒了但没给理由：") + r.why + " [" + r.rel + "]");
        }

        struct Accept {
            const char* rel;
            const char* want;  // 去掉 root 之后的相对路径（'/' 分隔）
        };
        const Accept accepts[] = {
            {"a/b.txt", "a/b.txt"},
            {"a//b.txt", "a/b.txt"},      // 空段被丢掉
            {"a/./b.txt", "a/b.txt"},     // `.` 段同上
            {"a\\b.txt", "a/b.txt"},      // 反斜杠先归一
            {"deep/deeper/x.dds", "deep/deeper/x.dds"},
            // 尾随空格/点不是 ..，不能拒绝，但落点按 Windows 有效名归一
            {"a. /b.txt", "a/b.txt"},
            {"a/b.txt.", "a/b.txt"},
            {"a/b.txt ", "a/b.txt"},
        };
        for (const Accept& a : accepts) {
            const efs::OutPathResult got = efs::safe_out_path(root, a.rel);
            check(ctx, got.ok, std::string("应接受而被拒：") + got.reason + " [" + a.rel + "]");
            if (!got.ok) continue;
            // 落盘路径必须以 root 的规范化结果为**组件级**前缀（不是字符串前缀）
            std::string tail = got.path;
            const size_t pos = tail.find("xrkit_out_root");
            if (pos == std::string::npos) {
                check(ctx, false, "落盘路径里找不到输出根: " + got.path);
                continue;
            }
            tail = tail.substr(pos + std::string("xrkit_out_root").size());
            while (!tail.empty() && (tail.front() == '/' || tail.front() == '\\')) tail.erase(0, 1);
            std::string want = a.want;
            for (char& c : tail) {
                if (c == '\\') c = '/';
            }
            check(ctx, tail == want, "规范化结果不符：得到 " + tail + "，期望 " + want);
        }
    });
}

}  // namespace

// 依赖探针计数：skip 单独统计，不与 ok 混同。
struct DepCounts {
    int ok = 0;
    int skip = 0;
    int fail = 0;
};

namespace {

void register_dep_checks(xrkit::core::CheckRegistry& reg, DepCounts& counts) {
    using xrkit::core::CheckContext;
    using xrkit::core::check;
    using ProbeFn = xrkit::engine::ProbeResult (*)();

    struct Item {
        const char* name;
        ProbeFn fn;
    };
    static const Item items[] = {
        {"deps: zlib 往返压缩", &xrkit::engine::probe_zlib},
        {"deps: lz4 往返压缩", &xrkit::engine::probe_lz4},
        {"deps: zstd 往返压缩", &xrkit::engine::probe_zstd},
        {"deps: xz/liblzma 往返压缩", &xrkit::engine::probe_xz},
        {"deps: lzo 往返压缩", &xrkit::engine::probe_lzo},
        {"deps: PCRE2 lookbehind 匹配", &xrkit::engine::probe_pcre2},
        {"deps: FreeType 字形栅格", &xrkit::engine::probe_freetype},
    };

    for (const Item& item : items) {
        reg.add(item.name, [fn = item.fn, &counts](CheckContext& ctx) {
            const xrkit::engine::ProbeResult r = fn();
            if (r.skipped) {
                ++counts.skip;
            } else if (r.ok) {
                ++counts.ok;
            } else {
                ++counts.fail;
            }
            xrkit::core::log(r.ok ? xrkit::core::Level::Info : xrkit::core::Level::Warn, r.detail);
            check(ctx, r.ok || r.skipped, r.detail);
        });
    }
}

}  // namespace

// ── P16-1b：站点表的**文本形态**（只有 CLI/判据用；插件侧直接给值类型）──────────
//   每行一条：`site id=… kind=… offset=0x… expect="41 8B" patched="E8 …" [helper=A]
//   [tail="…"] [before="…"] [after="…"] [layout_delta=0x…] [layout_section=.text] [note="…"]`
//   取值可加双引号（含空格时必须加）；`#` 开头是注释。
namespace {

std::vector<std::string> split_tokens(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quote = false;
    for (char c : line) {
        if (c == '"') { in_quote = !in_quote; cur.push_back(c); continue; }
        if (!in_quote && (c == ' ' || c == '\t')) {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string strip_quotes(const std::string& v) {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') return v.substr(1, v.size() - 2);
    return v;
}

bool parse_u64(const std::string& text, uint64_t& out) {
    try {
        size_t used = 0;
        out = std::stoull(text, &used, 0);
        return used == text.size();
    } catch (...) {
        return false;
    }
}

bool parse_patch_sites(const std::string& text,
                       std::vector<xrkit::engine::patch::PatchSite>& out, std::string& error) {
    int line_no = 0;
    for (const std::string& raw_line : [&] {
             std::vector<std::string> lines;
             std::string cur;
             for (char c : text) {
                 if (c == '\n') { lines.push_back(cur); cur.clear(); }
                 else if (c != '\r') cur.push_back(c);
             }
             if (!cur.empty()) lines.push_back(cur);
             return lines;
         }()) {
        ++line_no;
        const std::string line = [&] {
            std::string t = raw_line;
            const size_t hash = t.find('#');
            if (hash != std::string::npos) t = t.substr(0, hash);
            return t;
        }();
        const std::vector<std::string> tokens = split_tokens(line);
        if (tokens.empty()) continue;
        if (tokens[0] != "site") {
            error = "第 " + std::to_string(line_no) + " 行不是 `site` 开头";
            return false;
        }
        xrkit::engine::patch::PatchSite site;
        for (size_t i = 1; i < tokens.size(); ++i) {
            const size_t eq = tokens[i].find('=');
            if (eq == std::string::npos) {
                error = "第 " + std::to_string(line_no) + " 行的 token 缺 `=`：" + tokens[i];
                return false;
            }
            const std::string key = tokens[i].substr(0, eq);
            const std::string val = strip_quotes(tokens[i].substr(eq + 1));
            if (key == "id") site.id = val;
            else if (key == "kind") site.kind = val;
            else if (key == "offset") {
                if (!parse_u64(val, site.offset)) {
                    error = "第 " + std::to_string(line_no) + " 行 offset 解析不了：" + val;
                    return false;
                }
            } else if (key == "expect") site.expect_hex = val;
            else if (key == "patched") site.patched_hex = val;
            else if (key == "helper") site.helper = val;
            else if (key == "tail") site.tail_hex = val;
            else if (key == "before") site.before_hex = val;
            else if (key == "after") site.after_hex = val;
            else if (key == "layout_delta") {
                if (!parse_u64(val, site.layout_delta)) {
                    error = "第 " + std::to_string(line_no) + " 行 layout_delta 解析不了：" + val;
                    return false;
                }
            } else if (key == "layout_section") site.layout_section = val;
            else if (key == "note") site.note = val;
            else {
                error = "第 " + std::to_string(line_no) + " 行有未知键：" + key;
                return false;
            }
        }
        if (site.id.empty() || site.kind.empty()) {
            error = "第 " + std::to_string(line_no) + " 行缺 id 或 kind";
            return false;
        }
        out.push_back(site);
    }
    if (out.empty()) {
        error = "一份站点都没解析到（空表不算一份表）";
        return false;
    }
    return true;
}

}  // namespace

namespace {

// C1：CLI 写盘点统一入口，只负责写盘并返回状态，打印与覆盖守卫留在各站点。
enum class CliWriteStatus { Ok, OpenFailed, WriteFailed };

// C2：内部使用 write_file_atomic；先判父目录，不存在时映射为 OpenFailed。
// 校验档位使用默认 Streamed，不为读回支付额外 I/O。
inline CliWriteStatus write_cli_output_impl(const std::string& path_utf8, const uint8_t* data,
                                           size_t size) {
    const std::filesystem::path target = xrkit::core::path_from_utf8(path_utf8);
    const std::filesystem::path parent = target.parent_path();
    if (!parent.empty()) {
        std::error_code dir_ec;
        if (!std::filesystem::exists(parent, dir_ec) || dir_ec) {
            return CliWriteStatus::OpenFailed;   // 父目录不存在时保持打不开的语义
        }
    }
    std::string why;
    const std::vector<uint8_t> bytes(data, data + size);
    if (xrkit::core::write_file_atomic(path_utf8, bytes, /*atomic=*/true, why)) {
        return CliWriteStatus::Ok;
    }
    return CliWriteStatus::WriteFailed;
}

inline CliWriteStatus write_cli_output(const std::string& path_utf8,
                                       const std::vector<uint8_t>& bytes) {
    return write_cli_output_impl(path_utf8, bytes.data(), bytes.size());
}

inline CliWriteStatus write_cli_output(const std::string& path_utf8, std::string_view text) {
    return write_cli_output_impl(path_utf8, reinterpret_cast<const uint8_t*>(text.data()),
                                 text.size());
}

}  // namespace


namespace {
// 追更用：一次遍历收集 manifest（rel -> kind/size/sha256）+ JSGME 行序。
// 与 --snapshot 的遍历同义；两边都改时先改这里（差一处就会有"两个 manifest"）。
struct TrackFileInfo {
    std::string kind;
    unsigned long long size = 0;
    long long mtime = 0;   // 复用缓存的判据之一：size 与 mtime 都相等才复用 sha256
    std::string sha256;
};

bool collect_manifest(const std::filesystem::path& root,
                      std::map<std::string, TrackFileInfo>& out,
                      std::vector<std::string>& jsgme, std::string& err,
                      const std::filesystem::path& exclude = {}) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) { err = "不是目录：" + path_to_utf8(root); return false; }
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(entry.path(), root, ec);
        const std::string rel_key = rel.generic_string();
        if (rel_key == "JSGME.ini") continue;
        if (!exclude.empty() && fs::equivalent(entry.path(), exclude, ec)) continue;
        std::string hash_error;
        const std::string sha = xrkit::core::sha256_file(path_to_utf8(entry.path()), hash_error);
        if (sha.empty()) { err = "算哈希失败 " + rel_key + "：" + hash_error; return false; }
        TrackFileInfo info;
        const auto dot = rel_key.find_last_of('.');
        std::string ext = dot == std::string::npos ? "" : rel_key.substr(dot);
        for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        info.kind = (ext == ".xml") ? "xml" : (ext.rfind(".db", 0) == 0 ? "db" : "other");
        info.size = static_cast<unsigned long long>(fs::file_size(entry.path(), ec));
        {
            std::error_code time_ec;
            const auto write_time = fs::last_write_time(entry.path(), time_ec);
            if (!time_ec) {
                const auto sys_time = std::chrono::time_point_cast<std::chrono::seconds>(
                    write_time - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                info.mtime = static_cast<long long>(sys_time.time_since_epoch().count());
            }
        }
        info.sha256 = sha;
        out[rel_key] = info;
    }
    const fs::path jsgme_path = root / "JSGME.ini";
    if (fs::is_regular_file(jsgme_path, ec)) {
        std::ifstream in(jsgme_path);
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) jsgme.push_back(line);
        }
    }
    return true;
}

struct BaselineCacheEntry {
    unsigned long long size = 0;
    long long mtime = 0;
    std::string sha256;
};

// 读 --snapshot 产出的 json（只读我们自己的形状：每行一个 file 对象 + 一行 root_fingerprint）
bool load_baseline_json(const std::string& path, std::map<std::string, BaselineCacheEntry>& files,
                        std::string& abs_root, std::size_t& count, unsigned long long& bytes,
                        std::string& err) {
    std::ifstream in(path_from_utf8(path));
    if (!in) { err = "读不了 baseline：" + path; return false; }
    const std::regex entry(
        R"re("rel":\s*"([^"]+)".*?"size":\s*(\d+),\s*"mtime":\s*(-?\d+),\s*"sha256":\s*"([0-9a-f]+)")re");
    const std::regex fp(
        R"re("root_fingerprint":\s*\{[^}]*"abs":\s*"([^"]*)",\s*"files":\s*(\d+),\s*"bytes":\s*(\d+))re");
    std::string line;
    bool got_fp = false;
    while (std::getline(in, line)) {
        std::smatch m;
        if (std::regex_search(line, m, entry)) {
            BaselineCacheEntry e;
            e.size = std::stoull(m[2].str());
            e.mtime = std::stoll(m[3].str());
            e.sha256 = m[4].str();
            files[m[1].str()] = e;
        }
        if (!got_fp && std::regex_search(line, m, fp)) {
            abs_root = m[1].str();
            count = static_cast<std::size_t>(std::stoull(m[2].str()));
            bytes = std::stoull(m[3].str());
            got_fp = true;
        }
    }
    if (files.empty() || !got_fp) { err = "baseline 缺 files/root_fingerprint（不是 --snapshot 产物？）：" + path; return false; }
    return true;
}

// 带缓存的基线树收集：size 与 mtime 都相等才复用 sha256；rehash 时全部重算并校验缓存
bool collect_manifest_cached(const std::filesystem::path& root,
                            const std::map<std::string, BaselineCacheEntry>& cache, bool rehash,
                            bool verify_cached_sha,
                            std::map<std::string, TrackFileInfo>& out,
                            std::vector<std::string>& jsgme, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) { err = "不是目录：" + path_to_utf8(root); return false; }
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const fs::path rel = fs::relative(entry.path(), root, ec);
        const std::string rel_key = rel.generic_string();
        if (rel_key == "JSGME.ini") continue;
        TrackFileInfo info;
        const auto dot = rel_key.find_last_of('.');
        std::string ext = dot == std::string::npos ? "" : rel_key.substr(dot);
        for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        info.kind = (ext == ".xml") ? "xml" : (ext.rfind(".db", 0) == 0 ? "db" : "other");
        info.size = static_cast<unsigned long long>(fs::file_size(entry.path(), ec));
        {
            std::error_code time_ec;
            const auto write_time = fs::last_write_time(entry.path(), time_ec);
            if (!time_ec) {
                const auto sys_time = std::chrono::time_point_cast<std::chrono::seconds>(
                    write_time - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                info.mtime = static_cast<long long>(sys_time.time_since_epoch().count());
            }
        }
        const auto it = cache.find(rel_key);
        // XML 一律现算，避免复制保留 mtime 时漏报内容变化。
        const bool force_hash = rehash || info.kind == "xml";
        if (!force_hash && it != cache.end() &&
            (it->second.size != info.size || it->second.mtime != info.mtime)) {
            // 基线树在快照后发生变化时不得静默使用缓存 sha
            err = "old_root 与 baseline 快照不一致（文件 " + rel_key + "）：快照 size=" +
                  std::to_string(it->second.size) + " mtime=" + std::to_string(it->second.mtime) +
                  "，现 size=" + std::to_string(info.size) + " mtime=" + std::to_string(info.mtime) +
                  "；确认基线树没动过，或加 --rehash 全部重算";
            return false;
        }
        if (!force_hash && it != cache.end() && it->second.size == info.size &&
            it->second.mtime == info.mtime) {
            info.sha256 = it->second.sha256;   // 命中缓存
        } else {
            std::string hash_error;
            info.sha256 = xrkit::core::sha256_file(path_to_utf8(entry.path()), hash_error);
            if (info.sha256.empty()) { err = "算哈希失败 " + rel_key + "：" + hash_error; return false; }
        }
        if (verify_cached_sha && it != cache.end() && it->second.sha256 != info.sha256) {
            // --rehash 不采用缓存值（已按现算结果继续）；但"缓存与现算不一致"必须可见
            std::cout << "TRACK warn baseline 的 sha256 与现算不一致（文件 " << rel_key << "）：缓存 "
                      << it->second.sha256.substr(0, 12) << " vs 现算 "
                      << info.sha256.substr(0, 12) << " —— 已按现算结果继续（--rehash）\n";
        }
        out[rel_key] = info;
    }
    const fs::path jsgme_path = root / "JSGME.ini";
    if (fs::is_regular_file(jsgme_path, ec)) {
        std::ifstream in(jsgme_path);
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) jsgme.push_back(line);
        }
    }
    return true;
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') { o += "\\n"; }
        else if (c == '\t') { o += "\\t"; }
        else if (c == '\r') { o += "\\r"; }
        else { o += c; }
    }
    return o;
}
}  // namespace

static std::string default_font_path() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path app = xrkit::core::path_from_utf8(xrkit::core::app_dir());
    std::vector<fs::path> dirs{app};
    if (const char* windir = std::getenv("WINDIR")) dirs.push_back(fs::path(windir) / "Fonts");
    for (const fs::path& dir : dirs) {
        for (const char* name : {"NotoSansSC-VF.ttf", "NotoSansSC-Regular.ttf",
                                 "NotoSansSC.ttf", "NotoSansSC-VF.otf",
                                 "NotoSansSC-Regular.otf", "msyh.ttc", "msyh.ttf"}) {
            const fs::path candidate = dir / name;
            if (fs::is_regular_file(candidate, ec)) {
                return xrkit::core::path_to_utf8(candidate.string());
            }
        }
    }
    return {};
}

static int wrap_jsgme_layout(const std::string& out_root, const std::string& category,
                             const std::string& name) {
    // <out>/MODS/<name>/{gamedata,ixr_addons,…}；并把 JSGME.exe/.lng 放到 <out>/
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path out = xrkit::core::path_from_utf8(out_root);
    const fs::path mods = out / "MODS";
    // JSGME 只扫描 MODS 下一层，因此统一平铺到 MODS/<name>；
    // category 仅为兼容历史命令行保留，传入时忽略并告警。
    if (!category.empty()) {
        std::cout << "FONTPACK warn reason=--jsgme-category 已忽略：JSGME 只认 MODS 下一层，分类目录不会被加载\n";
    }
    const fs::path mod = mods / xrkit::core::path_from_utf8(name);
    fs::create_directories(mod, ec);
    int moved = 0;
    for (const char* top : {"gamedata", "ixr_addons", "localization"}) {
        const fs::path src = out / top;
        if (!fs::exists(src, ec)) continue;
        const fs::path dst = mod / top;
        fs::remove_all(dst, ec);
        fs::rename(src, dst, ec);
        if (ec) {
            std::cerr << "FONTPACK error reason=JSGME 摆盘失败：" << top << "（" << ec.message()
                      << "）\n";
            return kExitFail;
        }
        ++moved;
    }
    // 字号补丁：<out>/_patches/font+7 → MODS/字号补丁 字号+7/
    const fs::path patches_root = out / "_patches";
    if (fs::is_directory(patches_root, ec)) {
        for (fs::directory_iterator it(patches_root, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            std::string suffix = xrkit::core::path_to_utf8(it->path().filename());
            if (suffix.rfind("font", 0) == 0) suffix = suffix.substr(4);
            const std::string patch_name = "字号补丁 字号" + suffix;
            const fs::path patch_mod =
                mod.parent_path() / xrkit::core::path_from_utf8(patch_name);
            fs::create_directories(patch_mod, ec);
            for (const char* top : {"gamedata", "ixr_addons", "localization"}) {
                const fs::path src = it->path() / top;
                if (!fs::exists(src, ec)) continue;
                const fs::path dst = patch_mod / top;
                fs::remove_all(dst, ec);
                fs::rename(src, dst, ec);
                if (ec) {
                    std::cerr << "FONTPACK error reason=JSGME 字号补丁摆盘失败：" << top
                              << "（" << ec.message() << "）\n";
                    return kExitFail;
                }
            }
            std::cout << "FONTPACK jsgme patch=MODS/"
                      << patch_name << "\n";
        }
        fs::remove_all(patches_root, ec);
    }
    // JSGME 最小包随工具发在场（third_party/jsgme）；能找到就复制到 <out>/
    const fs::path app = xrkit::core::path_from_utf8(xrkit::core::app_dir());
    for (const fs::path& cand : {app / "third_party" / "jsgme",
                                 app / ".." / "third_party" / "jsgme",
                                 app / ".." / ".." / "third_party" / "jsgme",
                                 app / ".." / ".." / ".." / "third_party" / "jsgme",
                                 app / ".." / ".." / ".." / ".." / "third_party" / "jsgme"}) {
        if (!fs::is_directory(cand, ec)) continue;
        for (const char* f : {"JSGME.exe", "JSGME.lng"}) {
            const fs::path src = cand / f;
            if (!fs::exists(src, ec)) continue;
            fs::copy_file(src, out / f, fs::copy_options::overwrite_existing, ec);
        }
        break;
    }
    std::cout << "FONTPACK jsgme mod=MODS/" << name
              << " top=" << moved << "\n";
    return kExitOk;
}

int run_cli(const std::vector<std::string>& args) {
    bool verbose = false;
    bool pack_dirs = false;
    // T-07：--pack-sqfs 的压缩器，默认 xz，逐字节对拍判据依赖该默认值
    std::string pack_compressor = "xz";
    bool clean = false;
    std::string text_prefix;
    std::string text_id_prefix;
    std::string text_lang = "rus";
    bool text_lang_given = false;
    std::string text_encoding = "auto";
    std::string only_list;   // --unpack-tree 的 --only <清单文件>（每行一个镜像内路径）
    bool extract_all = false;
    // --unpack-tree 的**写后校验档位**（用户裁决 ③）：默认＝边写边算哈希（零额外 I/O）；
    // 显式给本开关才回到"读回逐字节复核"。也用于 `--selftest` 的注入自证（见下方安装点）。
    bool verify_readback = false;
    std::string plugins_dir;   // --plugins <目录>（空 ⇒ exe 旁边的 plugins/，与 GUI 同口径）
    bool plugins_given = false;
    std::string python_home;   // --python-home <目录>（P2：CPython 宿主的 home，仅探针用）
    // 模块子集参数，详见 --module-subset 解析与 --status-line 动作
    std::string module_subset;
    bool module_subset_given = false;
    std::string action;
    std::vector<std::string> operands;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-v" || a == "--verbose") {
            verbose = true;
            continue;
        }
        if (a == "--compressor" && i + 1 < args.size()) {
            pack_compressor = args[++i];
            continue;
        }
        if (a == "--compressor") {
            std::cerr << "PACK error reason=用法：--compressor <xz|gzip>\n";
            return kExitUsage;
        }
        if (a == "--pack-dirs") {
            pack_dirs = true;
            continue;
        }
        if (a == "--clean") {
            clean = true;
            continue;
        }
        if (a == "--prefix" && i + 1 < args.size()) {
            text_prefix = args[++i];
            continue;
        }
        if (a == "--id-prefix" && i + 1 < args.size()) {
            text_id_prefix = args[++i];
            continue;
        }
        if (a == "--lang" && i + 1 < args.size()) {
            text_lang = args[++i];
            text_lang_given = true;
            continue;
        }
        if (a == "--encoding" && i + 1 < args.size()) {
            text_encoding = args[++i];
            continue;
        }
        if (a == "--only" && i + 1 < args.size()) {
            only_list = args[++i];
            continue;
        }
        if (a == "--plugins" && i + 1 < args.size()) {
            plugins_dir = args[++i];
            plugins_given = true;
            continue;
        }
        if (a == "--plugins") {
            std::cerr << "PLUGINS error reason=用法：--plugins <目录>\n";
            return kExitUsage;
        }
        // P2：CPython 宿主的 Python home，仅供 --python-host 使用；缺省时自动解析。
        if (a == "--python-home" && i + 1 < args.size()) {
            python_home = args[++i];
            continue;
        }
        if (a == "--python-home") {
            std::cerr << "PYHOST error reason=用法：--python-home <目录>\n";
            return kExitUsage;
        }
        if (a == "--all") {
            extract_all = true;
            continue;
        }
        if (a == "--verify-readback") {
            verify_readback = true;
            continue;
        }
        // 诊断开关：把当前引擎模块集收窄为给定列表，只影响诊断动作。
        if (a == "--module-subset" && i + 1 < args.size()) {
            module_subset = args[++i];
            module_subset_given = true;
            continue;
        }
        if (a == "--module-subset") {
            std::cerr << "MODULES error reason=用法：--module-subset <a,b,c>（可给空串 ⇒ 一块都不生效）\n";
            return kExitUsage;
        }
        if (a == "-h" || a == "--help") {
            // `--help <动作>` ⇒ 单动作 schema；不带参数 ⇒ 任务视图索引
            if (i + 1 < args.size()) {
                const ActionSpec* spec = find_action_spec(args[i + 1]);
                if (spec != nullptr) {
                    print_action_detail(*spec);
                    return kExitOk;
                }
                // `--help --full` 留待后续；明确说清而不是静默给全量
                if (args[i + 1] != "--full") {
                    std::cout << "HELP warn reason=没有 " << args[i + 1]
                              << " 的结构化说明（走全量索引）\n";
                }
            }
            print_usage();
            return kExitOk;
        }
        if (a == "--actions") {
            // 机器可读的能力清单（给 AI/脚本全枚举用，不靠名字联想）
            print_actions_json();
            return kExitOk;
        }
        if (a == "--version") {
            // 只报告二进制自身的构建号；发行包版本由 --exe-version 区分。
            std::cout << xrkit::core::version_string() << " build=" << xrkit::core::kBuildNumber
                      << "\n";
            return kExitOk;
        }
        if (a.size() > 1 && a[0] == '-' && action.empty()) {
            action = a;
            continue;
        }
        operands.push_back(a);
    }

    if (action.empty()) {
        print_usage();
        return kExitUsage;
    }

    // 把模块子集应用到引擎，只影响诊断动作，产品动作不读取模块表
    if (module_subset_given) {
        std::vector<std::string> names;
        std::string piece;
        for (char ch : module_subset) {
            if (ch == ',') {
                if (!piece.empty()) names.push_back(piece);
                piece.clear();
                continue;
            }
            piece.push_back(ch);
        }
        if (!piece.empty()) names.push_back(piece);
        xrkit::engine::set_module_subset(names);
    }

    // 动作分派前建立插件注册表并注入引擎，与 GUI 使用同一套加载口径；
    // 加载失败只记录不阻塞，动作结束后复位活动注册表。
    xrkit::plugin::Registry plugin_registry;
    {
        const std::string dir = plugins_given ? plugins_dir : (xrkit::core::app_dir() + "/plugins");
        // C-03：诊断动作不加载插件，白名单只收完全不碰注册表的动作；显式 --plugins 仍加载。
        const bool skip_plugins = !plugins_given && action == "--exe-version";
        // C-01：默认插件目录不存在不算错；显式 --plugins 指向不存在的目录仍要报账。
        const bool dir_exists =
            std::filesystem::is_directory(xrkit::core::path_from_utf8(dir));
        std::vector<xrkit::plugin::RegistrationError> plugin_errors;
        if (!skip_plugins && (plugins_given || dir_exists)) {
            // P2b：与 GUI 共用统一插件入口，同时加载 dll 与 py
            plugin_errors =
                xrkit::plugin::load_all_plugins_from_dir(dir, plugin_registry);
        }
        if (plugins_given) {
            // 仅显式指定插件目录时向 stdout 报账，默认路径保持输出稳定
            std::cout << "PLUGINS dir=" << dir << " errors=" << plugin_errors.size() << "\n";
            for (const xrkit::plugin::RegistrationError& e : plugin_errors) {
                std::cout << "PLUGINS warn plugin=" << e.plugin << " reason=" << e.message << "\n";
            }
        } else if (!plugin_errors.empty()) {
            // C-01：默认插件目录的加载错误写入 stderr，前缀 PLUGINS-DEFAULT 与显式路径区分。
            std::cerr << "PLUGINS-DEFAULT dir=" << dir << " errors=" << plugin_errors.size() << "\n";
            for (const xrkit::plugin::RegistrationError& e : plugin_errors) {
                std::cerr << "PLUGINS-DEFAULT warn plugin=" << e.plugin << " reason=" << e.message
                          << "\n";
            }
        }
    }
    // RAII：钩子在**任何** return 路径上都会被收回（注册表是这个函数的局部对象，
    // 钩子绝不允许活得比它久）。作用域要罩住后面整段动作分派。
    const xrkit::plugin::ActiveRegistryScope active_plugin_registry(&plugin_registry);

    // 原子写自校验由自检锁自行注入探针，这里不再安装进程级探针。
    (void)verify_readback;

    if (action == "--selftest") {
        xrkit::core::CheckRegistry reg;
        DepCounts counts;
        register_core_checks(reg);
        register_dep_checks(reg, counts);
        const int rc = xrkit::core::run_registry(reg, verbose);
        std::cout << "DEPCHECK ok=" << counts.ok << " skip=" << counts.skip
                  << " fail=" << counts.fail << "\n";
        return rc;
    }
    // user.ltx 的 [theme] scale 读侧探针：打印原始串和解析结果，不修改文件。
    if (action == "--ui-scale-probe") {
        const std::string raw = xrkit::core::load_user_value(xrkit::core::kPrefSection,
                                                            xrkit::core::kPrefScaleKey, "");
        const double scale = xrkit::core::load_ui_scale();
        std::cout << "UISCALE ok raw=" << (raw.empty() ? "-" : raw) << " scale=" << scale
                  << " path=" << xrkit::core::user_ltx_path() << "\n";
        return kExitOk;
    }

    if (action == "--video-plan") {
        // 视频规划判据：用与基线相同的用例表交给引擎计算 argv，供黄金对拍。
        namespace vid = xrkit::engine::video;
        struct Case {
            const char* name;
            bool has_ref;
            bool ref_has_video;
            const char* ref_codec;
            int ref_w, ref_h;
            double ref_fps;
            long long ref_vbitrate;
            bool ref_has_audio;
            int ref_ar, ref_ac;
            long long ref_abitrate;
            bool src_parsed;
            bool src_has_video;
            int src_w, src_h;
            double src_fps;
            bool src_has_audio;
            int encoder_set;  // 0=三个都有 1=无 libxvid 2=只有 mpeg4
        };
        const Case cases[] = {
            {"theora_ref_bitrate_src_same_audio", true, true, "theora", 640, 480, 25.0, 800000, true,
             44100, 2, 128000, true, true, 640, 480, 25.0, true, 0},
            {"theora_ref_no_bitrate_src_diff_noaudio", true, true, "h264", 0, 0, 0.0, 0, false, 0, 0,
             0, true, true, 320, 240, 30.0, true, 0},
            {"mpeg4_ref_no_bitrate_src_noaudio", true, true, "mpeg4", 640, 480, 25.0, 0, true, 0, 0,
             0, true, true, 640, 480, 25.0, false, 0},
            {"mpeg4_ref_fallback_noxvid", true, true, "mpeg4", 640, 480, 25.0, 0, true, 0, 0,
             0, true, true, 640, 480, 25.0, true, 1},
            {"last_resort_only_mpeg4", true, true, "theora", 640, 480, 25.0, 800000, true, 44100, 2,
             128000, true, true, 640, 480, 25.0, true, 2},
            {"ffprobe_failed_keeps_audio", true, true, "theora", 640, 480, 25.0, 800000, true, 44100,
             2, 128000, false, false, 0, 0, 0.0, false, 0},
            // P17-101：无参考且探针失败时只看探针，并必须置告警位
            {"no_reference_and_probe_failed", false, false, "", 0, 0, 0.0, 0, false, 0, 0, 0, false,
             false, 0, 0, 0.0, false, 0},
            {"no_reference_at_all", false, false, "", 0, 0, 0.0, 0, false, 0, 0, 0, true, true, 640,
             480, 25.0, true, 0},
            // P17-9：非整数参考帧率需与 Python repr 精度一致
            {"ref_fps_24000_1001_src_same", true, true, "theora", 640, 480, 24000.0 / 1001.0, 800000,
             true, 44100, 2, 128000, true, true, 640, 480, 25.0, true, 0},
            {"ref_fps_30000_1001_src_same", true, true, "theora", 640, 480, 30000.0 / 1001.0, 800000,
             true, 44100, 2, 128000, true, true, 640, 480, 25.0, true, 0},
        };
        for (const Case& item : cases) {
            vid::TranscodeRequest request;
            request.ffmpeg = "FFMPEG";
            request.input = "IN.avi";
            request.output = "OUT.ogm";
            request.has_reference = item.has_ref;
            if (item.has_ref) {
                request.reference.has_video = item.ref_has_video;
                request.reference.has_audio = item.ref_has_audio;
                request.reference.video.codec = item.ref_codec;
                request.reference.video.width = item.ref_w;
                request.reference.video.height = item.ref_h;
                request.reference.video.fps = item.ref_fps;
                request.reference.video.bitrate = item.ref_vbitrate;
                request.reference.audio.sample_rate = item.ref_ar;
                request.reference.audio.channels = item.ref_ac;
                request.reference.audio.bitrate = item.ref_abitrate;
            }
            request.source.parsed = item.src_parsed;
            request.source.has_video = item.src_has_video;
            request.source.has_audio = item.src_has_audio;
            request.source.video.width = item.src_w;
            request.source.video.height = item.src_h;
            request.source.video.fps = item.src_fps;
            if (item.encoder_set == 0) {
                request.available_encoders = {"libtheora", "libvorbis", "libxvid", "mpeg4"};
            } else if (item.encoder_set == 1) {
                request.available_encoders = {"libtheora", "libvorbis", "mpeg4"};
            } else {
                // P-782 的 **error 用例**：没有 libtheora ⇒ 不该产出 argv
                request.available_encoders = {"libvorbis", "mpeg4"};
            }
            const vid::TranscodePlan plan = vid::plan_transcode(request);
            std::string joined;
            for (const std::string& part : plan.argv) {
                if (!joined.empty()) joined += '\x1f';
                joined += part;
            }
            std::cout << "PLAN\t" << item.name << "\t" << joined << "\n";
            // P-782：硬失败单独输出 PLANERR 行，不影响既有 PLANSUM 格式
            if (!plan.error.empty()) {
                std::cout << "PLANERR\t" << item.name << "\t" << plan.error << "\n";
            }
            // PLANSUM：界面「视频参数」面板读的那些值（scale/fps/码率/音频）。
            // 期望值由黄金脚本从基线 argv 反推，保证面板与 ffmpeg 输入一致
            std::cout << "PLANSUM\t" << item.name << "\t" << plan.video_encoder
                      << "|scale=" << (plan.scale_applied ? 1 : 0)
                      << "|fps=" << (plan.fps_applied ? 1 : 0) << "|vbr=" << plan.video_bitrate
                      << "|abr=" << plan.audio_bitrate << "|ar=" << plan.audio_sample_rate
                      << "|ac=" << plan.audio_channels << "|an=" << (plan.audio_disabled ? 1 : 0)
                      // P17-101：探针失败告警位
                      << "|probe_warn=" << (plan.audio_kept_on_probe_failure ? 1 : 0)
                      // P-787/P-789：编码器警告位
                      << "|enc_warn=" << (plan.encoder_warning ? 1 : 0)
                      // P-785：错误用例标记
                      << "|err=" << (plan.error.empty() ? 0 : 1)
                      << "\n";
        }
        return kExitOk;
    }
    if (action == "--video-probe") {
        // ffprobe 解析判据：用录制的 ffprobe 输出喂解析器，与黄金脚本逐字段比对。
        if (operands.empty()) {
            std::cerr << "VIDEOPROBE error reason=用法：--video-probe <ffprobe-json 文件>\n";
            return kExitUsage;
        }
        const std::vector<uint8_t> raw = read_all(operands[0]);
        const std::string text(raw.begin(), raw.end());
        const xrkit::engine::video::MediaInfo info =
            xrkit::engine::video::parse_ffprobe_json(text);
        char buffer[128];
        auto emit = [](const char* key, const char* value) {
            std::cout << "PROBE\t" << key << "\t" << value << "\n";
        };
        emit("parsed", info.parsed ? "1" : "0");
        emit("has_video", info.has_video ? "1" : "0");
        emit("has_audio", info.has_audio ? "1" : "0");
        std::snprintf(buffer, sizeof(buffer), "%.6f", info.duration);
        emit("duration", buffer);
        std::snprintf(buffer, sizeof(buffer), "%.6f", info.size_mb);
        emit("size_mb", buffer);
        emit("video.codec", info.video.codec.c_str());
        std::snprintf(buffer, sizeof(buffer), "%d", info.video.width);
        emit("video.width", buffer);
        std::snprintf(buffer, sizeof(buffer), "%d", info.video.height);
        emit("video.height", buffer);
        std::snprintf(buffer, sizeof(buffer), "%.6f", info.video.fps);
        emit("video.fps", buffer);
        std::snprintf(buffer, sizeof(buffer), "%lld", info.video.bitrate);
        emit("video.bitrate", buffer);
        emit("audio.codec", info.audio.codec.c_str());
        std::snprintf(buffer, sizeof(buffer), "%d", info.audio.channels);
        emit("audio.channels", buffer);
        std::snprintf(buffer, sizeof(buffer), "%d", info.audio.sample_rate);
        emit("audio.sample_rate", buffer);
        std::snprintf(buffer, sizeof(buffer), "%lld", info.audio.bitrate);
        emit("audio.bitrate", buffer);
        return kExitOk;
    }
    if (action == "--video-encoders") {
        // 解析判据：`ffmpeg -encoders` 的**真输出**喂给 `parse_encoder_list`。
        if (operands.empty()) {
            std::cerr << "VIDEOENC error reason=用法：--video-encoders <ffmpeg -encoders 输出文件>\n";
            return kExitUsage;
        }
        const std::vector<uint8_t> raw = read_all(operands[0]);
        const std::string text(raw.begin(), raw.end());
        const std::vector<std::string> names = xrkit::engine::video::parse_encoder_list(text);
        std::cout << "ENCODERS\t" << names.size() << "\n";
        for (const std::string& name : names) std::cout << "ENC\t" << name << "\n";
        return kExitOk;
    }
    if (action == "--video-output-check") {
        // 输出目标冲突由引擎在起跑前判定，这里输出机器可解析的结论
        //   用法：--video-output-check <源文件> <参考OGM|-> <输出文件>
        if (operands.size() < 3) {
            std::cerr << "VIDEOOUTPUT error reason=用法：--video-output-check <源文件> "
                         "<参考OGM|-> <输出文件>\n";
            return kExitUsage;
        }
        namespace vid = xrkit::engine::video;
        vid::TranscodeRequest request;
        request.input = operands[0];
        request.reference_path = (operands[1] == "-") ? std::string() : operands[1];
        request.output = operands[2];
        const vid::OutputConflict conflict = vid::check_output_conflict(request);
        const char* name = "none";
        switch (conflict) {
            case vid::OutputConflict::SameAsSource: name = "same-as-source"; break;
            case vid::OutputConflict::SameAsReference: name = "same-as-reference"; break;
            case vid::OutputConflict::Exists: name = "exists"; break;
            case vid::OutputConflict::None: name = "none"; break;
        }
        std::cout << "VIDEOOUTPUT conflict=" << name << "\n";
        std::cout << "VIDEOOUTPUT reason=" << vid::output_conflict_reason(conflict, request) << "\n";
        return kExitOk;
    }
    if (action == "--status-line") {
        // 状态行探针：输出机器可解析的模块计数与清单，供门禁验证随模块集变化。
        const std::string line = xrkit::engine::status_line();
        const int on = xrkit::engine::module_ready_count();
        const int used = xrkit::engine::module_count();
        const int all = xrkit::engine::all_module_count();
        std::cout << "STATUSLINE line=" << line << " used=" << used << " on=" << on
                  << " all=" << all << " ready=" << (xrkit::engine::ready() ? 1 : 0) << " names=";
        const std::vector<std::string> names = xrkit::engine::module_names();
        for (size_t i = 0; i < names.size(); ++i) std::cout << (i ? "," : "") << names[i];
        std::cout << "\n";
        return kExitOk;
    }
    if (action == "--write-version") {
        return xrkit_cli::run_write_version(operands);
    }

    if (action == "--version-store") {
        if (operands.empty()) {
            std::cerr << "VERSIONSTORE error reason=用法：--version-store <version.json> [set <版本> <标记>]\n";
            return kExitUsage;
        }
        const std::string store_path = operands[0];
        xrkit::core::VersionStore store;
        std::string verr;
        if (!xrkit::core::load_version_store(store_path, store, verr)) {
            // 解析失败与文件不存在必须区分：存在但读不出时如实报错，不覆盖原文件。
            if (std::filesystem::exists(xrkit::core::path_from_utf8(store_path))) {
                std::cout << "VERSIONSTORE error reason=解析失败（已保留原文件，不覆盖）：" << verr
                          << "\n";
                return kExitFail;
            }
            store = xrkit::core::VersionStore{};
            store.current_version = "2.0.0";
            store.current_prerelease = "BETA";
            store.current_index = 1;
            if (!xrkit::core::save_version_store(store_path, store, verr)) {
                std::cout << "VERSIONSTORE error reason=" << verr << "\n";
                return kExitFail;
            }
            std::cout << "VERSIONSTORE created=" << store_path << "\n";
        }
        if (operands.size() >= 2 && operands[1] == "write-header") {
            // H1-2：把最后一次成功发包的标记与序号写回 version.h，来源是 version.json 的 tree；
            // .rc 需由调用方重跑 gen_winres.py 保持派生一致。
            std::string last_version;
            std::string last_prerelease;
            int last_index = 0;
            if (!xrkit::core::last_release(store, last_version, last_prerelease, last_index, verr)) {
                std::cout << "VERSIONSTORE error reason=" << verr << "\n";
                return kExitFail;
            }
            const std::string header = "include/xrkit/core/version.h";
            const std::string want = last_prerelease.empty()
                                         ? std::string()
                                         : last_prerelease + "." + std::to_string(last_index);
            std::string herr;
            if (!xrkit::core::save_version_header(header, want, last_index, herr)) {
                std::cout << "VERSIONSTORE error reason=" << herr << "\n";
                return kExitFail;
            }
            std::string got;
            int got_index = -1;
            if (!xrkit::core::load_version_header(header, got, got_index, herr)) {
                std::cout << "VERSIONSTORE error reason=" << herr << "\n";
                return kExitFail;
            }
            std::cout << "VERSIONSTORE ok wrote-header path=" << header
                      << " prerelease=" << got << " build=" << got_index
                      << " release=" << xrkit::core::release_version_string(
                             last_version, last_prerelease, last_index)
                      << "（接着必须重跑 python tools/gen_winres.py 让 .rc 同源）\n";
            return kExitOk;
        }
        if (operands.size() >= 4 && operands[1] == "set") {
            store.current_version = operands[2];
            store.current_prerelease = operands[3];
            store.current_index = store.next_index(operands[2], operands[3]);
            if (!xrkit::core::save_version_store(store_path, store, verr)) {
                std::cout << "VERSIONSTORE error reason=" << verr << "\n";
                return kExitFail;
            }
        } else {
            store.current_index = store.next_index(store.current_version, store.current_prerelease);
        }
        size_t history = 0;
        for (const auto& v : store.tree) {
            for (const auto& m : v.second) history += m.second.size();
        }
        std::cout << "VERSIONSTORE ok version=" << store.current_version
                  << " prerelease=" << store.current_prerelease
                  << " next=" << store.current_index
                  << " full=" << store.full_version()
                  << " versions=" << store.tree.size()
                  << " history=" << history << "\n";
        return kExitOk;
    }

    if (action == "--build-package") {
        return xrkit_cli::run_build_package(operands);
    }

    if (action == "--sha256") {
        // 统一哈希实现供打包链与判据调用，输出机器可解析的 SHA256 行。
        if (operands.empty()) {
            std::cerr << "SHA256 error reason=用法：--sha256 <文件>\n";
            return kExitUsage;
        }
        std::string hash_error;
        const std::string hex = xrkit::core::sha256_file(operands[0], hash_error);
        if (hex.empty()) {
            std::cout << "SHA256 error reason=" << hash_error << "\n";
            return kExitFail;
        }
        std::cout << "SHA256 " << hex << " " << operands[0] << "\n";
        return kExitOk;
    }

    if (action == "--exe-version") {
        // 直接读取 exe 的 VERSIONINFO，供打包链校验包内版本与发版串一致。
        //   输出：`EXEVERSION product=<...> file=<...> numeric=<a.b.c.d>`（机器可解析）。
        if (operands.empty()) {
            std::cerr << "EXEVERSION error reason=用法：--exe-version <exe>\n";
            return kExitUsage;
        }
#ifdef _WIN32
        const std::filesystem::path exe = xrkit::core::path_from_utf8(operands[0]);
        DWORD handle = 0;
        const DWORD size = ::GetFileVersionInfoSizeW(exe.c_str(), &handle);
        if (size == 0) {
            std::cout << "EXEVERSION error reason=读不到版本资源（文件不存在 / 没有 VERSIONINFO）："
                      << operands[0] << "\n";
            return kExitFail;
        }
        std::vector<uint8_t> block(size);
        if (::GetFileVersionInfoW(exe.c_str(), 0, size, block.data()) == FALSE) {
            std::cout << "EXEVERSION error reason=GetFileVersionInfoW 失败："
                      << static_cast<unsigned long>(::GetLastError()) << "\n";
            return kExitFail;
        }
        struct LangAndCodePage {
            WORD language;
            WORD code_page;
        };
        LangAndCodePage* translation = nullptr;
        UINT translation_len = 0;
        if (::VerQueryValueW(block.data(), L"\\VarFileInfo\\Translation",
                             reinterpret_cast<void**>(&translation), &translation_len) == FALSE ||
            translation_len < sizeof(LangAndCodePage)) {
            std::cout << "EXEVERSION error reason=没有 VarFileInfo\\Translation\n";
            return kExitFail;
        }
        const auto string_field = [&](const wchar_t* name) -> std::string {
            wchar_t sub[128];
            std::swprintf(sub, 128, L"\\StringFileInfo\\%04x%04x\\%s", translation->language,
                          translation->code_page, name);
            wchar_t* value = nullptr;
            UINT value_len = 0;
            if (::VerQueryValueW(block.data(), sub, reinterpret_cast<void**>(&value), &value_len) ==
                    FALSE ||
                value == nullptr) {
                return std::string();
            }
            return xrkit::core::path_to_utf8(std::filesystem::path(value));
        };
        VS_FIXEDFILEINFO* fixed = nullptr;
        UINT fixed_len = 0;
        std::string numeric;
        if (::VerQueryValueW(block.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixed_len) !=
                FALSE &&
            fixed != nullptr) {
            numeric = std::to_string(HIWORD(fixed->dwFileVersionMS)) + "." +
                      std::to_string(LOWORD(fixed->dwFileVersionMS)) + "." +
                      std::to_string(HIWORD(fixed->dwFileVersionLS)) + "." +
                      std::to_string(LOWORD(fixed->dwFileVersionLS));
        }
        std::cout << "EXEVERSION product=" << string_field(L"ProductVersion")
                  << " file=" << string_field(L"FileVersion") << " numeric=" << numeric
                  << " path=" << operands[0] << "\n";
        return kExitOk;
#else
        std::cout << "EXEVERSION error reason=只在 Windows 上有 VERSIONINFO\n";
        return kExitSkip;
#endif
    }

    if (action == "--bench") {
        std::cout << "BENCH skip reason=engine-not-implemented\n";
        return kExitSkip;
    }
    if (action == "--dump") {
        if (operands.empty()) {
            std::cerr << "DUMP error reason=missing-path\n";
            return kExitUsage;
        }
        const std::string& target = operands.front();
        // 先过解密闸门再判类型，加密 SquashFS 的头部不是 hsqs
        std::string effective_target = target;
        {
            const xrkit::plugin::DecryptGateResult gate = xrkit::plugin::gate_active_read(target);
            if (!gate.ok) {
                std::cout << "DUMP error reason=" << gate.error << "\n";
                return kExitFail;
            }
            if (gate.used_plugin && !gate.path.empty()) effective_target = gate.path;
        }
        if (is_squashfs_head(effective_target)) {
            const xrkit::engine::fs::ListResult res = xrkit::engine::fs::list_entries(effective_target);
            if (!res.ok) {
                std::cout << "DUMP error reason=" << res.error << "\n";
                return kExitFail;
            }
            // TSV：<d|f> TAB <路径> TAB <大小>（路径与 rdsquashfs --describe 同格式）
            for (const xrkit::engine::fs::Entry& e : res.entries) {
                std::cout << (e.is_dir ? 'd' : 'f') << '\t' << e.path << '\t' << e.size << '\n';
            }
                        // batch-3/3b：读侧接受重名但必须报数，索引采用 first-wins
            for (const auto& [first, second] : res.duplicates) {
                std::cout << "DUMP note duplicate first=" << first << " second=" << second
                          << "\n";
            }
std::cout << "DUMP ok kind=sqfs entries=" << res.entries.size()
                      << " ms=" << static_cast<long long>(res.elapsed_ms)
                      << " duplicates=" << res.duplicate_count << "\n";
            return kExitOk;
        }

        std::optional<xrkit::engine::fs::DbFormat> fmt;
        // CLI 识别 auto，且与不传格式等价；使用引擎谓词判断，不手写字符串比较。
        if (operands.size() >= 2 && !xrkit::engine::fs::format_key_is_auto(operands[1])) {
            fmt = xrkit::engine::fs::db_format_from_any(operands[1]);
            if (!fmt) {
                std::cout << "DUMP error reason=未知格式名: " << operands[1] << "\n";
                return kExitUsage;
            }
        }
        // DB 列条目使用 seek 式读取，只读块头和尾部条目表。
        const xrkit::engine::fs::DbListing res = xrkit::engine::fs::list_db_seek(effective_target, fmt);
        if (!res.ok) {
            std::cout << "DUMP error reason=" << res.error << "\n";
            return kExitFail;
        }
        // TSV：<d|f> TAB 路径 TAB size_real TAB size_comp TAB offset TAB use_lzhuf
        for (const xrkit::engine::fs::DbEntry& e : res.entries) {
            std::cout << (e.is_dir ? 'd' : 'f') << '\t' << e.path << '\t' << e.size_real << '\t'
                      << e.size_comp << '\t' << e.offset << '\t' << (e.use_lzhuf ? 1 : 0) << '\n';
        }
        std::cout << "DUMP ok kind=db format=" << xrkit::engine::fs::db_format_key(res.format)
                  << " entries=" << res.entries.size()
                  << " ms=" << static_cast<long long>(res.elapsed_ms)
                  << " seek=" << (res.used_seek ? 1 : 0)
                  << " header_bytes=" << res.header_bytes
                  << " file_bytes=" << res.file_size << "\n";
        // P17-71：退回整包读时同时输出字节数和理由，正常包不输出。
        if (!res.whole_file_reason.empty()) {
            std::cout << "DUMP note=整包读 reason=" << res.whole_file_reason << "\n";
        }
        return kExitOk;
    }

    if (action == "--extract") {
        if (operands.size() < 3) {
            std::cerr << "EXTRACT error reason=用法：--extract <源> <内部路径> <输出文件> [DB格式]\n";
            return kExitUsage;
        }
        const std::string& source = operands[0];
        const std::string& rel = operands[1];
        std::vector<uint8_t> data;

        if (is_squashfs_head(source)) {
            const xrkit::engine::fs::FileData r = xrkit::engine::fs::read_file(source, rel);
            if (!r.ok) {
                std::cout << "EXTRACT error reason=" << r.error << "\n";
                return kExitFail;
            }
            data = r.data;
        } else {
            // 列条目与取条目都走 seek，大 DB 不整包读入内存
            std::optional<xrkit::engine::fs::DbFormat> fmt;
            if (operands.size() >= 4) fmt = xrkit::engine::fs::db_format_from_any(operands[3]);
            const xrkit::engine::fs::DbListing list = xrkit::engine::fs::list_db_seek(source, fmt);
            if (!list.ok) {
                std::cout << "EXTRACT error reason=" << list.error << "\n";
                return kExitFail;
            }
            const xrkit::engine::fs::DbEntry* found = nullptr;
            for (const xrkit::engine::fs::DbEntry& e : list.entries) {
                if (e.path == rel) {
                    found = &e;
                    break;
                }
            }
            if (found == nullptr) {
                std::cout << "EXTRACT error reason=归档里没有该条目: " << rel << "\n";
                return kExitFail;
            }
            // T-02：取条目时使用 list.read_path；存在解密器时它是解密产物。
            const std::string& db_source = list.read_path.empty() ? source : list.read_path;
            const xrkit::engine::fs::DbExtract r =
                xrkit::engine::fs::extract_entry_seek(db_source, *found);
            if (!r.ok) {
                std::cout << "EXTRACT error reason=" << r.error << "\n";
                return kExitFail;
            }
            data = r.data;
        }

        // P17-49：输出已存在即拒绝，除非指定 --force；本动作按单一输出路径判断。
        bool extract_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") extract_force = true;
        }
        if (!extract_force && std::filesystem::exists(path_from_utf8(operands[2]))) {
            std::cerr << "EXTRACT error reason=输出已存在：" << operands[2]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus ex_st = write_cli_output(operands[2], data);
        if (ex_st == CliWriteStatus::OpenFailed) {
            std::cout << "EXTRACT error reason=无法写输出文件：" << operands[2] << "\n";
            return kExitFail;
        }
        if (ex_st == CliWriteStatus::WriteFailed) {
            std::cout << "EXTRACT error reason=写失败（" << operands[2] << "）\n";
            return kExitFail;
        }
        std::cout << "EXTRACT ok path=" << rel << " bytes=" << data.size() << "\n";
        return kExitOk;
    }

    // --only 清单统一读法：剥 BOM、去行尾 CR、跳过空行、反斜杠转斜杠、去掉前导 ./。
    // 大小写保持敏感，与包内路径一致。
    auto read_only_list = [](const std::string& path, std::vector<std::string>* out) -> bool {
        out->clear();
        std::ifstream in(xrkit::core::path_from_utf8(path), std::ios::binary);
        if (!in) return false;
        std::string line;
        bool first_line = true;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (first_line) {
                first_line = false;
                if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
                    static_cast<unsigned char>(line[1]) == 0xBB &&
                    static_cast<unsigned char>(line[2]) == 0xBF) {
                    line.erase(0, 3);
                }
            }
            // 去首尾空白（清单里常见的行尾空格）
            const size_t b = line.find_first_not_of(" \t");
            if (b == std::string::npos) continue;
            const size_t e = line.find_last_not_of(" \t");
            line = line.substr(b, e - b + 1);
            for (char& ch : line) {
                if (ch == '\\') ch = '/';
            }
            while (line.size() >= 2 && line[0] == '.' && line[1] == '/') line.erase(0, 2);
            if (line.empty()) continue;
            out->push_back(line);
        }
        return true;
    };

    // 整树导出不调用外部 exe，直接使用引擎实现。
    if (action == "--unpack-tree") {
        if (operands.size() < 2) {
            std::cerr << "UNPACK error reason=用法：--unpack-tree <镜像> <输出根> [--only <清单文件>] "
                         "[--verify-readback]\n";
            return kExitUsage;
        }
        xrkit::engine::fs::ExtractTreeOptions options;
        options.verify_readback = verify_readback;   // 默认 false ⇒ 边写边算哈希
        if (!only_list.empty() && !extract_all) {
            if (!read_only_list(only_list, &options.only)) {
                std::cout << "UNPACK error reason=读不到清单文件：" << only_list << "\n";
                return kExitFail;
            }
            // 6.10：**空清单 ≠ 全部**（空清单的拒绝由引擎 `extract_tree` 统一给出）。
            options.selection = xrkit::engine::fs::Selection::Listed;
        }
        const xrkit::engine::fs::ExtractTreeResult res =
            xrkit::engine::fs::extract_tree(operands[0], operands[1], options);
        for (const xrkit::engine::fs::ExtractTreeFailure& f : res.failures) {
            std::cout << "UNPACK fail path=" << f.path << " reason=" << f.reason << "\n";
        }
        if (!res.ok) {
            std::cout << "UNPACK error reason=" << res.error << "\n";
            return kExitFail;
        }
        std::cout << "UNPACK ok files=" << res.files_written << " dirs=" << res.dirs_created
                  << " skipped_dirs=" << res.skipped_dirs << " bytes=" << res.bytes_written
                  << " dups=" << res.duplicate_records
                  << " failed=" << res.failures.size()
                  << " ms=" << static_cast<long long>(res.elapsed_ms) << "\n";
        // 有单项失败时不返回成功
        return res.failures.empty() ? kExitOk : kExitFail;
    }

    // GUI「解包」按钮的 CLI 等价物：源可为包或目录，落点与 GUI 共用 plan_unpack_targets。
    // --unpack-tree 负责原样摊开一棵树，本条负责按 GUI 规则解包。
    if (action == "--unpack-package") {
        if (operands.size() < 1) {
            std::cerr << "UNPACK-PKG error reason=用法：--unpack-package <包|目录> [输出根] "
                         "[--only <清单文件>] [--verify-readback] [DB格式]\n";
            return kExitUsage;
        }
        const std::string& src = operands[0];
        // 输出根可省略，缺省时使用引擎 resolve_output_root，与 GUI 留空行为一致。
        // operands[1] 能作为 DB 格式名且无第 3 个操作数时，按格式解释。
        bool out_root_given = false;
        std::string out_root;
        std::string fmt_operand;
        if (operands.size() >= 2) {
            // auto 也视为格式位置的操作数，避免被当成输出根
            const bool second_is_fmt =
                (xrkit::engine::fs::format_key_is_auto(operands[1]) ||
                 xrkit::engine::fs::format_key_to_db(operands[1]).has_value()) &&
                operands.size() == 2;
            if (second_is_fmt) {
                fmt_operand = operands[1];
            } else {
                out_root = operands[1];
                out_root_given = true;
                if (operands.size() >= 3) fmt_operand = operands[2];
            }
        }
        std::optional<xrkit::engine::fs::DbFormat> fallback;
        if (!fmt_operand.empty() && !xrkit::engine::fs::format_key_is_auto(fmt_operand)) {
            fallback = xrkit::engine::fs::format_key_to_db(fmt_operand);
            if (!fallback.has_value()) {
                std::cerr << "UNPACK-PKG error reason=不认识的 DB 格式：" << fmt_operand << "\n";
                return kExitUsage;
            }
        }
        (void)out_root_given;
        // ① 收源（目录 ⇒ 递归找包；文件 ⇒ 它自己）
        std::vector<std::string> images;
        std::error_code ec;
        const std::filesystem::path src_path = xrkit::core::path_from_utf8(src);
        if (std::filesystem::is_directory(src_path, ec)) {
            for (std::filesystem::recursive_directory_iterator it(src_path, ec), end; it != end;
                 it.increment(ec)) {
                if (ec) break;
                if (!it->is_regular_file(ec)) continue;
                const std::string f = xrkit::core::path_to_utf8(it->path());
                if (xrkit::engine::fs::is_package_file_name(f)) images.push_back(f);
            }
            std::sort(images.begin(), images.end());
        } else {
            images.push_back(src);
        }
        // 输出根缺省使用引擎规则：第一个源所在目录，没有源则当前目录
        if (out_root.empty()) {
            const std::string front = images.empty() ? std::string() : images.front();
            out_root = xrkit::engine::fs::resolve_output_root(
                front, xrkit::core::path_to_utf8(std::filesystem::current_path()));
        }
        std::cout << "UNPACK-PKG root=" << out_root << "\n";
        // ② `--only` 清单读一次（空清单**不等于**全部 —— 与 `--unpack-tree` 同一口径）
        std::vector<std::string> only_paths;
        if (!only_list.empty() && !extract_all) {
            if (!read_only_list(only_list, &only_paths)) {
                std::cout << "UNPACK-PKG error reason=读不到清单文件：" << only_list << "\n";
                return kExitFail;
            }
            // 空清单按拒绝处理，不落盘，与 --unpack-tree 语义一致
            if (only_paths.empty()) {
                std::cout << "UNPACK-PKG error reason=选中集为空：拒绝执行（与 --unpack-tree 同口径；"
                             "不再把空清单当作「全部」）\n";
                return kExitFail;
            }
        }
        // ③ 多源 ⇒ 落点（**引擎那一份**）；条目表用于判断"包内是否已自带同名壳"
        std::vector<std::pair<std::string, std::vector<std::string>>> plan_input;
        for (const std::string& img : images) {
            std::string err;
            const std::vector<xrkit::engine::fs::EntryInfo> entries =
                xrkit::engine::fs::package_entries(img, fallback, err);
            if (!err.empty()) {
                // 列条目失败时输出引擎理由并非零退出
                std::cout << "UNPACK-PKG error image=" << img << " reason=" << err << "\n";
                return kExitFail;
            }
            std::vector<std::string> paths;
            paths.reserve(entries.size());
            for (const xrkit::engine::fs::EntryInfo& e : entries) paths.push_back(e.path);
            plan_input.emplace_back(img, std::move(paths));
        }
        const std::vector<xrkit::engine::fs::UnpackTarget> plan =
            xrkit::engine::fs::plan_unpack_targets(out_root, plan_input);
        // ④ 逐包导出（`extract_package` 按类型分派 ⇒ SquashFS 与 DB 六格式同一条路）
        // entries 按最终产物去重计数，records 按包内记录忠实计数；
        // --dump 保持记录数口径。
        uint64_t files = 0, dirs = 0, bytes = 0, failed = 0, done = 0, dups = 0, overwritten = 0;
        for (size_t i = 0; i < plan.size(); ++i) {
            std::cout << "UNPACK-PKG plan image=" << plan[i].image << " target=" << plan[i].target
                      << " entries=" << xrkit::engine::fs::unique_entry_count(plan_input[i].second)
                      << " records=" << plan_input[i].second.size() << "\n";
            xrkit::engine::fs::ExtractTreeOptions options;
            // 本动作也支持 --verify-readback，与 --unpack-tree 能力一致
            options.verify_readback = verify_readback;   // 默认 false ⇒ 边写边算哈希
            if (!only_paths.empty()) {
                // 使用引擎唯一匹配规则 selection_matches，同时识别落点路径与包内路径
                std::vector<std::string> paths_for_match;
                paths_for_match.reserve(plan_input[i].second.size());
                for (const std::string& p : plan_input[i].second) paths_for_match.push_back(p);
                for (const std::string& one : only_paths) {
                    if (xrkit::engine::fs::selection_matches(plan[i].image, paths_for_match, one)) {
                        options.only.push_back(one);
                    }
                }
                if (options.only.empty()) continue;   // 这一包里没有清单中的项 ⇒ 不排它（同 GUI 勾选模式）
                options.selection = xrkit::engine::fs::Selection::Listed;
            }
            const xrkit::engine::fs::ExtractTreeResult res =
                xrkit::engine::fs::extract_package(plan[i].image, plan[i].target, options, fallback);
            for (const xrkit::engine::fs::ExtractTreeFailure& f : res.failures) {
                std::cout << "UNPACK-PKG fail image=" << plan[i].image << " path=" << f.path
                          << " reason=" << f.reason << "\n";
            }
            if (!res.ok) {
                std::cout << "UNPACK-PKG error image=" << plan[i].image << " reason=" << res.error << "\n";
                ++failed;
                continue;
            }
            ++done;
            files += res.files_written;
            dirs += res.dirs_created;
            bytes += res.bytes_written;
            dups += res.duplicate_records;
            failed += res.failures.size();
            // 覆盖已存在文件时逐条报告并计数，默认落点不变
            for (const std::string& p : res.overwritten) {
                std::cout << "UNPACK-PKG overwrite image=" << plan[i].image << " path=" << p << "\n";
            }
            overwritten += res.overwritten_size();
        }
        // --only 清单一条都没命中时输出明确原因行，退出码仍由 failed 决定。
        const bool only_zero_hit = !only_paths.empty() && files == 0 && failed == 0;
        if (only_zero_hit) {
            // P0-2：零产物不能返回成功
            std::cout << "UNPACK-PKG error reason=--only 清单一条都没命中（清单 "
                      << only_paths.size() << " 条，plan " << plan.size()
                      << " 个包都没排上）—— 本次没有产物写出；检查路径前缀/BOM/编码\n";
        }
        std::cout << "UNPACK-PKG ok sources=" << plan.size() << " done=" << done << " files=" << files
                  << " dirs=" << dirs << " bytes=" << bytes << " dups=" << dups
                  << " overwritten=" << overwritten
                  << " failed=" << failed << "\n";
        return (failed == 0 && !only_zero_hit) ? kExitOk : kExitFail;
    }

    // 有损编解码探针（Python `errors="replace"` 的逐字节对拍用）。
    // 门禁 [12] 用 Python 同名 codec 驱动它：单字节 / UTF-8 截断 / GB 家族边界。
    // 严格编解码入口：加 strict 位置参数时调用 decode_strict/encode_strict。
    if (action == "--codec-lossy") {
        if (operands.size() < 4) {
            std::cerr << "CODEC error reason=用法：--codec-lossy <decode|encode> <编码> <输入> <输出>"
                         "（“严格”语义：加第四个位置参数 strict）\n";
            return kExitUsage;
        }
        const std::string& mode = operands[0];
        const std::string& encoding = operands[1];
        // 位置与帮助行一一对应：`<decode|encode> <编码> <输入> [strict] <输出>`
        const bool strict = operands.size() >= 5 && operands[3] == "strict";
        const size_t out_arg = strict ? 4 : 3;
        std::string body;
        {
            std::ifstream in(xrkit::core::path_from_utf8(operands[2]), std::ios::binary);
            if (!in) {
                std::cout << "CODEC error reason=读不到输入：" << operands[2] << "\n";
                return kExitFail;
            }
            body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        std::vector<uint8_t> out;
        std::string err;
        if (mode == "decode") {
            std::string text;
            const bool decoded =
                strict ? xrkit::engine::text::decode_strict(
                             encoding, reinterpret_cast<const uint8_t*>(body.data()), body.size(),
                             text, err)
                       : xrkit::engine::text::decode_lossy(
                             encoding, reinterpret_cast<const uint8_t*>(body.data()), body.size(),
                             text, err);
            if (!decoded) {
                std::cout << "CODEC error mode=" << (strict ? "strict" : "lossy")
                          << " reason=" << err << "\n";
                return kExitFail;
            }
            out.assign(text.begin(), text.end());
        } else if (mode == "encode") {
            const bool encoded = strict
                                     ? xrkit::engine::text::encode_strict(encoding, body, out, err)
                                     : xrkit::engine::text::encode_lossy(encoding, body, out, err);
            if (!encoded) {
                std::cout << "CODEC error mode=" << (strict ? "strict" : "lossy")
                          << " reason=" << err << "\n";
                return kExitFail;
            }
        } else {
            std::cerr << "CODEC error reason=未知模式（decode|encode）\n";
            return kExitUsage;
        }
        // P17-33：输出已存在即拒绝，除非 --force；输出位置动态，使用 out_arg 下标。
        bool codec_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") codec_force = true;
        }
        if (!codec_force && std::filesystem::exists(path_from_utf8(operands[out_arg]))) {
            std::cerr << "CODEC error reason=输出已存在：" << operands[out_arg]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus cd_st = write_cli_output(operands[out_arg], out);
        if (cd_st == CliWriteStatus::OpenFailed) {
            std::cout << "CODEC error reason=写不到输出：" << operands[out_arg] << "\n";
            return kExitFail;
        }
        if (cd_st == CliWriteStatus::WriteFailed) {
            std::cout << "CODEC error reason=写失败（" << operands[out_arg] << "）\n";
            return kExitFail;
        }
        std::cout << "CODEC ok mode=" << (strict ? "strict" : "lossy") << " encoding="
                  << xrkit::engine::text::canonical_encoding_name(encoding)
                  << " bytes=" << out.size() << "\n";
        return kExitOk;
    }

    // 整表导出 big5/shift_jis/euc-kr 反向编码表，供一次性对拍。
    // 输出每行 T <编码> <码位> <十六进制字节>，末行 T END。
    if (action == "--codec-encode-table") {
        struct DumpSpec {
            const char* name;
            int which;
        };
        static const DumpSpec kDump[] = {
            {xrkit::engine::text::kBig5, 0},
            {xrkit::engine::text::kShiftJis, 1},
            {xrkit::engine::text::kEucKr, 2},
        };
        for (const DumpSpec& spec : kDump) {
            auto rows = xrkit::engine::text::codec_encode_table(spec.which);
            std::sort(rows.begin(), rows.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& row : rows) {
                std::cout << "T " << spec.name << " " << row.first << " ";
                static const char* kHex = "0123456789abcdef";
                for (unsigned char b : row.second) {
                    std::cout << kHex[(b >> 4) & 0xF] << kHex[b & 0xF];
                }
                std::cout << "\n";
            }
        }
        std::cout << "T END\n";
        return kExitOk;
    }

    // XML 声明规范化探针，供逐字节对拍
    if (action == "--decl-fix") {
        if (operands.size() < 3) {
            std::cerr << "DECLFIX error reason=用法：--decl-fix <输入> <目标编码> <输出>\n";
            return kExitUsage;
        }
        std::ifstream in(xrkit::core::path_from_utf8(operands[0]), std::ios::binary);
        if (!in) {
            std::cout << "DECLFIX error reason=读不到输入：" << operands[0] << "\n";
            return kExitFail;
        }
        const std::string body((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        const std::string fixed = xrkit::engine::text::fix_xml_decl(body, operands[1]);
        // P17-27：输出已存在即拒绝，除非指定 --force
        bool declfix_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") declfix_force = true;
        }
        if (!declfix_force && std::filesystem::exists(path_from_utf8(operands[2]))) {
            std::cerr << "DECLFIX error reason=输出已存在：" << operands[2]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus df_st = write_cli_output(operands[2], fixed);
        if (df_st == CliWriteStatus::OpenFailed) {
            std::cout << "DECLFIX error reason=写不到输出：" << operands[2] << "\n";
            return kExitFail;
        }
        if (df_st == CliWriteStatus::WriteFailed) {
            std::cout << "DECLFIX error reason=写失败（" << operands[2] << "）\n";
            return kExitFail;
        }
        std::cout << "DECLFIX ok bytes=" << fixed.size() << "\n";
        return kExitOk;
    }

    // S1-2：插件 init 返回 0 时必须回滚本次注册，按 owner 名逐容器验证零残留。
    // P2b/P2c/P3：宿主、插件加载链和控件门面能力表三个诊断动作，实现位于引擎层唯一一份。
    // 宿主内置 HTTP（联网开关在 core::http 统一拦截）。
    if (action == "--http-get" || action == "--http-download") {
        if (operands.empty()) {
            std::cerr << "HTTP error reason=用法：--http-get <url> [out] | --http-download <url> <out>\n";
            return kExitUsage;
        }
        const bool download = action == "--http-download";
        if (download && operands.size() < 2) {
            std::cerr << "HTTP error reason=用法：--http-download <url> <out>\n";
            return kExitUsage;
        }
        const xrkit::core::HttpResult result =
            download ? xrkit::core::http_download(operands[0], operands[1])
                     : xrkit::core::http_get(operands[0]);
        std::cout << "HTTP " << (result.ok ? "ok" : "error")
                  << " status=" << result.status << " bytes=" << result.bytes
                  << " truncated=" << (result.truncated ? 1 : 0);
        if (!result.ok) std::cout << " reason=" << result.error;
        std::cout << "\n";
        return result.ok ? kExitOk : kExitFail;
    }

    // --app-update 已删除，本体更新统一由 xrkit_updater.exe 负责。

    // 插件目录级更新事务，供联网插件与管理器使用，本动作不联网。
    //   --plugin-update <plugins> <target> <staged> <key> <transaction> <apply|commit|rollback|recover-ok|recover-fail>
    if (action == "--plugin-update") {
        if (operands.size() != 6) {
            std::cerr << "PLUGIN-UPDATE error reason=用法：--plugin-update <plugins> <target> <staged> <key> <transaction> <apply|activate|commit|rollback|recover-ok|recover-fail>\n";
            return kExitUsage;
        }
        xrkit::core::PluginUpdatePlan plan;
        plan.plugins_dir = operands[0];
        plan.target_dir = operands[1];
        plan.staged_dir = operands[2];
        plan.disabled_key = operands[3];
        plan.transaction = operands[4];
        const std::string verb = operands[5];
        xrkit::core::UpdateResult result;
        bool was_enabled = false;
        if (verb == "apply") {
            const xrkit::core::PluginUpdateState began =
                xrkit::core::plugin_update_begin(plan);
            was_enabled = began.was_enabled;
            if (!began.ok) {
                result = xrkit::core::UpdateResult::failure(began.error);
            } else {
                result = xrkit::core::plugin_update_apply(plan);
            }
        } else if (verb == "commit") {
            result = xrkit::core::plugin_update_commit(plan);
        } else if (verb == "activate") {
            result = xrkit::core::plugin_update_activate(plan);
        } else if (verb == "rollback") {
            result = xrkit::core::plugin_update_rollback(plan);
        } else if (verb == "recover-ok") {
            result = xrkit::core::plugin_update_recover(plan, true);
        } else if (verb == "recover-fail") {
            result = xrkit::core::plugin_update_recover(plan, false);
        } else {
            std::cerr << "PLUGIN-UPDATE error reason=未知动作 " << verb << "\n";
            return kExitUsage;
        }
        std::cout << "PLUGIN-UPDATE " << (result.ok ? "ok" : "error")
                  << " action=" << verb
                  << " was_enabled=" << (was_enabled ? 1 : 0)
                  << " transaction=" << plan.transaction;
        if (!result.ok) std::cout << " reason=" << result.error;
        std::cout << "\n";
        return result.ok ? kExitOk : kExitFail;
    }

    if (action == "--python-host" || action == "--py-plugins" || action == "--py-plugins-scan" ||
        action == "--ui-facade" || action == "--py-plugin-call") {
        return xrkit::plugin::run_python_host_probe(args, [](const std::string& line) {
            std::cout << line << "\n";
        });
    }

        // --plugin-init-rollback 探针已随 C ABI 移除

    // P17-106 重启探针：初始化、关闭、再初始化，第二次必须明确拒绝并给出理由。
    if (action == "--python-restart-probe") {
        const std::string home = python_home;
        const xrkit::plugin::PyHostStatus first = xrkit::plugin::init_python(home);
        std::cout << "PYRESTART first initialized=" << (first.initialized ? 1 : 0)
                  << " enabled=" << (first.enabled ? 1 : 0)
                  << " version=" << (first.version.empty() ? "(空)" : first.version) << "\n";
        if (first.reason.size() > 0) std::cout << "PYRESTART first reason=" << first.reason << "\n";
        xrkit::plugin::shutdown_python();
        const xrkit::plugin::PyHostStatus second = xrkit::plugin::init_python(home);
        std::cout << "PYRESTART second initialized=" << (second.initialized ? 1 : 0) << "\n";
        std::cout << "PYRESTART second reason=" << second.reason << "\n";
        std::vector<std::string> bad;
        const auto want2 = [&bad](bool cond, const std::string& what) {
            if (!cond) bad.push_back(what);
        };
        if (!first.enabled) {
            std::cout << "PYRESTART skip reason=本构建没编 Python 宿主\n";
            return kExitSkip;
        }
        want2(first.initialized, "第一次没起来（探针前提不成立）");
        // 口径 A：第二次不得初始化成功、必须给理由并说明不支持重启
        want2(!second.initialized,
              "第二次 init 又「起来」了 —— 那是半死宿主（口径 A 不许）");
        want2(!second.reason.empty(), "第二次 init 被拒却没给理由（零静默）");
        want2(second.reason.find("重启") != std::string::npos ||
                  second.reason.find("Py_FinalizeEx") != std::string::npos,
              "理由里看不出「不支持在本进程内重启」");
        if (!bad.empty()) {
            std::cout << "PYRESTART fail count=" << bad.size() << " why=";
            for (size_t i = 0; i < bad.size(); ++i) std::cout << (i ? "；" : "") << bad[i];
            std::cout << "\n";
            return kExitFail;
        }
        std::cout << "PYRESTART ok refused_restart=1 reason_visible=1\n";
        return kExitOk;
    }

    // P17-110/P17-112：散装层链接与上限探针、大小写折叠探针。
    // 折叠探针从 stdin 逐行读取，输出 FOLD <原文 hex> <折叠 hex>。
    if (action == "--case-fold-probe") {
        // 本地 hex（不引依赖：判据只按 ASCII 通道读这行）
        const auto to_hex_local = [](const std::string& s) {
            static const char* kDigits = "0123456789abcdef";
            std::string hex;
            hex.reserve(s.size() * 2);
            for (const unsigned char byte : s) {
                hex.push_back(kDigits[(byte >> 4) & 0xF]);
                hex.push_back(kDigits[byte & 0xF]);
            }
            return hex;
        };
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            // 同时输出 case_fold_lower 与 path_lower，判据覆盖实际排序键
            const std::string folded = xrkit::engine::text::case_fold_lower(line);
            const std::string as_path = xrkit::engine::text::path_lower(line);
            std::cout << "FOLD " << to_hex_local(line) << " " << to_hex_local(folded) << " "
                      << to_hex_local(as_path) << "\n";
        }
        return kExitOk;
    }

    // 单独动作验证自指 junction 不会导致 loose_entries 不终止，超时由判据脚本掌控。
    // 输出 LOOSE 行与逐条目行，字段与实现一致。
    if (action == "--loose-entries") {
        if (operands.empty()) {
            std::cerr << "LOOSE error reason=用法：--loose-entries <根目录>\n";
            return kExitUsage;
        }
        // 只报告条目本身的 path/dir/size，使用全名避免别名冲突
        std::string error;
        // 读取结构化截断标志，不依赖中文前缀判断语义
        xrkit::engine::fs::LooseInfo loose_info;
        const auto items = xrkit::engine::fs::loose_entries(operands[0], error, &loose_info);
        std::string flat = error.empty() ? std::string("(空)") : error;
        for (char& ch : flat) {
            if (ch == '\n' || ch == '\r') ch = ' ';
        }
        std::cout << "LOOSE root=" << operands[0] << " entries=" << items.size()
                  << " error=" << flat
                  << " truncated=" << (loose_info.truncated ? 1 : 0) << "\n";
        if (loose_info.truncated) {
            std::string reason = loose_info.truncated_reason;
            for (char& ch : reason) {
                if (ch == '\n' || ch == '\r') ch = ' ';
            }
            std::cout << "LOOSE truncated_reason=" << reason << "\n";
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            std::cout << "LOOSE entry " << items[i].path << " dir=" << (items[i].is_dir ? 1 : 0)
                      << " size=" << items[i].size << "\n";
        }
        // 出错时返回非零；截断使用结构化标志，error 中不再混入截断文案。
        if (!error.empty()) {
            return kExitFail;
        }
        return kExitOk;
    }

    // 文本提取的请求守卫探针（⑦7.1/7.5）：页面与自检共用引擎那一份判据。
    if (action == "--text-plan") {
        if (operands.size() < 2) {
            std::cerr << "TEXTPLAN error reason=用法：--text-plan <源目录> <输出目录>\n";
            return kExitUsage;
        }
        xrkit::engine::text::ExtractRequest request;
        request.source_dir = operands[0];
        request.target_dir = operands[1];
        const std::string reason = xrkit::engine::text::validate_request(request);
        if (!reason.empty()) {
            std::cout << "TEXTPLAN reject reason=" << reason << "\n";
            return kExitFail;
        }
        xrkit::engine::text::ExtractKind kind = xrkit::engine::text::ExtractKind::Gameplay;
        std::string err;
        xrkit::engine::text::kind_from_dir_name(request.source_dir, kind, err);
        std::cout << "TEXTPLAN ok kind="
                  << (kind == xrkit::engine::text::ExtractKind::Gameplay ? "gameplay" : "scripts")
                  << "\n";
        return kExitOk;
    }

    // XML 统计探针：行数口径与 ID 计数，供与 Python 参照逐文件对拍。
    if (action == "--xml-stats") {
        if (operands.empty()) {
            std::cerr << "XMLSTATS error reason=用法：--xml-stats <文件> [--encoding X]\n";
            return kExitUsage;
        }
        std::string body;
        {
            std::ifstream in(xrkit::core::path_from_utf8(operands[0]), std::ios::binary);
            if (!in) {
                std::cout << "XMLSTATS error reason=读不到文件：" << operands[0] << "\n";
                return kExitFail;
            }
            body.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        // 显式编码直接严格解码，auto 使用编码判定链
        std::string text;
        std::string used = text_encoding;
        std::string err;
        const std::vector<uint8_t> raw(body.begin(), body.end());
        if (text_encoding == "auto") {
            const xrkit::engine::text::SniffResult sniffed =
                xrkit::engine::text::sniff_encoding(raw, "auto");
            used = sniffed.encoding;
        }
        if (!xrkit::engine::text::decode_lossy(used, raw.data(), raw.size(), text, err)) {
            std::cout << "XMLSTATS error reason=" << err << "\n";
            return kExitFail;
        }
        const xrkit::engine::xml::XmlSideStats stats =
            xrkit::engine::xml::parse_stats_text(text, used);
        std::cout << "XMLSTATS ok lines=" << stats.lines << " ids=" << stats.id_counts.size()
                  << " enc=" << used << "\n";
        return kExitOk;
    }

    // 追更新：manifest 预筛与 XML 文本级对比，复用现有 compare_text。
    if (action == "--track") {
        if (operands.size() < 3) {
            std::cerr << "TRACK error reason=用法：--track <baseline 目录> <current 目录> <out 目录>"
                         " [--baseline <基线快照.json>] [--rehash]\n";
            return kExitUsage;
        }
        std::string baseline_json;
        bool rehash = false;
        for (std::size_t i = 3; i < operands.size(); ++i) {
            if (operands[i] == "--baseline" && i + 1 < operands.size()) {
                baseline_json = operands[++i];
            } else if (operands[i] == "--rehash") {
                rehash = true;
            } else {
                std::cerr << "TRACK error reason=未知参数 " << operands[i] << "\n";
                return kExitUsage;
            }
        }
        namespace fs = std::filesystem;
        // 路径必须经 path_from_utf8 转换，避免按 ANSI 代码页解释
        const fs::path base_root = path_from_utf8(operands[0]);
        const fs::path cur_root = path_from_utf8(operands[1]);
        const fs::path out_dir = path_from_utf8(operands[2]);
        std::error_code ec;
        fs::create_directories(out_dir / "changed", ec);

        std::cout << "TRACK caps text=xml others=manifest-only (.ltx/.script/.txt 只报文件级变化) note=ltx 含 UI 文本、script 含对话，均未做条目级（TODO）\n";

        std::map<std::string, TrackFileInfo> base_files, cur_files;
        std::vector<std::string> base_jsgme, cur_jsgme;
        std::string err;
        bool base_ok = false;
        if (baseline_json.empty()) {
            base_ok = collect_manifest(base_root, base_files, base_jsgme, err);
        } else {
            // 基线 json 只复用已有 sha256，仍需提供原目录以读取原有文本
            std::error_code dir_ec;
            if (!std::filesystem::is_directory(base_root, dir_ec)) {
                std::cerr << "TRACK error reason=缺少原目录（不是目录）：" << operands[0]
                          << " —— 没有 old_root 就无法输出 old 文本\n";
                return kExitFail;
            }
            std::map<std::string, BaselineCacheEntry> cache;
            std::string cached_abs;
            std::size_t cached_count = 0;
            unsigned long long cached_bytes = 0;
            if (!load_baseline_json(baseline_json, cache, cached_abs, cached_count, cached_bytes, err)) {
                std::cerr << "TRACK error reason=" << err << "\n";
                return kExitFail;
            }
            // 指纹：绝对路径 + 文件数 + 总字节数（路径没变但内容整体换了也要变）
            std::error_code fp_ec;
            const std::string abs_root = std::filesystem::absolute(base_root, fp_ec).generic_string();
            std::size_t live_count = 0;
            unsigned long long live_bytes = 0;
            for (const auto& e : std::filesystem::recursive_directory_iterator(base_root, fp_ec)) {
                if (!e.is_regular_file(fp_ec)) continue;
                const std::string rel = std::filesystem::relative(e.path(), base_root, fp_ec).generic_string();
                if (rel == "JSGME.ini") continue;
                ++live_count;
                live_bytes += static_cast<unsigned long long>(std::filesystem::file_size(e.path(), fp_ec));
            }
            const bool fp_match = (abs_root == cached_abs && live_count == cached_count &&
                                   live_bytes == cached_bytes);
            if (!fp_match && !rehash) {
                std::cerr << "TRACK error reason=baseline 指纹不符（原目录变了或挪了位置）：现 "
                          << abs_root << " files=" << live_count << " bytes=" << live_bytes
                          << "，快照 " << cached_abs << " files=" << cached_count
                          << " bytes=" << cached_bytes << "\n";
                return kExitFail;
            }
            // 指纹相符时，rehash 顺便校验缓存 sha 是否可信
            base_ok = collect_manifest_cached(base_root, cache, rehash,
                                              /*verify_cached_sha=*/rehash && fp_match,
                                              base_files, base_jsgme, err);
        }
        if (!base_ok || !collect_manifest(cur_root, cur_files, cur_jsgme, err)) {
            std::cerr << "TRACK error reason=" << err << "\n";
            return kExitFail;
        }

        const auto read_bytes = [](const fs::path& path, std::vector<uint8_t>& out) {
            std::ifstream in(path, std::ios::binary);
            if (!in) return false;
            out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            return true;
        };
        const auto decode = [](const std::vector<uint8_t>& raw, std::string& text) {
            std::string enc;
            bool trusted = false;
            if (!xrkit::engine::font::decode_xml_bytes(raw, text, enc, trusted)) return false;
            return trusted;
        };
        // TSV 里字段必须转义：文件名/原文里的 tab、换行会把列错开
        const auto tsv_escape = [](const std::string& s) {
            std::string o;
            for (char c : s) {
                if (c == '\t') o += "\\t";
                else if (c == '\n') o += "\\n";
                else if (c == '\r') o += "\\r";
                else o += c;
            }
            return o;
        };

        std::vector<std::string> added, removed, modified;
        for (const auto& [rel, info] : cur_files) {
            auto it = base_files.find(rel);
            if (it == base_files.end()) added.push_back(rel);
            else if (it->second.sha256 != info.sha256) modified.push_back(rel);
        }
        for (const auto& [rel, info] : base_files) {
            if (cur_files.find(rel) == cur_files.end()) removed.push_back(rel);
        }
        const bool jsgme_changed = (base_jsgme != cur_jsgme);

        std::size_t changed_files = 0, changed_entries = 0;
        std::ostringstream report;
        report << "{\n  \"schema\": 1,\n  \"caps\": {\"text\": \"xml\", \"others\": \"manifest-only\"},\n"
               << "  \"jsgme_changed\": " << (jsgme_changed ? 1 : 0) << ",\n";
        const auto json_list = [&report](const char* key, const std::vector<std::string>& items,
                                         bool last) {
            report << "  \"" << key << "\": [";
            for (std::size_t i = 0; i < items.size(); ++i)
                report << (i ? ", " : "") << "\"" << json_escape(items[i]) << "\"";
            report << "]" << (last ? "\n" : ",\n");
        };
        json_list("added", added, false);
        json_list("removed", removed, false);
        json_list("modified", modified, true);
        report << "  ,\"entries\": [\n";
        std::size_t written = 0;
        const auto emit_entry = [&](const std::string& rel, const std::string& id,
                                    const std::string& status, const std::string& old_text,
                                    const std::string& new_text, std::string& tsv) {
            report << (written ? ",\n" : "") << "    {\"rel\": \"" << json_escape(rel)
                   << "\", \"id\": \"" << json_escape(id) << "\", \"status\": \"" << status << "\"";
            if (!old_text.empty()) report << ", \"old\": \"" << json_escape(old_text) << "\"";
            if (!new_text.empty()) report << ", \"new\": \"" << json_escape(new_text) << "\"";
            report << "}";
            ++written;
            tsv += status + "\t" + tsv_escape(rel) + "\t" + tsv_escape(id) + "\t" +
                   tsv_escape(old_text) + "\t" + tsv_escape(new_text) + "\n";
        };

        // added XML：文件里所有 id 都是"新增文本"
        for (const std::string& rel : added) {
            if (cur_files[rel].kind != "xml") continue;
            std::vector<uint8_t> raw;
            std::string text;
            if (!read_bytes(cur_root / path_from_utf8(rel), raw) || !decode(raw, text)) continue;
            const xrkit::engine::xml::XmlTextSide side =
                xrkit::engine::xml::parse_text_by_id(text, "utf-8");
            if (!side.ok) continue;
            std::string tsv;
            for (const auto& [id, val] : side.id_text) emit_entry(rel, id, "added", "", val, tsv);
            if (!tsv.empty()) {
                std::string name = rel;
                for (auto& ch : name) if (ch == '/') ch = '_';
                if (write_cli_output(path_to_utf8(out_dir / "changed" / (name + ".tsv")), tsv) !=
                    CliWriteStatus::Ok) {
                    std::cerr << "TRACK error reason=写不了 changed/" << name << ".tsv\n";
                    return kExitFail;
                }
            }
            changed_entries += side.id_text.size();
            if (!side.id_text.empty()) ++changed_files;
            std::cout << "TRACK file " << rel << " added_ids=" << side.id_text.size() << "\n";
        }
        // 已删除 XML 中的所有 id 都记为删除文本
        for (const std::string& rel : removed) {
            if (base_files[rel].kind != "xml") continue;
            std::vector<uint8_t> raw;
            std::string text;
            if (!read_bytes(base_root / path_from_utf8(rel), raw) || !decode(raw, text)) continue;
            const xrkit::engine::xml::XmlTextSide side =
                xrkit::engine::xml::parse_text_by_id(text, "utf-8");
            if (!side.ok) continue;
            std::string tsv;
            for (const auto& [id, val] : side.id_text) emit_entry(rel, id, "removed", val, "", tsv);
            if (!tsv.empty()) {
                std::string name = rel;
                for (auto& ch : name) if (ch == '/') ch = '_';
                if (write_cli_output(path_to_utf8(out_dir / "changed" / (name + ".tsv")), tsv) !=
                    CliWriteStatus::Ok) {
                    std::cerr << "TRACK error reason=写不了 changed/" << name << ".tsv\n";
                    return kExitFail;
                }
            }
            changed_entries += side.id_text.size();
            if (!side.id_text.empty()) ++changed_files;
            std::cout << "TRACK file " << rel << " removed_ids=" << side.id_text.size() << "\n";
        }
        // modified XML：逐 id 比文本（复用 compare_text；编码走探测链后统一 UTF-8）
        for (const std::string& rel : modified) {
            if (cur_files[rel].kind != "xml") {
                std::cout << "TRACK file " << rel << " modified(manifest-only)\n";
                continue;
            }
            std::vector<uint8_t> raw_old, raw_new;
            std::string old_text, new_text;
            if (!read_bytes(base_root / path_from_utf8(rel), raw_old) ||
                !read_bytes(cur_root / path_from_utf8(rel), raw_new) ||
                !decode(raw_old, old_text) || !decode(raw_new, new_text)) {
                std::cout << "TRACK file " << rel << " text=decode-failed\n";
                continue;
            }
            const xrkit::engine::xml::XmlCompareResult cmp =
                xrkit::engine::xml::compare_text(rel, old_text, new_text, "utf-8", "utf-8");
            std::string tsv;
            for (const auto& row : cmp.text_diff) emit_entry(rel, row[0], "changed", row[1], row[2], tsv);
            for (const auto& id : cmp.only_a) emit_entry(rel, id, "removed", "", "", tsv);
            for (const auto& id : cmp.only_b) emit_entry(rel, id, "added", "", "", tsv);
            if (!tsv.empty()) {
                std::string name = rel;
                for (auto& ch : name) if (ch == '/') ch = '_';
                if (write_cli_output(path_to_utf8(out_dir / "changed" / (name + ".tsv")), tsv) !=
                    CliWriteStatus::Ok) {
                    std::cerr << "TRACK error reason=写不了 changed/" << name << ".tsv\n";
                    return kExitFail;
                }
            }
            const std::size_t n = cmp.text_diff.size() + cmp.only_a.size() + cmp.only_b.size();
            changed_entries += n;
            if (n > 0) ++changed_files;
            std::cout << "TRACK file " << rel << " text=" << cmp.text_diff.size()
                      << " only_old=" << cmp.only_a.size() << " only_new=" << cmp.only_b.size() << "\n";
        }
        report << "\n  ]\n}\n";
        if (write_cli_output(path_to_utf8(out_dir / "report.json"), report.str()) != CliWriteStatus::Ok) {
            std::cerr << "TRACK error reason=写不了 " << path_to_utf8(out_dir / "report.json") << "\n";
            return kExitFail;
        }
        const bool any = !added.empty() || !removed.empty() || !modified.empty() || jsgme_changed;
        std::cout << "TRACK ok added=" << added.size() << " removed=" << removed.size()
                  << " modified=" << modified.size() << " changed_files=" << changed_files
                  << " changed_entries=" << changed_entries
                  << " jsgme_changed=" << (jsgme_changed ? 1 : 0)
                  << " changed=" << (any ? 1 : 0) << "\n";
        return kExitOk;
    }

if (action == "--snapshot") {
        // 追更第一步：**文件级 manifest**（与 --track 共用 collect_manifest，只有一份遍历）。
        if (operands.size() < 2) {
            std::cerr << "SNAPSHOT error reason=用法：--snapshot <根目录> <out.json>\n";
            return kExitUsage;
        }
        namespace fs = std::filesystem;
        const fs::path root = path_from_utf8(operands[0]);
        const fs::path out = path_from_utf8(operands[1]);
        std::map<std::string, TrackFileInfo> files;
        std::vector<std::string> jsgme;
        std::string err;
        if (!collect_manifest(root, files, jsgme, err, out)) {
            std::cerr << "SNAPSHOT error reason=" << err << "\n";
            return kExitFail;
        }
        std::ostringstream json;
        json << "{\n  \"schema\": 1,\n  \"root\": \"\",\n  \"jsgme_lines\": [";
        for (std::size_t i = 0; i < jsgme.size(); ++i)
            json << (i ? ", " : "") << "\"" << json_escape(jsgme[i]) << "\"";
        json << "],\n";
        {
            // root 指纹：绝对路径 + 文件数 + 总字节数（路径没变但内容整体换了也要变）
            unsigned long long total_bytes = 0;
            for (const auto& [rel, info] : files) total_bytes += info.size;
            std::error_code abs_ec;
            const std::string abs_root = fs::absolute(root, abs_ec).generic_string();
            json << "  \"root_fingerprint\": {\"abs\": \"" << json_escape(abs_root)
                 << "\", \"files\": " << files.size() << ", \"bytes\": " << total_bytes << "},\n";
        }
        json << "  \"files\": [\n";
        std::size_t written = 0;
        for (const auto& [rel, info] : files) {
            json << (written ? ",\n" : "") << "    {\"rel\": \"" << json_escape(rel)
                 << "\", \"kind\": \"" << info.kind << "\", \"size\": " << info.size
                 << ", \"mtime\": " << info.mtime << ", \"sha256\": \"" << info.sha256 << "\"}";
            ++written;
        }
        json << "\n  ]\n}\n";
        if (write_cli_output(operands[1], json.str()) != CliWriteStatus::Ok) {
            std::cerr << "SNAPSHOT error reason=写不了 " << operands[1] << "\n";
            return kExitFail;
        }
        std::cout << "SNAPSHOT ok files=" << files.size() << " jsgme=" << jsgme.size()
                  << " out=" << operands[1] << "\n";
        return kExitOk;
    }

if (action == "--diff-snapshot") {
        // 追更第二步：**只比 manifest**（文件级 added/removed/modified），不读内容。
        if (operands.size() < 2) {
            std::cerr << "SNAPDIFF error reason=用法：--diff-snapshot <原.json> <新.json>\n";
            return kExitUsage;
        }
        const auto load = [](const std::string& path,
                             std::map<std::string, std::string>& out_sha,
                             std::vector<std::string>& out_jsgme,
                             std::string& err) {
            std::ifstream in(path);
            if (!in) { err = "读不了 " + path; return false; }
            std::string line;
            static const std::regex entry(
                R"re("rel":\s*"([^"]+)".*?"sha256":\s*"([0-9a-f]+)")re");
            bool in_jsgme = false;
            while (std::getline(in, line)) {
                if (line.find("\"jsgme_lines\"") != std::string::npos) in_jsgme = true;
                std::smatch m;
                if (std::regex_search(line, m, entry)) out_sha[m[1].str()] = m[2].str();
                if (in_jsgme) {
                    static const std::regex js(R"re("([^"]*)")re");
                    auto begin = std::sregex_iterator(line.begin(), line.end(), js);
                    for (auto it = begin; it != std::sregex_iterator(); ++it) {
                        const std::string v = (*it)[1].str();
                        if (v == "jsgme_lines") continue;
                        out_jsgme.push_back(v);
                    }
                    if (line.find(']') != std::string::npos) in_jsgme = false;
                }
            }
            return true;
        };
        std::map<std::string, std::string> old_sha, new_sha;
        std::vector<std::string> old_jsgme, new_jsgme;
        std::string err;
        if (!load(operands[0], old_sha, old_jsgme, err) || !load(operands[1], new_sha, new_jsgme, err)) {
            std::cerr << "SNAPDIFF error reason=" << err << "\n";
            return kExitFail;
        }
        std::size_t added = 0, removed = 0, modified = 0;
        for (const auto& [rel, sha] : new_sha) {
            auto it = old_sha.find(rel);
            if (it == old_sha.end()) { ++added; std::cout << "SNAPDIFF added " << rel << "\n"; }
            else if (it->second != sha) { ++modified; std::cout << "SNAPDIFF modified " << rel << "\n"; }
        }
        for (const auto& [rel, sha] : old_sha) {
            if (new_sha.find(rel) == new_sha.end()) { ++removed; std::cout << "SNAPDIFF removed " << rel << "\n"; }
        }
        std::size_t jsgme_changed = (old_jsgme == new_jsgme) ? 0 : 1;
        if (jsgme_changed) std::cout << "SNAPDIFF jsgme_changed\n";
        std::cout << "SNAPDIFF ok added=" << added << " removed=" << removed
                  << " modified=" << modified << " jsgme_changed=" << jsgme_changed
                  << " changed=" << ((added + removed + modified + jsgme_changed) ? 1 : 0) << "\n";
        // 退出码：**不改**现有语义（2 = 跳过）⇒ 有变化也返回 0，看 changed= 行
        return kExitOk;
    }

    if (action == "--xml-compare-dirs") {
        if (operands.size() < 2) {
            std::cerr << "XMLDIRS error reason=用法：--xml-compare-dirs <A 目录> <B 目录> "
                         "[--mode stats|text] [--enc-a X] [--enc-b Y]\n";
            return kExitUsage;
        }
        xrkit::engine::xml::DirDiffOptions opt;
        opt.dir_a = operands[0];
        opt.dir_b = operands[1];
        for (size_t i = 2; i < operands.size(); ++i) {
            if (operands[i] == "--mode" && i + 1 < operands.size()) {
                opt.mode_key = operands[++i];
            } else if (operands[i] == "--enc-a" && i + 1 < operands.size()) {
                opt.enc_a = operands[++i];
            } else if (operands[i] == "--enc-b" && i + 1 < operands.size()) {
                opt.enc_b = operands[++i];
            } else if (operands[i] == "--align-mod-dirs") {
                // B 侧为 mod 覆盖树时剥到根再配对
                opt.align_mod_dirs = true;
            } else {
                std::cerr << "XMLDIRS error reason=未知参数 " << operands[i] << "\n";
                return kExitUsage;
            }
        }
        // --mode 支持插件键时使用插件注册的 compare 回调
        if (!opt.mode_key.empty() && opt.mode_key != "stats" && opt.mode_key != "text") {
            if (const auto* mode = plugin_registry.compare_mode(opt.mode_key)) {
                opt.compare = mode->compare;
            } else {
                std::cerr << "XMLDIRS error reason=未知模式 " << opt.mode_key << "\n";
                return kExitUsage;
            }
        }
        const xrkit::engine::xml::DirDiffReport report =
            xrkit::engine::xml::compare_dirs(opt);
        // 逐行输出（**判据对拍用的就是这些行**：rel / kind / 两侧行数 / id 数 / 差异数）
        for (const xrkit::engine::xml::DirDiffRow& row : report.rows) {
            std::cout << "XMLDIRS row rel=" << row.result.rel << " kind=" << row.kind
                      << " lines_a=" << row.result.lines_a << " lines_b=" << row.result.lines_b
                      << " ids_a=" << row.result.ids_a << " ids_b=" << row.result.ids_b
                      << " count_diff=" << row.result.count_diff.size()
                      << " structure=" << (row.result.structure_diff ? 1 : 0)
                      << " text_diff=" << row.result.text_diff.size()
                      << " only_a=" << row.result.only_a.size()
                      << " only_b=" << row.result.only_b.size()
                      << " consistent=" << (row.result.consistent ? 1 : 0)
                      << " untrusted="
                      << ((row.result.untrusted_a || row.result.untrusted_b) ? 1 : 0) << "\n";
        }
        // 默认 stats 只比较 ID 集合与文件数，不比较文本，需要显式提示
        if (opt.mode_key.empty() || opt.mode_key == "stats") {
            std::cout << "XMLDIRS note 本模式只比 ID 集合与文件数，不比文本内容；"
                         "要找文本改动请切「ID 文本对比」（--mode text）\n";
        }
        std::cout << "XMLDIRS ok total=" << report.total
                  << " rows=" << report.rows.size()
                  << " cancelled=" << (report.cancelled ? 1 : 0)
                  << " errors=" << report.errors.size() << "\n";
        // P17-10：遍历错误逐条输出并返回非零退出码
        if (!report.errors.empty()) {
            for (const std::string& e : report.errors) {
                std::cerr << "XMLDIRS error reason=" << e << "\n";
            }
            return kExitFail;
        }
        return kExitOk;
    }

    if (action == "--xml-compare") {
        if (operands.size() < 3) {
            std::cerr << "XMLCMP error reason=用法：--xml-compare <rel> <A 文件> <B 文件>\n";
            return kExitUsage;
        }
        const auto read_text = [](const std::string& path, std::string& text) {
            std::ifstream in(xrkit::core::path_from_utf8(path), std::ios::binary);
            if (!in) return false;
            const std::string body((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            const std::vector<uint8_t> raw(body.begin(), body.end());
            std::string err;
            return xrkit::engine::text::decode_lossy("utf-8", raw.data(), raw.size(), text, err);
        };
        std::string text_a;
        std::string text_b;
        if (!read_text(operands[1], text_a) || !read_text(operands[2], text_b)) {
            std::cout << "XMLCMP error reason=读不到输入\n";
            return kExitFail;
        }
        const xrkit::engine::xml::XmlCompareResult result =
            xrkit::engine::xml::compare_stats(operands[0], text_a, text_b, "utf-8", "utf-8");
        std::cout << "XMLCMP ok consistent=" << (result.consistent ? 1 : 0)
                  << " lines_a=" << result.lines_a << " lines_b=" << result.lines_b
                  << " ids_a=" << result.ids_a << " ids_b=" << result.ids_b
                  << " only_a=" << result.only_a.size() << " only_b=" << result.only_b.size()
                  << " count_diff=" << result.count_diff.size()
                  << " structure=" << (result.structure_diff ? 1 : 0) << "\n";
        return kExitOk;
    }

    // XML 文本模式的比较探针（ID 文本对比）
    if (action == "--xml-text") {
        if (operands.size() < 3) {
            std::cerr << "XMLTEXT error reason=用法：--xml-text <rel> <A 文件> <B 文件>\n";
            return kExitUsage;
        }
        const auto read_text = [](const std::string& path, std::string& text) {
            std::ifstream in(xrkit::core::path_from_utf8(path), std::ios::binary);
            if (!in) return false;
            const std::string body((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            const std::vector<uint8_t> raw(body.begin(), body.end());
            std::string err;
            return xrkit::engine::text::decode_lossy("utf-8", raw.data(), raw.size(), text, err);
        };
        std::string text_a;
        std::string text_b;
        if (!read_text(operands[1], text_a) || !read_text(operands[2], text_b)) {
            std::cout << "XMLTEXT error reason=读不到输入\n";
            return kExitFail;
        }
        const xrkit::engine::xml::XmlCompareResult result =
            xrkit::engine::xml::compare_text(operands[0], text_a, text_b, "utf-8", "utf-8");
        std::cout << "XMLTEXT ok consistent=" << (result.consistent ? 1 : 0)
                  << " ids_a=" << result.ids_a << " ids_b=" << result.ids_b
                  << " only_a=" << result.only_a.size() << " only_b=" << result.only_b.size()
                  << " text_diff=" << result.text_diff.size()
                  << " untrusted=" << ((result.untrusted_a || result.untrusted_b) ? 1 : 0) << "\n";
        for (const std::array<std::string, 3>& item : result.text_diff) {
            std::cout << "XMLTEXT diff id=" << item[0] << "\ta=" << item[1] << "\tb=" << item[2]
                      << "\n";
        }
        for (const std::string& id : result.only_a) std::cout << "XMLTEXT only_a=" << id << "\n";
        for (const std::string& id : result.only_b) std::cout << "XMLTEXT only_b=" << id << "\n";
        return kExitOk;
    }

    // CSV 渲染探针（10.5 的机制对拍：BOM + \r\n + excel 引号规则）。
    // 表内容固定，只为让"引号/换行/BOM"这三件事能被 Python 的 csv 模块逐字节比对。
    if (action == "--xml-csv-probe") {
        if (operands.empty()) {
            std::cerr << "XMLCSV error reason=用法：--xml-csv-probe <输出 csv>\n";
            return kExitUsage;
        }
        xrkit::engine::xml::XmlCsvReport report;
        report.mode_name = "行数/ID 统计";
        report.folder_a = "A 目录";
        report.folder_b = "B 目录";
        report.filter_label = "全部";
        report.generated_at = "2026-09" "-24 00:00:00";
        report.columns = {"文件 (相对路径)", "状态", "差异详情"};
        report.rows = {
            {"a.xml", "一致", "无差异"},
            {"b,c.xml", "不一致", "仅 A 有 1；文本不同 2"},
            {"quote\".xml", "不一致", "有 \"引号\" 的摘要"},
            {"multi\nline.xml", "不一致", "摘要里有换行"},
            {"中文.xml", "一致", "无差异"},
            {"", "", ""},
        };
        report.consistent = 3;
        report.inconsistent = 3;
        report.only_a = 1;
        report.only_b = 0;
        report.encodings_used = "A=windows-1251 / B=utf-8";
        std::string error;
        if (!xrkit::engine::xml::write_csv_file(operands[0], report, error)) {
            std::cout << "XMLCSV error reason=" << error << "\n";
            return kExitFail;
        }
        std::cout << "XMLCSV ok bytes=" << xrkit::engine::xml::render_csv(report).size() << "\n";
        return kExitOk;
    }

    if (action == "--pack-db") {
        if (operands.size() < 3) {
            std::cerr << "PACKDB error reason=用法：--pack-db <输出文件> <格式> <输入目录>\n";
            return kExitUsage;
        }
        const auto fmt = xrkit::engine::fs::db_format_from_any(operands[1]);
        if (!fmt) {
            std::cout << "PACKDB error reason=未知格式名: " << operands[1] << "\n";
            return kExitUsage;
        }
        std::error_code ec;
        const std::filesystem::path root = path_from_utf8(operands[2]);
        struct Found {
            std::string rel;             // UTF-8，'/' 分隔
            std::filesystem::path full;  // 用宽字符路径读文件（否则非 ASCII 名读不到）
            bool is_dir = false;
        };
        std::vector<Found> found;
        for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end;
             it.increment(ec)) {
            if (ec) break;
            const std::filesystem::path rel = std::filesystem::relative(it->path(), root, ec);
            if (ec) continue;
            found.push_back({path_to_utf8(rel), it->path(), it->is_directory()});
        }
        std::sort(found.begin(), found.end(),
                  [](const Found& a, const Found& b) { return a.rel < b.rel; });
        // B-1：--pack-db 携带目录条目，空目录也会进包，因此 skipped_dirs 如实为 0。
        std::cout << "PACKDB skipped_dirs=0 reason=目录条目随包（含空目录）—— 这条收集一直带 is_dir\n";
        // T-05：先统计总量，超过 db_pack_max_bytes 时明确拒绝，不读数据也不产出半成品。
        {
            std::uintmax_t total = 0;
            for (const Found& f : found) {
                if (f.is_dir) continue;
                std::error_code size_ec;
                const std::uintmax_t one = std::filesystem::file_size(f.full, size_ec);
                if (size_ec) {
                    std::cerr << "PACKDB error reason=量不出文件尺寸（" << size_ec.message()
                              << "）：" << f.rel << "\n";
                    return kExitFail;
                }
                total += one;
            }
            const std::uint64_t pack_limit = xrkit::engine::fs::db_pack_max_bytes();
            if (total > pack_limit) {
                std::cerr << "PACKDB error reason=待封入的字节数 " << total
                          << " 超过 DB 封包上限 " << pack_limit
                          << "（untrusted_limits.h 的 XRKIT_DB_MAX_PACK_BYTES；"
                             "环境变量 XRKIT_DB_PACK_LIMIT 只能往小改）"
                             "⇒ 一个字节都没读、不产出半成品\n";
                return kExitFail;
            }
        }
        std::vector<xrkit::engine::fs::DbPackItem> items;
        for (const Found& f : found) {
            xrkit::engine::fs::DbPackItem item;
            item.path = f.rel;
            item.is_dir = f.is_dir;
            if (!f.is_dir) item.data = read_all_path(f.full);
            items.push_back(std::move(item));
        }
        // 封包侧收集条目名改写记录与错误理由，4 GiB 窄化检查失败时不写盘。
        std::vector<xrkit::engine::fs::DbNameRewrite> rewrites;
        std::string packdb_err;
        // 重名默认只警告并逐对打印，--strict 才拒绝。
        std::vector<xrkit::engine::fs::DbDuplicate> packdb_dups;
        bool packdb_strict = false;
        for (const std::string& op : operands) {
            if (op == "--strict") packdb_strict = true;
        }
        const std::vector<uint8_t> bytes = xrkit::engine::fs::pack_db(
            items, *fmt, &rewrites, &packdb_err, &packdb_dups, packdb_strict);
        if (!packdb_err.empty()) {
            std::cerr << "PACKDB error reason=" << packdb_err << "\n";
            return kExitFail;
        }
        if (!packdb_dups.empty()) {
            std::cout << "PACKDB warning duplicates=" << packdb_dups.size()
                      << " reason=同一包内归一化后路径相同（官方语义：解包 last-wins，后一条覆盖前一条）"
                         "；加 --strict 可拒绝产出\n";
            for (const xrkit::engine::fs::DbDuplicate& d : packdb_dups) {
                std::cout << "PACKDB duplicate first=" << d.first << " second=" << d.second << "\n";
            }
        } else {
            std::cout << "PACKDB warning duplicates=0\n";
        }
        // 输出可为目录或无扩展名路径，按引擎规则补落点和扩展名；完整路径保持原样。
        const xrkit::engine::fs::PackTarget tgt = xrkit::engine::fs::resolve_pack_target(
            operands[0], xrkit::core::path_to_utf8(root.filename()), operands[1]);
        std::cout << "PACKDB target=" << tgt.path << "\n";
        // P17-48：输出已存在即拒绝，除非 --force；检查引擎解析后的真实落点 tgt.path。
        bool packdb_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") packdb_force = true;
        }
        if (!packdb_force && std::filesystem::exists(path_from_utf8(tgt.path))) {
            std::cerr << "PACKDB error reason=输出已存在：" << tgt.path
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus pd_st = write_cli_output(tgt.path, bytes);
        if (pd_st == CliWriteStatus::OpenFailed) {
            // 写输出失败时带上具体路径
            std::cout << "PACKDB error reason=无法写输出文件：" << tgt.path << "\n";
            return kExitFail;
        }
        if (pd_st == CliWriteStatus::WriteFailed) {
            std::cout << "PACKDB error reason=写失败（" << tgt.path << "）\n";
            return kExitFail;
        }
        // 封包后立即回读自检，条目数或可解析性不符即失败
        {
            const xrkit::engine::fs::DbListing back =
                xrkit::engine::fs::list_db_seek(tgt.path, fmt);
            if (!back.ok) {
                std::cout << "PACKDB error reason=封包后自检失败（回读解析不了）：" << back.error
                          << "\n";
                return kExitFail;
            }
            if (back.entries.size() != items.size()) {
                std::cout << "PACKDB error reason=封包后自检失败（回读 " << back.entries.size()
                          << " 条 != 写入 " << items.size() << " 条）\n";
                return kExitFail;
            }
        }

        std::cout << "PACKDB ok items=" << items.size() << " bytes=" << bytes.size() << "\n";
        // 名字改写台账（**清零静默**）：只在真发生改写时打，逐条给「源名 → 写进包里的名字」。
        // 计数行**恒在**（=0 也要说）——"没打印"与"没发生"必须能区分开。
        if (!rewrites.empty()) {
            std::cout << "PACKDB warning names_rewritten=" << rewrites.size()
                      << " reason=cp1251 表示不了的字符被逐码点顶替成 '?'"
                         "（引擎不认中文名；包照常产出，请核对下列名字）\n";
            for (const xrkit::engine::fs::DbNameRewrite& r : rewrites) {
                std::cout << "PACKDB rewrite src=" << r.source << " -> written=" << r.written
                          << "\n";
            }
        } else {
            std::cout << "PACKDB warning names_rewritten=0\n";
        }
        return kExitOk;
    }

    // SquashFS 封包只做确定性枚举并调用引擎，枚举规则：递归、不跟随目录链接、只收普通文件，
    // 相对路径统一斜杠并按字节序排序；--pack-dirs 时目录也作为条目。
    if (action == "--pack-sqfs") {
        if (operands.size() < 2) {
            std::cerr << "PACK error reason=用法：--pack-sqfs <输出> <输入目录> [--pack-dirs]\n";
            return kExitUsage;
        }
        // 输出可为目录或无扩展名路径，按引擎规则补 .sqfs；完整路径保持原样。
        const std::filesystem::path root = path_from_utf8(operands[1]);
        const xrkit::engine::fs::PackTarget tgt = xrkit::engine::fs::resolve_pack_target(
            operands[0], xrkit::core::path_to_utf8(root.filename()), "sqfs");
        std::cout << "PACK target=" << tgt.path << "\n";
        const std::string& out_path = tgt.path;
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec)) {
            std::cout << "PACK error reason=输入目录不存在：" << operands[1] << "\n";
            return kExitFail;
        }

        struct Found {
            std::string rel;
            std::string full;
            bool is_dir = false;
        };
        std::vector<Found> found;
        for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end;
             it.increment(ec)) {
            if (ec) break;
            std::error_code ec2;
            const bool is_dir = it->is_directory(ec2);
            const bool is_file = it->is_regular_file(ec2);
            if (!is_dir && !is_file) continue;
            // B-1：目录也收集，用于统计空目录；是否进包在构建条目时决定
            const std::filesystem::path rel = std::filesystem::relative(it->path(), root, ec2);
            if (ec2) continue;
            std::string rel_utf8 = path_to_utf8(rel);
            std::replace(rel_utf8.begin(), rel_utf8.end(), '\\', '/');
            if (rel_utf8.empty() || rel_utf8.rfind("..", 0) == 0) continue;
            found.push_back(Found{rel_utf8, path_to_utf8(it->path()), is_dir});
        }
        std::sort(found.begin(), found.end(),
                  [](const Found& a, const Found& b) { return a.rel < b.rel; });
        // B-1：带 --pack-dirs 时空目录不丢，否则按口径统计
        const int sqfs_empty_dirs = pack_dirs ? 0 : [&found] {
            std::vector<std::pair<std::string, bool>> scan;
            scan.reserve(found.size());
            for (const Found& f : found) scan.emplace_back(f.rel, f.is_dir);
            return count_empty_dirs(scan);
        }();
        std::cout << "PACK skipped_dirs=" << sqfs_empty_dirs
                  << " reason=" << (pack_dirs ? "带 --pack-dirs：目录条目进包，空目录不丢"
                                              : "不带 --pack-dirs：空目录不会进包（逐条口径见 B-1）")
                  << "\n";

        std::vector<xrkit::engine::fs::PackItem> items;
        items.reserve(found.size());
        for (const Found& f : found) {
            if (f.is_dir && !pack_dirs) continue;   // B-1：不带 --pack-dirs 时目录不进包
            xrkit::engine::fs::PackItem item;
            item.path = f.rel;
            item.is_dir = f.is_dir;
            item.source_path = f.is_dir ? std::string() : f.full;
            items.push_back(std::move(item));
        }

        // T-07：压缩器来自 --compressor，默认 xz；不认识的名称明确拒绝
        xrkit::engine::fs::PackOptions pack_options;
        const std::string comp_key = pack_compressor;
        if (comp_key == "xz") {
            pack_options.compressor = xrkit::engine::fs::Compression::Xz;
        } else if (comp_key == "gzip") {
            pack_options.compressor = xrkit::engine::fs::Compression::Gzip;
        } else {
            std::cout << "PACK error reason=不支持的压缩器：" << comp_key
                      << "（可选：xz / gzip；lzo/lz4/zstd 需要先补参照基线）\n";
            return kExitFail;
        }
        std::cout << "PACK compressor=" << comp_key << "\n";
        const xrkit::engine::fs::PackResult r =
            xrkit::engine::fs::pack_squashfs(out_path, items, pack_options);
        if (!r.ok) {
            std::cout << "PACK error reason=" << r.error << "\n";
            return kExitFail;
        }
        std::cout << "PACK ok items=" << items.size() << " bytes_used=" << r.bytes_used
                  << " file_size=" << r.file_size << " inodes=" << r.inode_count
                  << " fragments=" << r.fragment_count << " data_blocks=" << r.data_blocks
                  << " frag_blocks=" << r.fragment_blocks << " dedup_blocks=" << r.dedup_blocks
                  << " dedup_frags=" << r.dedup_fragments
                  << " ms=" << static_cast<long long>(r.elapsed_ms) << "\n";
        return kExitOk;
    }

    // 字库可行性探针（M1-7 第①步）：把 FreeType 栅格结果按**定长容器**导出，
    // 供 tests/golden_font_raster.py 与 Pillow 的 getmask 逐字节对拍。
    // 只做"导出"这一件事：比较逻辑在 Python 侧（Pillow 在那边）。
    if (action == "--glyph-dump") {
        if (operands.size() < 3) {
            std::cerr << "GLYPH error reason=用法：--glyph-dump <字体文件> <字号> <输出文件> "
                         "[字符集文件]\n";
            return kExitUsage;
        }
        const std::string& font_path = operands[0];
        const int size = std::atoi(operands[1].c_str());
        const std::string& out_path = operands[2];
        std::vector<uint32_t> cps;
        if (operands.size() >= 4) {
            const std::vector<uint8_t> raw = read_all(operands[3]);
            const std::string text(raw.begin(), raw.end());
            size_t pos = 0;
            while (pos < text.size()) {
                size_t end = text.find('\n', pos);
                if (end == std::string::npos) end = text.size();
                std::string token = text.substr(pos, end - pos);
                pos = end + 1;
                while (!token.empty() && (token.back() == '\r' || token.back() == ' ')) {
                    token.pop_back();
                }
                if (token.empty()) continue;
                cps.push_back(static_cast<uint32_t>(std::strtoul(token.c_str(), nullptr, 16)));
            }
        }
        if (!xrkit::engine::font::dump_glyphs(font_path, size, cps, out_path)) {
            std::cout << "GLYPH error reason=导出失败（字体打不开 / 字号非法 / 写不出文件）\n";
            return kExitFail;
        }
        std::cout << "GLYPH ok font=" << font_path << " size=" << size << " out=" << out_path
                  << "\n";
        return kExitOk;
    }

    // 字库渲染管线：生成一个字号的 DDS 与 ini，字符集文件每行一个十六进制码位，顺序即槽位顺序。
    if (action == "--font-render") {
        if (operands.size() < 6) {
            std::cerr << "FONTRENDER error reason=用法：--font-render <字体> <渲染字号> <x2:0|1> "
                         "<8888|A8> <字符集文件> <输出前缀>\n";
            return kExitUsage;
        }
        const std::string& font_path = operands[0];
        const int render_size = std::atoi(operands[1].c_str());
        const bool x2 = (operands[2] == "1");
        const std::string& fmt = operands[3];        const std::vector<uint8_t> raw = read_all(operands[4]);
        if (raw.empty()) {
            std::cout << "FONTRENDER error reason=字符集文件读不到或为空：" << operands[4] << "\n";
            return kExitFail;
        }
        std::vector<uint32_t> chars;
        {
            const std::string text(raw.begin(), raw.end());
            size_t pos = 0;
            while (pos < text.size()) {
                size_t end = text.find('\n', pos);
                if (end == std::string::npos) end = text.size();
                std::string token = text.substr(pos, end - pos);
                pos = end + 1;
                while (!token.empty() && (token.back() == '\r' || token.back() == ' ')) {
                    token.pop_back();
                }
                if (token.empty()) continue;
                chars.push_back(static_cast<uint32_t>(std::strtoul(token.c_str(), nullptr, 16)));
            }
        }
        if (x2) {
            // x2 档已实现（Pillow 的 LANCZOS 见 font/resample.cpp，门禁 [20] 孤立锁）。
        }
        xrkit::engine::font::FontProduct product;
        if (!xrkit::engine::font::render_font(font_path, chars, render_size, x2, fmt, product)) {
            std::cout << "FONTRENDER error reason=" << product.error << "\n";
            return kExitFail;
        }
        const std::string dds_path = operands[5] + ".dds";
        const std::string ini_path = operands[5] + ".ini";
        // C2：失败时只删除本次新建的产物，覆盖场景不删除已有文件。
        bool created_dds = false;
        bool created_ini = false;
        {
            std::error_code ec_d;
            created_dds = !std::filesystem::exists(path_from_utf8(dds_path), ec_d) || ec_d;
            std::error_code ec_i;
            created_ini = !std::filesystem::exists(path_from_utf8(ini_path), ec_i) || ec_i;
        }
        const std::string ini_bytes =
            xrkit::engine::font::to_windows_newlines(product.ini);
        {
            // P17-30：DDS 与 ini 两份产物都存在时必须同时拒绝，除非 --force。
        bool fontrender_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") fontrender_force = true;
        }
        if (!fontrender_force) {
            for (const std::string* probe : {&dds_path, &ini_path}) {
                if (std::filesystem::exists(path_from_utf8(*probe))) {
                    std::cerr << "FONTRENDER error reason=输出已存在：" << *probe
                              << "（拒绝静默截断；确认要覆盖请加 --force）\n";
                    return kExitUsage;
                }
            }
        }
        const CliWriteStatus fr_dds = write_cli_output(dds_path, product.dds);
            if (fr_dds == CliWriteStatus::OpenFailed) {
                std::cout << "FONTRENDER error reason=写不出 " << dds_path << "\n";
                return kExitFail;
            }
            if (fr_dds == CliWriteStatus::WriteFailed) {
                std::cout << "FONTRENDER error reason=写 DDS 失败（" << dds_path
                          << "，原子写未留下半成品）\n";
                return kExitFail;
            }
        }
        {
            // ini 使用 Windows 换行（CRLF）
            const CliWriteStatus fr_ini = write_cli_output(ini_path, ini_bytes);
            if (fr_ini != CliWriteStatus::Ok) {
                // 只删除本次新建的 dds，覆盖场景不动已有文件
                std::cout << "FONTRENDER error reason=写不出 " << ini_path << "\n";
                if (created_dds) {
                    std::error_code rm_ec;
                    const bool removed =
                        std::filesystem::remove(path_from_utf8(dds_path), rm_ec);
                    if (removed && !rm_ec) {
                        std::cout << "FONTRENDER note=dds 已删除（本次新建，全或无）\n";
                    } else {
                        std::cout << "FONTRENDER note=dds 删除失败（" << rm_ec.message()
                                  << "）—— 盘上仍有 " << dds_path << "\n";
                    }
                } else {
                    std::cout << "FONTRENDER note=dds 已写出（覆盖了原有文件）、ini 未写出 ："
                              << dds_path << "\n";
                }
                return kExitFail;
            }
        }
        std::cout << "FONTRENDER ok size=" << render_size << " x2=" << (x2 ? 1 : 0)
                  << " fmt=" << fmt << " chars=" << chars.size()
                  << " fitted=" << product.fitted_size
                  << " tex=" << product.tex_w << "x" << product.tex_h
                  << " max_y=" << product.max_y
                  << " clipped=" << product.clipped
                  << " substituted=" << product.substituted.size()
                  << " dds=" << product.dds.size() << " ini=" << ini_bytes.size() << "\n";
        return kExitOk;
    }

    // 字符集提取：递归扫描 XML 目录，输出每行一个十六进制码位。
    if (action == "--extract-chars") {
        if (operands.empty()) {
            std::cerr << "CHARSET error reason=用法：--extract-chars <xml目录> [输出文件] "
                         "[--no-full-cyrillic]\n";
            return kExitUsage;
        }
        bool full_cyrillic = true;
        std::vector<std::string> args;
        for (const std::string& op : operands) {
            if (op == "--no-full-cyrillic") {
                full_cyrillic = false;
            } else {
                args.push_back(op);
            }
        }
        // 守卫检查过滤后的 args，空列表时返回用法错误
        if (args.empty()) {
            std::cerr << "CHARSET error reason=用法：--extract-chars <xml目录> [输出文件] "
                         "[--no-full-cyrillic]\n";
            return kExitUsage;
        }
        const std::string& xml_dir = args[0];
        xrkit::engine::font::CharsetResult result;
        if (!xrkit::engine::font::extract_chars(xml_dir, full_cyrillic, result)) {
            std::cout << "CHARSET error reason="
                      << (result.error.empty() ? ("目录不存在：" + xml_dir) : result.error) << "\n";
            return kExitFail;
        }
        // 打不开的 XML 计入失败并返回非零
        if (result.files_unreadable > 0) {
            std::cout << "CHARSET error reason=有 " << result.files_unreadable
                      << " 个 XML 读不出来（被占用/权限不足/路径过长）：";
            for (size_t i = 0; i < result.guessed.size(); ++i) {
                if (i > 0) std::cout << " | ";
                std::cout << result.guessed[i];
            }
            std::cout << "\n";
            return kExitFail;
        }
        const std::string body = xrkit::engine::font::charset_to_lines(result.chars);
        if (args.size() >= 2) {
            // P17-34：输出已存在即拒绝，除非 --force；输出取自 args[1]
        bool extractchars_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") extractchars_force = true;
        }
        if (!extractchars_force && std::filesystem::exists(path_from_utf8(args[1]))) {
            std::cerr << "CHARSET error reason=输出已存在：" << args[1]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        // 本动作的路径来自 args[1]，与 operands 过滤规则不同
        const CliWriteStatus cs_st = write_cli_output(args[1], body);
            if (cs_st == CliWriteStatus::OpenFailed) {
                std::cout << "CHARSET error reason=写不出 " << args[1] << "\n";
                return kExitFail;
            }
            if (cs_st == CliWriteStatus::WriteFailed) {
                std::cout << "CHARSET error reason=写失败\n";
                return kExitFail;
            }
        } else {
            std::cout << body;
        }
        std::cout << "CHARSET ok dir=" << xml_dir << " chars=" << result.chars.size()
                  << " files=" << result.files_scanned
                  << " undecodable=" << result.files_undecodable
                  << " unreadable=" << result.files_unreadable
                  << " guessed=" << result.guessed.size()
                  << " full_cyrillic=" << (full_cyrillic ? 1 : 0) << "\n";
        return kExitOk;
    }

    // 批量转换：按源编码到目标编码处理目录树，支持递归、备份与排除。
    if (action == "--convert-batch") {
        if (operands.size() < 4) {
            std::cerr << "CONVERTBATCH error reason=用法：--convert-batch <源> <输出目录> "
                         "<源编码> <目标编码> [--ext .xml] [--no-recursive] [--backup] "
                         "[--exclude <模式>]\n";
            return kExitUsage;
        }
        xrkit::engine::text::BatchOptions opt;
        opt.source = operands[0];
        opt.output_dir = operands[1];
        opt.source_encoding = operands[2];
        opt.target_encoding = operands[3];
        for (size_t i = 4; i < operands.size(); ++i) {
            if (operands[i] == "--ext" && i + 1 < operands.size()) {
                opt.extensions.push_back(operands[++i]);
            } else if (operands[i] == "--no-recursive") {
                opt.recursive = false;
            } else if (operands[i] == "--backup") {
                opt.backup = true;
            } else if (operands[i] == "--no-backup") {
                opt.backup = false;
            } else if (operands[i] == "--exclude" && i + 1 < operands.size()) {
                opt.exclude_patterns = operands[++i];
            } else {
                std::cerr << "CONVERTBATCH error reason=未知参数 " << operands[i] << "\n";
                return kExitUsage;
            }
        }
        // 自动识别编码时给出非阻塞提示，无备份时追加备份建议；手动指定不提示。
        if (opt.source_encoding == "auto") {
            std::cout << "CONVERTBATCH warn=自动识别可能无法应对复杂情况而不建议使用。";
            if (!opt.backup) {
                std::cout << "如使用建议开启备份。";
            }
            std::cout << "\n";
        }
        const xrkit::engine::text::BatchOutcome outcome =
            xrkit::engine::text::convert_batch(opt, {});
        // P17-87：无法弹窗时原样输出问句与诊断并返回 3，不转换任何文件。
        if (outcome.needs_confirm) {
            std::cout << "CONVERTBATCH needs-confirm path=" << outcome.confirm_path << "\n";
            std::cout << "CONVERTBATCH question:\n" << outcome.confirm_question << "\n";
            std::cout << "CONVERTBATCH diagnostics " << outcome.confirm_diagnostics << "\n";
            std::cout << "CONVERTBATCH stopped processed=" << outcome.processed
                      << " success=" << outcome.success << " skipped=" << outcome.skipped
                      << " failed=" << outcome.failed << " exit=" << outcome.exit_code
                      << " reason=" << outcome.stop_reason << "\n";
            std::cout << "CONVERTBATCH hint=没有任何文件被转换；请显式指定源编码"
                         "（把 <源编码> 从 auto 改成具体编码）后重跑\n";
            return 3;
        }
        std::cout << "CONVERTBATCH ok single_file=" << (outcome.single_file ? 1 : 0)
                  << " depth=" << outcome.collect.depth << " dirs=" << outcome.collect.dirs
                  << " files_seen=" << outcome.collect.files_seen
                  << " selected=" << outcome.collect.selected
                  << " skipped_ext=" << outcome.collect.skipped_ext
                  << " skipped_excluded=" << outcome.collect.skipped_excluded
                  << " skipped_backup=" << outcome.collect.skipped_backup
                  << " candidates=" << outcome.candidates << " processed=" << outcome.processed
                  << " success=" << outcome.success << " skipped=" << outcome.skipped
                  << " failed=" << outcome.failed << " backed_up=" << outcome.backed_up
                  << " backup_existed=" << outcome.backup_existed
                  << " backup_failed=" << outcome.backup_failed
                  << " exit=" << outcome.exit_code << "\n";
        return outcome.exit_code == 0 ? kExitOk : 1;
    }

    // 标准语言包装配（XML 校对第三模式「提取文本」的落点）
    if (action == "--langpack-collect") {
        // 从已解包的松散树收敛语言包，不抽字面量、不解包、不修改源
        if (operands.size() < 2) {
            std::cerr << "LANGPACK-COLLECT error reason=用法：--langpack-collect <源松散树> <输出根> "
                         "[--lang rus] [--overwrite]\n";
            return kExitUsage;
        }
        xrkit::engine::text::LangPackCollectOptions opt;
        opt.source_root = operands[0];
        opt.out_root = operands[1];
        if (text_lang_given) opt.langs.push_back(text_lang);
        for (std::size_t i = 2; i < operands.size(); ++i) {
            const std::string& a = operands[i];
            if (a == "--lang" && i + 1 < operands.size()) {
                // 逗号或空格分隔；不重复
                std::string list = operands[++i];
                std::size_t start = 0;
                while (start <= list.size()) {
                    const std::size_t comma = list.find(',', start);
                    std::string one = list.substr(
                        start, comma == std::string::npos ? std::string::npos : comma - start);
                    while (!one.empty() && (one.back() == ' ' || one.back() == '\t')) one.pop_back();
                    std::size_t b = 0;
                    while (b < one.size() && (one[b] == ' ' || one[b] == '\t')) ++b;
                    one = one.substr(b);
                    if (!one.empty() &&
                        std::find(opt.langs.begin(), opt.langs.end(), one) == opt.langs.end()) {
                        opt.langs.push_back(one);
                    }
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
            } else if (a == "--overwrite") {
                opt.overwrite = true;
            } else {
                std::cerr << "LANGPACK-COLLECT error reason=未知参数 " << a << "\n";
                return kExitUsage;
            }
        }
        const xrkit::engine::text::LangPackCollectResult res =
            xrkit::engine::text::collect_language_pack(opt);
        for (const std::string& warn : res.warnings) {
            std::cout << "LANGPACK-COLLECT warn " << warn << "\n";
        }
        if (!res.ok) {
            std::cout << "LANGPACK-COLLECT error reason=" << res.error << "\n";
            return kExitFail;
        }
        std::string langs;
        for (const std::string& one : res.langs) {
            if (!langs.empty()) langs += ",";
            langs += one;
        }
        std::cout << "LANGPACK-COLLECT ok out=" << res.out_root << " files=" << res.copied
                  << " skipped=" << res.skipped_existing << " langs=" << langs << "\n";
        if (res.langs.size() <= 1) {
            std::cout << "LANGPACK-COLLECT note 源里只扫到 " << res.langs.size()
                      << " 种语言（要多种语言，请把**游戏根/包含它的树**当源）\n";
        }
        return kExitOk;
    }

    if (action == "--langpack-build") {
        if (operands.size() < 3) {
            std::cerr << "LANGPACK-BUILD error reason=用法：--langpack-build <文本目录> "
                         "<提取产物|-> <输出根> [--lang L] [--overwrite]\n";
            return kExitUsage;
        }
        bool from_game = false;
        xrkit::engine::text::LangPackBuildOptions opt;
        opt.texts_dir = operands[0];
        opt.rewritten = operands[1] == "-" ? std::string() : operands[1];
        opt.out_root = operands[2];
        for (size_t i = 3; i < operands.size(); ++i) {
            if (operands[i] == "--lang" && i + 1 < operands.size()) {
                opt.lang = operands[++i];
            } else if (operands[i] == "--pack-layout") {
                opt.pack_layout = true;
            } else if (operands[i] == "--overwrite") {
                opt.overwrite = true;
            } else if (operands[i] == "--no-texts") {
                opt.include_texts = false;
            } else if (operands[i] == "--no-rewritten") {
                opt.include_rewritten = false;
            } else if (operands[i] == "--extract") {
                from_game = true;
            } else {
                std::cerr << "LANGPACK-BUILD error reason=未知参数 " << operands[i] << "\n";
                return kExitUsage;
            }
        }
        if (from_game) {
            // 「提取文本」的完整链：先按标准提取抽 scripts/gameplay，再按标准语言包摆盘。
            xrkit::engine::text::LangPackFromGameOptions gopt;
            gopt.source_dir = operands[0];
            gopt.out_root = operands[2];
            // 语言优先取 --lang，其次从目录名或唯一 text/<lang> 推断，歧义时报错
            std::string lang = opt.lang;
            if (lang.empty() && text_lang_given) lang = text_lang;
            if (lang.empty()) {
                namespace fs = std::filesystem;
                const fs::path src = xrkit::core::path_from_utf8(operands[0]);
                const std::string parent = src.parent_path().filename().string();
                if (parent == "text") lang = src.filename().string();
            }
            if (lang.empty()) {
                namespace fs = std::filesystem;
                std::vector<std::string> found;
                for (const char* sub : {"configs/text", "config/text",
                                        "gamedata/configs/text", "gamedata/config/text"}) {
                    std::error_code ec;
                    const fs::path dir = xrkit::core::path_from_utf8(operands[0]) / sub;
                    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                        if (it->is_directory(ec)) found.push_back(it->path().filename().string());
                    }
                    if (!found.empty()) break;
                }
                std::sort(found.begin(), found.end());
                found.erase(std::unique(found.begin(), found.end()), found.end());
                if (found.size() == 1) {
                    lang = found.front();
                } else if (found.size() > 1) {
                    std::cout << "LANGPACK-BUILD error reason=源里有多语言（";
                    for (std::size_t i = 0; i < found.size(); ++i) {
                        std::cout << (i ? "," : "") << found[i];
                    }
                    std::cout << "），请用 --lang 指定\n";
                    return kExitFail;
                }
            }
            if (lang.empty()) {
                std::cout << "LANGPACK-BUILD error reason=无法确定语言（没有唯一的 "
                             "text/<lang> 目录）：请用 --lang 指定\n";
                return kExitFail;
            }
            gopt.lang = lang;
            gopt.include_texts = opt.include_texts;
            gopt.include_rewritten = opt.include_rewritten;
            gopt.overwrite = opt.overwrite;
            gopt.pack_layout = opt.pack_layout;
            const xrkit::engine::text::LangPackFromGameResult g =
                xrkit::engine::text::build_language_pack_from_game(gopt);
            if (!g.ok) {
                std::cout << "LANGPACK-BUILD error reason=" << g.error << "\n";
                return kExitFail;
            }
            for (const std::string& warn : g.warnings) {
                std::cout << "LANGPACK-BUILD warn " << warn << "\n";
            }
            std::cout << "LANGPACK-BUILD ok out=" << g.pack.out_dir << " lang=" << g.pack.lang
                      << " xml=" << g.pack.xml_written << " rewritten=" << g.pack.rewritten_copied
                      << " empty_tables=" << g.pack.empty_tables
                      << " skipped_existing=" << g.pack.skipped_existing
                      << " extracted_files=" << g.extracted_files
                      << " extracted_strings=" << g.extracted_strings << "\n";
            return kExitOk;
        }
        const xrkit::engine::text::LangPackBuildResult r =
            xrkit::engine::text::build_language_pack(opt);
        if (!r.ok) {
            std::cout << "LANGPACK-BUILD error reason=" << r.error << "\n";
            return kExitFail;
        }
        for (const std::string& warn : r.warnings) {
            std::cout << "LANGPACK-BUILD warn " << warn << "\n";
        }
        std::cout << "LANGPACK-BUILD ok out=" << r.out_dir << " lang=" << r.lang
                  << " xml=" << r.xml_written << " rewritten=" << r.rewritten_copied
                  << " empty_tables=" << r.empty_tables
                  << " skipped_existing=" << r.skipped_existing << "\n";
        return kExitOk;
    }

    // 视频降级探测：解析录制好的 `ffmpeg -i` stderr（L1/L2 判据用；不依赖本机 ffprobe）
    if (action == "--video-probe-text") {
        if (operands.empty()) {
            std::cerr << "VIDEOPROBETEXT error reason=用法：--video-probe-text <stderr文件> [size_bytes]\n";
            return kExitUsage;
        }
        std::string text;
        {
            std::ifstream in(operands[0], std::ios::binary);
            if (!in) {
                std::cerr << "VIDEOPROBETEXT error reason=读不到 " << operands[0] << "\n";
                return kExitFail;
            }
            std::stringstream buffer;
            buffer << in.rdbuf();
            text = buffer.str();
        }
        long long size_bytes = -1;
        if (operands.size() > 1) size_bytes = std::atoll(operands[1].c_str());
        const xrkit::engine::video::ProbeTextResult result =
            xrkit::engine::video::parse_ffmpeg_i_stderr(text, size_bytes);
        std::cout << "PROBETEXT parsed=" << (result.info.parsed ? 1 : 0)
                  << " has_video=" << (result.info.has_video ? 1 : 0)
                  << " codec=" << result.info.video.codec
                  << " w=" << result.info.video.width << " h=" << result.info.video.height
                  << " fps=" << result.info.video.fps
                  << " vbr=" << result.info.video.bitrate
                  << " has_vbr=" << (result.has_video_bitrate ? 1 : 0)
                  << " has_audio=" << (result.info.has_audio ? 1 : 0)
                  << " acodec=" << result.info.audio.codec
                  << " sr=" << result.info.audio.sample_rate
                  << " ch=" << result.info.audio.channels
                  << " abr=" << result.info.audio.bitrate
                  << " has_abr=" << (result.has_audio_bitrate ? 1 : 0)
                  << " dur=" << result.info.duration
                  << " size_mb=" << result.info.size_mb
                  << " error=" << result.error << "\n";
        return result.info.parsed ? kExitOk : kExitFail;
    }

    // 视频 ffmpeg 版本探测（P-739 的行为判据；复核要求"判据打在产物上"）
    if (action == "--video-ffmpeg-probe") {
        const std::string app_dir = operands.empty() ? "." : operands[0];
        xrkit::engine::video::FfmpegConfig config;
        config.path = xrkit::core::load_user_value("ffmpeg", "path");
        config.probe = xrkit::core::load_user_value("ffmpeg", "probe");
        const xrkit::engine::video::FfmpegPaths paths =
            xrkit::engine::video::find_ffmpeg(app_dir, config);
        const int major = xrkit::engine::video::major_version(paths.version);
        const bool rejected = xrkit::engine::video::version_rejected(paths.version);
        std::cout << "FFMPEGV found=" << (paths.found ? 1 : 0)
                  << " path=" << paths.ffmpeg
                  << " version_major=" << major
                  << " rejected=" << (rejected ? 1 : 0) << "\n";
        return paths.found && major > 0 ? kExitOk : kExitFail;
    }

    // 依赖路由：打印 [runtime] 解析结果，供自检与排障
    if (action == "--runtime-paths") {
        const std::string app_dir = operands.empty() ? "." : operands[0];
        const std::string root = xrkit::core::runtime_root(app_dir);
        std::cout << "RUNTIME root=" << (root.empty() ? "(none)" : root) << "\n";
        struct Item {
            const char* name;
            const char* key;
            const char* under_root;
            const char* under_app;
            bool required;   // P-798：ffprobe 可选，缺失时降级到 ffmpeg -i
        };
        const Item items[] = {
            {"ffmpeg", "ffmpeg", "bin/ffmpeg.exe", "bin/ffmpeg.exe", true},
            {"ffprobe", "ffprobe", "bin/ffprobe.exe", "bin/ffprobe.exe", false},
            {"python", "python", "python/python.exe", "python/python.exe", true},
            {"ixr_run", "ixr_run", "tools/ixr_run.py", "tools/ixr_run.py", true},
            {"fontlib", "fontlib", "tools/fontlib", "tools/fontlib", true},
        };
        int missing_required = 0;
        int missing_optional = 0;
        for (const Item& item : items) {
            const xrkit::core::RuntimeDep dep = xrkit::core::resolve_runtime_dep(
                app_dir, item.key, item.under_root, item.under_app);
            std::cout << "RUNTIME " << item.name << "="
                      << (dep.path.empty() ? "(missing)" : dep.path)
                      << " source=" << xrkit::core::runtime_source_name(dep.source)
                      << (item.required ? " required=1" : " required=0") << "\n";
            if (dep.path.empty()) {
                if (item.required) ++missing_required; else ++missing_optional;
            }
        }
        std::cout << "RUNTIME ok missing=" << missing_required
                  << " optional_missing=" << missing_optional << "\n";
        return missing_required == 0 ? kExitOk : kExitFail;
    }

    // ori 树：复制源树、在容器内提取并生成 ori/<容器>/ 结构
    if (action == "--ori-tree") {
        if (operands.size() < 2) {
            std::cerr << "ORI error reason=用法：--ori-tree <源目录> <ori 目录> [--lang L] [--clean]\n";
            return kExitUsage;
        }
        xrkit::engine::text::OriOptions opt;
        opt.source_dir = operands[0];
        opt.out_dir = operands[1];
        opt.lang = text_lang_given ? text_lang : std::string();
        bool clean = false;
        for (size_t i = 2; i < operands.size(); ++i) {
            const std::string& a = operands[i];
            if (a == "--lang" && i + 1 < operands.size()) {
                opt.lang = operands[++i];
            } else if (a == "--clean") {
                clean = true;
            } else if (a == "--texts-only") {
                // 只提取文本，不复制整树
                opt.texts_only = true;
            } else {
                std::cerr << "ORI error reason=未知参数 " << a << "\n";
                return kExitUsage;
            }
        }
        opt.clean = clean;
        const xrkit::engine::text::OriResult result =
            xrkit::engine::text::build_ori_tree(opt);
        for (const std::string& warning : result.warnings) {
            std::cout << "ORI warn " << warning << "\n";
        }
        if (!result.ok) {
            std::cout << "ORI error reason=" << result.error << "\n";
            return kExitFail;
        }
        for (const auto& container : result.containers) {
            std::cout << "ORI container rel=" << (container.rel.empty() ? "." : container.rel)
                      << " lang=" << container.lang
                      << " lang_source=" << container.lang_source
                      << " kind=" << container.kind
                      << " extracted=" << container.extracted
                      << " rewritten=" << container.rewritten
                      << " texts=" << container.texts << "\n";
        }
        // 输出本次生成使用的 Profile，下游只消费这一行，不自行推断语言或源根。
        std::cout << "ORI profile="
                  << xrkit::engine::text::ori_profile_json(result) << "\n";
        std::cout << "ORI ok out=" << result.out_dir << " lang=" << result.lang
                  << " containers=" << result.containers.size()
                  << " files=" << result.files_copied
                  << " extracted=" << result.extracted
                  << " rewritten=" << result.rewritten
                  << " texts=" << result.texts << "\n";
        return kExitOk;
    }

    // IX-Ray 矢量包（外部 fonttools 助手；产品入口与页面共用一份）
    if (action == "--font-sample") {
        if (operands.size() < 4) {
            std::cerr << "SAMPLE error reason=用法：--font-sample <字体> <文本> <字号> <out.ppm> [wght]\n";
            return kExitUsage;
        }
        const int px = std::atoi(operands[2].c_str());
        const int weight = operands.size() >= 5 ? std::atoi(operands[4].c_str()) : 0;
        const xrkit::engine::font::TextSample s = xrkit::engine::font::render_text_sample(
            operands[0], operands[1], px, operands[3], weight);
        if (!s.ok) {
            std::cout << "SAMPLE error reason=" << s.error << "\n";
            return kExitFail;
        }
        std::cout << "SAMPLE ok width=" << s.width << " height=" << s.height
                  << " missing=" << s.missing << " out=" << operands[3] << "\n";
        if (s.missing > 0) {
            // P2-6：缺字时列出具体码位并给出可行动建议
            std::cout << "SAMPLE missing_chars=";
            const std::size_t show = std::min<std::size_t>(s.missing_chars.size(), 32);
            for (std::size_t i = 0; i < show; ++i) {
                if (i) std::cout << ",";
                std::cout << "U+" << std::hex << std::uppercase << s.missing_chars[i]
                          << std::dec;
            }
            if (s.missing_chars.size() > show) std::cout << "…(+" << (s.missing_chars.size() - show) << ")";
            std::cout << "\n";
            std::cout << "SAMPLE advice=所选字体缺 " << s.missing
                      << " 个字形，界面会显示方块/空白；换一款覆盖这些字符的字体，"
                         "或用字库合并（A 路线）补字形，或缩小字符集\n";
        }
        return kExitOk;
    }

    // 语言包识别（只读）：IX-Ray 生成器「指定」模式的底座。
    // 输出是机器行（LANGPACK ...）；认不出四档 ⇒ 退出码 3（"什么都没做"，不是 1=失败）。
    if (action == "--langpack-scan") {
        if (operands.size() < 1) {
            std::cerr << "LANGPACK error reason=用法：--langpack-scan <语言包目录>\n";
            return kExitUsage;
        }
        const xrkit::engine::font::LangPackModel m =
            xrkit::engine::font::scan_lang_pack(operands[0]);
        std::cout << "LANGPACK profile=" << xrkit::engine::font::profile_name(m.profile)
                  << " lang=" << m.lang << " lang_from_ltx=" << (m.lang_from_ltx ? 1 : 0)
                  << " config_dir=" << (m.config_dir.empty() ? "-" : m.config_dir)
                  << " font_config=" << (m.font_config.empty() ? "-" : m.font_config)
                  << " slots=" << m.font_slots.size() << " ttf=" << m.ttf_count
                  << " dds=" << m.dds_count
                  << " text_dir=" << (m.text_dir.empty() ? "-" : m.text_dir) << "\n";
        for (const auto& slot : m.font_slots) {
            std::cout << "LANGPACK slot section=" << slot.section
                      << " base=" << (slot.base.empty() ? "-" : slot.base)
                      << " name=" << (slot.has_name ? slot.name : "-")
                      << " size=" << slot.size
                      << " opentype=" << (slot.opentype.empty() ? "-" : slot.opentype)
                      << " shader=" << (slot.shader.empty() ? "-" : slot.shader) << "\n";
        }
        for (const std::string& line : m.evidence) {
            std::cout << "LANGPACK evidence " << line << "\n";
        }
        if (m.profile == xrkit::engine::font::PackProfile::Unknown) {
            std::cout << "LANGPACK unrecognized\n";
            return kExitSkip;   // 2：认不出四档（"没出错、但不是正常路径"，与 --sniff 低置信同口径）
        }
        std::cout << "LANGPACK ok profile=" << xrkit::engine::font::profile_name(m.profile) << "\n";
        return kExitOk;
    }


    if (action == "--font-size-patch") {
        if (operands.size() != 3) {
            std::cerr << "FONTSIZEPATCH error reason=用法：--font-size-patch <参照包> <offset> <输出目录>\n";
            return kExitUsage;
        }
        xrkit::engine::font::FontSizePatchRequest req;
        req.ref = operands[0];
        req.offset = std::atoi(operands[1].c_str());
        req.out = operands[2];
        const xrkit::engine::font::FontSizePatchResult res =
            xrkit::engine::font::build_font_size_patch(req);
        if (!res.ok) {
            std::cout << "FONTSIZEPATCH error reason=" << res.error << "\n";
            return kExitFail;
        }
        std::cout << "FONTSIZEPATCH ok out=" << res.out_file
                  << " sizes=" << res.sizes_changed << " offset=" << req.offset << "\n";
        return kExitOk;
    }

    if (action == "--font-pack") {
        // 只调用统一引擎入口 build_font_pack，不直接调用 build_package 或 ixr_build
        std::map<std::string, std::string> kv;
        bool require_full_cyrillic = false;
        bool missing_warn = false;
        std::string on_missing = "fail";
        std::vector<int> only_sizes;
        std::vector<int> patch_offsets;
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const std::string& a = operands[i];
            if (a == "--require-full-cyrillic") {
                require_full_cyrillic = true;
            } else if (a == "--force") {
                kv["force"] = "1";
            } else if (a == "--jsgme") {
                // 无值开关：成品按 JSGME 结构摆盘（提取不做这件事）
                kv["jsgme"] = "1";
            } else if (a == "--on-missing" && i + 1 < operands.size()) {
                on_missing = operands[++i];
            } else if (a.rfind("--", 0) == 0 && i + 1 < operands.size()) {
                kv[a.substr(2)] = operands[++i];
            } else {
                std::cerr << "FONTPACK error reason=用法：--font-pack --ref <参照包|builtin> "
                             "--text-root <译文根> --font <TTF> --out <目录> "
                             "[--game SoC|ClS|CoP] [--langs rus] [--suffix s] [--offset n] "
                             "[--only-size 11,14] [--on-missing fail|warn] [--require-full-cyrillic] "
                             "[--patch-offsets 3,-1]\n";
                return kExitUsage;
            }
        }
        if (on_missing != "fail" && on_missing != "warn") {
            std::cerr << "FONTPACK error reason=用法：--on-missing 只接受 fail|warn\n";
            return kExitUsage;
        }
        missing_warn = (on_missing == "warn");
        xrkit::engine::font::FontPackRequest req;
        req.ref = kv.count("ref") ? kv["ref"] : std::string();
        req.text_root = kv.count("text-root") ? kv["text-root"] : std::string();
        req.font = kv.count("font") ? kv["font"] : std::string();
        req.out = kv.count("out") ? kv["out"] : std::string();
        // 游戏版本由扫描判定，--game 仅在无参照或无法判定时需要
        req.game = kv.count("game") ? kv["game"] : std::string();
        // --langs 为统一参数名，--lang 保留为同义别名
        req.langs = kv.count("langs") ? kv["langs"] : (kv.count("lang") ? kv["lang"] : "");
        if (req.langs.empty()) {
            std::cout << "FONT-PACK error reason=缺 --langs/--lang：无证据不猜语言"
                         "（页面会从扫描结果给下拉；CLI 请显式指定）\n";
            return kExitUsage;
        }
        req.lang = req.langs;
        if (!req.langs.empty() && req.langs.find(',') == std::string::npos) {
            req.lang = req.langs;
        }
        req.missing_warn = missing_warn;
        req.require_full_cyrillic = require_full_cyrillic;
        req.suffix = kv.count("suffix") ? kv["suffix"] : std::string();
        req.offset = kv.count("offset") ? std::atoi(kv["offset"].c_str()) : 0;
        if (kv.count("only-size")) {
            std::string s = kv["only-size"];
            std::size_t start_pos = 0;
            while (start_pos <= s.size()) {
                const std::size_t comma = s.find(',', start_pos);
                const std::string item =
                    s.substr(start_pos, comma == std::string::npos ? std::string::npos
                                                                   : comma - start_pos);
                if (!item.empty()) only_sizes.push_back(std::atoi(item.c_str()));
                if (comma == std::string::npos) break;
                start_pos = comma + 1;
            }
        }
        req.only_sizes = only_sizes;
        if (kv.count("patch-offsets")) {
            std::string s = kv["patch-offsets"];
            std::size_t start_pos = 0;
            while (start_pos <= s.size()) {
                const std::size_t comma = s.find(',', start_pos);
                const std::string item =
                    s.substr(start_pos, comma == std::string::npos ? std::string::npos
                                                                   : comma - start_pos);
                if (!item.empty()) patch_offsets.push_back(std::atoi(item.c_str()));
                if (comma == std::string::npos) break;
                start_pos = comma + 1;
            }
        }
        req.merge_glyphs = kv.count("merge-glyphs") ? kv["merge-glyphs"] : std::string();
        // writer 与段表来源解耦，默认按证据选择，可用 --writer 强制；取值校验交给引擎。
        req.writer = kv.count("writer") ? kv["writer"] : std::string();
        req.font_weight = kv.count("font-weight") ? std::atoi(kv["font-weight"].c_str()) : 700;
        req.force = kv.count("force") != 0;
        // 成品包可摆成 JSGME 结构
        const bool jsgme = kv.count("jsgme") != 0 || kv.count("jsgme-name") != 0;
        // 不默认分类名，结构固定为 MODS/<名>/，因为 JSGME 只扫描下一层
        const std::string jsgme_category = kv.count("jsgme-category") ? kv["jsgme-category"]
                                                                     : std::string();
        const std::string jsgme_name = kv.count("jsgme-name")
                                           ? kv["jsgme-name"]
                                           : (req.langs.empty() ? req.lang : req.langs);
        // 默认字体：NotoSansSC 优先，微软雅黑兜底（与 GUI `default_font_path` 同口径）。
        if (req.font.empty()) req.font = default_font_path();
        if (req.ref.empty() || req.font.empty() || req.out.empty()) {
            std::cerr << "FONTPACK error reason=用法：--font-pack 需要 --ref / --out"
                         "（--font 可省略，自动找 NotoSansSC/微软雅黑；builtin 还需要 --text-root）\n";
            return kExitUsage;
        }
        req.use_ref = (req.ref != "builtin");
        // --merge-glyphs 仅对矢量路径有效，位图路径明确报错
        if (!req.use_ref && !req.merge_glyphs.empty()) {
            std::cerr << "FONTPACK error reason=用法：--merge-glyphs 只对矢量路径有效"
                         "（需要 --ref <参照包>）；位图路径不消费额外源字体\n";
            return kExitUsage;
        }
        if (!req.use_ref && req.text_root.empty()) {
            std::cerr << "FONTPACK error reason=用法：--ref builtin 需要 --text-root <译文根>\n";
            return kExitUsage;
        }
        // 字号补丁只含字体纹理与 INI，base 固定标准档，每个偏移生成一个补丁目录
        if (!patch_offsets.empty()) {
            if (req.offset != 0) {
                std::cerr << "FONTPACK error reason=--patch-offsets 模式下 base 固定标准档；"
                             "字号加值请写进 --patch-offsets（例如 --patch-offsets 7）\n";
                return kExitUsage;
            }
            if (!req.only_sizes.empty()) {
                std::cerr << "FONTPACK error reason=字号补丁必须覆盖全部 10 个槽位，不能与 --only-size 同用\n";
                return kExitUsage;
            }
            xrkit::engine::font::FontDistributionRequest dist;
            dist.base = req;
            dist.base.offset = 0;
            dist.base.patch_only = false;
            dist.patch_offsets = patch_offsets;
            const xrkit::engine::font::FontDistributionOutcome outcome =
                xrkit::engine::font::build_font_distribution(dist);
            const xrkit::engine::font::FontPackOutcome& base_res = outcome.base;
            std::cout << "CHARSET count=" << base_res.charset_count << "\n";
            for (const std::string& warn : base_res.warnings_extra) {
            std::cout << "FONTPACK warn " << warn << "\n";
        }
        std::cout << "SEGMENTS source=" << (base_res.segments_from_ref ? "ref" : "builtin")
                      << " n=" << base_res.segments << "\n";
            if (base_res.ok) {
                for (const std::string& warn : base_res.bitmap.warnings) {
                    std::cout << "FONTPACK warn " << warn << "\n";
                }
                if (base_res.vector_path) {
                    std::cout << "FONTPACK ok writer=vector out=" << req.out << "\n";
                } else {
                    std::cout << "FONTPACK ok writer=bitmap out=" << base_res.bitmap.out_gamedata
                              << " lang=" << base_res.bitmap.lang
                              << " fonts=" << base_res.bitmap.fonts_written
                              << " xml=" << base_res.bitmap.xml_written
                              << " scripts=" << base_res.bitmap.scripts_copied
                              << " gameplay=" << base_res.bitmap.gameplay_copied
                              << " warnings=" << base_res.bitmap.warnings.size()
                              << " stale_removed=" << base_res.bitmap.stale_removed.size() << "\n";
                }
            }
            for (const xrkit::engine::font::FontDistributionPatch& patch : outcome.patches) {
                if (!patch.ok) {
                    std::cout << "FONTPACK patch error offset=" << patch.offset
                              << " reason=" << patch.error << "\n";
                    continue;
                }
                std::cout << "FONTPACK patch offset=" << patch.offset
                          << " kind=" << (patch.vector_path ? "vector" : "bitmap")
                          << " out=" << patch.out;
                if (patch.vector_path) {
                    std::cout << " sizes=" << patch.sizes_changed;
                } else {
                    std::cout << " fonts=" << patch.fonts;
                }
                std::cout << "\n";
            }
            if (!outcome.ok) {
                std::cout << "FONTPACK error reason=" << outcome.error << "\n";
                return kExitFail;
            }
            if (jsgme) {
                const int jsgme_rc = wrap_jsgme_layout(req.out, jsgme_category, jsgme_name);
                if (jsgme_rc != kExitOk) return jsgme_rc;
            }
            return kExitOk;
        }
        const xrkit::engine::font::FontPackOutcome res =
            xrkit::engine::font::build_font_pack(req);
        for (const std::string& warn : res.warnings_extra) {
            std::cout << "FONTPACK warn " << warn << "\n";
        }
        std::cout << "CHARSET count=" << res.charset_count << "\n";
        std::cout << "SEGMENTS source=" << (res.segments_from_ref ? "ref" : "builtin")
                  << " n=" << res.segments << "\n";
        if (!res.ok) {
            std::cout << "FONTPACK error reason=" << res.error << "\n";
            // 转发内层最后一条 IXRGEN error reason，避免失败原因被吞
            {
                const std::string tail = res.vector_result.stdout_tail + "\n" +
                                         res.vector_result.stderr_tail;
                const std::size_t at = tail.rfind("IXRGEN error reason=");
                if (at != std::string::npos) {
                    std::size_t end = tail.find('\n', at);
                    std::cout << "FONTPACK error inner="
                              << tail.substr(at, end == std::string::npos ? std::string::npos
                                                                          : end - at)
                              << "\n";
                }
            }
            return kExitFail;
        }
        if (res.vector_path) {
            if (jsgme) {
                const int jsgme_rc = wrap_jsgme_layout(req.out, jsgme_category, jsgme_name);
                if (jsgme_rc != kExitOk) return jsgme_rc;
            }
            std::cout << "FONTPACK ok writer=vector out=" << req.out << "\n";
            // 缺字必须强烈提示，并列出三条处置建议
            if (res.missing > 0) {
                std::cout << "\n";
                std::cout << "FONTPACK !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n";
                std::cout << "FONTPACK !!! 缺字 " << res.missing << " 个";
                if (!res.missing_cps.empty()) {
                    std::cout << "：";
                    for (std::size_t i = 0; i < res.missing_cps.size() && i < 20; ++i) {
                        if (i != 0) std::cout << ",";
                        std::cout << res.missing_cps[i];
                    }
                    if (res.missing > 20) std::cout << " …";
                }
                std::cout << "\n";
                std::cout << "FONTPACK !!! 影响：这几个字在游戏里会显示成空白/方块"
                             "（含动态俄文、歌名、车辆型号等硬编码 UI）\n";
                std::cout << "FONTPACK !!! 怎么办（任选其一）：\n";
                std::cout << "FONTPACK !!!   1) 换字体：--font <含这些字的 TTF>\n";
                std::cout << "FONTPACK !!!   2) 合并字形：--merge-glyphs <源 TTF>（只增不改）\n";
                std::cout << "FONTPACK !!!   3) 缩字符集：改 --text-root 里的文本，别用这些字\n";
                std::cout << "FONTPACK !!! 本次包**已生成**（缺字不阻断）；"
                             "要强制完整西里尔加 --require-full-cyrillic（缺则不出包）\n";
                std::cout << "FONTPACK !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n\n";
            }
            if (!res.vector_result.stdout_tail.empty()) {
                std::cout << res.vector_result.stdout_tail;
                if (res.vector_result.stdout_tail.back() != '\n') std::cout << "\n";
            }
            return kExitOk;
        }
        for (const std::string& warn : res.bitmap.warnings) {
            std::cout << "FONTPACK warn " << warn << "\n";
        }
        if (jsgme) {
            const int jsgme_rc = wrap_jsgme_layout(req.out, jsgme_category, jsgme_name);
            if (jsgme_rc != kExitOk) return jsgme_rc;
        }
        std::cout << "FONTPACK ok writer=bitmap out=" << (jsgme ? req.out : res.bitmap.out_gamedata)
                  << " lang=" << res.bitmap.lang << " fonts=" << res.bitmap.fonts_written
                  << " xml=" << res.bitmap.xml_written
                  << " scripts=" << res.bitmap.scripts_copied
                  << " gameplay=" << res.bitmap.gameplay_copied
                  << " warnings=" << res.bitmap.warnings.size()
                  << " ws_fixed=" << res.bitmap.ws_fixed
                  << " stale_removed=" << res.bitmap.stale_removed.size()
                  << " game=" << (res.game.empty() ? "?" : res.game) << "\n";
        if (res.bitmap.lang != req.lang) {
            std::cout << "FONTPACK note 语言采用产物内 profile：lang=" << res.bitmap.lang << "\n";
        }
        return kExitOk;
    }

    if (action == "--themecheck") {
        int checks = 0;
        int failed = 0;
        auto check = [&](bool good, const std::string& what) {
            ++checks;
            if (!good) {
                ++failed;
                std::cout << "  THEMECHECK fail " << what << "\n";
            }
        };
        auto is_hex_color = [](const char* s) {
            if (s == nullptr || std::strlen(s) != 7 || s[0] != '#') return false;
            for (int i = 1; i < 7; ++i) {
                const char c = s[i];
                const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                 (c >= 'A' && c <= 'F');
                if (!hex) return false;
            }
            return true;
        };
        const int roles = xrkit::core::theme_role_count();
        check(roles > 0, "颜色角色数 > 0");
        for (int i = 0; i < roles; ++i) {
            const char* role = xrkit::core::theme_role(i);
            check(role != nullptr && *role != '\0', "角色名非空");
            check(is_hex_color(xrkit::core::theme_color(xrkit::core::ThemeMode::Dark, role)),
                  std::string("暗色 ") + (role ? role : "?") + " 是 #RRGGBB");
            check(is_hex_color(xrkit::core::theme_color(xrkit::core::ThemeMode::Light, role)),
                  std::string("亮色 ") + (role ? role : "?") + " 是 #RRGGBB");
        }
        // 配色断言：正文对比度、强调色与背景亮度差、导航项与窗口底可区分。
        {
            struct Rgb {
                int r = 0, g = 0, b = 0;
            };
            auto rgb_of = [&](xrkit::core::ThemeMode m, const char* role) {
                Rgb out;
                const char* hex = xrkit::core::theme_color(m, role);
                if (hex == nullptr || std::strlen(hex) != 7) return out;
                auto hv = [](char c) {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return 0;
                };
                out.r = hv(hex[1]) * 16 + hv(hex[2]);
                out.g = hv(hex[3]) * 16 + hv(hex[4]);
                out.b = hv(hex[5]) * 16 + hv(hex[6]);
                return out;
            };
            auto rel_lum = [](const Rgb& c) {  // WCAG 相对亮度
                auto ch = [](int v) {
                    const double s = static_cast<double>(v) / 255.0;
                    return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
                };
                return 0.2126 * ch(c.r) + 0.7152 * ch(c.g) + 0.0722 * ch(c.b);
            };
            auto contrast = [&](const Rgb& a, const Rgb& b) {
                const double la = rel_lum(a);
                const double lb = rel_lum(b);
                const double hi = la > lb ? la : lb;
                const double lo = la > lb ? lb : la;
                return (hi + 0.05) / (lo + 0.05);
            };
            auto same = [](const Rgb& a, const Rgb& b) {
                return a.r == b.r && a.g == b.g && a.b == b.b;
            };
            auto brief = [](double v) { return std::to_string(v).substr(0, 4); };
            const struct {
                xrkit::core::ThemeMode mode;
                const char* label;
            } modes[] = {{xrkit::core::ThemeMode::Dark, "dark"},
                         {xrkit::core::ThemeMode::Light, "light"}};
            for (const auto& m : modes) {
                const Rgb card = rgb_of(m.mode, "surface2");
                const double c_text = contrast(rgb_of(m.mode, "text"), card);
                const double c_dim = contrast(rgb_of(m.mode, "text_dim"), card);
                check(c_text >= 4.5, std::string(m.label) + " 正文/卡片对比度>=4.5 实测" + brief(c_text));
                check(c_dim >= 3.0, std::string(m.label) + " 次要文字/卡片对比度>=3.0 实测" + brief(c_dim));
                const Rgb accent = rgb_of(m.mode, "accent");
                const Rgb bg = rgb_of(m.mode, "bg");
                const double delta = std::abs(rel_lum(accent) - rel_lum(bg));
                check(delta >= 0.25,
                      std::string(m.label) + " 强调色与背景亮度差>=25% 实测" + brief(delta));
                check(!same(rgb_of(m.mode, "selected"), bg),
                      std::string(m.label) + " 当前导航项与窗口底不同色");
            }
        }

        const int fonts = xrkit::core::theme_font_count();
        check(fonts > 0, "字体角色数 > 0");
        for (int i = 0; i < fonts; ++i) {
            const xrkit::core::ThemeFontSpec& f = xrkit::core::theme_font(i);
            check(f.role != nullptr && *f.role != '\0', "字体角色名非空");
            check(f.family != nullptr && *f.family != '\0', "字体族非空");
            check(f.size > 0, "字体字号 > 0");
        }
        // HiDPI：96 DPI 基准值 × 缩放
        xrkit::core::set_ui_scale(1.0);
        check(xrkit::core::px(24) == 24, "px(24) @1.0 = 24");
        xrkit::core::set_ui_scale(1.5);
        check(xrkit::core::px(24) == 36, "px(24) @1.5 = 36");
        xrkit::core::set_ui_scale(2.0);
        check(xrkit::core::px(24) == 48, "px(24) @2.0 = 48");
        xrkit::core::set_ui_scale(1.0);
        // 模式切换（外壳那边要"原地更新"，这里只验数据层的取色跟着模式走）
        xrkit::core::ThemeMode mode = xrkit::core::ThemeMode::Dark;
        check(xrkit::core::theme_mode_from_name("LIGHT", mode) &&
                  mode == xrkit::core::ThemeMode::Light,
              "模式名大小写不敏感");
        xrkit::core::set_theme_mode(xrkit::core::ThemeMode::Light);
        check(std::strcmp(xrkit::core::theme_color_current("bg"),
                          xrkit::core::theme_color(xrkit::core::ThemeMode::Light, "bg")) == 0,
              "切到亮色后取色跟着变");
        xrkit::core::set_theme_mode(xrkit::core::ThemeMode::Dark);
        check(xrkit::core::theme_color_current("__没有这个角色__") == nullptr,
              "未知角色返回 nullptr");
        // user.ltx：改一项、保留其它段（内存里跑）
        const std::string fixture =
            "[theme]\nmode = light\n\n[ffmpeg]\npath = D:/ffmpeg/bin/ffmpeg.exe\nprobe = 1\n\n"
            "[font]\nfile = msyh.ttf\n; 注释与垃圾行\n这不是键值对\n";
        xrkit::core::LtxData data = xrkit::core::parse_ltx(fixture);
        check(data.sections.size() == 3, "user.ltx 解析出 3 段");
        std::string rendered = xrkit::core::render_ltx(data);
        const xrkit::core::LtxData again = xrkit::core::parse_ltx(rendered);
        check(again.sections == data.sections && again.items == data.items,
              "user.ltx 渲染→再解析 幂等");
        check(rendered.find("[ffmpeg]") != std::string::npos &&
                  rendered.find("path = D:/ffmpeg/bin/ffmpeg.exe") != std::string::npos,
              "重写后其它段原样保留");
        std::cout << "THEMECHECK ok roles=" << roles << " fonts=" << fonts << " checks=" << checks
                  << " failed=" << failed << " mode=" << xrkit::core::theme_mode_name(
                         xrkit::core::theme_mode())
                  << " bg=" << xrkit::core::theme_color_current("bg") << "\n";
        return failed == 0 ? kExitOk : kExitFail;
    }

    // 字库几何探针：导出槽位、EAW、推进宽、简繁与框宽裁决，供 Python 侧重算对拍。
    if (action == "--font-metrics") {
        if (operands.empty()) {
            std::cerr << "FONTMETRICS error reason=用法：--font-metrics <输出文件>\n";
            return kExitUsage;
        }
        const std::string& out_path = operands[0];
        if (!xrkit::engine::font::dump_metrics(out_path)) {
            std::cout << "FONTMETRICS error reason=写不出文件\n";
            return kExitFail;
        }
        std::cout << "FONTMETRICS ok out=" << out_path << "\n";
        return kExitOk;
    }

    // 重采样探针（M1-7 第⑥步）：把**原始 8 位图**按 Pillow 的 LANCZOS 重采样后导出，
    // 供 tests/golden_font_resample.py 与 `PIL.Image.resize(..., LANCZOS)` 逐字节对拍。
    // 单独拆出来是为了让 x2 档那个"看着像实则全错"的高危点能被**孤立**验证。
    if (action == "--resample-dump") {
        if (operands.size() < 6) {
            std::cerr << "RESAMPLE error reason=用法：--resample-dump <输入raw> <源宽> <源高> "
                         "<目标宽> <目标高> <输出raw>\n";
            return kExitUsage;
        }
        const std::vector<uint8_t> src = read_all(operands[0]);
        const int sw = std::atoi(operands[1].c_str());
        const int sh = std::atoi(operands[2].c_str());
        const int dw = std::atoi(operands[3].c_str());
        const int dh = std::atoi(operands[4].c_str());
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 ||
            src.size() != static_cast<size_t>(sw) * static_cast<size_t>(sh)) {
            std::cout << "RESAMPLE error reason=输入大小与源宽高不符（" << src.size() << " vs "
                      << sw * sh << "）\n";
            return kExitFail;
        }
        std::vector<uint8_t> dst(static_cast<size_t>(dw) * static_cast<size_t>(dh), 0);
        xrkit::engine::font::resample_lanczos_8bpc(src.data(), sw, sh, dst.data(), dw, dh);
        // P17-29：输出已存在即拒绝，除非 --force；黄金测试已补 --force。
        bool resample_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") resample_force = true;
        }
        if (!resample_force && std::filesystem::exists(path_from_utf8(operands[5]))) {
            std::cerr << "RESAMPLE error reason=输出已存在：" << operands[5]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus rs_st = write_cli_output(operands[5], dst);
        if (rs_st == CliWriteStatus::OpenFailed) {
            std::cout << "RESAMPLE error reason=写不出 " << operands[5] << "\n";
            return kExitFail;
        }
        if (rs_st == CliWriteStatus::WriteFailed) {
            std::cout << "RESAMPLE error reason=写失败\n";
            return kExitFail;
        }
        std::cout << "RESAMPLE ok " << sw << "x" << sh << " -> " << dw << "x" << dh
                  << " out=" << operands[5] << "\n";
        return kExitOk;
    }

    // 编码判定链探针：输出步号、编码与解码结果，供与参照逐项对拍。
    if (action == "--patch-identify") {
        if (operands.size() < 2) {
            std::cerr << "PATCH error reason=用法：--patch-identify <exe> <站点表文件>\n";
            return kExitUsage;
        }
        std::ifstream site_in(path_from_utf8(operands[1]), std::ios::binary);
        if (!site_in) {
            std::cout << "PATCH error reason=读不到站点表：" << operands[1] << "\n";
            return kExitFail;
        }
        const std::string site_text((std::istreambuf_iterator<char>(site_in)),
                                    std::istreambuf_iterator<char>());
        std::vector<xrkit::engine::patch::PatchSite> sites;
        std::string perr;
        if (!parse_patch_sites(site_text, sites, perr)) {
            std::cout << "PATCH error reason=站点表解析失败：" << perr << "\n";
            return kExitFail;
        }
        const xrkit::engine::patch::PatchIdentifyResult r =
            xrkit::engine::patch::identify_file(operands[0], sites);
        if (!r.error.empty()) {
            std::cout << "PATCH error reason=" << r.error << "\n";
            return kExitFail;
        }
        char buf[256];
        std::snprintf(buf, sizeof(buf), " delta=0x%llX", static_cast<unsigned long long>(r.delta));
        std::cout << "PATCH layout parsed=" << (r.layout.parsed ? 1 : 0)
                  << " hard_ok=" << (r.layout.hard_ok ? 1 : 0)
                  << " inside_text=" << (r.layout.targets_inside_text ? 1 : 0) << buf << "\n";
        std::cout << "PATCH layout_note " << r.layout.note << "\n";
        std::cout << "PATCH verdict key=" << r.verdict_key << " text=" << r.verdict_text
                  << " thunk_intact=" << (r.thunk_intact ? 1 : 0)
                  << " cave_all_zero=" << (r.cave_all_zero ? 1 : 0)
                  << " file_size=" << r.file_size
                  << " diff_bytes=" << r.reference_diff_bytes << "\n";
        std::cout << "PATCH count orig=" << r.n_orig << " patched=" << r.n_patched
                  << " kept=" << r.n_kept << " broken=" << r.n_broken
                  << " other=" << r.n_other << " context=" << r.n_context
                  << " range=" << r.n_range << "\n";
        for (const xrkit::engine::patch::PatchItemState& item : r.items) {
            std::snprintf(buf, sizeof(buf), "0x%08llX", static_cast<unsigned long long>(item.offset));
            std::cout << "PATCH item id=" << item.id << " kind=" << item.kind
                      << " offset=" << buf << " state=" << item.state
                      << " expect=\"" << item.expect_hex << "\""
                      << " patched=\"" << item.patched_hex << "\""
                      << " actual=\"" << item.actual_hex << "\"";
            if (item.call_target >= 0) {
                std::snprintf(buf, sizeof(buf), " target=0x%08llX",
                              static_cast<unsigned long long>(item.call_target));
                std::cout << buf;
            }
            if (item.call_target_defect >= 0) {
                std::snprintf(buf, sizeof(buf), " target_defect=0x%08llX",
                              static_cast<unsigned long long>(item.call_target_defect));
                std::cout << buf;
            }
            std::cout << "\n";
            if (!item.context_problem.empty()) {
                std::cout << "PATCH item_note id=" << item.id << " " << item.context_problem
                          << "\n";
            }
        }
        std::cout << "PATCH verdict_detail " << r.detail << "\n";
        return kExitOk;
    }
    if (action == "--patch-apply") {
        if (operands.size() < 3) {
            std::cerr << "PATCH-APPLY error reason=用法：--patch-apply <原版exe> <输出exe> "
                         "<站点表文件> [--force]\n";
            return kExitUsage;
        }
        bool force = false;
        for (const std::string& a : args) {
            if (a == "--force") force = true;
        }
        std::ifstream site_in(path_from_utf8(operands[2]), std::ios::binary);
        if (!site_in) {
            std::cout << "PATCH-APPLY fail refused=none reason=读不到站点表：" << operands[2]
                      << "\n";
            return kExitFail;
        }
        const std::string site_text((std::istreambuf_iterator<char>(site_in)),
                                    std::istreambuf_iterator<char>());
        std::vector<xrkit::engine::patch::PatchSite> sites;
        std::string perr;
        if (!parse_patch_sites(site_text, sites, perr)) {
            std::cout << "PATCH-APPLY fail refused=none reason=站点表解析失败：" << perr << "\n";
            return kExitFail;
        }
        const xrkit::engine::patch::PatchApplyResult r =
            xrkit::engine::patch::apply_patch(operands[0], operands[1], sites, force);
        for (const std::string& note : r.notes) {
            std::cout << "PATCH-APPLY note " << note << "\n";
        }
        if (!r.ok) {
            std::cout << "PATCH-APPLY fail refused="
                      << (r.refused_input_is_output ? "input"
                                                    : (r.refused_output_exists ? "exists"
                                                                               : "none"))
                      << " reason=" << r.reason << "\n";
            return kExitFail;
        }
        std::cout << "PATCH-APPLY ok out=" << r.out_path
                  << " written_bytes=" << r.written_bytes << "\n";
        return kExitOk;
    }
    if (action == "--sniff") {
        if (operands.size() < 2) {
            std::cerr << "SNIFF error reason=用法：--sniff <输入文件> <输出文件> "
                         "[--encoding <手动指定>]\n";
            return kExitUsage;
        }
        const std::vector<uint8_t> raw = read_all(operands[0]);
        if (raw.empty() && !std::filesystem::exists(path_from_utf8(operands[0]))) {
            std::cout << "SNIFF error reason=读不到文件：" << operands[0] << "\n";
            return kExitFail;
        }
        const xrkit::engine::text::SniffResult sr =
            xrkit::engine::text::sniff_encoding(raw, text_encoding);
        const xrkit::engine::text::DecodedBytes db =
            xrkit::engine::text::decode_bytes(raw, text_encoding);
        if (!db.ok) {
            std::cout << "SNIFF error reason=" << db.error << "\n";
            return kExitFail;
        }
        // P17-31：输出已存在即拒绝，除非 --force；所有写盘已统一到 write_cli_output。
        bool sniff_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") sniff_force = true;
        }
        if (!sniff_force && std::filesystem::exists(path_from_utf8(operands[1]))) {
            std::cerr << "SNIFF error reason=输出已存在：" << operands[1]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus sn_st = write_cli_output(operands[1], db.text);
        if (sn_st == CliWriteStatus::OpenFailed) {
            std::cout << "SNIFF error reason=无法写输出文件：" << operands[1] << "\n";
            return kExitFail;
        }
        if (sn_st == CliWriteStatus::WriteFailed) {
            std::cout << "SNIFF error reason=写失败（" << operands[1] << "）\n";
            return kExitFail;
        }
        // 输出置信度、覆盖声明、统计证据与 mism；低置信返回 2，正常返回 0。
        char conf_buf[16];
        char score_buf[16];
        std::snprintf(conf_buf, sizeof(conf_buf), "%.3f", sr.confidence);
        std::snprintf(score_buf, sizeof(score_buf), "%+.3f", sr.stat_score);
        std::cout << "SNIFF ok step=" << static_cast<int>(sr.step) << " enc=" << sr.encoding
                  << " used=" << db.used_encoding << " forced=" << (db.forced ? 1 : 0)
                  << " chars=" << db.chars << " bytes=" << db.text.size()
                  << " conf=" << conf_buf
                  << " lowconf=" << (sr.low_confidence ? 1 : 0)
                  << " overdecl=" << (sr.override_decl ? 1 : 0)
                  << " statn=" << sr.stat_evidence
                  << " statscore=" << score_buf
                  << " mism=" << (db.used_mismatch ? 1 : 0) << "\n";
        return sr.low_confidence ? kExitSkip : kExitOk;
    }

    // 文本提取：类型只看源目录名，产物为改写树与文本 XML，编排逻辑仅在引擎一份。
    if (action == "--extract-pack") {
        if (operands.size() < 2) {
            std::cerr << "EXTRACTPACK error reason=用法：--extract-pack <源根> <输出根> "
                         "[--no-language-pack] [--no-rewritten]\n";
            return kExitUsage;
        }
        xrkit::engine::text::ExtractPackOptions opt;
        opt.source_root = operands[0];
        opt.out_root = operands[1];
        for (std::size_t i = 2; i < operands.size(); ++i) {
            if (operands[i] == "--no-language-pack") opt.copy_language_pack = false;
            else if (operands[i] == "--no-rewritten") opt.write_rewritten = false;
            else {
                std::cerr << "EXTRACTPACK error reason=未知参数 " << operands[i] << "\n";
                return kExitUsage;
            }
        }
        opt.message = [](const std::string& text) { std::cout << "EXTRACTPACK note " << text << "\n"; };
        opt.progress = [](int pct) { std::cout << "EXTRACTPACK progress=" << pct << "\n"; };
        const xrkit::engine::text::ExtractPackResult result =
            xrkit::engine::text::extract_language_pack(opt);
        if (!result.ok) {
            std::cout << "EXTRACTPACK error reason=" << result.error << "\n";
            return kExitFail;
        }
        std::cout << "EXTRACTPACK ok source=" << opt.source_root << " out=" << opt.out_root
                  << " lang=" << result.lang << " files=" << result.files
                  << " strings=" << result.strings << " notext=" << result.no_text
                  << " copied=" << result.copied << " jobs=" << result.jobs << "\n";
        if (result.empty) {
            std::cout << "EXTRACTPACK error reason=未找到可提取的源文件/文本\n";
            return kExitFail;
        }
        return kExitOk;
    }

    if (action == "--extract-text") {
        if (operands.size() < 2) {
            std::cerr << "TEXT error reason=用法：--extract-text <源目录(gameplay|scripts|游戏根|addons根)> <输出目录>"
                         " [--prefix p] [--id-prefix p] [--lang rus] [--clean] [--append-texts]\n";
            return kExitUsage;
        }
        const std::string& source = operands[0];
        const std::string& target = operands[1];
        xrkit::engine::text::ExtractKind kind{};
        std::string kind_err;
        if (!xrkit::engine::text::kind_from_dir_name(source, kind, kind_err)) {
            // 源不是 scripts/gameplay 本身：按“游戏根/模组根/addons 根”处理。
            // 递归发现所有 scripts/gameplay，输出树保持相对源根的路径。
            xrkit::engine::text::ExtractOptions root_opt;
            if (!text_prefix.empty()) root_opt.prefix = text_prefix;
            root_opt.id_prefix = text_id_prefix;
            root_opt.lang = text_lang;
            root_opt.clean = clean;
            for (std::size_t i = 2; i < operands.size(); ++i) {
                if (operands[i] == "--append-texts") root_opt.append_texts = true;
            }
            const auto root_st = xrkit::engine::text::extract_root(source, target, root_opt);
            std::cout << "TEXT root jobs=" << root_st.jobs
                      << " files=" << root_st.files << " strings=" << root_st.strings
                      << " chars=" << root_st.chars << " notext=" << root_st.no_text_files
                      << " skipped=" << root_st.skipped.size()
                      << " replskip=" << root_st.repl_skipped.size()
                      << " writefail=" << root_st.write_failures
                      << " long=" << root_st.long_texts.size()
                      << " xml=" << root_st.texts.size()
                      << " ms=" << static_cast<long long>(root_st.elapsed_ms) << "\n";
            for (const std::string& t : root_st.texts) std::cout << "TEXT table " << t << "\n";
            for (const std::string& s : root_st.skipped) std::cout << "TEXT skip " << s << "\n";
            for (const std::string& s : root_st.repl_skipped)
                std::cout << "TEXT repl-skip " << s << "\n";
            if (!root_st.ok) {
                std::cout << "TEXT error reason=" << root_st.error << "\n";
                return kExitFail;
            }
            if (root_st.cancelled) {
                std::cout << "TEXT cancelled reason=" << root_st.error << "\n";
                return kExitFail;
            }
            if (root_st.empty) {
                std::cout << "TEXT error reason=没有可提取的文本（根目录下 scripts/gameplay 都为空）："
                          << source << "\n";
                return kExitFail;
            }
            std::cout << "TEXT ok kind=root jobs=" << root_st.jobs
                      << " files=" << root_st.files << " strings=" << root_st.strings
                      << " chars=" << root_st.chars << " notext=" << root_st.no_text_files
                      << " xml=" << root_st.texts.size() << "\n";
            return kExitOk;
        }
        const std::string type_dir =
            (kind == xrkit::engine::text::ExtractKind::Gameplay) ? "gameplay" : "scripts";
        const std::filesystem::path target_sub =
            std::filesystem::path(path_from_utf8(target)) / path_from_utf8(type_dir);
        xrkit::engine::text::ExtractOptions opt;
        if (!text_prefix.empty()) opt.prefix = text_prefix;
        opt.id_prefix = text_id_prefix;
        opt.clean = clean;
        // 多源（根 scripts 与 configs/scripts）追加到同一份文本表
        for (std::size_t i = 2; i < operands.size(); ++i) {
            if (operands[i] == "--append-texts") opt.append_texts = true;
        }
        const xrkit::engine::text::ExtractStats st =
            xrkit::engine::text::extract_dir(source, path_to_utf8(target_sub), target, opt);
        // S1-1：先输出台账再判断结论，失败时也保留跳过清单与计数
        for (const std::string& s : st.skipped) {
            std::cout << "TEXT skip " << s << "\n";
        }
        // 因保护而未替换的命中逐条输出，计数进入 replskip 字段
        for (const std::string& s : st.repl_skipped) {
            std::cout << "TEXT repl-skip " << s << "\n";
        }
        // 超长文本逐条打印并写入 _xrkit_long_texts.log，包含文件名、id、码位与预览
        if (!st.long_texts.empty()) {
            std::cout << "TEXT warn long=" << st.long_texts.size() << " limit=1024\n";
            std::size_t shown = 0;
            for (const std::string& s : st.long_texts) {
                if (shown++ >= 5) {
                    std::cout << "TEXT warn ...（共 " << st.long_texts.size() << " 条，见日志）\n";
                    break;
                }
                std::cout << "TEXT warn " << s << "\n";
            }
            // 写盘统一走 write_cli_output
            std::string log_text = "long_texts=" + std::to_string(st.long_texts.size()) +
                                   " limit=1024\n";
            for (const std::string& s : st.long_texts) log_text += s + "\n";
            const std::filesystem::path log_path =
                std::filesystem::path(path_from_utf8(target)) / "_xrkit_long_texts.log";
            const CliWriteStatus log_st = write_cli_output(path_to_utf8(log_path), log_text);
            if (log_st == CliWriteStatus::Ok) {
                std::cout << "TEXT warn log=" << path_to_utf8(log_path) << "\n";
            } else {
                std::cout << "TEXT warn log-write-failed=" << path_to_utf8(log_path) << "\n";
            }
        }
        const bool nothing_extracted =
            st.ok && !st.cancelled && st.files == 0 && st.strings == 0;
        std::cout << (st.ok && !nothing_extracted ? "TEXT ok " : "TEXT fail ")
                  << "kind=" << type_dir << " files=" << st.files
                  << " strings=" << st.strings << " chars=" << st.chars
                  << " notext=" << st.no_text_files
                  << " skipped=" << st.skipped.size()
                  << " replskip=" << st.repl_skipped.size()
                  << " writefail=" << st.write_failures
                  << " long=" << st.long_texts.size()
                  << " xml=" << (st.texts_xml_name.empty() ? "-" : st.texts_xml_name)
                  << " ms=" << static_cast<long long>(st.elapsed_ms) << "\n";
        if (nothing_extracted) {
            // 目录名合法但没有可提取内容时明确失败并给出原因
            std::cout << "TEXT error reason=未找到可提取的源文件/文本：" << source
                      << "（目录名虽是 " << type_dir
                      << "，但里面没有可提取的 .script/.ltx/.xml 文本；"
                         "检查是否选错了层，例如真正的 scripts 在源根而不是 configs/scripts）\n";
            return kExitFail;
        }
        if (!st.ok) {
            std::cout << "TEXT error reason=" << st.error << "\n";
            return kExitFail;
        }
        return kExitOk;
    }

    // 文本解码黑盒入口：输出 UTF-8 正文与编码名、码位数，供逐文件对拍。
    if (action == "--decode-text") {
        if (operands.size() < 2) {
            std::cerr << "DECODE error reason=用法：--decode-text <输入文件> <输出文件>\n";
            return kExitUsage;
        }
        const xrkit::engine::text::DecodeResult r =
            xrkit::engine::text::read_text_file(operands[0]);
        if (!r.ok) {
            std::cout << "DECODE error reason=" << r.error << "\n";
            return kExitFail;
        }
        // P17-32：输出已存在即拒绝，除非 --force；判据按动作名 DECODE 锚定。
        bool decode_force = false;
        for (const std::string& op : operands) {
            if (op == "--force") decode_force = true;
        }
        if (!decode_force && std::filesystem::exists(path_from_utf8(operands[1]))) {
            std::cerr << "DECODE error reason=输出已存在：" << operands[1]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        const CliWriteStatus dc_st = write_cli_output(operands[1], r.text);
        if (dc_st == CliWriteStatus::OpenFailed) {
            std::cout << "DECODE error reason=无法写输出文件：" << operands[1] << "\n";
            return kExitFail;
        }
        if (dc_st == CliWriteStatus::WriteFailed) {
            std::cout << "DECODE error reason=写失败（" << operands[1] << "）\n";
            return kExitFail;
        }
        std::cout << "DECODE ok enc=" << r.encoding << " chars=" << r.chars
                  << " bytes=" << r.text.size() << "\n";
        return kExitOk;
    }

    // 引擎级小工具：LZHUF 编/解码对拍用（判据要能直接打在 LZHUF 上，而不是隔着 DB 猜）
    if (action == "--lzhuf") {
        if (operands.size() < 3) {
            std::cerr << "LZHUF error reason=用法：--lzhuf <encode|decode> <输入> <输出>\n";
            return kExitUsage;
        }
        const std::vector<uint8_t> in = read_all(operands[1]);
        if (in.empty()) {
            std::cout << "LZHUF error reason=输入为空或读不到\n";
            return kExitFail;
        }
        std::vector<uint8_t> out;
        if (operands[0] == "encode") {
            out = xrkit::engine::fs::lzhuf_encode(in.data(), in.size());
        } else if (operands[0] == "decode") {
            std::string err;
            if (!xrkit::engine::fs::lzhuf_decode(in.data(), in.size(), out, err)) {
                std::cout << "LZHUF error reason=" << err << "\n";
                return kExitFail;
            }
        } else {
            std::cerr << "LZHUF error reason=未知子命令: " << operands[0] << "\n";
            return kExitUsage;
        }
        // P17-26：输出已存在即拒绝，除非 --force，返回用法错误码 3。
        bool lzhuf_force = false;   // 本动作块自己的作用域
        for (const std::string& op : operands) {
            if (op == "--force") lzhuf_force = true;
        }
        if (!lzhuf_force && std::filesystem::exists(path_from_utf8(operands[2]))) {
            std::cerr << "LZHUF error reason=输出已存在：" << operands[2]
                      << "（拒绝静默截断；确认要覆盖请加 --force）\n";
            return kExitUsage;
        }
        // 路径必须经 path_from_utf8，避免 Windows 按 ACP 解释导致中文路径打不开
        const CliWriteStatus lz_st = write_cli_output(operands[2], out);
        if (lz_st == CliWriteStatus::OpenFailed) {
            // 写失败文案必须点名路径
            std::cout << "LZHUF error reason=无法写输出文件：" << operands[2] << "\n";
            return kExitFail;
        }
        if (lz_st == CliWriteStatus::WriteFailed) {
            std::cout << "LZHUF error reason=写失败（" << operands[2] << "）\n";
            return kExitFail;
        }
        std::cout << "LZHUF ok mode=" << operands[0] << " in=" << in.size()
                  << " out=" << out.size() << "\n";
        return kExitOk;
    }

    static const char* const kRetiredActions[] = {"--build-font-pack", "--ixr-build"};
    bool retired = false;
    for (const char* name : kRetiredActions) {
        if (action == name) retired = true;
    }
    if (retired) {
        // 历史入口直接失败并给出替代命令，不保留别名
        std::cerr << "FONTPACK error reason=" << action
                  << " 已由 --font-pack 取代：\n"
                     "  --font-pack --ref builtin --game <SoC|ClS|CoP> --lang <lang>"
                     " --text-root <xml> --font <TTF> --out <目录>   （位图）\n"
                     "  --font-pack --ref <参照包> --text-root <译文根> --font <TTF>"
                     " --out <目录> [--langs rus]                    （矢量）\n";
        return kExitFail;
    }
    std::cerr << "未知动作: " << action << "\n";
    print_usage();
    return kExitUsage;
}

#ifdef _WIN32
namespace {

std::string wide_to_utf8(const wchar_t* w) {
    if (w == nullptr) return {};
    const int need = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string out(static_cast<size_t>(need), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
    out.resize(static_cast<size_t>(need - 1));  // 去掉结尾的 NUL
    return out;
}

}  // namespace

// 使用 wmain 接收宽字符参数，避免 char** argv 按 ANSI 代码页转换破坏路径
int wmain(int argc, wchar_t** argv) {
    // 输出统一是 UTF-8；cmd.exe 默认代码页（936）会把中文显示成乱码。
    // 控制台存在时切到 UTF-8；重定向到文件时这步无副作用（文件本来就是 UTF-8）。
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc > 0 ? argc - 1 : 0));
    for (int i = 1; i < argc; ++i) args.push_back(wide_to_utf8(argv[i]));
    return run_cli(args);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    return run_cli(args);
}
#endif
