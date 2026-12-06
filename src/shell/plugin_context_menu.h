#pragma once
// 将注册表中的 context 命令追加到右键菜单。
// 菜单顺序为原有项、分隔符、插件项；按当次 context 判定 when。
// 没有插件项时不添加分隔符；回调异常进入 registration_errors。
// 内置页面和插件页面共用这一份实现。

#include <QMenu>
#include <QObject>

#include "xrkit/engine/plugin/registry.h"

namespace xrkit::shell {

int append_registry_context_items(QMenu* menu, xrkit::plugin::Registry* registry,
                                 const std::string& host_page_id,
                                 const xrkit::plugin::Context& context, QObject* owner);

}  // namespace xrkit::shell
