#include "xrkit/core/case_fold.h"
#include "xrkit/engine/fs/db.h"
#include "xrkit/engine/fs/untrusted_limits.h"   // 统一的不可信输入上限

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <unordered_map>

#include "minilzo.h"

#include "xrkit/core/path.h"
#include "xrkit/engine/fs/lzhuf.h"
#include "xrkit/engine/plugin/registry.h"

namespace xrkit::engine::fs {
namespace {

#include "cp1251_tables.inc"

constexpr uint32_t kScramblerMul = 0x8088405u;
// 取值来自 untrusted_limits.h 的统一上限。
constexpr uint64_t kMaxDecompressBytes = XRKIT_DB_MAX_ENTRY_DECOMPRESS_BYTES;
constexpr uint64_t kMaxLzoRatio = 1024;

std::string cp1251_to_utf8(const uint8_t* p, size_t n) {
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        uint32_t cp = p[i];
        if (cp >= 0x80) cp = kCp1251ToUnicode[cp - 0x80];
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

// 反向表：Unicode 码点 → cp1251 字节（未定义码位不参与）
const std::array<int16_t, 0x10000>& unicode_to_cp1251() {
    static const std::array<int16_t, 0x10000> table = [] {
        std::array<int16_t, 0x10000> t{};
        t.fill(-1);
        for (int b = 0; b < 128; ++b) t[static_cast<size_t>(b)] = static_cast<int16_t>(b);
        for (int i = 0; i < 128; ++i) {
            const uint16_t cp = kCp1251ToUnicode[i];
            if (cp == 0xFFFD) continue;  // 未定义字节不参与编码
            t[cp] = static_cast<int16_t>(0x80 + i);
        }
        return t;
    }();
    return table;
}

// 不可表示的码位逐码位替换为 ?，不能截断。
// 返回值表示是否发生了替换。
bool utf8_to_cp1251(const std::string& s, std::vector<uint8_t>& out) {
    const auto& rev = unicode_to_cp1251();
    bool lossy = false;
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0;
        size_t len = 1;
        bool ok = true;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= s.size() || (static_cast<uint8_t>(s[i + 1]) & 0xC0) != 0x80) {
                ok = false;
            } else {
                cp = ((c & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
                if (cp < 0x80) ok = false;   // overlong
                len = 2;
            }
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= s.size() ||
                (static_cast<uint8_t>(s[i + 1]) & 0xC0) != 0x80 ||
                (static_cast<uint8_t>(s[i + 2]) & 0xC0) != 0x80) {
                ok = false;
            } else {
                cp = ((c & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) |
                     (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
                if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) ok = false;
                len = 3;
            }
        } else {
            ok = false;
        }
        if (!ok || cp >= 0x10000 || rev[cp] < 0) {
            out.push_back('?');  // 不可表示时替换，不截断
            lossy = true;
            i += len;
            continue;
        }
        out.push_back(static_cast<uint8_t>(rev[cp]));
        i += len;
    }
    return !lossy;
}

std::string normalize_path(std::string s) {
    for (char& ch : s) {
        if (ch == '\\') ch = '/';
    }
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

// ── 小端读取 ─────────────────────────────────────────────────────────
uint16_t rd16(const std::vector<uint8_t>& d, size_t p) {
    return static_cast<uint16_t>(d[p] | (d[p + 1] << 8));
}
uint32_t rd32(const std::vector<uint8_t>& d, size_t p) {
    return static_cast<uint32_t>(d[p]) | (static_cast<uint32_t>(d[p + 1]) << 8) |
           (static_cast<uint32_t>(d[p + 2]) << 16) | (static_cast<uint32_t>(d[p + 3]) << 24);
}
void put16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
}
void put32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}

// ── Scrambler（2947ru / 2947ww）──────────────────────────────────────
class Scrambler {
public:
    Scrambler(uint32_t seed, uint32_t s0, int mult) : seed_(seed) {
        for (int i = 0; i < 256; ++i) enc_[i] = static_cast<uint8_t>(i);
        uint32_t s = s0;
        for (int k = 0; k < mult * 256; ++k) {
            uint32_t a = 0;
            uint32_t b = 0;
            s = 1 + s * kScramblerMul;
            a = (s >> 24) & 0xFF;
            while (true) {
                s = 1 + s * kScramblerMul;
                b = (s >> 24) & 0xFF;
                if (a != b) break;
            }
            std::swap(enc_[a], enc_[b]);
        }
        for (int i = 0; i < 256; ++i) dec_[enc_[i]] = static_cast<uint8_t>(i);
    }

    std::vector<uint8_t> encrypt(const std::vector<uint8_t>& data) const {
        uint32_t s = seed_;
        std::vector<uint8_t> r(data.size());
        for (size_t i = 0; i < data.size(); ++i) {
            s = 1 + s * kScramblerMul;
            r[i] = static_cast<uint8_t>(enc_[data[i]] ^ ((s >> 24) & 0xFF));
        }
        return r;
    }

    std::vector<uint8_t> decrypt(const std::vector<uint8_t>& data) const {
        uint32_t s = seed_;
        std::vector<uint8_t> r(data.size());
        for (size_t i = 0; i < data.size(); ++i) {
            s = 1 + s * kScramblerMul;
            r[i] = dec_[data[i] ^ ((s >> 24) & 0xFF)];
        }
        return r;
    }

private:
    uint32_t seed_;
    uint8_t enc_[256] = {};
    uint8_t dec_[256] = {};
};

const Scrambler* scrambler_for(DbFormat f) {
    static const Scrambler ru(0x131A9D3u, 0x1329436u, 8);
    static const Scrambler ww(0x16EB2EBu, 0x5BBC4Bu, 4);
    if (f == DbFormat::Ru2947) return &ru;
    if (f == DbFormat::Ww2947) return &ww;
    return nullptr;
}

// ── 条目解析（六格式）────────────────────────────────────────────────
std::vector<DbEntry> parse_xdb(const std::vector<uint8_t>& d) {
    std::vector<DbEntry> out;
    size_t p = 0;
    while (p + 2 <= d.size()) {
        const uint16_t nf = rd16(d, p);
        if (nf < 16) break;  // 条目头长度不足，结束解析
        p += 2;
        const size_t nl = nf - 16;  // 名字长度 = 总长度 - 固定字段
        if (p + 12 + nl + 4 > d.size()) break;
        DbEntry e;
        e.size_real = rd32(d, p);
        e.size_comp = rd32(d, p + 4);
        e.crc = rd32(d, p + 8);
        p += 12;
        e.path = normalize_path(cp1251_to_utf8(d.data() + p, nl));
        p += nl;
        e.offset = rd32(d, p);
        p += 4;
        e.is_dir = (e.offset == 0 && e.size_real == 0 && e.size_comp == 0);
        // 文件条目的 offset 不能为 0；解析阶段标记为 malformed。
        if (!e.is_dir && e.offset == 0) e.malformed = true;
        out.push_back(std::move(e));
    }
    return out;
}

// null 系：name\0 + nf 个 u32
std::vector<std::pair<std::string, std::vector<uint32_t>>> parse_null(const std::vector<uint8_t>& d,
                                                                     int nf) {
    std::vector<std::pair<std::string, std::vector<uint32_t>>> out;
    size_t p = 0;
    while (p < d.size()) {
        size_t n = p;
        while (n < d.size() && d[n] != 0) ++n;
        if (n >= d.size()) break;
        std::string nm = normalize_path(cp1251_to_utf8(d.data() + p, n - p));
        p = n + 1;
        if (p + static_cast<size_t>(nf) * 4 > d.size()) break;
        std::vector<uint32_t> fs(static_cast<size_t>(nf));
        for (int i = 0; i < nf; ++i) fs[static_cast<size_t>(i)] = rd32(d, p + static_cast<size_t>(i) * 4);
        p += static_cast<size_t>(nf) * 4;
        out.emplace_back(std::move(nm), std::move(fs));
    }
    return out;
}

// null 系格式的字段索引基于“名字 + 字段”元组；本实现把名字拆出后，
// 调用方传入的是纯字段下标。
std::vector<DbEntry> fmt_null(const std::vector<uint8_t>& d, int nf, int off_i, int sr_i, int sc_i,
                              int dir_i) {
    std::vector<DbEntry> out;
    for (auto& kv : parse_null(d, nf)) {
        const size_t n = kv.second.size();
        if (off_i < 0 || sr_i < 0 || sc_i < 0 || dir_i < 0 ||
            static_cast<size_t>(off_i) >= n || static_cast<size_t>(sr_i) >= n ||
            static_cast<size_t>(sc_i) >= n || static_cast<size_t>(dir_i) >= n) {
            continue;  // 畸形条目：跳过，绝不越界读
        }
        DbEntry e;
        e.path = kv.first;
        e.offset = kv.second[static_cast<size_t>(off_i)];
        e.size_real = kv.second[static_cast<size_t>(sr_i)];
        e.size_comp = kv.second[static_cast<size_t>(sc_i)];
        e.crc = 0;
        e.is_dir = (kv.second[static_cast<size_t>(dir_i)] == 0);
        // 目录标志等于 offset 为 0；目录的 size 字段也必须为 0。
        if (e.is_dir && (e.offset != 0 || e.size_real != 0 || e.size_comp != 0)) {
            e.malformed = true;
        }
        out.push_back(std::move(e));
    }
    return out;
}

std::vector<DbEntry> fmt_11xx(const std::vector<uint8_t>& d) {
    std::vector<DbEntry> out;
    for (auto& kv : parse_null(d, 3)) {  // (name, uncompressed, offset, size)
        DbEntry e;
        e.path = kv.first;
        const uint32_t uncomp = kv.second[0];
        e.offset = kv.second[1];
        const uint32_t sz = kv.second[2];
        e.size_real = uncomp ? sz : 0;
        e.size_comp = sz;
        e.crc = 0;
        e.is_dir = (e.offset == 0);
        e.use_lzhuf = (uncomp == 0);
        // 11xx 的目录必须同时满足 offset==0 和 size==0。
        if (e.is_dir && (e.size_comp != 0 || e.size_real != 0)) {
            e.malformed = true;
        }
        out.push_back(std::move(e));
    }
    return out;
}

std::vector<DbEntry> parse_format(const std::vector<uint8_t>& d, DbFormat f) {
    switch (f) {
        case DbFormat::Xdb:
        case DbFormat::Ru2947:
        case DbFormat::Ww2947: return parse_xdb(d);
        case DbFormat::F2945: return fmt_null(d, 4, 1, 2, 3, 1);
        case DbFormat::F2215: return fmt_null(d, 3, 0, 1, 2, 0);
        case DbFormat::F11xx: return fmt_11xx(d);
        case DbFormat::Unknown: break;
    }
    return {};
}

// 自洽性检查：显式传入文件大小，目录条目也必须满足 offset/size 约束。
bool entries_fit_size(uint64_t file_size, const std::vector<DbEntry>& entries) {
    for (const DbEntry& e : entries) {
        if (e.malformed) return false;
        if (e.is_dir) {
            if (e.offset != 0 || e.size_real != 0 || e.size_comp != 0) return false;
            continue;
        }
        if (e.path.empty()) return false;
        for (char c : e.path) {
            if (static_cast<unsigned char>(c) < 32) return false;
        }
        const uint64_t sc = e.size_comp;
        if (e.offset == 0 || e.offset + sc > file_size) return false;
        if (e.size_comp != 0 && e.size_real > sc * kMaxLzoRatio) return false;
    }
    return true;
}

bool entries_self_consistent_size(uint64_t file_size, const std::vector<DbEntry>& entries) {
    if (entries.empty()) return false;
    if (!entries_fit_size(file_size, entries)) return false;
    return std::any_of(entries.begin(), entries.end(), [](const DbEntry& e) { return !e.is_dir; });
}

bool entries_self_consistent(const std::vector<uint8_t>& raw,
                             const std::vector<DbEntry>& entries) {
    return entries_self_consistent_size(raw.size(), entries);
}

// ── HEADER 块校验（fmt 已知时不要求 ASCII）───────────────────────────
bool validate_header(const std::vector<uint8_t>& hdr, bool comp, DbFormat fmt,
                     std::vector<DbEntry>& out) {
    const bool strict = (fmt == DbFormat::Unknown);
    const DbFormat candidates[6] = {DbFormat::Xdb,    DbFormat::Ru2947, DbFormat::Ww2947,
                                    DbFormat::F2945,  DbFormat::F2215,  DbFormat::F11xx};
    const int count = strict ? 6 : 1;
    for (int ci = 0; ci < count; ++ci) {
        const DbFormat f = strict ? candidates[ci] : fmt;
        std::vector<uint8_t> data = hdr;
        const Scrambler* sc = scrambler_for(f);
        std::string err;
        if (comp) {
            if (sc) data = sc->decrypt(data);
            std::vector<uint8_t> plain;
            if (!lzhuf_decode(data.data(), data.size(), plain, err)) continue;
            data = std::move(plain);
        } else if (sc) {
            data = sc->decrypt(data);
        }
        std::vector<DbEntry> entries = parse_format(data, f);
        if (entries.empty()) continue;
        for (const DbEntry& e : entries) {
            if (e.is_dir) continue;
            if (e.size_real >= 2000000000ull) continue;
            const std::string& p = e.path;
            if (p.size() < 1) continue;
            bool ctrl = false;
            for (char c : p) {
                if (static_cast<unsigned char>(c) < 32) ctrl = true;
            }
            if (ctrl) continue;
            if (strict) {
                // 条目名可以是 ASCII 字母或 cp1251 字母（含俄文字母）。
                const size_t lim = std::min<size_t>(8, p.size());
                bool has_letter = false;
                for (size_t i = 0; i < lim; ++i) {
                    const unsigned char ch = static_cast<unsigned char>(p[i]);
                    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch >= 0xC0 ||
                        ch == 0xA8 || ch == 0xB8) {
                        has_letter = true;
                        break;
                    }
                }
                if (!has_letter) continue;
            }
            out = std::move(entries);
            return true;
        }
    }
    return false;
}

// ── chunk 扫描（结构自洽优先）────────────────────────────────────────
struct Chunks {
    bool has_data = false;
    bool has_header = false;
    bool comp = false;
    std::vector<uint8_t> header;
};

bool read_chunks(const std::vector<uint8_t>& raw, DbFormat fmt, Chunks& out) {
    std::vector<uint8_t> fallback;
    bool fallback_comp = false;
    bool has_fallback = false;

    size_t pos = 0;
    while (pos + 8 <= raw.size()) {
        const uint32_t rid = rd32(raw, pos);
        const uint32_t sz = rd32(raw, pos + 4);
        const uint32_t cid = rid & 0x7FFFFFFFu;
        // 检查块头时同时计入 pos 和块大小，避免越界读取或 32 位窄化。
        if (cid <= 1 && pos + 8ull + sz <= raw.size() && sz > 0) {
            const bool comp = (rid & 0x80800000u) != 0;
            const size_t data_begin = pos + 8;
            const size_t data_end = data_begin + sz;
            std::vector<uint8_t> data(raw.begin() + static_cast<std::ptrdiff_t>(data_begin),
                                      raw.begin() + static_cast<std::ptrdiff_t>(data_end));
            if (cid == 0) {
                if (!out.has_data) {
                    out.has_data = true;
                    out.comp = comp;
                }
            } else {
                std::vector<DbEntry> entries;
                if (validate_header(data, comp, fmt, entries)) {
                    if (entries_self_consistent(raw, entries)) {
                        out.has_header = true;
                        out.comp = comp;
                        out.header = std::move(data);
                    } else if (!has_fallback) {
                        has_fallback = true;
                        fallback = std::move(data);
                        fallback_comp = comp;
                    }
                    if (out.has_data && out.has_header) return true;
                }
            }
            pos += 8 + sz;
        } else {
            pos += 1;  // 逐字节回退：非 8 字节对齐的数据也要能认出来
        }
        if (pos > raw.size() - 8) break;
    }
    if (!out.has_header && has_fallback) {
        out.has_header = true;
        out.comp = fallback_comp;
        out.header = std::move(fallback);
    }
    return out.has_header;
}

uint32_t le32_at(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// HEADER 表的合理上界：真档案的条目表是 MB 级；超过这个数说明要么不是标准块结构、
// 要么是坏值 ⇒ 退回整文件读（绝不为一个 4 GB 的假 sz 分配内存）。
constexpr uint64_t kMaxSeekHeaderBytes = XRKIT_DB_MAX_SEEK_HEADER_BYTES;   // 统一上限
// "找块链起点"的探测窗口与次数上限（**有界**，绝不退化成扫全文件）
constexpr uint64_t kStartProbeBytes = 4ull * 1024 * 1024;
constexpr int kMaxStartProbes = 64;

// 一个块头是否合法（与 `read_chunks` 同一判据）
bool chunk_head_at(const uint8_t* p, uint64_t remain, uint32_t& rid, uint32_t& sz) {
    rid = le32_at(p);
    sz = le32_at(p + 4);
    const uint32_t cid = rid & 0x7FFFFFFFu;
    return cid <= 1 && sz > 0 && 8ull + sz <= remain;
}

bool walk_chain_from(std::ifstream& in, uint64_t file_size, uint64_t start,
                     std::vector<uint8_t>& header, bool& comp) {
    uint64_t pos = start;
    while (pos + 8 <= file_size) {
        in.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
        uint8_t head[8] = {};
        in.read(reinterpret_cast<char*>(head), 8);
        if (in.gcount() != 8) return false;
        uint32_t rid = 0;
        uint32_t sz = 0;
        if (!chunk_head_at(head, file_size - pos, rid, sz)) return false;
        if ((rid & 0x7FFFFFFFu) == 1) {
            if (sz > kMaxSeekHeaderBytes) return false;
            std::vector<uint8_t> data(static_cast<size_t>(sz));
            in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(sz));
            if (in.gcount() != static_cast<std::streamsize>(sz)) return false;
            header = std::move(data);
            comp = (rid & 0x80800000u) != 0;   // 与 `read_chunks` 同一处取 comp 位
            return true;
        }
        pos += 8ull + sz;   // DATA 块：整块跳过（这正是省掉 8 s 的地方）
    }
    return false;
}

bool seek_header_chunk(std::ifstream& in, uint64_t file_size, std::vector<uint8_t>& header,
                       bool& comp) {
    // ① 标准档案：第一个块头就在文件开头 ⇒ 直接走链，一个多余字节都不读
    if (walk_chain_from(in, file_size, 0, header, comp)) return true;

    const uint64_t probe = std::min<uint64_t>(file_size, kStartProbeBytes);
    std::vector<uint8_t> win(static_cast<size_t>(probe));
    in.clear();
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(win.data()), static_cast<std::streamsize>(probe));
    const size_t got = static_cast<size_t>(in.gcount());
    int tries = 0;
    for (size_t p = 1; p + 8 <= got; ++p) {
        uint32_t rid = 0;
        uint32_t sz = 0;
        if (!chunk_head_at(win.data() + p, file_size - p, rid, sz)) continue;
        if (++tries > kMaxStartProbes) return false;
        if (walk_chain_from(in, file_size, p, header, comp)) return true;
    }
    return false;
}

}  // namespace

// ── 公开接口 ─────────────────────────────────────────────────────────
const char* db_format_key(DbFormat f) {
    switch (f) {
        case DbFormat::Xdb: return "xdb";
        case DbFormat::Ru2947: return "2947ru";
        case DbFormat::Ww2947: return "2947ww";
        case DbFormat::F2945: return "2945";
        case DbFormat::F2215: return "2215";
        case DbFormat::F11xx: return "11xx";
        case DbFormat::Unknown: break;
    }
    return "unknown";
}

const char* db_format_name(DbFormat f) {
    switch (f) {
        case DbFormat::Xdb: return "XDB (CS/CoP)";
        case DbFormat::Ru2947: return "2947RU (SoC RUS)";
        case DbFormat::Ww2947: return "2947WW (SoC WW)";
        case DbFormat::F2945: return "2945 (Builds 2571-2945)";
        case DbFormat::F2215: return "2215 (Builds 1482-2232)";
        case DbFormat::F11xx: return "11xx (Builds 1096-1472)";
        case DbFormat::Unknown: break;
    }
    return "unknown";
}

std::optional<DbFormat> db_format_from_any(const std::string& name_or_key) {
    const DbFormat all[6] = {DbFormat::Xdb,   DbFormat::Ru2947, DbFormat::Ww2947,
                             DbFormat::F2945, DbFormat::F2215,  DbFormat::F11xx};
    for (DbFormat f : all) {
        if (name_or_key == db_format_key(f) || name_or_key == db_format_name(f)) return f;
    }
    return std::nullopt;
}

DbList unpack_db(const std::vector<uint8_t>& raw, DbFormat fmt) {
    DbList res;
    const auto t0 = std::chrono::steady_clock::now();
    res.format = fmt;
    if (fmt == DbFormat::Unknown) {
        res.error = "未知 DB 格式";
        return res;
    }
    Chunks chunks;
    if (!read_chunks(raw, fmt, chunks)) {
        res.error = "找不到可解析的 HEADER 块";
        return res;
    }
    std::vector<uint8_t> data = chunks.header;
    const Scrambler* sc = scrambler_for(fmt);
    if (chunks.comp) {
        if (sc) data = sc->decrypt(data);
        std::vector<uint8_t> plain;
        std::string err;
        if (!lzhuf_decode(data.data(), data.size(), plain, err)) {
            res.error = "HEADER 解压失败：" + err;
            return res;
        }
        data = std::move(plain);
    } else if (sc) {
        data = sc->decrypt(data);
    }
    res.entries = parse_format(data, fmt);
    // 显式指定格式时也要拒绝畸形条目。
    for (const DbEntry& e : res.entries) {
        if (e.malformed) {
            res.error = "条目表畸形：目录条目字段自相矛盾（或文件条目 offset==0）—— 条目「" +
                        e.path + "」offset=" + std::to_string(e.offset) + " size=" +
                        std::to_string(e.size_comp) + " is_dir=" + (e.is_dir ? "1" : "0");
            return res;
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.ok = true;
    return res;
}

std::optional<DbFormat> auto_detect(const std::vector<uint8_t>& raw) {
    const DbFormat all[6] = {DbFormat::Xdb,   DbFormat::Ru2947, DbFormat::Ww2947,
                             DbFormat::F2945, DbFormat::F2215,  DbFormat::F11xx};
    std::vector<DbFormat> hits;
    for (DbFormat f : all) {
        const DbList r = unpack_db(raw, f);
        if (r.ok && entries_self_consistent(raw, r.entries)) hits.push_back(f);
    }
    if (hits.size() == 1) return hits[0];
    return std::nullopt;
}

namespace {

// 解码一段"已经是这一条的原始字节"的缓冲（`p` 指向文件里 `entry.offset` 处，`n` 是可读长度）。
// 内存版（整包在内存）与 seek 版（只读了那一段）**共用这一份** —— 两条路的产物必须逐值一致。
DbExtract decode_entry_bytes(const uint8_t* p, size_t n, const DbEntry& entry) {
    DbExtract res;
    if (entry.use_lzhuf) {
        if (entry.size_comp > n) {
            res.error = "偏移越界";
            return res;
        }
        std::string err;
        if (!lzhuf_decode(p, static_cast<size_t>(entry.size_comp), res.data, err)) {
            res.error = "LZHUF 解压失败：" + err;
            return res;
        }
        res.ok = true;
        return res;
    }

    const uint64_t sc = entry.size_comp ? entry.size_comp : entry.size_real;
    if (sc > n) {
        res.error = "偏移越界";
        return res;
    }
    if (sc == entry.size_real) {
        res.data.assign(p, p + sc);
        res.ok = true;
        return res;
    }

    // 解压前检查解压上限和压缩比上限。
    if (entry.size_real > kMaxDecompressBytes ||
        (sc > 0 && entry.size_real > sc * kMaxLzoRatio)) {
        res.error = "超过解压上限或压缩比上限（拒绝分配内存）";
        return res;
    }
    static std::once_flag lzo_once;
    static bool lzo_ok = false;
    std::call_once(lzo_once, [] { lzo_ok = (lzo_init() == LZO_E_OK); });
    if (!lzo_ok) {
        res.error = "lzo_init 失败";
        return res;
    }
    res.data.resize(static_cast<size_t>(entry.size_real));
    lzo_uint out_len = static_cast<lzo_uint>(res.data.size());
    const int rc = lzo1x_decompress_safe(p, static_cast<lzo_uint>(sc), res.data.data(), &out_len,
                                         nullptr);
    if (rc != LZO_E_OK) {
        res.error = "lzo 解压失败（code=" + std::to_string(rc) + "）";
        res.data.clear();
        return res;
    }
    res.data.resize(out_len);
    res.ok = true;
    return res;
}

// 这一条需要从文件里取的字节数（= 解码真正会读到的那一段）
uint64_t entry_read_bytes(const DbEntry& entry) {
    if (entry.use_lzhuf) return entry.size_comp;
    return entry.size_comp ? entry.size_comp : entry.size_real;
}

}  // namespace

DbExtract extract_entry(const std::vector<uint8_t>& raw, const DbEntry& entry) {
    DbExtract res;
    if (entry.is_dir) {
        res.error = "该条目是目录";
        return res;
    }
    const uint64_t sc = entry_read_bytes(entry);
    if (entry.offset > raw.size() || sc > raw.size() - entry.offset) {
        res.error = "偏移越界";
        return res;
    }
    return decode_entry_bytes(raw.data() + entry.offset, static_cast<size_t>(sc), entry);
}

DbListing list_db_seek(const std::string& path, std::optional<DbFormat> db_fallback,
                       const xrkit::plugin::Registry* registry) {
    // list_db_seek 是内层原语，不在这里清理解密临时文件；
    // 由外层操作在批处理结束后统一清理。
    DbListing res;
    const auto t0 = std::chrono::steady_clock::now();
    const auto stamp = [&res, t0]() {
        res.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                   t0)
                             .count();
    };

    std::error_code ec;
    // CLI 与 GUI 共用解密闸门；没有解密器命中时直接使用原路径。
    const xrkit::plugin::DecryptGateResult gate = xrkit::plugin::gate_active_read(path, registry);
    if (!gate.ok) {
        res.error = gate.error;
        stamp();
        return res;
    }
    const std::string& source = gate.used_plugin ? gate.path : path;
    // 返回条目偏移所属的文件；解密后必须使用这个路径。
    res.read_path = source;
    const auto bytes = std::filesystem::file_size(xrkit::core::path_from_utf8(source), ec);
    if (ec) {
        res.error = "读不出文件：" + source;
        stamp();
        return res;
    }
    res.file_size = static_cast<uint64_t>(bytes);
    if (res.file_size == 0) {
        res.error = "文件是空的：" + source;
        stamp();
        return res;
    }

    std::ifstream in(xrkit::core::path_from_utf8(source), std::ios::binary);
    if (!in) {
        res.error = "读不出文件：" + source;
        stamp();
        return res;
    }

    std::vector<uint8_t> header;
    bool comp = false;
    if (seek_header_chunk(in, res.file_size, header, comp)) {
        // 与内存版 `auto_detect` **同一条判据**（唯一自洽才认），只是字节只来自尾部那一块。
        // 注意用 `validate_header(..., fmt, ...)`（fmt 已知 ⇒ 非严格档）：这正是 `unpack_db`
        // 内部走的那条路，连"至少一条非目录条目可用"的轻校验都照旧。
        const DbFormat all[6] = {DbFormat::Xdb,    DbFormat::Ru2947, DbFormat::Ww2947,
                                 DbFormat::F2945,  DbFormat::F2215,  DbFormat::F11xx};
        int hits = 0;
        DbFormat picked = DbFormat::Unknown;
        std::vector<DbEntry> picked_entries;
        for (DbFormat f : all) {
            std::vector<DbEntry> entries;
            if (!validate_header(header, comp, f, entries)) continue;
            if (!entries_self_consistent_size(res.file_size, entries)) continue;
            ++hits;
            picked = f;
            picked_entries = std::move(entries);
        }
        if (hits == 1) {
            res.used_seek = true;
            res.header_bytes = header.size();
            res.format = picked;
            res.entries = std::move(picked_entries);
            res.ok = true;
            stamp();
            return res;
        }
        res.ambiguous = hits > 1;

        // 显式指定格式时，先在 seek 路径上用该格式校验尾部块；
        // 通过则直接返回，不读取整个文件。失败后仍按原流程回退。
        if (hits != 1 && db_fallback.has_value() && *db_fallback != DbFormat::Unknown) {
            std::vector<DbEntry> forced_entries;
            if (validate_header(header, comp, *db_fallback, forced_entries) &&
                entries_self_consistent_size(res.file_size, forced_entries) &&
                !forced_entries.empty()) {
                res.used_seek = true;
                res.header_bytes = header.size();
                res.format = *db_fallback;
                res.entries = std::move(forced_entries);
                res.whole_file_reason = std::string("按**显式选定**的格式 ") +
                                        db_format_key(*db_fallback) +
                                        " 走 seek 解析（未整包读）";
                res.ok = true;
                stamp();
                return res;
            }
        }
    }

    // 回退到整文件读取；读取前先检查大小上限。
    // 尺寸由 filesystem::file_size 获取，失败时拒绝读取。
    std::error_code size_ec;
    const std::uintmax_t stat_size = std::filesystem::file_size(
        xrkit::core::path_from_utf8(source), size_ec);
    // 区分三种情况：不存在、空文件、存在但无法查询尺寸。
    // 最后一种直接拒绝，不能当成 0 字节放行。
    if (size_ec && std::filesystem::exists(xrkit::core::path_from_utf8(source))) {
        res.whole_file_reason = "量不出文件尺寸（" + size_ec.message() +
                                "）⇒ **拒绝**退回整包读（闸门不 fail-open；"
                                "要么确认文件可读，要么在下拉里选定具体 DB 格式）";
        res.error = res.whole_file_reason;
        stamp();
        return res;
    }
    const uint64_t file_bytes = size_ec ? 0u : static_cast<uint64_t>(stat_size);
    res.file_size = file_bytes;   // 既有字段（不加同义字段）
    // 查询尺寸后显式回绕文件流，确保后续整包读取从文件头开始。
    in.clear();
    in.seekg(0, std::ios::beg);
    uint64_t limit = XRKIT_DB_MAX_WHOLE_READ_BYTES;
    if (const char* env = std::getenv("XRKIT_DB_WHOLE_READ_LIMIT")) {
        // 环境变量只能收紧上限：必须大于 0 且不超过默认值，否则保持默认。
        char* endp = nullptr;
        const unsigned long long parsed = std::strtoull(env, &endp, 10);
        const bool well_formed = (endp != env) && (endp != nullptr) && (*endp == '\0');
        if (well_formed && parsed > 0 && parsed <= XRKIT_DB_MAX_WHOLE_READ_BYTES) {
            limit = static_cast<uint64_t>(parsed);
        }
        // else：保持默认（不因为环境变量写坏/想放宽就把闸门放开）
    }
    if (file_bytes > limit) {
        // 超过上限时拒绝整包读取，并通过 whole_file_reason 返回原因。
        res.whole_file_reason = "文件 " + std::to_string(file_bytes) +
                                " 字节超过整包读上限 " + std::to_string(limit) +
                                " 字节 ⇒ 拒绝整包读（这是「认不出格式时的兜底路径」；"
                                "请在下拉里选定具体 DB 格式，或换用本工具能 seek 的包）";
        res.error = res.whole_file_reason;
        stamp();
        return res;
    }
    const std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    if (raw.empty()) {
        res.error = "文件是空的：" + source;
        stamp();
        return res;
    }
    res.header_bytes = raw.size();
    // 记录退回整包读取的原因，便于界面和 CLI 展示。
    res.whole_file_reason = "seek 式读取不可用，已退回整包读（读入 " +
                            std::to_string(raw.size()) + " 字节）";
    std::optional<DbFormat> fmt = auto_detect(raw);
    if (!fmt.has_value() && db_fallback.has_value()) fmt = db_fallback;
    if (!fmt.has_value()) {
        res.error = "认不出这个包的格式（DB 自洽判定有歧义；在下拉里选定具体格式后重试，"
                    "或它就是加密包/需要解密插件）";
        stamp();
        return res;
    }
    const DbList listed = unpack_db(raw, *fmt);
    if (!listed.ok) {
        res.error = std::string(db_format_key(*fmt)) + " 解析失败：" + listed.error;
        stamp();
        return res;
    }
    if (listed.entries.empty()) {
        // 自动判定失败、退回下拉格式时**必须**有这一条：不然"拿错格式硬解"会静默变成一个空包
        res.error = std::string("在 ") + db_format_key(*fmt) + " 下一个条目都解不出来（格式不对？）";
        stamp();
        return res;
    }
    res.format = *fmt;
    res.entries = listed.entries;
    res.ok = true;
    stamp();
    return res;
}

DbExtract extract_entry_seek(const std::string& path, const DbEntry& entry) {
    DbExtract res;
    if (entry.is_dir) {
        res.error = "该条目是目录";
        return res;
    }
    const uint64_t sc = entry_read_bytes(entry);
    if (sc == 0) {
        res.ok = true;   // 合法空文件（与内存版的 `sc == size_real == 0` 分支同结果）
        return res;
    }
    // 逐条提取也必须经过解密闸门，使用条目偏移所属的文件；
    // 已在解密产物目录中的路径不会再次解密。
    const xrkit::plugin::DecryptGateResult gate =
        xrkit::plugin::gate_active_read(path, nullptr);
    if (!gate.ok) {
        res.error = gate.error;
        return res;
    }
    const std::string& source = gate.used_plugin ? gate.path : path;
    std::ifstream in(xrkit::core::path_from_utf8(source), std::ios::binary);
    if (!in) {
        res.error = "读不出文件：" + source;
        return res;
    }
    in.seekg(static_cast<std::streamoff>(entry.offset), std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sc));
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sc));
    if (in.gcount() != static_cast<std::streamsize>(sc)) {
        res.error = "偏移越界";
        return res;
    }
    return decode_entry_bytes(buf.data(), buf.size(), entry);
}

namespace {

// 编码发生替换时，记录源名和实际写入包内的名字；log 可以为空。
void note_rewrite(const std::string& name, const std::vector<uint8_t>& nb, bool clean,
                  std::vector<DbNameRewrite>* log) {
    if (clean || log == nullptr) return;
    log->push_back({name, cp1251_to_utf8(nb.data(), nb.size())});
}

void append_entry_xdb(std::vector<uint8_t>& h, const std::string& name, uint32_t sr, uint32_t sc,
                      uint32_t crc, uint32_t off, std::vector<DbNameRewrite>* log) {
    std::vector<uint8_t> nb;
    const bool clean = utf8_to_cp1251(name, nb);
    note_rewrite(name, nb, clean, log);
    // 条目名长度超过 65535-16 时拒绝，避免长度窄化后生成无法读取的包。
    if (nb.size() + 16 > 0xFFFF) return;
    put16(h, static_cast<uint16_t>(nb.size() + 16));
    put32(h, sr);
    put32(h, sc);
    put32(h, crc);
    h.insert(h.end(), nb.begin(), nb.end());
    put32(h, off);
}

void append_entry_null(std::vector<uint8_t>& h, const std::string& name,
                       const std::vector<uint32_t>& fields, std::vector<DbNameRewrite>* log) {
    std::vector<uint8_t> nb;
    const bool clean = utf8_to_cp1251(name, nb);
    note_rewrite(name, nb, clean, log);
    h.insert(h.end(), nb.begin(), nb.end());
    h.push_back(0);
    for (uint32_t v : fields) put32(h, v);
}

std::vector<uint8_t> build_header(const std::vector<DbPackItem>& items, DbFormat fmt,
                                 std::vector<DbNameRewrite>* log, std::string* error,
                                 bool* ok) {
    // 成功与否通过 ok 返回；error 只用于说明失败原因。
    *ok = true;
    std::vector<uint8_t> h;
    uint32_t off = 8;  // file-absolute offset（在 DATA chunk 头之后）
    for (const DbPackItem& it : items) {
        // 检查单条目大小和累计偏移是否超过 uint32 上限。
        // 失败通过 ok 返回，error 只用于说明原因。
        {
            if (!it.is_dir && it.data.size() > 0xFFFFFFFFull) {
                *ok = false;
                if (error != nullptr) {
                    *error = "单条目超过 4 GiB（DB 头字段是 uint32）：" + it.path + " = " +
                             std::to_string(it.data.size()) + " 字节";
                }
                return {};
            }
            const uint64_t end = static_cast<uint64_t>(off) +
                                 static_cast<uint64_t>(it.is_dir ? 0 : it.data.size());
            if (end > 0xFFFFFFFFull) {
                *ok = false;
                if (error != nullptr) {
                    *error = "DB 总长越过 4 GiB（文件内偏移是 uint32）：处理到 " + it.path +
                             " 时累计 " + std::to_string(end) + " 字节";
                }
                return {};
            }
        }
        const uint32_t sz = static_cast<uint32_t>(it.data.size());
        if (it.is_dir) {
            if (fmt == DbFormat::Xdb || fmt == DbFormat::Ru2947 || fmt == DbFormat::Ww2947) {
                append_entry_xdb(h, it.path + "\\", 0, 0, 0, 0, log);
            } else if (fmt == DbFormat::F2945) {
                append_entry_null(h, it.path + "\\", {0, 0, 0, 0}, log);
            } else if (fmt == DbFormat::F2215) {
                append_entry_null(h, it.path + "\\", {0, 0, 0}, log);
            } else {
                // 11xx 目录条目的三个字段必须全零；保留目录条目以保存空目录信息。
                append_entry_null(h, it.path + "\\", {0, 0, 0}, log);
            }
        } else {
            if (fmt == DbFormat::Xdb || fmt == DbFormat::Ru2947 || fmt == DbFormat::Ww2947) {
                append_entry_xdb(h, it.path, sz, sz, 0, off, log);
            } else if (fmt == DbFormat::F2945) {
                append_entry_null(h, it.path, {0, off, sz, sz}, log);
            } else if (fmt == DbFormat::F2215) {
                append_entry_null(h, it.path, {off, sz, sz}, log);
            } else {
                append_entry_null(h, it.path, {1, off, sz}, log);
            }
            off += sz;
        }
    }
    return h;
}

}  // namespace

std::uint64_t db_pack_max_bytes() {
    // 封包上限：环境变量只能收紧，不能放宽。
    std::uint64_t limit = XRKIT_DB_MAX_PACK_BYTES;
    if (const char* env = std::getenv("XRKIT_DB_PACK_LIMIT")) {
        char* endp = nullptr;
        const unsigned long long parsed = std::strtoull(env, &endp, 10);
        const bool well_formed = (endp != env) && (endp != nullptr) && (*endp == '\0');
        if (well_formed && parsed > 0 && parsed <= XRKIT_DB_MAX_PACK_BYTES) {
            limit = static_cast<std::uint64_t>(parsed);
        }
    }
    return limit;
}

namespace {

// 重名键：反斜杠归一为 /，去掉空段和点，Windows 上再做 Unicode 小写折叠。
std::string dup_key(const std::string& path) {
    std::string out;
    std::string seg;
    auto flush = [&]() {
        if (seg.empty() || seg == ".") {
            seg.clear();
            return;
        }
        if (!out.empty()) out += '/';
#ifdef _WIN32
        // 判重使用 Unicode 小写折叠，大小写不同的路径视为重名。
        seg = xrkit::core::case_fold_lower(seg);
#endif
        out += seg;
        seg.clear();
    };
    for (char c : path) {
        if (c == '/' || c == '\\') {
            flush();
        } else {
            seg += c;
        }
    }
    flush();
    return out;
}

}  // namespace

std::vector<uint8_t> pack_db(const std::vector<DbPackItem>& in_items, DbFormat fmt,
                             std::vector<DbNameRewrite>* rewrites, std::string* error,
                             std::vector<DbDuplicate>* duplicates, bool strict) {
    if (error != nullptr) error->clear();
    // 未知格式直接拒绝，与 unpack_db 的处理保持一致。
    if (fmt == DbFormat::Unknown) {
        if (error != nullptr) {
            *error = "未知 DB 格式（DbFormat::Unknown）：pack_db 需要明确格式";
        }
        return {};
    }
    // 重名检测默认只记录警告；strict 模式才拒绝。
    // 检测在路径归一化之前进行，记录的是用户原始路径。
    {
        std::unordered_map<std::string, std::string> seen;   // key → 第一条原始路径
        for (const DbPackItem& it : in_items) {
            const std::string key = dup_key(it.path);
            if (key.empty()) continue;
            const auto found = seen.find(key);
            if (found == seen.end()) {
                seen.emplace(key, it.path);
                continue;
            }
            if (duplicates != nullptr) duplicates->push_back(DbDuplicate{found->second, it.path});
            if (strict) {
                if (error != nullptr) {
                    *error = "重复路径（--strict）：「" + found->second + "」与「" + it.path +
                             "」归一化后相同 —— 官方格式允许重名、解包是 last-wins；"
                             "strict 档拒绝产出这种包";
                }
                return {};
            }
        }
    }

    std::vector<DbPackItem> items;
    items.reserve(in_items.size());
    for (const DbPackItem& it : in_items) {
        DbPackItem copy = it;
        for (char& c : copy.path) {
            if (c == '/') c = '\\';
        }
        items.push_back(std::move(copy));
    }

    // 封包前检查已进入内存的条目总大小，防止超过上限。
    {
        std::uint64_t total = 0;
        for (const DbPackItem& it : items) {
            if (!it.is_dir) total += it.data.size();
        }
        const std::uint64_t limit = db_pack_max_bytes();
        if (total > limit) {
            if (error != nullptr) {
                *error = "待封入的字节数 " + std::to_string(total) + " 超过 DB 封包上限 " +
                         std::to_string(limit) +
                         "（上限来自 untrusted_limits.h 的 XRKIT_DB_MAX_PACK_BYTES；环境变量 "
                         "XRKIT_DB_PACK_LIMIT 只能往小改）⇒ 不产出包";
            }
            return {};
        }
    }

    if (rewrites != nullptr) rewrites->clear();
    bool header_ok = true;
    std::vector<uint8_t> header = build_header(items, fmt, rewrites, error, &header_ok);
    // 失败信号只看 header_ok，不看 error 是否为空；失败时一律不产出包。
    if (!header_ok) {
        if (error != nullptr && error->empty()) {
            *error = "DB 头构造失败（4 GiB 窄化检查命中）⇒ 不产出包";
        }
        return {};
    }
    std::vector<uint8_t> compressed = lzhuf_encode(header.data(), header.size());
    if (const Scrambler* sc = scrambler_for(fmt)) compressed = sc->encrypt(compressed);

    std::vector<uint8_t> data;
    for (const DbPackItem& it : items) {
        if (!it.is_dir) data.insert(data.end(), it.data.begin(), it.data.end());
    }

    std::vector<uint8_t> db;
    put32(db, 0);
    put32(db, static_cast<uint32_t>(data.size()));
    db.insert(db.end(), data.begin(), data.end());
    put32(db, 0x80000001u);
    put32(db, static_cast<uint32_t>(compressed.size()));
    db.insert(db.end(), compressed.begin(), compressed.end());
    return db;
}

}  // namespace xrkit::engine::fs
