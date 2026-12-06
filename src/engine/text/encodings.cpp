// 源编码和目标编码的共用表。
// 源编码列表不包含 ascii，因为自动检测不会猜 ascii；目标编码列表额外提供 ascii。

#include "xrkit/engine/text/encodings.h"

#include "xrkit/engine/text/encoding.h"

namespace xrkit::engine::text {

const std::vector<std::string>& manual_encodings() {
    static const std::vector<std::string> table = {
        kUtf8,       kWindows1251, kWindows1252, kGb18030, kGbk,     kGb2312,
        kBig5,       kShiftJis,    kEucKr,       kLatin1,
        // UTF-16/32 六种字节序均支持有损编解码。
        kUtf16,      kUtf16Le,     kUtf16Be,     kUtf32,   kUtf32Le, kUtf32Be};
    return table;
}

const std::vector<std::string>& target_only_encodings() {
    // 目标编码额外支持 ascii。
    static const std::vector<std::string> table = {kAscii};
    return table;
}

}  // namespace xrkit::engine::text
