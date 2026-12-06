// 字库选择器的唯一实现，口径见 font_picker.h。
// 字体状态缓存使用文件内静态数据，选中结果通过回调返回。

#include "font_picker.h"
#include "i18n.h"

#include "dialog_start.h"
#include "theme.h"

#include "xrkit/core/theme.h"
#include "xrkit/engine/font/metrics.h"
#include "xrkit/engine/font/system_dirs.h"

#include <QApplication>
#include <QColor>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QHash>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QSet>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>

namespace xrkit::shell {
namespace {

namespace efont = xrkit::engine::font;

QString utf8(const std::string& text) { return QString::fromStdString(text); }

// 字体后缀白名单，比较时统一转小写
const char* kFontExts[] = {".ttf", ".ttc", ".otf"};

bool font_ext_ok(const QString& name) {
    const QString lower = name.toLower();
    for (const char* ext : kFontExts) {
        if (lower.endsWith(QString::fromLatin1(ext))) return true;
    }
    return false;
}

// 四态标记缓存，跨对话框复用。
std::map<QString, QString>& mark_cache() {
    static std::map<QString, QString> instance;
    return instance;
}

}  // namespace

QStringList font_candidates(const QString& keyword, const QString& current_font) {
    QStringList dirs;
    // 系统字体目录由引擎提供，与 api.host.system_font_dirs 共用。
    for (const std::string& raw_dir : efont::system_font_dirs()) {
        const QString qdir = utf8(raw_dir);
        if (!dirs.contains(qdir)) dirs << qdir;
    }
    // 当前已选字体所在目录也加入候选
    if (!current_font.trimmed().isEmpty()) {
        const QString parent = QFileInfo(current_font.trimmed()).absolutePath();
        if (!parent.isEmpty() && !dirs.contains(parent)) dirs << parent;
    }
    // 存在的目录排在前面，缺失目录仍保留在候选中以便解释。
    QStringList existing;
    QStringList missing;
    for (const QString& dir : dirs) (QFileInfo(dir).isDir() ? existing : missing) << dir;

    QStringList out;
    QSet<QString> seen;   // 按完整路径去重
    const QString word = keyword.trimmed().toLower();
    for (const QString& dir : existing + missing) {
        QDir d(dir);
        if (!d.exists()) continue;
        const QStringList names = d.entryList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString& name : names) {
            if (!font_ext_ok(name)) continue;                       // 仅接受白名单后缀
            if (!word.isEmpty() && !name.toLower().contains(word)) continue;  // 按子串过滤
            const QString full = QDir::toNativeSeparators(d.filePath(name));
            if (seen.contains(full)) continue;
            seen.insert(full);
            out << full;
        }
    }
    return out;
}

const efont::CjkFontCheck& font_check_of(const QString& font_path) {
    static std::map<QString, efont::CjkFontCheck> cache;
    const auto it = cache.find(font_path);
    if (it != cache.end()) return it->second;
    return cache.emplace(font_path, efont::classify_cjk_font(
                                        font_path.toUtf8().toStdString()))
        .first->second;
}

QString font_mark_of(const QString& font_path) {
    if (font_path.isEmpty()) return QString();
    auto& cache = mark_cache();
    const auto it = cache.find(font_path);
    if (it != cache.end()) return it->second;
    // 判据**只有引擎那一份**（列表标记与预览标题共用它 ⇒ 两处结论不可能矛盾）
    const QString mark = utf8(efont::cjk_state_mark(font_check_of(font_path).state));
    cache.emplace(font_path, mark);
    return mark;
}

QString font_mark_cached(const QString& font_path) {
    if (font_path.isEmpty()) return QString();
    auto& cache = mark_cache();
    const auto it = cache.find(font_path);
    return it == cache.end() ? QString() : it->second;
}

int preview_font_id(const QString& path) {
    static QHash<QString, int> cache;
    const auto it = cache.find(path);
    if (it != cache.end()) return it.value();
    const int id = QFontDatabase::addApplicationFont(path);
    cache.insert(path, id);
    return id;
}


QPixmap font_preview_pixmap(const QString& font_path, const QString& line1,
                            const QString& line2, int pixel_size, int weight) {
    const int id = preview_font_id(font_path);
    const QStringList families =
        id >= 0 ? QFontDatabase::applicationFontFamilies(id) : QStringList();
    QFont font = families.isEmpty() ? QApplication::font() : QFont(families.first());
    if (weight > 0) font.setVariableAxis(QFont::Tag("wght"), static_cast<float>(weight));
    font.setPixelSize(std::max(6, pixel_size));
    const QFontMetrics metrics(font);
    const int pad = xrkit::core::px(8);
    const bool two_lines = !line2.isEmpty();
    const int width = std::max(metrics.horizontalAdvance(line1),
                               two_lines ? metrics.horizontalAdvance(line2) : 0) + 2 * pad;
    const int height = (two_lines ? 2 : 1) * metrics.height() + (two_lines ? 3 : 2) * pad;
    QPixmap pixmap(std::max(1, width), std::max(1, height));
    pixmap.fill(QColor(QString::fromUtf8(xrkit::core::theme_color_current("surface"))));
    QPainter painter(&pixmap);
    painter.setFont(font);
    painter.setPen(QColor(QString::fromUtf8(xrkit::core::theme_color_current("text"))));
    painter.drawText(pad, pad + metrics.ascent(), line1);
    if (two_lines) {
        painter.setPen(QColor(QString::fromUtf8(xrkit::core::theme_color_current("text_dim"))));
        painter.drawText(pad, pad + metrics.height() + pad / 2 + metrics.ascent(), line2);
    }
    return pixmap;
}

QString font_preview_line(const QString& font_path, int which) {
    // 生成两行字体预览样本
    QString line = which == 0 ? xrkit::shell::tr_zh("汉化测试你好ABC") : xrkit::shell::tr_zh("Привет 世界 123");
    // 日语字体预览时将缺失的简体字替换为繁体字形。
    const efont::CjkFontCheck& check = font_check_of(font_path);
    if (check.state == efont::CjkFontState::Japanese) {
        QString replaced;
        for (const QChar ch : line) {
            const std::string key = QString(ch).toUtf8().toStdString();
            const auto it = check.fallbacks.find(key);
            replaced += it == check.fallbacks.end() ? QString(ch) : utf8(it->second);
        }
        line = replaced;
    }
    return line;
}

QString default_font_path(const QString& saved) {
    // ① 上次使用且仍然存在的字体
    if (!saved.isEmpty() && QFileInfo::exists(saved)) return QDir::toNativeSeparators(saved);
    // ② 优先 NotoSansSC，微软雅黑作为兜底。
    static const char* kNotoNames[] = {"NotoSansSC-Regular.otf", "NotoSansSC-Regular.ttf",
                                       "NotoSansSC-VF.otf", "NotoSansSC-VF.ttf",
                                       "NotoSansSC.ttf", "NotoSansSC.otf"};
    const auto first_in = [](const QString& dir, const char* const* names, size_t n) -> QString {
        for (size_t i = 0; i < n; ++i) {
            const QString cand = QDir(dir).filePath(QString::fromLatin1(names[i]));
            if (QFileInfo::exists(cand)) return cand;
        }
        return QString();
    };
    // 系统目录中先找 NotoSansSC，再找微软雅黑
    for (const std::string& raw_dir : efont::system_font_dirs()) {
        const QString dir = utf8(raw_dir);
        const QString noto = first_in(dir, kNotoNames, std::size(kNotoNames));
        if (!noto.isEmpty()) return QDir::toNativeSeparators(noto);
        for (const char* name : {"msyh.ttc", "msyh.ttf", "msyhl.ttc"}) {
            const QString cand = QDir(dir).filePath(QString::fromLatin1(name));
            if (QFileInfo::exists(cand)) return QDir::toNativeSeparators(cand);
        }
    }
    // ③ 程序目录中查找 NotoSansSC 或 msyh.ttf
    const QString local_dir = QString::fromStdString(xrkit::core::app_dir());
    const QString local_noto = first_in(local_dir, kNotoNames, std::size(kNotoNames));
    if (!local_noto.isEmpty()) return QDir::toNativeSeparators(local_noto);
    const QString local = QDir(local_dir).filePath(QStringLiteral("msyh.ttf"));
    if (QFileInfo::exists(local)) return QDir::toNativeSeparators(local);
    return QString();
}

QString font_family_name(const QString& font_path) {
    const QString trimmed = font_path.trimmed();
    if (trimmed.isEmpty()) return QString();
    const int id = QFontDatabase::addApplicationFont(trimmed);
    QString family;
    if (id >= 0) {
        const QStringList families = QFontDatabase::applicationFontFamilies(id);
        if (!families.isEmpty()) family = families.first();
        QFontDatabase::removeApplicationFont(id);   // 只是"问一下名字"，别把它留在应用字体表里
    }
    if (!family.isEmpty()) return family;
    // 回落：文件名主干（**绝不返回空串** —— `[font] name` 的意义就是"可读的身份"）
    const QString stem = QFileInfo(trimmed).completeBaseName();
    return stem.isEmpty() ? trimmed : stem;
}

QDialog* make_font_picker(QWidget* parent, const QString& current,
                          std::function<DialogStart()> start_judge,
                          std::function<void(const QString&)> on_picked,
                          std::function<void(const QString&)> on_problem) {
    auto* dialog = new QDialog(parent);
    dialog->setObjectName(QStringLiteral("font_picker"));
    dialog->setWindowTitle(xrkit::shell::tr_zh("选择字体文件"));
    dialog->resize(xrkit::core::px(900), xrkit::core::px(520));
    auto* outer = new QVBoxLayout(dialog);

    // 预览缩放（原来是页成员；现在**只属于这个对话框**）
    auto zoom = std::make_shared<double>(1.0);
    const auto preview_zoom = [zoom] {
        return *zoom;
    };
    const auto zoom_preview = [zoom](double delta) {
        double next = *zoom + delta;
        next = std::round(next * 10.0) / 10.0;   // 缩放档位取一位小数
        *zoom = next < 0.5 ? 0.5 : (next > 4.0 ? 4.0 : next);
    };
    const auto preview_pixel_size = [preview_zoom] {
        // 预览字号为 40 乘缩放，最小 12
        const int size = static_cast<int>(40.0 * preview_zoom());
        return size < 12 ? 12 : size;
    };

    // 过滤框：输入时刷新字体列表
    auto* bar = new QHBoxLayout;
    bar->addWidget(new QLabel(xrkit::shell::tr_zh("过滤："), dialog), 0);
    auto* keyword = new QLineEdit(dialog);
    keyword->setObjectName(QStringLiteral("font_picker_filter"));
    bar->addWidget(keyword, 1);
    outer->addLayout(bar);

    auto* body = new QHBoxLayout;
    auto* list = new QListWidget(dialog);
    list->setObjectName(QStringLiteral("font_picker_list"));
    body->addWidget(list, 3);
    auto* right = new QVBoxLayout;
    auto* zoom_row = new QHBoxLayout;
    zoom_row->addWidget(new QLabel(xrkit::shell::tr_zh("预览"), dialog), 0);
    zoom_row->addStretch(1);
    auto* zoom_out = new QPushButton(QStringLiteral("−"), dialog);
    zoom_out->setObjectName(QStringLiteral("font_picker_zoom_out"));
    zoom_out->setMaximumWidth(xrkit::core::px(40));
    auto* zoom_label = new QLabel(QStringLiteral("100%"), dialog);
    zoom_label->setObjectName(QStringLiteral("font_picker_zoom"));
    auto* zoom_in = new QPushButton(QStringLiteral("+"), dialog);
    zoom_in->setObjectName(QStringLiteral("font_picker_zoom_in"));
    zoom_in->setMaximumWidth(xrkit::core::px(40));
    zoom_row->addWidget(zoom_out, 0);
    zoom_row->addWidget(zoom_label, 0);
    zoom_row->addWidget(zoom_in, 0);
    right->addLayout(zoom_row);
    // 预览图随内容增长，放大后启用滚动条。
    auto* preview_scroll = new QScrollArea(dialog);
    preview_scroll->setObjectName(QStringLiteral("font_picker_preview_scroll"));
    // 预览标签按内容确定大小，不随视口拉伸。
    preview_scroll->setWidgetResizable(false);
    auto* preview = new QLabel;
    preview->setObjectName(QStringLiteral("font_picker_preview"));
    preview->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    preview_scroll->setWidget(preview);
    right->addWidget(preview_scroll, 1);
    auto* caption = new QLabel(dialog);
    caption->setObjectName(QStringLiteral("font_picker_caption"));
    caption->setWordWrap(true);
    right->addWidget(caption, 0);
    body->addLayout(right, 2);
    outer->addLayout(body, 1);

    // 状态符号图例
    auto* legend = new QLabel(dialog);
    legend->setObjectName(QStringLiteral("font_picker_legend"));
    legend->setText(xrkit::shell::tr_zh("图例: %1 · %2 · %3")
                        .arg(utf8(efont::cjk_state_mark(efont::CjkFontState::Ok)),
                             utf8(efont::cjk_state_mark(efont::CjkFontState::Missing)),
                             utf8(efont::cjk_state_mark(efont::CjkFontState::Unknown))));
    legend->setWordWrap(true);
    outer->addWidget(legend, 0);

    auto* buttons = new QHBoxLayout;
    auto* pick = new QPushButton(xrkit::shell::tr_zh("选择"), dialog);
    pick->setObjectName(QStringLiteral("font_picker_pick"));
    auto* browse_other = new QPushButton(xrkit::shell::tr_zh("浏览其他目录…"), dialog);
    browse_other->setObjectName(QStringLiteral("font_picker_browse"));
    auto* cancel = new QPushButton(xrkit::shell::tr_zh("取消"), dialog);
    cancel->setObjectName(QStringLiteral("font_picker_cancel"));
    buttons->addWidget(pick, 0);
    buttons->addWidget(browse_other, 0);
    buttons->addStretch(1);
    buttons->addWidget(cancel, 0);
    outer->addLayout(buttons);

    // 列表行显示文件名、目录和状态标记。
    const QStringList items = font_candidates(keyword->text(), current);
    const auto refill = [list, current](const QStringList& paths) {
        list->clear();
        for (const QString& path : paths) {
            const QString mark = font_mark_cached(path);   // 只读取缓存，后台分批计算
            auto* item = new QListWidgetItem(
                QStringLiteral("%1  [%2]  %3")
                    .arg(QFileInfo(path).fileName(), QFileInfo(path).absolutePath(), mark));
            item->setData(Qt::UserRole, path);
            list->addItem(item);
            if (path == current) list->setCurrentItem(item);
        }
    };
    refill(items);

    // 打开时不批量识别所有字体，只显示缓存标记，选中项按需计算。
    // 预览字号随缩放变化，图像随内容增长。
    const auto render_preview = [list, preview, caption, zoom_label, dialog, preview_zoom,
                                 preview_pixel_size] {
        QListWidgetItem* item = list->currentItem();
        zoom_label->setText(QStringLiteral("%1%").arg(static_cast<int>(preview_zoom() * 100)));
        if (item == nullptr) {
            preview->clear();
            caption->clear();
            return;
        }
        const QString path = item->data(Qt::UserRole).toString();
        // 字体名和四态标记，与列表标记使用同一引擎判据
        int font_id = preview_font_id(path);
        QStringList families;
        QString family = xrkit::shell::tr_zh("(解析失败)");
        if (font_id >= 0) {
            families = QFontDatabase::applicationFontFamilies(font_id);
            if (!families.isEmpty()) family = families.first();
        }
        const QString line1 = font_preview_line(path, 0);
        const QString line2 = font_preview_line(path, 1);
        const QPixmap pixmap =
            font_preview_pixmap(path, line1, line2, preview_pixel_size(), 0);
        preview->setPixmap(pixmap);
        preview->adjustSize();
        // 标题显示文件名、字体名和四态标记
        QString text =
            QStringLiteral("%1  [%2]  %3").arg(QFileInfo(path).fileName(), family,
                                               font_mark_of(path));
        const efont::CjkFontCheck& check = font_check_of(path);
        if (check.state == efont::CjkFontState::Japanese && !check.fallbacks.empty()) {
            QStringList pairs;
            for (const auto& [from, to] : check.fallbacks) {
                pairs << QStringLiteral("%1→%2").arg(utf8(from), utf8(to));
            }
            text += xrkit::shell::tr_zh("（缺 %1 个简体字，预览已用繁体字形显示：%2）")
                        .arg(check.fallbacks.size())
                        .arg(pairs.join(QStringLiteral("、")));
        }
        caption->setText(text);
    };

    const auto accept_path = [dialog, on_picked, on_problem](const QString& path) {
        if (path.isEmpty()) return;
        if (on_picked != nullptr) on_picked(path);
        if (on_problem != nullptr) on_problem(QString());
        dialog->accept();
    };

    QObject::connect(keyword, &QLineEdit::textChanged, dialog,
                     [list, refill, current](const QString& text) {
                         refill(font_candidates(text, current));
                     });
    QObject::connect(list, &QListWidget::currentItemChanged, dialog,
                     [render_preview](QListWidgetItem*, QListWidgetItem*) { render_preview(); });
    // 双击列表项等同于选择
    QObject::connect(list, &QListWidget::itemDoubleClicked, dialog,
                     [pick](QListWidgetItem*) { pick->click(); });
    QObject::connect(zoom_out, &QPushButton::clicked, dialog, [zoom_preview, render_preview] {
        zoom_preview(-0.5);
        render_preview();
    });
    QObject::connect(zoom_in, &QPushButton::clicked, dialog, [zoom_preview, render_preview] {
        zoom_preview(0.5);
        render_preview();
    });
    QObject::connect(pick, &QPushButton::clicked, dialog, [list, accept_path] {
        QListWidgetItem* item = list->currentItem();
        if (item == nullptr) return;
        accept_path(item->data(Qt::UserRole).toString());
    });
    QObject::connect(browse_other, &QPushButton::clicked, dialog,
                     [dialog, accept_path, start_judge, current] {
                         // 起点由页面判据或当前字体路径计算，不写死系统字体目录。
                         const DialogStart spec = start_judge != nullptr
                                                      ? start_judge()
                                                      : dialog_start_for_input_file(
                                                            current, QStringList());
                         const QString start = resolve_dialog_start(spec);
                         const QString picked = QFileDialog::getOpenFileName(
                             dialog, xrkit::shell::tr_zh("选择字体文件"), start,
                             xrkit::shell::tr_zh("字体文件 (*.ttf *.ttc *.otf)"));
                         accept_path(picked);   // 浏览其他目录同样视为选择
                     });
    QObject::connect(cancel, &QPushButton::clicked, dialog, [dialog] { dialog->reject(); });

    // 预览延后到事件循环执行，避免构造期同步解析字体。
    QTimer::singleShot(0, dialog, render_preview);
    return dialog;
}

}  // namespace xrkit::shell
