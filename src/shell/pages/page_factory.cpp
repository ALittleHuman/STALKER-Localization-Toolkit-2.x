#include "page_factory.h"
#include "../i18n.h"

#include "convert_page.h"
#include "fontpack_page.h"
#include "fs_page.h"
#include "page_base.h"
#include "video_page.h"
#include "xml_page.h"

#include <QString>

namespace xrkit::shell {
namespace {

// 内置页面清单，id 为稳定标识，order 为内置带内顺序。
// 副标题当前均为空。
constexpr PageInfo kBuiltinPages[] = {
    {"fs", "文件系统", "", 0},
    {"convert", "编码转换", "", 1},
    {"xml", "文本工具", "", 2},
    {"video", "视频转换", "", 3},
    {"fontpack", "汉化包生成", "", 4},
};

constexpr int kBuiltinPageCount =
    static_cast<int>(sizeof(kBuiltinPages) / sizeof(kBuiltinPages[0]));

// 页面 id 到控件类的唯一映射；未知 id 返回兜底页。
QWidget* build_builtin(const QString& id, const QString& title, QWidget* parent) {
    if (id == QStringLiteral("fs")) return new FsPage(parent);
    if (id == QStringLiteral("convert")) return new ConvertPage(parent);
    if (id == QStringLiteral("xml")) return new XmlPage(parent);
    if (id == QStringLiteral("video")) return new VideoPage(parent);
    if (id == QStringLiteral("fontpack")) return new FontPackPage(parent);
    return new PageBase(id, title, parent);
}

}  // namespace

int builtin_page_count() { return kBuiltinPageCount; }

const PageInfo& builtin_page(int index) {
    static const PageInfo kFallback{"", ""};
    if (index < 0 || index >= kBuiltinPageCount) return kFallback;
    return kBuiltinPages[index];
}

void register_builtin_pages(PageRegistry& pages) {
    for (int i = 0; i < kBuiltinPageCount; ++i) {
        const PageInfo& info = kBuiltinPages[i];
        PageSpec spec;
        spec.id = info.id;
        spec.title = xrkit::shell::tr_zh(info.title);
        spec.subtitle = QString::fromUtf8(info.subtitle);
        spec.order = info.order;
        spec.band = kBuiltinPageBand;  // 内置带（见 page_host.h）
        const QString id = QString::fromUtf8(info.id);
        const QString title = xrkit::shell::tr_zh(info.title);
        // 内置页面必须显式声明 PageKind::Builtin，kind 与 owner 不一致时会被拒绝。
        pages.register_page(kBuiltinPageOwner, PageKind::Builtin, spec,
                            [id, title](QWidget* parent) { return build_builtin(id, title, parent); });
    }
}

QWidget* create_builtin_page_widget(const std::string& id, QWidget* parent) {
    const QString key = QString::fromStdString(id);
    for (int i = 0; i < kBuiltinPageCount; ++i) {
        if (key == QString::fromUtf8(kBuiltinPages[i].id)) {
            return build_builtin(key, xrkit::shell::tr_zh(kBuiltinPages[i].title), parent);
        }
    }
    return build_builtin(key, key, parent);
}

PageBase* create_page(int index, QWidget* parent) {
    if (index < 0 || index >= kBuiltinPageCount) return nullptr;
    const PageInfo& info = kBuiltinPages[index];
    // 各页陆续换成自己的实现类；还没轮到的戴 `PageBase` 的框架
    //（标题 / 页内视口 / 贴底操作栏 —— 形态从第一天起就是一致的）。
    const QString id = QString::fromUtf8(info.id);
    const QString title = xrkit::shell::tr_zh(info.title);
    return dynamic_cast<PageBase*>(build_builtin(id, title, parent));
}

}  // namespace xrkit::shell
