#include "xrkit/engine/plugin/loader.h"

// P2b：唯一入口把 `.py`（新契约）拉进来 —— 命名判据与加载实现都在 py_host。
#include "xrkit/engine/plugin/py_host.h"

#include <string>
#include <vector>


namespace xrkit::plugin {

std::vector<RegistrationError> load_all_plugins_from_dir(const std::string& dir, Registry& registry) {
    return load_python_plugins_from_dir(dir, registry);
}

}  // namespace xrkit::plugin
