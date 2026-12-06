#pragma once
// 页面宿主注册表：维护页面 id、标题、顺序、替换关系和 builder。
// 本类不识别具体页面类，也不操作控件树。
// 内置页面和插件页面通过同一张注册表管理；具体页面映射在 pages/page_factory.cpp。

#include <QString>

#include <functional>
#include <string>
#include <vector>

class QWidget;

namespace xrkit::shell {

class PageBase;

// 内置页的 owner 哨兵（"内置"只许一份：与比较模式的 `<builtin>` 同字面量、同语义）。
inline constexpr const char* kBuiltinPageOwner = "<builtin>";

// owner 和 kind 是权限边界。
// 注册时必须显式声明 kind，且与 owner 自洽；不一致时拒绝并记录诊断。
enum class PageKind {
    Builtin,  // 内置页：owner **必须**是 `kBuiltinPageOwner`
    Plugin,   // 插件贡献的页：owner **必须不是** `kBuiltinPageOwner`
    Fixture,  // 夹具页（非产品）：owner 两种写法都允许 —— 自检要能造两边的反例
};

// 排序带：内置页面在前，插件页面按 order 稳定追加。
// order 只在同一带内生效；插件要用 replaces 占用内置页面槽位。
inline constexpr int kBuiltinPageBand = 0;
inline constexpr int kPluginPageBand = 1000;

struct PageSpec {
    std::string id;   // 稳定标识；为空时拒绝注册
    QString title;    // 页面标题；为空时拒绝注册
    QString subtitle; // 页面副标题，可空
    int order = 0;    // 带内升序，同值按注册顺序排序
    // 非空表示显式替换该 id；被替换页面只隐藏，不删除。
    std::string replaces;
    int band = kPluginPageBand;  // 内置页面使用 kBuiltinPageBand
};

// 创建页面；parent 为空时由调用方接管所有权。
// 返回 nullptr 表示创建失败，调用方应使用占位页并记录原因。
using PageBuilder = std::function<QWidget*(QWidget* parent)>;

struct PageReg {
    std::string owner;  // 谁注册的（内置 = kBuiltinPageOwner；插件 = 插件名/dll 名）
    PageKind kind = PageKind::Plugin;  // 页面自报身份，注册时与 owner 校验
    PageSpec spec;
    PageBuilder builder;
    size_t seq = 0;     // 注册序（稳定排序的第二关键字；0 起）
};

// 注册诊断：fatal 表示注册被拒绝，否则只是需要展示的事实。
struct PageDiag {
    bool fatal = false;
    std::string owner;
    std::string message;
};

class PageRegistry {
public:
    // 注册页面；id/title 为空、id 重复、重复 replaces、自替换或 kind 与 owner 不一致时拒绝。
    // 拒绝理由写入 take_diagnostics。
    bool register_page(const std::string& owner, PageKind kind, PageSpec spec, PageBuilder builder);
    // 便利重载，等价于 kind = Plugin；内置页面必须使用显式重载。
    bool register_page(const std::string& owner, PageSpec spec, PageBuilder builder) {
        return register_page(owner, PageKind::Plugin, std::move(spec), std::move(builder));
    }
    // 返回页面自报的身份。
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
