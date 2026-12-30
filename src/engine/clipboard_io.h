// Host side of the clipboard history & Content Hub feature.
//
// The engine process owns the platform clipboard: it snapshots enabled formats
// immediately, materializes byte assets and offline OCR off the UI thread under
// %LOCALAPPDATA%\PIME\clipboard, evaluates smart contextual insights (math,
// timestamps, OTP, clean URLs, color spaces, JWT/Base64, live templates), and
// writes an entry back when picked. The chain's clipboard plugin owns ordered
// history, search, Content Hub, undo stack and classification; the wire between
// the two is a flat `k=v&k=v` record (percent-encoded).
#pragma once

#include <windows.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace pimewin {

constexpr int kClipTabCount = 8;

// One captured or Content Hub entry. Paths are relative to ClipboardDir
// (payloads/, images/, thumbs/) so a backup can be moved unchanged.
struct ClipMeta {
    std::wstring id;          // content hash or hub id, also asset file stem
    std::wstring kind;        // text | rich | files | image | hub
    std::wstring sub;         // plain | url | color | email | path | html | rtf | code | math | timestamp | otp | ip | template | phrase | symbol | kaomoji
    std::wstring lang;        // detected code language (C++, Python, JSON, ...)
    std::wstring otp;         // extracted verification code digits
    std::wstring text;        // inline full text when present
    std::wstring preview;     // multi-line UTF-8 character-safe preview
    std::wstring text_file;   // payloads/<id>.txt when text is external
    std::wstring html_file;   // payloads/<id>.html (native "HTML Format" bytes)
    std::wstring rtf_file;    // payloads/<id>.rtf
    std::wstring files_file;  // payloads/<id>.files (newline-joined paths)
    std::wstring image_file;  // images/<id>.png
    std::wstring thumb_file;  // thumbs/<id>.png
    std::wstring color;       // #RRGGBB or #AARRGGBB for a color entry
    std::wstring app;         // source application display name
    std::wstring app_path;    // source executable path
    std::wstring note;        // user note / search alias / hub description
    std::wstring url;         // URL when sub == url
    std::wstring url_title;   // fetched page title
    std::wstring ocr;         // extracted image text (offline Windows OCR)
    std::vector<std::wstring> files;
    uint32_t hcat = 0;        // Content Hub category (1 tpl, 2 phrase, 3 sym, 4 kao)
    uint32_t img_w = 0;
    uint32_t img_h = 0;
    uint32_t file_count = 0;
    uint64_t time_ms = 0;
    uint64_t bytes = 0;
    uint32_t use = 1;
    bool pinned = false;
    bool missing = false;
};

using ClipFields = std::map<std::string, std::string>;

// `\x1ePIMECLIP1&k=v&...` when sentinel is set; the sentinel marks a payload
// the host must interpret instead of inserting as text. Plain k=v otherwise.
std::string EncodeClipFields(const ClipFields& fields, bool sentinel);
bool DecodeClipFields(const std::string& text, ClipFields* out);
// Percent coding for a single value inside a record.
std::string ClipEscape(const std::wstring& text);
std::wstring ClipUnescape(const std::string& text);
ClipFields ClipFieldsFrom(const ClipMeta& meta);
ClipMeta ClipMetaFrom(const ClipFields& fields);

// Parses optional `tc=c0,c1,...` tab counts (supports 6 or 8 slots).
bool ParseClipTabCounts(const ClipFields& fields, int* out_counts,
                        int max_slots);
template <size_t N>
inline bool ParseClipTabCounts(const ClipFields& fields,
                               int (&out_counts)[N]) {
    return ParseClipTabCounts(fields, out_counts, static_cast<int>(N));
}
void ParseClipListExtras(const ClipFields& fields, int* out_hub_cat,
                         int* out_undo_count);

struct CaptureOptions {
    bool capture_text = true;
    bool capture_images = true;
    bool capture_files = true;
    uint32_t max_image_mb = 32;
    uint32_t inline_chars = 4096;
};

// Raw in-memory clipboard snapshot taken quickly while holding OpenClipboard,
// then materialized on a background worker thread without blocking UI/hooks.
struct ClipboardSnapshot {
    DWORD sequence = 0;
    uint64_t time_ms = 0;
    std::wstring kind;
    std::wstring sub;
    std::wstring text;
    std::wstring app;
    std::wstring app_path;
    std::vector<std::wstring> files;
    std::vector<uint8_t> html_bytes;
    std::vector<uint8_t> rtf_bytes;
    std::vector<uint8_t> image_bytes;
};

bool SnapshotClipboard(const CaptureOptions& options, ClipboardSnapshot* out,
                       std::wstring* reason);
bool MaterializeClipboardSnapshot(ClipboardSnapshot&& snapshot,
                                  const CaptureOptions& options,
                                  ClipMeta* out, std::wstring* reason);

// Convenience synchronous wrapper (Snapshot + Materialize).
bool CaptureClipboard(const CaptureOptions& options, ClipMeta* out,
                      std::wstring* reason);
// Builds a files entry from paths (drag/drop import). Writes assets like a
// normal capture.
bool CaptureFileList(const std::vector<std::wstring>& paths,
                     uint32_t inline_chars, ClipMeta* out);

// Directory and asset helpers.
std::wstring ClipboardDir();
std::wstring ClipboardAssetPath(const std::wstring& relative);
bool ClipboardAssetExists(const std::wstring& relative);
bool ResolveClipAsset(const std::wstring& relative, std::wstring* absolute);

// Writes an asset relative to ClipboardDir and records the path.
bool WriteClipAsset(const std::wstring& subdir, const std::wstring& name,
                    const std::vector<uint8_t>& bytes,
                    std::wstring* relative);

// Asset index for retention/garbage collection (pinned entries survive).
struct AssetIndexEntry {
    uint64_t time_ms = 0;
    uint64_t bytes = 0;
    bool pinned = false;
};
void LoadAssetIndex();
void ReloadAssetIndex();
void SaveAssetIndex();
void ClearClipAssets();
void ClearUnpinnedClipAssets();
void RememberAsset(const std::wstring& id, uint64_t time_ms, uint64_t bytes,
                   bool pinned);
void SetAssetPinned(const std::wstring& id, bool pinned);
void ForgetAsset(const std::wstring& id);
void RemoveClipAssets(const std::wstring& id);
// Drops unpinned assets past retention and past max_items (newest kept).
void CollectClipAssets(uint32_t max_items, uint32_t retention_days);
void ClipboardCacheStats(uint32_t* entry_count, uint64_t* total_bytes);

// Reads current OS plain-text clipboard (used for search paste & {{clipboard}}).
std::wstring ReadCurrentOsClipboardText();

// Live template expansion ({{date}}, {{date_zh}}, {{time}}, {{datetime}},
// {{weekday}}, {{iso}}, {{unix}}, {{uuid}}, {{clipboard}}).
bool HasClipTemplateVars(const std::wstring& text);
std::wstring ExpandClipTemplate(
    const std::wstring& tpl,
    const std::wstring& clipboard_override = std::wstring());

// Smart contextual insight derived offline for the Inspector & quick paste.
enum class ClipInsightKind {
    None = 0,
    Template,
    Otp,
    Math,
    Timestamp,
    CleanUrl,
    Color,
    Jwt,
    Base64,
};

struct ClipInsight {
    ClipInsightKind kind = ClipInsightKind::None;
    std::wstring badge;         // e.g. "算式结果", "提取验证码", "纯净链接"
    std::wstring headline;      // primary derived output
    std::wstring detail;        // secondary explanation / UTC / hex
    std::wstring action_label;  // e.g. "粘贴结果", "粘贴验证码", "粘贴纯净链接"
    std::wstring paste_value;   // exact string to paste/copy when clicked
    std::wstring color_chips[3];  // [0]=#RRGGBB, [1]=rgb(...), [2]=hsl(...)
};

ClipInsight EvaluateClipInsight(const ClipMeta& meta,
                                const std::wstring& full_text);

// Writes an entry back to the platform clipboard; plain_text drops rich formats.
bool WriteClipboardEntry(const ClipMeta& meta, bool plain_text);
bool WriteClipboardPlainText(const std::wstring& text);
// Synthesizes modifier-safe Ctrl+V (releases held Shift/Alt/Win first so
// Shift+Paste never turns into Ctrl+Shift+V or re-triggers Ctrl+Alt+V).
bool SendPasteKey();
bool OpenClipUrl(const ClipMeta& meta);
bool RevealClipInExplorer(const ClipMeta& meta);
bool SaveClipImage(HWND owner, const ClipMeta& meta);

// Offline Windows 10/11 OCR text extraction for an image entry (cached on disk).
bool ExtractClipImageOcr(const ClipMeta& meta, std::wstring* out_text);

// Reads the plain text payload (inline or text_file) of an entry.
bool ReadClipText(const ClipMeta& meta, std::wstring* text);
bool ReadClipFilePaths(const ClipMeta& meta, std::vector<std::wstring>* paths);
bool ReadClipPayload(const std::wstring& relative, std::vector<uint8_t>* bytes);

// Clipboard write marker so our own paste never re-enters the history.
void InitClipboardFormats();
bool ClipboardWriteIsOurs();

// Classification shared with the panel: colour extraction (#RRGGBB / #AARRGGBB).
bool ParseColorText(const std::wstring& text, std::wstring* hex);

// Builds a preview (whitespace collapsed, UTF-16 safe truncation by chars).
std::wstring ClipPreview(const std::wstring& text, uint32_t chars);

// Background URL title fetch. Returns an empty string on failure/refusal.
std::wstring FetchUrlTitle(const std::wstring& url);

enum class ClipTransform {
    JsonPretty,
    JsonMinify,
    UntrackUrl,
    MergePdfLines,
    CleanWhitespace,
    PanguSpacing,
    SortUniqueLines,
    NamingCycle,
    MarkdownCode,
    MarkdownQuote,
    ExtractUrls,
    ExtractNumbers,
    ToUpper,
    ToLower,
    Base64Encode,
    Base64Decode,
    UrlEncode,
    UrlDecode,
};
std::wstring TransformClipText(const std::wstring& text, ClipTransform kind);

// App identity of the current foreground window (source of a copy).
void ForegroundApp(std::wstring* name, std::wstring* path);

}  // namespace pimewin
