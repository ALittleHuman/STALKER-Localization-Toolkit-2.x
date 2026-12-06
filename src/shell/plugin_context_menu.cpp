// 将注册表中的 context 项追加到右键菜单，内置页面与插件页面共用。

#include "plugin_context_menu.h"

#include <QAction>
#include <QString>

namespace xrkit::shell {

int append_registry_context_items(QMenu* menu, xrkit::plugin::Registry* registry,
                                 const std::string& host_page_id,
                                 const xrkit::plugin::Context& context, QObject* owner) {
    if (menu == nullptr || registry == nullptr) return 0;
    const std::vector<const xrkit::plugin::CommandReg*> items =
        registry->menu_items_for(host_page_id, "context", context);
    if (items.empty()) return 0;   // 没有插件项时不添加分隔符
    if (!menu->actions().isEmpty()) menu->addSeparator();
    QObject* connect_owner = owner != nullptr ? owner : menu;
    int added = 0;
    for (const xrkit::plugin::CommandReg* command : items) {
        if (command == nullptr) continue;
        const std::string plugin = command->plugin;
        const std::string label = command->label;
        const xrkit::plugin::CommandHandler handler = command->handler;
        QAction* action = menu->addAction(QString::fromStdString(label));
        action->setObjectName(QStringLiteral("plugin_ctx_") +
                              QString::fromStdString(command->id));
        QObject::connect(action, &QAction::triggered, connect_owner,
                         [registry, plugin, label, handler] {
                             registry->invoke(plugin, label, handler);
                         });
        ++added;
    }
    return added;
}

}  // namespace xrkit::shell
