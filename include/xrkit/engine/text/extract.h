#pragma once
// xrkit::engine::text —— 文本提取（gameplay XML / .script / .ltx 三分支）。
//
// 逐字节复刻 1.x `apps/text_extract_app.py` 的 `_extract_gameplay` / `_extract_scripts`：
// 产物 = ① 改写后的源文件树（把原文换成 ID 引用，写进 目标目录/{gameplay|scripts}/）
//        ② 汇总的文本 XML（目标目录/{prefix}_{gameplay|scripts}_texts.xml，固定 utf-8）。
//
// 口径（1.x 的血账，逐条继承）：
//   · 候选遍历**必须排序**（Python set 迭代随哈希随机化，不排序会让同一份源两次运行
//     得到不同 ID）；我们这里直接产出"排序去重"后的候选表。
//   · 正则用 PCRE2（`std::regex` 不支持 lookbehind）；`PCRE2_UTF|PCRE2_UCP` 对齐
//     Python `re` 的 Unicode `\s` 语义。
//   · 低层 `extract_dir` 的源目录名必须是 gameplay / scripts；上层 `extract_root`
//     支持游戏根/addons 根，向下发现子树（页面/CLI 的“根目录”入口用它）。

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace xrkit::engine::text {

enum class ExtractKind { Gameplay, Scripts };

inline constexpr const char* kDefaultIdPrefix = "gs";
inline constexpr const char* kFallbackIdPrefix = "mod";

struct ExtractOptions {
    // 文本 XML 文件名用的用户前缀（1.x `GP_TEXTS_NAME.format(prefix=...)`）
    std::string prefix = kDefaultIdPrefix;
    // ID 前缀（1.x `sgtat_{prefix}_{abbr}_{ts}`）。留空则按 prefix + kind 生成（ts=0）。
    // ★ 对拍时必须显式给固定值：1.x 的 `run_extraction` 里 ts = int(time.time())。
    std::string id_prefix;
    // 先清目标目录里的 gameplay/scripts 与 {prefix}_*_texts.xml（1.x UI 里默认勾选）
    bool clean = false;
    // ★ 2026-11-10：多源合并（例如游戏根 `scripts/` + `configs/scripts/`）时，
    //   第二次提取把条目**追加**到同一份 `{prefix}_scripts_texts.xml`，不覆盖第一份。
    //   调用方必须给不同的 `id_prefix`，避免 id 冲突。
    bool append_texts = false;
    // ★ 2026-11-25：根模式的文本表落点 `gamedata/configs/text/<lang>/`（默认 rus）。
    std::string lang = "rus";
    // ★ 2026-10-06（用户红线：取消要**真停**）：可选的停止谓词。**只在文件边界轮询**
    //   ⇒ 停下来时已写出的产物都是**完整的单文件产物**，绝不写半个文件（零静默的反面：
    //   "停是停了，但产物半截" 比不停更糟）。默认空 ⇒ 行为与旧版逐字节相同。
    //   引擎**不依赖 Qt**：这里用 std::function（前端把"取消请求位"包成 lambda）。
    std::function<bool()> should_stop;
    // ★ 2026-11-07（用户：进度条一直不动）：可选的进度回调，**只在文件边界**调用。
    //   (已完成文件数, 总文件数)；总数为 0 表示"未知总量"（调用方按不定进度显示）。
    std::function<void(uint64_t done, uint64_t total)> progress;
};

struct ExtractStats {
    bool ok = false;
    std::string error;
    ExtractKind kind = ExtractKind::Gameplay;
    uint64_t files = 0;
    uint64_t strings = 0;
    uint64_t chars = 0;
    // ★ 2026-11-10（用户）：**没有抽到任何文本的文件不复制到输出目录**。
    //   以前 `files` 把"逐字节原样复制"也算成改写（真机样例 2265 个里 1220 个其实没动）。
    //   这里单独记账，`files` 只统计**真的写了改写内容**的文件。
    uint64_t no_text_files = 0;
    std::vector<std::string> skipped;  // 「相对路径：原因」，对应 1.x 的 log_detail
    // ★★ S1-1（2026-10-06 只读审计·零静默）：**产物写不出去**的文件数（编码失败 / 写盘失败）。
    //   修前这两条路只往 `skipped` 里塞一条、`ok` 仍是 true ⇒ 调用方按 `ok` 判退码时表现为
    //   "产物一个都没落盘却报成功"（`--clean` 把源目录删空之后 `files=0` 也照样退 0）。
    //   >0 ⇒ `ok=false`（`error` 里给第一条失败理由），调用方**必须**如实报失败。
    //   注意它**不**包括"读不了/定位不了"那类跳过（那类照 1.x 口径仍算跳过，但逐条可见）。
    uint64_t write_failures = 0;
    // ★★ 2026-10-06（本批）：**因保护而没替换**的命中台账（零静默：跳过了就必须逐条看得见）。
    //   形态 = 「相对路径：<原串> → <理由>（行 N）」。两类理由：
    //     · 命中在**注释**里（';' 之后到行尾）—— .ltx 的注释是给编辑器看的，改写它只破坏语料；
    //     · 命中落在**更长标识符内部**（前后邻接 .ltx 标识符字符）—— 裸值换进去会把
    //       键名/标识符切碎（例如 `inv_name = a` 的 a 命中 `a_b` 就会写出
    //       `game.translate_string("...")_b`，那已经不是合法 .ltx 了）。
    //   **为什么是保护而不是无脑替换**：1.x 是裸 `str.replace`，上面两件事它都做（实测），
    //   破坏是**静默**的；本批按"零静默 + 不切碎语料"处理 —— 跳过 + 逐条报出来。
    //   计数进 ASCII 收尾行 `replskip=`（供脚本判红）。
    std::vector<std::string> repl_skipped;
    // ★★ 2026-10-28（用户）：「有出现一段文本没有换行过的，超过上限需要弹警告并且写日志，
    //   好定位修改。」⇒ 每条正文都量一次：**不含换行**且超过上限的，逐条记账。
    //   形态：「<相对路径>|<id>|<码位数>|<前 120 字节>」；上限见 extract.cpp 的 kLongTextLimit。
    std::vector<std::string> long_texts;
    std::string texts_xml_name;        // 实际产出的文本 XML 文件名（空=这一类没提到文本）
    double elapsed_ms = 0.0;
    // ★ 2026-10-06：`should_stop()` 在文件边界返回 true ⇒ **已按请求停下**。
    //   此时 `files/strings/chars` 是**停下前已经落盘的那部分**的如实计数（不是"全部"）。
    //   `ok` 仍为 true（没出错）；调用方**必须先看这个位**再报结论（否则会把"取消"
    //   报成"完成"——那就是静默）。
    bool cancelled = false;
};

// 源目录名 → 类型（不是 gameplay/scripts 就失败，理由同 1.x：不要选它们的上层目录）
bool kind_from_dir_name(const std::string& source_dir, ExtractKind& out, std::string& err);

// ── 7.1 / 7.5 的守卫（放引擎，免得两条入口各判一次还判得不一样）────────
struct ExtractRequest {
    std::string source_dir;  // 必须是 gameplay / scripts **文件夹本身**
    std::string target_dir;  // 必填；改写后的源文件与文本 XML 都写这里
    std::string prefix = kDefaultIdPrefix;
};

// 通过返回**空串**；否则是给用户看的中文理由（与 1.x 的 ValueError 文案逐字一致）。
// 检查顺序照 1.x `run_extraction`：源目录存在 → target 必填 → 文件夹名合法 →
// **目标子目录是否撞上源目录**（撞上＝原地覆盖，原文不可恢复）。
std::string validate_request(const ExtractRequest& request);

// 跑一个分支：把 src 下的候选文件提取到 dst（dst 是 **该类型的目标子目录**，例如 out/gameplay），
// 文本 XML 写到 `xml_out_dir`（通常就是 out 的根）。
ExtractStats extract_dir(const std::string& source_dir, const std::string& target_dir,
                         const std::string& xml_out_dir,
                         const ExtractOptions& options = ExtractOptions{});

// ── 2026-11-25（用户实测）：输入游戏根/模组根，自动找所有 scripts/gameplay/ui ─────
// 低层 `extract_dir` 仍只接受 scripts/gameplay/ui 本身；本入口负责：
//   · 递归发现 `scripts` / `gameplay` 目录（不进入已发现的目录再往下找）；
//   · 每个子树的输出路径保持它相对源根的路径（例如 addon/gamedata/scripts/...）；
//   · 文本表写到该子树的上一级目录（与原有 `{prefix}_{kind}_texts.xml` 命名一致）；
//   · 汇总所有子树的 files/strings/no_text/skipped/...
struct ExtractRootStats {
    bool ok = false;
    bool empty = false;
    bool cancelled = false;
    std::string error;
    uint64_t jobs = 0;
    uint64_t files = 0;
    uint64_t strings = 0;
    uint64_t chars = 0;
    uint64_t no_text_files = 0;
    uint64_t write_failures = 0;
    std::vector<std::string> skipped;
    std::vector<std::string> repl_skipped;
    std::vector<std::string> long_texts;
    std::vector<std::string> texts;   // 相对输出根的文本表路径
    double elapsed_ms = 0.0;
};

// 源根可以是游戏根、模组根、addons 根；根下面没有 scripts/gameplay/ui ⇒ ok=false + error。
// 文本表落点只此一份：<game_root>/<cfg_name>/text/<lang>。
// 根提取、extract_pack、GUI 共用；CLI/GUI 不再各自拼目录。
std::string text_table_dir(const std::string& game_root, const std::string& cfg_name,
                           const std::string& lang);

ExtractRootStats extract_root(const std::string& source_root,
                              const std::string& target_root,
                              const ExtractOptions& options = ExtractOptions{});

// 给内部/测试用：三分支的纯文本处理（不碰文件系统）
std::vector<std::string> config_xml_candidates(const std::string& text);
std::vector<std::string> script_candidates(const std::string& text);
std::vector<std::string> ltx_candidates(const std::string& text);
std::string normalize_xml_string(const std::string& text, bool need_fix_st, bool delete_header);
std::string generate_text_xml_body(const std::vector<std::pair<std::string, std::string>>& items);

}  // namespace xrkit::engine::text
