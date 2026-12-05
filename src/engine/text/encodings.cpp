// 源/目标编码表的唯一实现。源侧不包含 ascii，目标侧额外包含 ascii。
// big5、shift_jis、euc-kr 同时出现在源和目标列表中。

#include "xrkit/engine/text/encodings.h"

#include "xrkit/engine/text/encoding.h"

namespace xrkit::engine::text {

const std::vector<std::string>& manual_encodings() {
    static const std::vector<std::string> table = {
        kUtf8,       kWindows1251, kWindows1252, kGb18030, kGbk,     kGb2312,
        kBig5,       kShiftJis,    kEucKr,       kLatin1,
        // utf-16/32 六族支持严格编码和有损编码。
        kUtf16,      kUtf16Le,     kUtf16Be,     kUtf32,   kUtf32Le, kUtf32Be};
    return table;
}

const std::vector<std::string>& target_only_encodings() {
    // 目标侧额外支持 ascii。
    static const std::vector<std::string> table = {kAscii};
    return table;
}

}  // namespace xrkit::engine::text
