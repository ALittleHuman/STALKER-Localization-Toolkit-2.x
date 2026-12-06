#pragma once
// 路径分量（段）的名字合法性检查，解析、落盘和建树共用这一份规则。
//
// 控制字符（含 NUL）会被 Win32 路径 API 截断；Windows 保留设备名（CON、NUL、COM1 等）
// 写入时会被设备吞掉。两种情况都拒绝并返回明确理由。
// 名字长度上限不在这里处理，由调用方分别检查。

#include <string>

#include "xrkit/core/atomic_write.h"   // core::is_windows_reserved_name

namespace xrkit::engine::fs::name_check {

// 段里有没有控制字符（< 0x20 或 0x7f）。UTF-8 多字节（≥0x80）**不算**控制字符。
inline bool has_control_bytes(const std::string& seg) {
    for (char ch : seg) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F) return true;
    }
    return false;
}

inline bool is_reserved_device_name(const std::string& seg) {
    return xrkit::core::is_windows_reserved_name(seg);
}

// 段名归一化：Windows 会忽略段尾的点和空格，只剥尾部。
inline std::string normalize_segment(std::string seg) {
    std::size_t end = seg.size();
    while (end > 0 && (seg[end - 1] == '.' || seg[end - 1] == ' ')) --end;
    seg.resize(end);
    return seg;
}

// 空串表示合法；否则返回可直接展示的拒绝原因。
inline std::string segment_reject_reason(const std::string& seg) {
    if (seg.empty()) return std::string();   // 空段由调用方按各自口径处理（丢 or 拒）
    if (has_control_bytes(seg)) {
        return "分段含控制字符（含 NUL）：" + seg +
               " —— Win32 会在 NUL 处截断路径，落点会跑到别处";
    }
    if (is_reserved_device_name(seg)) {
        return "分段是 Windows 保留设备名：" + seg +
               " —— 对它写入会被设备吃掉（数据静默丢失）";
    }
    return std::string();
}

}  // namespace xrkit::engine::fs::name_check
