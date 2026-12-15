#include "common/pdict_compiler.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <string_view>
#include <unordered_map>

#include "common/user_dict_format.h"
#include "common/win_util.h"

namespace pimewin {
namespace {

constexpr uint32_t kBlockSize = 4096;
constexpr uint32_t kHeaderSize = 64;

uint16_t RdU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t RdU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void WrU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

void WrU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

void WrI32(std::vector<uint8_t>& buf, int32_t v) {
    WrU32(buf, static_cast<uint32_t>(v));
}

std::string Utf16LeToUtf8(const uint8_t* data, size_t byte_len) {
    if (byte_len < 2) return {};
    const int wlen = static_cast<int>(byte_len / 2);
    std::wstring ws(wlen, L'\0');
    std::memcpy(ws.data(), data, static_cast<size_t>(wlen) * 2);
    while (!ws.empty() && ws.back() == L'\0') ws.pop_back();
    if (ws.empty()) return {};
    return ToUtf8(ws);
}

std::string_view TrimSv(std::string_view s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

// Normalizes a pinyin key into space-separated lowercase ASCII syllables.
// Strips tone marks, maps ü / u: -> v, splits spaceless codes via
// DisplayUserCode when no space separator is present.
bool NormalizeSpacedPinyin(std::string_view raw, std::string* out) {
    std::string cleaned;
    cleaned.reserve(raw.size());
    bool has_space = false;
    size_t i = 0;
    while (i < raw.size()) {
        const uint8_t c = static_cast<uint8_t>(raw[i]);
        if (c >= 'A' && c <= 'Z') {
            cleaned.push_back(static_cast<char>(c - 'A' + 'a'));
            ++i;
        } else if (c >= 'a' && c <= 'z') {
            cleaned.push_back(static_cast<char>(c));
            ++i;
        } else if (c == ' ' || c == '\'' || c == '_') {
            if (!cleaned.empty() && cleaned.back() != ' ') {
                cleaned.push_back(' ');
                has_space = true;
            }
            ++i;
        } else if (c == ':' && !cleaned.empty() && cleaned.back() == 'u') {
            cleaned.back() = 'v';
            ++i;
        } else if (c >= 0x80) {
            // Decode UTF-8 accented pinyin vowel (āáǎà ēéěè īíǐì ōóǒò ūúǔù ǖǘǚǜü)
            uint32_t cp = 0;
            size_t step = 1;
            if ((c & 0xe0) == 0xc0 && i + 1 < raw.size()) {
                cp = ((c & 0x1fu) << 6) | (static_cast<uint8_t>(raw[i + 1]) & 0x3fu);
                step = 2;
            } else if ((c & 0xf0) == 0xe0 && i + 2 < raw.size()) {
                cp = ((c & 0x0fu) << 12) |
                     ((static_cast<uint8_t>(raw[i + 1]) & 0x3fu) << 6) |
                     (static_cast<uint8_t>(raw[i + 2]) & 0x3fu);
                step = 3;
            }
            char mapped = 0;
            switch (cp) {
                case 0x0101: case 0x00e1: case 0x01ce: case 0x00e0: mapped = 'a'; break;
                case 0x0113: case 0x00e9: case 0x011b: case 0x00e8: case 0x00ea: mapped = 'e'; break;
                case 0x012b: case 0x00ed: case 0x01d0: case 0x00ec: mapped = 'i'; break;
                case 0x014d: case 0x00f3: case 0x01d2: case 0x00f2: mapped = 'o'; break;
                case 0x016b: case 0x00fa: case 0x01d4: case 0x00f9: mapped = 'u'; break;
                case 0x01d6: case 0x01d8: case 0x01da: case 0x01dc: case 0x00fc: mapped = 'v'; break;
                case 0x0144: case 0x0148: case 0x01f9: mapped = 'n'; break;
                case 0x1e3f: mapped = 'm'; break;
                default: break;
            }
            if (mapped) cleaned.push_back(mapped);
            else return false;
            i += step;
        } else {
            return false;
        }
    }
    while (!cleaned.empty() && cleaned.back() == ' ') cleaned.pop_back();
    if (cleaned.empty() || cleaned.size() > 63) return false;
    if (!has_space) {
        std::string spaced = DisplayUserCode(cleaned);
        if (!spaced.empty() && spaced.size() <= 63) cleaned = std::move(spaced);
    }
    *out = std::move(cleaned);
    return true;
}

std::string InitialsOf(const std::string& spaced_key) {
    std::string out;
    bool at_start = true;
    int syls = 0;
    for (char c : spaced_key) {
        if (c == ' ') {
            at_start = true;
        } else if (at_start) {
            out.push_back(c);
            ++syls;
            at_start = false;
        }
    }
    if (syls < 2 || syls > 8) return {};
    return out;
}

bool LooksLikeCodeSv(std::string_view s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == ' ' || c == '\''))
            return false;
    }
    return true;
}

// Sogou .scel binary parser (magic 0x40 0x15 0x00 0x00).
bool ParseSogouScel(const std::vector<uint8_t>& bytes,
                    std::vector<PdictEntry>* out, uint32_t* skipped,
                    std::string* error) {
    if (bytes.size() < 0x2628 ||
        bytes[0] != 0x40 || bytes[1] != 0x15 || bytes[2] != 0x00 || bytes[3] != 0x00) {
        if (error) *error = "无效的搜狗 .scel 文件头";
        return false;
    }
    // Pinyin table starts at 0x1540 (4-byte magic 9D 01 00 00)
    size_t pos = 0x1540;
    if (pos + 4 > bytes.size()) {
        if (error) *error = "搜狗 .scel 拼音表截断";
        return false;
    }
    pos += 4;
    std::unordered_map<uint16_t, std::string> py_table;
    while (pos + 4 <= bytes.size() && pos < 0x2628) {
        const uint16_t idx = RdU16(bytes.data() + pos);
        const uint16_t len = RdU16(bytes.data() + pos + 2);
        pos += 4;
        if (pos + len > bytes.size()) break;
        std::string py = Utf16LeToUtf8(bytes.data() + pos, len);
        pos += len;
        py_table[idx] = std::move(py);
    }

    // Word section starts at 0x2628
    pos = 0x2628;
    while (pos + 4 <= bytes.size()) {
        const uint16_t same = RdU16(bytes.data() + pos);
        const uint16_t py_bytes = RdU16(bytes.data() + pos + 2);
        pos += 4;
        if (pos + py_bytes > bytes.size()) break;
        std::string raw_py;
        bool py_ok = true;
        for (size_t i = 0; i + 1 < py_bytes; i += 2) {
            const uint16_t idx = RdU16(bytes.data() + pos + i);
            auto it = py_table.find(idx);
            if (it == py_table.end()) {
                py_ok = false;
                break;
            }
            if (!raw_py.empty()) raw_py.push_back(' ');
            raw_py += it->second;
        }
        pos += py_bytes;
        std::string norm_key;
        if (py_ok) py_ok = NormalizeSpacedPinyin(raw_py, &norm_key);

        for (uint16_t s = 0; s < same; ++s) {
            if (pos + 2 > bytes.size()) break;
            const uint16_t word_bytes = RdU16(bytes.data() + pos);
            pos += 2;
            if (pos + word_bytes + 2 > bytes.size()) {
                pos = bytes.size();
                break;
            }
            std::string word = Utf16LeToUtf8(bytes.data() + pos, word_bytes);
            pos += word_bytes;
            const uint16_t ext_len = RdU16(bytes.data() + pos);
            pos += 2;
            int32_t freq = 500;
            if (ext_len >= 2 && pos + 2 <= bytes.size()) {
                const uint16_t raw_f = RdU16(bytes.data() + pos);
                if (raw_f > 0) freq = static_cast<int32_t>(raw_f);
            }
            if (pos + ext_len > bytes.size()) {
                pos = bytes.size();
                break;
            }
            pos += ext_len;
            if (py_ok && !word.empty() && word.size() <= 95) {
                out->push_back(PdictEntry{norm_key, std::move(word), freq});
            } else if (skipped) {
                ++(*skipped);
            }
        }
    }
    return true;
}

// Baidu .bdict binary parser (magic "bipt").
bool ParseBaiduBdict(const std::vector<uint8_t>& bytes,
                     std::vector<PdictEntry>* out, uint32_t* skipped,
                     std::string* error) {
    static const char* kInitials[] = {
        "c", "d", "b", "f", "g", "h", "ch", "j", "k", "l", "m", "n",
        "",  "p", "q", "r", "s", "t", "sh", "zh", "w", "x", "y", "z"};
    static const char* kFinals[] = {
        "uang", "iang", "ong", "ang", "eng", "ian", "iao", "ing", "ong",
        "uai",  "uan",  "ai",  "an",  "ao",  "ei",  "en",  "er",  "ua",
        "ie",   "in",   "iu",  "ou",  "ia",  "ue",  "ui",  "un",  "uo",
        "a",    "e",    "i",   "o",   "u",   "v"};

    if (bytes.size() < 0x350 || std::memcmp(bytes.data(), "bipt", 4) != 0) {
        if (error) *error = "无效的百度 .bdict 文件头";
        return false;
    }
    size_t pos = 0x350;
    while (pos + 4 <= bytes.size()) {
        const uint16_t word_len = RdU16(bytes.data() + pos);
        const uint16_t freq_raw = RdU16(bytes.data() + pos + 2);
        pos += 4;
        if (word_len == 0 || word_len > 32) {
            // Skip unknown block / non-standard entry safely
            break;
        }
        const size_t py_bytes = static_cast<size_t>(word_len) * 2;
        const size_t w_bytes = static_cast<size_t>(word_len) * 2;
        if (pos + py_bytes + w_bytes > bytes.size()) break;

        std::string raw_py;
        bool py_ok = true;
        for (uint16_t i = 0; i < word_len; ++i) {
            const uint8_t ini = bytes[pos + i * 2];
            const uint8_t fin = bytes[pos + i * 2 + 1];
            if (ini >= std::size(kInitials) || fin >= std::size(kFinals)) {
                py_ok = false;
                break;
            }
            if (!raw_py.empty()) raw_py.push_back(' ');
            raw_py += kInitials[ini];
            raw_py += kFinals[fin];
        }
        pos += py_bytes;
        std::string word = Utf16LeToUtf8(bytes.data() + pos, w_bytes);
        pos += w_bytes;

        std::string norm_key;
        if (py_ok && NormalizeSpacedPinyin(raw_py, &norm_key) &&
            !word.empty() && word.size() <= 95) {
            const int32_t freq = freq_raw > 0 ? static_cast<int32_t>(freq_raw) : 500;
            out->push_back(PdictEntry{std::move(norm_key), std::move(word), freq});
        } else if (skipped) {
            ++(*skipped);
        }
    }
    return true;
}

// Rime .dict.yaml or plain TSV/TXT parser.
bool ParseTextDict(const std::vector<uint8_t>& bytes,
                   std::vector<PdictEntry>* out, uint32_t* skipped,
                   bool allow_negative) {
    std::string_view all(reinterpret_cast<const char*>(bytes.data()),
                         bytes.size());
    if (all.size() >= 3 && all.substr(0, 3) == "\xEF\xBB\xBF")
        all.remove_prefix(3);

    int text_col = -1, code_col = -1, weight_col = -1;
    bool in_header = false, reading_cols = false;
    int col_idx = 0;

    size_t pos = 0;
    while (pos < all.size()) {
        const size_t nl = all.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? all.size() : nl;
        const std::string_view line = TrimSv(all.substr(pos, end - pos));
        pos = (nl == std::string_view::npos) ? all.size() : nl + 1;

        if (line.empty() || line.front() == '#') continue;
        if (in_header) {
            if (line == "...") {
                in_header = false;
                continue;
            }
            if (line.front() == '-' && reading_cols) {
                const std::string_view name = TrimSv(line.substr(1));
                if (name == "text") text_col = col_idx;
                else if (name == "code") code_col = col_idx;
                else if (name == "weight") weight_col = col_idx;
                ++col_idx;
            } else if (line.rfind("columns:", 0) == 0) {
                reading_cols = true;
                col_idx = 0;
            } else {
                reading_cols = false;
            }
            continue;
        }
        if (line == "---") {
            in_header = true;
            reading_cols = false;
            col_idx = 0;
            continue;
        }

        std::string_view fields[8];
        size_t field_count = 0;
        size_t start = 0;
        while (field_count < 8) {
            const size_t tab = line.find('\t', start);
            if (tab == std::string_view::npos) {
                fields[field_count++] = line.substr(start);
                break;
            }
            fields[field_count++] = line.substr(start, tab - start);
            start = tab + 1;
        }
        if (field_count < 2) {
            if (skipped) ++(*skipped);
            continue;
        }

        int ti = 0, ci = 1, wi = 2;
        if (text_col >= 0 && code_col >= 0) {
            ti = text_col;
            ci = code_col;
            wi = weight_col;
        } else if (LooksLikeCodeSv(TrimSv(fields[0])) &&
                   !LooksLikeCodeSv(TrimSv(fields[1]))) {
            ci = 0;
            ti = 1;
        }
        if (static_cast<size_t>(std::max(ti, ci)) >= field_count) {
            if (skipped) ++(*skipped);
            continue;
        }
        std::string norm_key;
        if (!NormalizeSpacedPinyin(TrimSv(fields[ci]), &norm_key)) {
            if (skipped) ++(*skipped);
            continue;
        }
        std::string word(TrimSv(fields[ti]));
        if (word.empty() || word.size() > 95) {
            if (skipped) ++(*skipped);
            continue;
        }
        int32_t freq = 500;
        if (wi >= 0 && static_cast<size_t>(wi) < field_count) {
            const std::string_view ws = TrimSv(fields[wi]);
            if (!ws.empty()) {
                bool neg = false;
                size_t k = 0;
                if (ws[0] == '-') {
                    neg = true;
                    k = 1;
                }
                int64_t val = 0;
                bool any = false;
                while (k < ws.size() && ws[k] >= '0' && ws[k] <= '9') {
                    val = val * 10 + (ws[k] - '0');
                    if (val > 100000000) val = 100000000;
                    any = true;
                    ++k;
                }
                if (any) freq = static_cast<int32_t>(neg ? -val : val);
            }
        }
        if (freq < 0 && !allow_negative) {
            if (skipped) ++(*skipped);
            continue;
        }
        if (freq == 0) freq = 100;
        out->push_back(PdictEntry{std::move(norm_key), std::move(word), freq});
    }
    return true;
}

}  // namespace

bool ParseExternalDictFile(const std::wstring& src_path,
                           std::vector<PdictEntry>* out,
                           uint32_t* skipped,
                           bool allow_negative,
                           std::string* error) {
    if (!out) return false;
    out->clear();
    if (skipped) *skipped = 0;

    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(src_path, &bytes)) {
        if (error) *error = "无法读取词库文件";
        return false;
    }
    if (bytes.size() >= 4 && bytes[0] == 0x40 && bytes[1] == 0x15 &&
        bytes[2] == 0x00 && bytes[3] == 0x00) {
        return ParseSogouScel(bytes, out, skipped, error);
    }
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "bipt", 4) == 0) {
        return ParseBaiduBdict(bytes, out, skipped, error);
    }
    return ParseTextDict(bytes, out, skipped, allow_negative);
}

PdictCompileResult WritePdictFile(const std::vector<PdictEntry>& entries,
                                  const std::wstring& out_path,
                                  const PdictCompileOptions& opts) {
    PdictCompileResult res;
    res.output_path = out_path;

    // Deduplicate (key, text) via flat sort instead of a 50k+ node std::map.
    const bool allow_neg = (opts.flags & 1u) != 0;
    std::vector<PdictEntry> prim;
    prim.reserve(entries.size());
    for (const auto& e : entries) {
        if (e.key.empty() || e.key.size() > 63 || e.text.empty() ||
            e.text.size() > 95) {
            ++res.skipped;
            continue;
        }
        if (e.freq < 0 && !allow_neg) {
            ++res.skipped;
            continue;
        }
        prim.push_back(e);
    }

    // Sort by (key, text) with winning weight first: negative suppression wins
    // when allow_neg, otherwise highest freq wins.
    std::sort(prim.begin(), prim.end(), [allow_neg](const PdictEntry& a, const PdictEntry& b) {
        if (a.key != b.key) return a.key < b.key;
        if (a.text != b.text) return a.text < b.text;
        if (allow_neg) {
            const bool an = a.freq < 0;
            const bool bn = b.freq < 0;
            if (an != bn) return an;
        }
        return a.freq > b.freq;
    });
    size_t write_idx = 0;
    for (size_t i = 0; i < prim.size(); ++i) {
        if (write_idx > 0 && prim[i].key == prim[write_idx - 1].key &&
            prim[i].text == prim[write_idx - 1].text) {
            continue;
        }
        if (write_idx != i) prim[write_idx] = std::move(prim[i]);
        ++write_idx;
    }
    prim.resize(write_idx);

    // Re-order within each equal-key group by (freq desc, text asc).
    size_t grp_start = 0;
    while (grp_start < prim.size()) {
        size_t grp_end = grp_start + 1;
        while (grp_end < prim.size() && prim[grp_end].key == prim[grp_start].key)
            ++grp_end;
        if (grp_end - grp_start > 1) {
            std::sort(prim.begin() + static_cast<ptrdiff_t>(grp_start),
                      prim.begin() + static_cast<ptrdiff_t>(grp_end),
                      [](const PdictEntry& a, const PdictEntry& b) {
                          if (a.freq != b.freq) return a.freq > b.freq;
                          return a.text < b.text;
                      });
        }
        grp_start = grp_end;
    }

    // Pack primary 4 KB blocks + 64-byte sparse index.
    std::vector<uint8_t> prim_idx;
    std::vector<uint8_t> prim_data;
    prim_idx.reserve((prim.size() / 120 + 2) * 64);
    prim_data.reserve((prim.size() / 120 + 2) * kBlockSize);
    uint32_t prim_blocks = 0;
    {
        std::vector<uint8_t> cur;
        cur.reserve(kBlockSize);
        uint16_t cur_count = 0;
        std::string first_key;
        auto flush = [&]() {
            if (cur_count == 0) return;
            const uint8_t fk_len = static_cast<uint8_t>(std::min<size_t>(first_key.size(), 63));
            const size_t idx_off = prim_idx.size();
            prim_idx.resize(idx_off + 64, 0);
            prim_idx[idx_off] = fk_len;
            std::memcpy(prim_idx.data() + idx_off + 1, first_key.data(), fk_len);

            const size_t blk_off = prim_data.size();
            prim_data.resize(blk_off + kBlockSize, 0);
            prim_data[blk_off] = static_cast<uint8_t>(cur_count & 0xffu);
            prim_data[blk_off + 1] = static_cast<uint8_t>((cur_count >> 8) & 0xffu);
            std::memcpy(prim_data.data() + blk_off + 4, cur.data(), cur.size());
            ++prim_blocks;
            cur.clear();
            cur_count = 0;
            first_key.clear();
        };

        for (const auto& e : prim) {
            const size_t rec_len = 6 + e.key.size() + e.text.size();
            if (4 + cur.size() + rec_len > kBlockSize || cur_count == 65535) {
                flush();
            }
            if (cur_count == 0) first_key = e.key;
            const size_t off = cur.size();
            cur.resize(off + rec_len);
            uint8_t* dst = cur.data() + off;
            dst[0] = static_cast<uint8_t>(e.key.size());
            dst[1] = static_cast<uint8_t>(e.text.size());
            std::memcpy(dst + 2, &e.freq, 4);
            std::memcpy(dst + 6, e.key.data(), e.key.size());
            std::memcpy(dst + 6 + e.key.size(), e.text.data(), e.text.size());
            ++cur_count;
        }
        flush();
    }

    // Build and pack initials section (2..8 syllables, top-K per initials key).
    std::vector<uint8_t> init_idx;
    std::vector<uint8_t> init_data;
    uint32_t init_blocks = 0;
    uint32_t init_count = 0;
    if (opts.build_initials) {
        struct InitRef {
            char ini[12];
            uint8_t ini_len;
            const PdictEntry* entry;
        };
        std::vector<InitRef> refs;
        refs.reserve(prim.size());
        for (const auto& e : prim) {
            if (e.freq <= 0) continue;
            InitRef r{};
            bool at_start = true;
            uint8_t syls = 0;
            for (char c : e.key) {
                if (c == ' ') {
                    at_start = true;
                } else if (at_start) {
                    if (syls < 9) r.ini[syls] = c;
                    ++syls;
                    at_start = false;
                }
            }
            if (syls >= 2 && syls <= 8) {
                r.ini_len = syls;
                r.entry = &e;
                refs.push_back(r);
            }
        }
        std::sort(refs.begin(), refs.end(), [](const InitRef& a, const InitRef& b) {
            const std::string_view sa(a.ini, a.ini_len);
            const std::string_view sb(b.ini, b.ini_len);
            if (sa != sb) return sa < sb;
            if (a.entry->freq != b.entry->freq) return a.entry->freq > b.entry->freq;
            if (a.entry->key != b.entry->key) return a.entry->key < b.entry->key;
            return a.entry->text < b.entry->text;
        });

        init_idx.reserve((refs.size() / 120 + 2) * 16);
        init_data.reserve((refs.size() / 120 + 2) * kBlockSize);
        std::vector<uint8_t> cur;
        cur.reserve(kBlockSize);
        uint16_t cur_count = 0;
        std::string_view first_init;
        auto flush = [&]() {
            if (cur_count == 0) return;
            const uint8_t fi_len = static_cast<uint8_t>(std::min<size_t>(first_init.size(), 15));
            const size_t idx_off = init_idx.size();
            init_idx.resize(idx_off + 16, 0);
            init_idx[idx_off] = fi_len;
            std::memcpy(init_idx.data() + idx_off + 1, first_init.data(), fi_len);

            const size_t blk_off = init_data.size();
            init_data.resize(blk_off + kBlockSize, 0);
            init_data[blk_off] = static_cast<uint8_t>(cur_count & 0xffu);
            init_data[blk_off + 1] = static_cast<uint8_t>((cur_count >> 8) & 0xffu);
            std::memcpy(init_data.data() + blk_off + 4, cur.data(), cur.size());
            ++init_blocks;
            cur.clear();
            cur_count = 0;
            first_init = {};
        };

        size_t i = 0;
        while (i < refs.size()) {
            const std::string_view key_sv(refs[i].ini, refs[i].ini_len);
            size_t j = i + 1;
            while (j < refs.size() &&
                   std::string_view(refs[j].ini, refs[j].ini_len) == key_sv) {
                ++j;
            }
            const size_t limit = std::min<size_t>(j - i, opts.init_topk);
            for (size_t k = 0; k < limit; ++k) {
                const PdictEntry& e = *refs[i + k].entry;
                const size_t rec_len = 8 + key_sv.size() + e.key.size() + e.text.size();
                if (4 + cur.size() + rec_len > kBlockSize || cur_count == 65535) {
                    flush();
                }
                if (cur_count == 0) first_init = key_sv;
                const size_t off = cur.size();
                cur.resize(off + rec_len);
                uint8_t* dst = cur.data() + off;
                dst[0] = static_cast<uint8_t>(key_sv.size());
                dst[1] = static_cast<uint8_t>(e.key.size());
                dst[2] = static_cast<uint8_t>(e.text.size());
                dst[3] = 0;
                std::memcpy(dst + 4, &e.freq, 4);
                std::memcpy(dst + 8, key_sv.data(), key_sv.size());
                std::memcpy(dst + 8 + key_sv.size(), e.key.data(), e.key.size());
                std::memcpy(dst + 8 + key_sv.size() + e.key.size(), e.text.data(), e.text.size());
                ++cur_count;
                ++init_count;
            }
            i = j;
        }
        flush();
    }

    auto align4k = [](uint32_t n) -> uint32_t {
        return (n + kBlockSize - 1u) & ~(kBlockSize - 1u);
    };
    const uint32_t prim_idx_off = kHeaderSize;
    const uint32_t prim_data_off = align4k(prim_idx_off + static_cast<uint32_t>(prim_idx.size()));
    const uint32_t init_idx_off = prim_data_off + static_cast<uint32_t>(prim_data.size());
    const uint32_t init_data_off = align4k(init_idx_off + static_cast<uint32_t>(init_idx.size()));
    const uint32_t total_size = init_data_off + static_cast<uint32_t>(init_data.size());

    std::vector<uint8_t> out;
    out.reserve(total_size);
    out.insert(out.end(), {'P', 'D', 'I', '1'});
    WrU32(out, 1);
    WrU32(out, opts.flags);
    WrU32(out, static_cast<uint32_t>(prim.size()));
    WrU32(out, kBlockSize);
    WrU32(out, prim_blocks);
    WrU32(out, prim_idx_off);
    WrU32(out, prim_data_off);
    WrU32(out, init_count);
    WrU32(out, init_blocks);
    WrU32(out, init_idx_off);
    WrU32(out, init_data_off);
    WrI32(out, opts.weight_bias);
    WrU32(out, 0);
    WrU32(out, 0);
    WrU32(out, 0);

    out.insert(out.end(), prim_idx.begin(), prim_idx.end());
    out.resize(prim_data_off, 0);
    out.insert(out.end(), prim_data.begin(), prim_data.end());
    out.insert(out.end(), init_idx.begin(), init_idx.end());
    out.resize(init_data_off, 0);
    out.insert(out.end(), init_data.begin(), init_data.end());

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(out_path).parent_path(), ec);
    if (!WriteFileBytes(out_path, out)) {
        res.error = "无法写入 .pdict 文件";
        return res;
    }
    res.ok = true;
    res.primary_count = static_cast<uint32_t>(prim.size());
    res.initials_count = init_count;
    res.output_bytes = out.size();
    return res;
}

PdictCompileResult CompileExternalDictToDir(const std::wstring& src_path,
                                            const std::wstring& dicts_dir,
                                            const PdictCompileOptions& opts) {
    PdictCompileResult res;
    std::filesystem::path src(src_path);
    std::wstring ext = src.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

    std::wstring stem = src.stem().wstring();
    // Handle double extension like foo.dict.yaml -> foo
    if (ext == L".yaml" && stem.size() > 5 &&
        stem.substr(stem.size() - 5) == L".dict") {
        stem.resize(stem.size() - 5);
    }
    if (stem.empty()) stem = L"imported";
    std::wstring dest = (std::filesystem::path(dicts_dir) / (stem + L".pdict")).wstring();

    // If source is already a validated PDI1 binary, copy directly.
    if (ext == L".pdict") {
        std::vector<uint8_t> bytes;
        if (!ReadFileBytes(src_path, &bytes) || bytes.size() < 64 ||
            std::memcmp(bytes.data(), "PDI1", 4) != 0) {
            res.error = "无效的 .pdict 文件";
            return res;
        }
        std::error_code ec;
        std::filesystem::create_directories(dicts_dir, ec);
        if (!WriteFileBytes(dest, bytes)) {
            res.error = "无法复制 .pdict 文件";
            return res;
        }
        res.ok = true;
        res.primary_count = RdU32(bytes.data() + 12);
        res.initials_count = RdU32(bytes.data() + 32);
        res.output_bytes = bytes.size();
        res.output_path = dest;
        return res;
    }

    std::vector<PdictEntry> entries;
    uint32_t skipped = 0;
    std::string err;
    const bool allow_neg = (opts.flags & 1u) != 0;
    if (!ParseExternalDictFile(src_path, &entries, &skipped, allow_neg, &err)) {
        res.error = std::move(err);
        return res;
    }
    if (entries.empty()) {
        res.error = "文件中没有可编译的有效词条";
        return res;
    }
    res = WritePdictFile(entries, dest, opts);
    res.skipped += skipped;
    return res;
}

}  // namespace pimewin
