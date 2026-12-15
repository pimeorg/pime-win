// Native PDICT v1 ("PDI1") compiler for pime-win.
//
// Parses Rime .dict.yaml, TSV/TXT, Sogou .scel, and Baidu .bdict files and
// compiles them directly into paged 4 KB PDICT v1 binary files under
// %LOCALAPPDATA%\PIME\dicts\ so pime-pinyin-translate can mount them via
// @dicts/ without rebuilding WASM or touching plugin .codehash.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pimewin {

struct PdictEntry {
    std::string key;   // space-separated lowercase pinyin ("wo shi")
    std::string text;  // UTF-8 word
    int32_t freq = 100;
};

struct PdictCompileOptions {
    uint32_t init_topk = 32;
    uint32_t flags = 0;         // bit 0 = delta/patch dict (allows freq < 0)
    int32_t weight_bias = 1200; // default boost for user external dicts
    bool build_initials = true;
};

struct PdictCompileResult {
    bool ok = false;
    std::string error;
    uint32_t primary_count = 0;
    uint32_t initials_count = 0;
    uint32_t skipped = 0;
    uint64_t output_bytes = 0;
    std::wstring output_path;
};

// Parses Rime .dict.yaml / TSV / Sogou .scel / Baidu .bdict into PdictEntry list.
bool ParseExternalDictFile(const std::wstring& src_path,
                           std::vector<PdictEntry>* out,
                           uint32_t* skipped,
                           bool allow_negative,
                           std::string* error);

// Writes a sorted, 4 KB-paged PDICT v1 ("PDI1") file from `entries`.
PdictCompileResult WritePdictFile(const std::vector<PdictEntry>& entries,
                                  const std::wstring& out_path,
                                  const PdictCompileOptions& opts = {});

// End-to-end helper: parses `src_path` (or copies if already .pdict) and writes
// `<dicts_dir>\<stem>.pdict`.
PdictCompileResult CompileExternalDictToDir(const std::wstring& src_path,
                                            const std::wstring& dicts_dir,
                                            const PdictCompileOptions& opts = {});

}  // namespace pimewin
