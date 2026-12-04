// Host side of the clipboard history feature.
//
// The engine process owns the platform clipboard: it reads every format the
// policy enables, stores the bytes it captured under %LOCALAPPDATA%\PIME\
// clipboard, and writes an entry back when the user picks it. The chain's
// clipboard plugin owns the ordered history, filtering and classification; the
// wire between the two is a flat `k=v&k=v` record (percent-encoded), carried
// through the existing pime_core clipboard text payload.
#pragma once

#include <windows.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace pimewin {

// One captured entry. Paths are relative to ClipboardDir (payloads/, images/,
// thumbs/) so a backup can be moved to another machine unchanged.
struct ClipMeta {
    std::wstring id;          // content hash, also the asset file stem
    std::wstring kind;        // text | rich | files | image
    std::wstring sub;         // plain | url | color | email | path | html | rtf | code
    std::wstring text;        // full plain text when it fits inline_chars
    std::wstring preview;     // single-line preview, always present
    std::wstring text_file;   // payloads/<id>.txt when text is external
    std::wstring html_file;   // payloads/<id>.html (native "HTML Format" bytes)
    std::wstring rtf_file;    // payloads/<id>.rtf
    std::wstring files_file;  // payloads/<id>.files (newline-joined paths)
    std::wstring image_file;  // images/<id>.png
    std::wstring thumb_file;  // thumbs/<id>.png
    std::wstring color;       // #RRGGBB(AA) for a color entry
    std::wstring app;         // source application display name
    std::wstring app_path;    // source executable path
    std::wstring note;        // user note / search alias
    std::wstring url;         // URL when sub == url
    std::wstring url_title;   // fetched page title
    std::vector<std::wstring> files;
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

struct CaptureOptions {
    bool capture_text = true;
    bool capture_images = true;
    bool capture_files = true;
    uint32_t max_image_mb = 32;
    uint32_t inline_chars = 2048;
};

// Reads the platform clipboard. Returns false when the clipboard is empty, is
// marked private, is a cut, or the enabled capture types do not match. Asset
// files are written under ClipboardDir.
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
// Resolves a relative asset name from a meta record to an absolute path.
bool ResolveClipAsset(const std::wstring& relative, std::wstring* absolute);

// Writes an asset relative to ClipboardDir (UTF-8 bytes) and records the entry
// in the asset index. Returns the relative name.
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
void RememberAsset(const std::wstring& id, uint64_t time_ms, uint64_t bytes,
                   bool pinned);
void SetAssetPinned(const std::wstring& id, bool pinned);
void ForgetAsset(const std::wstring& id);
void RemoveClipAssets(const std::wstring& id);
// Drops unpinned assets past retention and past max_items (newest kept).
void CollectClipAssets(uint32_t max_items, uint32_t retention_days);

// Writes an entry back to the platform clipboard. copy keeps it available;
// paste additionally sends Ctrl+V; plain_text drops rich payloads.
bool WriteClipboardEntry(const ClipMeta& meta, bool plain_text);
bool SendPasteKey();
bool OpenClipUrl(const ClipMeta& meta);
bool RevealClipInExplorer(const ClipMeta& meta);
// Saves the entry's PNG through a Save As dialog. Returns false on cancel.
bool SaveClipImage(HWND owner, const ClipMeta& meta);

// Reads the plain text payload (text_file) of an externalized entry.
bool ReadClipText(const ClipMeta& meta, std::wstring* text);
// Reads payloads/<id>.files.
bool ReadClipFilePaths(const ClipMeta& meta, std::vector<std::wstring>* paths);
bool ReadClipPayload(const std::wstring& relative, std::vector<uint8_t>* bytes);

// Clipboard write marker so our own paste never re-enters the history.
void InitClipboardFormats();
bool ClipboardWriteIsOurs();

// Classification shared with the panel: colour extraction for the swatch.
bool ParseColorText(const std::wstring& text, std::wstring* hex);

// Builds a preview (whitespace collapsed, UTF-8 safe truncation by chars).
std::wstring ClipPreview(const std::wstring& text, uint32_t chars);

// Background URL title fetch. Returns an empty string on failure/refusal.
std::wstring FetchUrlTitle(const std::wstring& url);

enum class ClipTransform {
    JsonPretty,
    JsonMinify,
    UntrackUrl,
    MergePdfLines,
};
// Applies one of the built-in text clean-ups. Returns the input unchanged when
// the transform does not apply (e.g. tracking-free URL, single-line text).
std::wstring TransformClipText(const std::wstring& text, ClipTransform kind);

// App identity of the current foreground window (source of a copy).
void ForegroundApp(std::wstring* name, std::wstring* path);

}  // namespace pimewin