#pragma once

#include <QMenu>
#include <QObject>

#include "xrkit/engine/plugin/registry.h"

namespace xrkit::shell {

int append_registry_context_items(QMenu* menu, xrkit::plugin::Registry* registry,
                                 const std::string& host_page_id,
                                 const xrkit::plugin::Context& context, QObject* owner);

}  // namespace xrkit::shell
