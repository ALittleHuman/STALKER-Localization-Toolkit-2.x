#pragma once

#include <QString>

#include <functional>
#include <string>
#include <vector>

class QWidget;

namespace xrkit::shell {

class PageBase;

// 内置页的 owner 哨兵（"内置"只许一份：与比较模式的 `<builtin>` 同字面量、同语义）。
inline constexpr const char* kBuiltinPageOwner = "<builtin>";

enum class PageKind {
    Builtin,  // 内置页：owner **必须**是 `kBuiltinPageOwner`
    Plugin,   // 插件贡献的页：owner **必须不是** `kBuiltinPageOwner`
    Fixture,  // 夹具页（非产品）：owner 两种写法都允许 —— 自检要能造两边的反例
};

inline constexpr int kBuiltinPageBand = 0;
inline constexpr int kPluginPageBand = 1000;

struct PageSpec {
    std::string id;   // 稳定标识（插件槽位 host / 日志 / 替换都按它走；空 ⇒ 拒绝注册）
    QString title;    // 界面上的标签名（空 ⇒ 拒绝注册）
    QString subtitle; // 一句说明（可空；六页当前全空，见 hub.cpp 的注释）
    int order = 0;    // 带内升序；同值按**注册顺序**稳定
    // 非空 ⇒ **显式**替换该 id：被替换页只隐藏、不删（回退＝撤掉替换者），
    // 且注册时就留一条可见的"X 被 Y 替换（可一键还原）"（禁止静默顶掉）。
    std::string replaces;
    int band = kPluginPageBand;  // 内置页注册时填 kBuiltinPageBand
};

// 造一页。parent 为空 ⇒ 由调用方（页栈）接管所有权。返回 nullptr 表示造不出来
// （由调用方兜底成占位页并留痕，**不许**变成"注册了却没出现"）。
using PageBuilder = std::function<QWidget*(QWidget* parent)>;

struct PageReg {
    std::string owner;  // 谁注册的（内置 = kBuiltinPageOwner；插件 = 插件名/dll 名）
    PageKind kind = PageKind::Plugin;
    PageSpec spec;
    PageBuilder builder;
    size_t seq = 0;     // 注册序（稳定排序的第二关键字；0 起）
};

// 一条诊断（零静默通道）：
//   fatal = true  ⇒ 这次注册**被拒**（理由必须让用户看见，否则表现成"注册了却不生效"）；
//   fatal = false ⇒ 需要让用户看见的事实（例："插件页 X 替换内置页 Y（可一键还原）"）。
struct PageDiag {
    bool fatal = false;
    std::string owner;
    std::string message;
};

class PageRegistry {
public:
    bool register_page(const std::string& owner, PageKind kind, PageSpec spec, PageBuilder builder);
    // 便利重载：等价于 `kind = Plugin`（既有调用点一行不用改；**内置页那条路必须走显式版**）。
    bool register_page(const std::string& owner, PageSpec spec, PageBuilder builder) {
        return register_page(owner, PageKind::Plugin, std::move(spec), std::move(builder));
    }
    PageKind page_kind(const std::string& id) const;
    // 按 owner 撤掉它注册的全部页（"插件卸载/重扫"的唯一入口）。返回撤掉的条数。
    size_t unregister_owner(const std::string& owner);
    // 按 id 撤掉一页。返回是否真撤掉（"一键还原被替换页"就是撤掉替换者）。
    bool unregister_id(const std::string& id);

    const PageReg* find(const std::string& id) const;
    bool contains(const std::string& id) const { return find(id) != nullptr; }
    size_t size() const { return regs_.size(); }
    std::vector<std::string> owners() const;  // 注册顺序去重

    // 全部页（含被替换的），按**生效槽位**排序（见 .cpp 的 slot 说明）。
    std::vector<const PageReg*> all_sorted() const;
    // **要显示出来的**页 ＝ 全部 − 被别人的 `replaces` 命中的那些
    //（只隐藏、不删 ⇒ 回退就是撤掉替换者）。
    std::vector<const PageReg*> visible_sorted() const;
    std::vector<const PageReg*> replaced() const;  // 被顶掉的（逐条可见，供界面/日志报出）

    // 零静默通道：取走并清空（Hub 负责写进日志栏/状态栏）。
    std::vector<PageDiag> take_diagnostics();

private:
    void reject(const std::string& owner, const std::string& message);
    void note(const std::string& owner, const std::string& message);

    std::vector<PageReg> regs_;
    std::vector<PageDiag> diags_;
    size_t next_seq_ = 0;
};

}  // namespace xrkit::shell
