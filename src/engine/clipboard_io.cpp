#include "engine/clipboard_io.h"

#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winhttp.h>
#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <map>
#include <mutex>
#include <vector>

#include <wrl/client.h>

#include "common/log.h"
#include "common/win_util.h"

using Microsoft::WRL::ComPtr;

namespace pimewin {
namespace {

constexpr DWORD kDropEffectCopy = 1;
constexpr DWORD kDropEffectMove = 2;
constexpr uint32_t kMaxTextChars = 4u * 1024u * 1024u;

std::mutex g_asset_mutex;
std::map<std::wstring, AssetIndexEntry> g_assets;
bool g_assets_loaded = false;

UINT g_format_ignore = 0;
UINT g_format_html = 0;
UINT g_format_rtf = 0;
UINT g_format_png = 0;
UINT g_format_priv_exclude = 0;
UINT g_format_priv_viewer = 0;
UINT g_format_can_include = 0;
UINT g_format_drop_effect = 0;
bool g_formats_ready = false;

std::wstring ClipboardIndexPath() {
    return PathJoin(ClipboardDir(), L"index.tsv");
}

std::wstring AssetRelative(const std::wstring& subdir, const std::wstring& name) {
    std::wstring relative = subdir;
    if (!relative.empty()) relative.push_back(L'\\');
    relative += name;
    return relative;
}

// ---- flat record coding ----------------------------------------------------

bool Unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
           c == '~';
}

std::string PercentEncode(const std::wstring& text) {
    const std::string utf8 = ToUtf8(text);
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(utf8.size());
    for (unsigned char c : utf8) {
        if (Unreserved(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
    }
    return out;
}

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::wstring PercentDecode(const std::string& text) {
    std::string bytes;
    bytes.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int hi = HexValue(text[i + 1]);
            const int lo = HexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                bytes.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        bytes.push_back(text[i]);
    }
    return ToWide(bytes);
}

std::string Value(const ClipFields& fields, const char* key) {
    const auto it = fields.find(key);
    return it == fields.end() ? std::string() : it->second;
}

std::wstring WideValue(const ClipFields& fields, const char* key) {
    return PercentDecode(Value(fields, key));
}

uint64_t U64Value(const ClipFields& fields, const char* key) {
    const std::string value = Value(fields, key);
    if (value.empty()) return 0;
    return _strtoui64(value.c_str(), nullptr, 10);
}

uint32_t U32Value(const ClipFields& fields, const char* key) {
    return static_cast<uint32_t>(U64Value(fields, key));
}

void Put(ClipFields* fields, const char* key, const std::wstring& value) {
    if (!value.empty()) (*fields)[key] = PercentEncode(value);
}

void PutNumber(ClipFields* fields, const char* key, uint64_t value) {
    if (value) (*fields)[key] = std::to_string(value);
}

void PutBool(ClipFields* fields, const char* key, bool value) {
    if (value) (*fields)[key] = "1";
}

// ---- clipboard formats -----------------------------------------------------

void EnsureClipboardFormats() {
    if (g_formats_ready) return;
    g_format_ignore = RegisterClipboardFormatW(L"PIME.IgnoreHistory");
    g_format_html = RegisterClipboardFormatW(L"HTML Format");
    g_format_rtf = RegisterClipboardFormatW(L"Rich Text Format");
    g_format_png = RegisterClipboardFormatW(L"PNG");
    g_format_priv_exclude = RegisterClipboardFormatW(
        L"ExcludeClipboardContentFromMonitorProcessing");
    g_format_priv_viewer = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");
    g_format_can_include =
        RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    g_format_drop_effect = RegisterClipboardFormatW(L"Preferred DropEffect");
    g_formats_ready = true;
}

bool ReadDword(HANDLE data, DWORD* out) {
    if (!data || !out) return false;
    const auto* value = static_cast<const DWORD*>(GlobalLock(data));
    if (!value) return false;
    *out = *value;
    GlobalUnlock(data);
    return true;
}

bool ReadGlobalBytes(HANDLE data, std::vector<uint8_t>* out) {
    if (!data) return false;
    SIZE_T size = GlobalSize(data);
    if (!size || size > (128u << 20)) return false;
    const auto* bytes = static_cast<const uint8_t*>(GlobalLock(data));
    if (!bytes) return false;
    out->assign(bytes, bytes + size);
    GlobalUnlock(data);
    return true;
}

std::vector<uint8_t> ToBytes(const std::wstring& text) {
    const std::string utf8 = ToUtf8(text);
    return std::vector<uint8_t>(utf8.begin(), utf8.end());
}

std::vector<uint8_t> ToBytes(const std::string& text) {
    return std::vector<uint8_t>(text.begin(), text.end());
}

uint64_t Fnv1a(const uint8_t* data, size_t size, uint64_t seed = 1469598103934665603ull) {
    uint64_t hash = seed;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

std::wstring Hex64(uint64_t value) {
    wchar_t buffer[17] = {};
    for (int i = 15; i >= 0; --i) {
        const int nibble = static_cast<int>(value & 0xF);
        buffer[i] = static_cast<wchar_t>(nibble < 10 ? L'0' + nibble
                                                     : L'a' + nibble - 10);
        value >>= 4;
    }
    return buffer;
}

std::wstring MakeId(const std::wstring& kind,
                    const std::vector<std::vector<uint8_t>>& parts) {
    uint64_t hash = Fnv1a(reinterpret_cast<const uint8_t*>(kind.data()),
                          kind.size() * sizeof(wchar_t));
    for (const auto& part : parts) {
        hash = Fnv1a(part.data(), part.size(), hash);
    }
    return Hex64(hash);
}

// ---- WIC -------------------------------------------------------------------

bool DecodeImage(const std::vector<uint8_t>& bytes,
                 IWICImagingFactory* wic,
                 ComPtr<IWICBitmapSource>* source, UINT* width, UINT* height) {
    if (!wic || bytes.empty()) return false;
    std::vector<uint8_t> mutable_bytes = bytes;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(mutable_bytes.data(),
                                            static_cast<DWORD>(mutable_bytes.size())))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
    WICPixelFormatGUID format = {};
    if (FAILED(frame->GetPixelFormat(&format))) return false;
    if (IsEqualGUID(format, GUID_WICPixelFormat32bppPBGRA)) {
        if (FAILED(frame.As(source))) return false;
    } else {
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic->CreateFormatConverter(&converter))) return false;
        if (FAILED(converter->Initialize(frame.Get(),
                                         GUID_WICPixelFormat32bppPBGRA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom))) {
            return false;
        }
        if (FAILED(converter.As(source))) return false;
    }
    if (width) *width = w;
    if (height) *height = h;
    return true;
}

bool SavePng(IWICImagingFactory* wic, IWICBitmapSource* source,
             const std::wstring& path) {
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
        return false;
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) {
        return false;
    }
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    if (FAILED(encoder->CreateNewFrame(&frame, &properties))) return false;
    if (FAILED(frame->Initialize(properties.Get()))) return false;
    if (FAILED(frame->WriteSource(source, nullptr))) return false;
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return false;
    return true;
}

bool SaveThumbnail(IWICImagingFactory* wic, IWICBitmapSource* source,
                   const std::wstring& path, uint32_t max_edge) {
    UINT w = 0, h = 0;
    if (FAILED(source->GetSize(&w, &h)) || !w || !h) return false;
    const double scale = std::min(1.0, std::min(static_cast<double>(max_edge) / w,
                                                 static_cast<double>(max_edge) / h));
    const UINT tw = std::max(1u, static_cast<UINT>(w * scale));
    const UINT th = std::max(1u, static_cast<UINT>(h * scale));
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
    if (FAILED(scaler->Initialize(source, tw, th, WICBitmapInterpolationModeFant))) {
        return false;
    }
    return SavePng(wic, scaler.Get(), path);
}

// CF_DIB payload -> a BMP file image WIC can decode.
std::vector<uint8_t> DibToBmp(const std::vector<uint8_t>& dib) {
    if (dib.size() < sizeof(BITMAPINFOHEADER)) return {};
    BITMAPINFOHEADER header{};
    std::memcpy(&header, dib.data(), sizeof(header));
    if (header.biSize < sizeof(BITMAPINFOHEADER) || header.biSize > dib.size()) {
        return {};
    }
    uint32_t palette = 0;
    if (header.biBitCount <= 8) {
        palette = header.biClrUsed ? header.biClrUsed
                                   : (1u << header.biBitCount);
        palette *= 4;
    } else if (header.biSize == sizeof(BITMAPINFOHEADER) &&
               header.biCompression == BI_BITFIELDS) {
        palette = 12;
    }
    const size_t offset = 14 + header.biSize + palette;
    std::vector<uint8_t> bmp(offset + (dib.size() - header.biSize), 0);
    BITMAPFILEHEADER file_header{};
    file_header.bfType = 0x4D42;
    file_header.bfSize = static_cast<DWORD>(bmp.size());
    file_header.bfOffBits = static_cast<DWORD>(offset);
    std::memcpy(bmp.data(), &file_header, sizeof(file_header));
    std::memcpy(bmp.data() + 14, dib.data(), dib.size());
    return bmp;
}

bool EncodeImageAssets(const std::vector<uint8_t>& source_bytes,
                       const std::wstring& id, std::wstring* image_rel,
                       std::wstring* thumb_rel, uint32_t* width,
                       uint32_t* height, uint64_t* bytes) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICBitmapSource> source;
    UINT w = 0, h = 0;
    if (!DecodeImage(source_bytes, wic.Get(), &source, &w, &h)) return false;

    const std::wstring image_name = id + L".png";
    const std::wstring thumb_name = id + L".png";
    const std::wstring image_path =
        ClipboardAssetPath(AssetRelative(L"images", image_name));
    const std::wstring thumb_path =
        ClipboardAssetPath(AssetRelative(L"thumbs", thumb_name));
    const std::wstring image_dir = ClipboardAssetPath(L"images");
    const std::wstring thumb_dir = ClipboardAssetPath(L"thumbs");
    if (!EnsureDirectory(image_dir) || !EnsureDirectory(thumb_dir)) return false;
    if (!SavePng(wic.Get(), source.Get(), image_path)) return false;
    if (!SaveThumbnail(wic.Get(), source.Get(), thumb_path, 96)) return false;

    *image_rel = AssetRelative(L"images", image_name);
    *thumb_rel = AssetRelative(L"thumbs", thumb_name);
    if (width) *width = w;
    if (height) *height = h;
    if (bytes) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(image_path.c_str(), GetFileExInfoStandard,
                                 &data)) {
            *bytes = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) |
                     data.nFileSizeLow;
        }
    }
    return true;
}

std::vector<uint8_t> PngFileBytes(const ClipMeta& meta) {
    std::vector<uint8_t> bytes;
    if (!meta.image_file.empty()) {
        ReadClipPayload(meta.image_file, &bytes);
    }
    return bytes;
}

// PNG file -> CF_DIB payload (BITMAPINFOHEADER + bottom-up BGRA rows).
std::vector<uint8_t> PngToDib(const std::vector<uint8_t>& png) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return {};
    }
    ComPtr<IWICBitmapSource> source;
    UINT w = 0, h = 0;
    if (!DecodeImage(png, wic.Get(), &source, &w, &h)) return {};
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter))) return {};
    if (FAILED(converter->Initialize(source.Get(), GUID_WICPixelFormat32bppBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return {};
    }
    const UINT stride = w * 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(stride) * h);
    if (FAILED(converter->CopyPixels(nullptr, stride,
                                     static_cast<UINT>(pixels.size()),
                                     pixels.data()))) {
        return {};
    }
    const size_t header_size = sizeof(BITMAPINFOHEADER);
    std::vector<uint8_t> dib(header_size + pixels.size(), 0);
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(header);
    header.biWidth = static_cast<LONG>(w);
    header.biHeight = static_cast<LONG>(h);
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    header.biSizeImage = static_cast<DWORD>(pixels.size());
    std::memcpy(dib.data(), &header, sizeof(header));
    for (UINT row = 0; row < h; ++row) {
        std::memcpy(dib.data() + header_size + static_cast<size_t>(row) * stride,
                    pixels.data() + static_cast<size_t>(h - 1 - row) * stride,
                    stride);
    }
    return dib;
}

// ---- asset index -----------------------------------------------------------

void LoadAssetsLocked() {
    if (g_assets_loaded) return;
    g_assets_loaded = true;
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(ClipboardIndexPath(), &bytes)) return;
    const std::string text(bytes.begin(), bytes.end());
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(start, end - start);
        start = end + 1;
        std::string id, time, pinned, size;
        size_t tab = 0;
        auto next = [&](std::string* out) {
            const size_t pos = line.find('\t', tab);
            *out = line.substr(tab, pos == std::string::npos ? std::string::npos
                                                             : pos - tab);
            tab = pos == std::string::npos ? line.size() : pos + 1;
            return pos != std::string::npos;
        };
        if (!next(&id) || !next(&time) || !next(&pinned) || !next(&size)) {
            continue;
        }
        AssetIndexEntry entry;
        entry.time_ms = _strtoui64(time.c_str(), nullptr, 10);
        entry.pinned = pinned == "1";
        entry.bytes = _strtoui64(size.c_str(), nullptr, 10);
        if (!id.empty()) g_assets[ToWide(id)] = entry;
    }
}

bool RemoveAssetFilesLocked(const std::wstring& id) {
    const std::wstring names[] = {
        L".txt", L".html", L".rtf", L".files",
    };
    bool removed = false;
    for (const std::wstring& suffix : names) {
        const std::wstring path =
            ClipboardAssetPath(AssetRelative(L"payloads", id + suffix));
        if (DeleteFileW(path.c_str())) removed = true;
    }
    if (DeleteFileW(
            ClipboardAssetPath(AssetRelative(L"images", id + L".png")).c_str())) {
        removed = true;
    }
    if (DeleteFileW(
            ClipboardAssetPath(AssetRelative(L"thumbs", id + L".png")).c_str())) {
        removed = true;
    }
    return removed;
}

}  // namespace

// ---- public: coding --------------------------------------------------------

std::string ClipEscape(const std::wstring& text) { return PercentEncode(text); }

std::wstring ClipUnescape(const std::string& text) {
    return PercentDecode(text);
}

std::string EncodeClipFields(const ClipFields& fields, bool sentinel) {
    std::string out;
    if (sentinel) out = "\x1ePIMECLIP1&";
    bool first = true;
    for (const auto& entry : fields) {
        if (entry.first.empty() || entry.second.empty()) continue;
        if (!first) out.push_back('&');
        out += entry.first;
        out.push_back('=');
        out += entry.second;
        first = false;
    }
    return out;
}

bool DecodeClipFields(const std::string& text, ClipFields* out) {
    if (!out) return false;
    out->clear();
    const char* prefix = "\x1ePIMECLIP1&";
    size_t start = 0;
    if (text.rfind(prefix, 0) == 0) {
        start = std::strlen(prefix);
    }
    while (start < text.size()) {
        size_t end = text.find('&', start);
        if (end == std::string::npos) end = text.size();
        const std::string pair = text.substr(start, end - start);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && eq > 0) {
            (*out)[pair.substr(0, eq)] = pair.substr(eq + 1);
        }
        start = end + 1;
    }
    return !out->empty();
}

ClipFields ClipFieldsFrom(const ClipMeta& meta) {
    ClipFields f;
    Put(&f, "id", meta.id);
    Put(&f, "kind", meta.kind);
    Put(&f, "sub", meta.sub);
    Put(&f, "text", meta.text);
    Put(&f, "preview", meta.preview);
    Put(&f, "text_file", meta.text_file);
    Put(&f, "html_file", meta.html_file);
    Put(&f, "rtf_file", meta.rtf_file);
    Put(&f, "files_file", meta.files_file);
    Put(&f, "image_file", meta.image_file);
    Put(&f, "thumb_file", meta.thumb_file);
    Put(&f, "color", meta.color);
    Put(&f, "app", meta.app);
    Put(&f, "app_path", meta.app_path);
    Put(&f, "note", meta.note);
    Put(&f, "url", meta.url);
    Put(&f, "url_title", meta.url_title);
    PutNumber(&f, "img_w", meta.img_w);
    PutNumber(&f, "img_h", meta.img_h);
    PutNumber(&f, "fc", meta.file_count);
    PutNumber(&f, "time", meta.time_ms);
    PutNumber(&f, "bytes", meta.bytes);
    PutNumber(&f, "use", meta.use);
    PutBool(&f, "pinned", meta.pinned);
    PutBool(&f, "missing", meta.missing);
    return f;
}

ClipMeta ClipMetaFrom(const ClipFields& fields) {
    ClipMeta meta;
    meta.id = WideValue(fields, "id");
    meta.kind = WideValue(fields, "kind");
    meta.sub = WideValue(fields, "sub");
    meta.text = WideValue(fields, "text");
    meta.preview = WideValue(fields, "preview");
    meta.text_file = WideValue(fields, "text_file");
    meta.html_file = WideValue(fields, "html_file");
    meta.rtf_file = WideValue(fields, "rtf_file");
    meta.files_file = WideValue(fields, "files_file");
    meta.image_file = WideValue(fields, "image_file");
    meta.thumb_file = WideValue(fields, "thumb_file");
    meta.color = WideValue(fields, "color");
    meta.app = WideValue(fields, "app");
    meta.app_path = WideValue(fields, "app_path");
    meta.note = WideValue(fields, "note");
    meta.url = WideValue(fields, "url");
    meta.url_title = WideValue(fields, "url_title");
    meta.img_w = U32Value(fields, "img_w");
    meta.img_h = U32Value(fields, "img_h");
    meta.file_count = U32Value(fields, "fc");
    meta.time_ms = U64Value(fields, "time");
    meta.bytes = U64Value(fields, "bytes");
    meta.use = std::max(1u, U32Value(fields, "use"));
    meta.pinned = Value(fields, "pinned") == "1";
    meta.missing = Value(fields, "missing") == "1";
    const std::wstring files = WideValue(fields, "files");
    size_t start = 0;
    while (start <= files.size()) {
        const size_t end = files.find(L'\n', start);
        const std::wstring path =
            files.substr(start, end == std::wstring::npos ? std::wstring::npos
                                                          : end - start);
        if (!path.empty()) meta.files.push_back(path);
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return meta;
}

// ---- public: paths ---------------------------------------------------------

std::wstring ClipboardDir() {
    return PathJoin(DataDirectory(), L"clipboard");
}

std::wstring ClipboardAssetPath(const std::wstring& relative) {
    return PathJoin(ClipboardDir(), relative);
}

bool ClipboardAssetExists(const std::wstring& relative) {
    return !relative.empty() && FileExists(ClipboardAssetPath(relative));
}

bool ResolveClipAsset(const std::wstring& relative, std::wstring* absolute) {
    if (relative.empty()) return false;
    if (relative.find(L"..") != std::wstring::npos) return false;
    const std::wstring path = ClipboardAssetPath(relative);
    if (!FileExists(path)) return false;
    if (absolute) *absolute = path;
    return true;
}

bool WriteClipAsset(const std::wstring& subdir, const std::wstring& name,
                    const std::vector<uint8_t>& bytes,
                    std::wstring* relative) {
    const std::wstring dir = ClipboardAssetPath(subdir);
    if (!EnsureDirectory(dir)) return false;
    const std::wstring rel = AssetRelative(subdir, name);
    if (!WriteFileBytes(ClipboardAssetPath(rel), bytes)) return false;
    if (relative) *relative = rel;
    return true;
}

bool ReadClipPayload(const std::wstring& relative, std::vector<uint8_t>* bytes) {
    if (!relative.empty() && relative.find(L"..") == std::wstring::npos) {
        return ReadFileBytes(ClipboardAssetPath(relative), bytes);
    }
    return false;
}

// ---- public: asset index ---------------------------------------------------

void LoadAssetIndex() {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
}

void ReloadAssetIndex() {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    g_assets.clear();
    g_assets_loaded = false;
    LoadAssetsLocked();
}

void ClearClipAssets() {
    {
        std::lock_guard<std::mutex> lock(g_asset_mutex);
        g_assets.clear();
        g_assets_loaded = true;
    }
    DeleteDirectory(ClipboardAssetPath(L"payloads"));
    DeleteDirectory(ClipboardAssetPath(L"images"));
    DeleteDirectory(ClipboardAssetPath(L"thumbs"));
    DeleteFileW(ClipboardIndexPath().c_str());
}

void SaveAssetIndex() {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    std::string text;
    for (const auto& entry : g_assets) {
        text += ToUtf8(entry.first);
        text.push_back('\t');
        text += std::to_string(entry.second.time_ms);
        text.push_back('\t');
        text.push_back(entry.second.pinned ? '1' : '0');
        text.push_back('\t');
        text += std::to_string(entry.second.bytes);
        text.push_back('\n');
    }
    if (!EnsureDirectory(ClipboardDir())) return;
    const std::wstring path = ClipboardIndexPath();
    const std::wstring temp = path + L".tmp";
    std::vector<uint8_t> bytes(text.begin(), text.end());
    if (WriteFileBytes(temp, bytes)) {
        MoveFileExW(temp.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
}

void RememberAsset(const std::wstring& id, uint64_t time_ms, uint64_t bytes,
                   bool pinned) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    AssetIndexEntry& entry = g_assets[id];
    if (!entry.time_ms) entry.time_ms = time_ms;
    entry.time_ms = std::max(entry.time_ms, time_ms);
    entry.bytes = bytes;
    entry.pinned = entry.pinned || pinned;
}

void SetAssetPinned(const std::wstring& id, bool pinned) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    const auto it = g_assets.find(id);
    if (it != g_assets.end()) it->second.pinned = pinned;
}

void ForgetAsset(const std::wstring& id) {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    g_assets.erase(id);
}

void RemoveClipAssets(const std::wstring& id) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    RemoveAssetFilesLocked(id);
    g_assets.erase(id);
}

void CollectClipAssets(uint32_t max_items, uint32_t retention_days) {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const uint64_t retention_ms =
        static_cast<uint64_t>(retention_days) * 24ull * 60ull * 60ull * 1000ull;

    std::vector<std::pair<std::wstring, AssetIndexEntry>> entries;
    entries.reserve(g_assets.size());
    for (const auto& entry : g_assets) entries.push_back(entry);
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.second.time_ms > b.second.time_ms;
    });

    uint32_t kept = 0;
    std::vector<std::wstring> remove;
    for (const auto& entry : entries) {
        const bool expired = retention_days > 0 && entry.second.time_ms > 0 &&
                             now > entry.second.time_ms &&
                             now - entry.second.time_ms > retention_ms;
        const bool excess = !entry.second.pinned && kept >= max_items;
        if (!entry.second.pinned && (expired || excess)) {
            remove.push_back(entry.first);
            continue;
        }
        if (!entry.second.pinned) ++kept;
    }
    for (const std::wstring& id : remove) {
        RemoveAssetFilesLocked(id);
        g_assets.erase(id);
    }
}

// ---- public: capture -------------------------------------------------------

bool CaptureClipboard(const CaptureOptions& options, ClipMeta* out,
                      std::wstring* reason) {
    EnsureClipboardFormats();
    if (reason) reason->clear();
    bool opened = false;
    for (int attempt = 0; attempt < 4 && !opened; ++attempt) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(8);
    }
    if (!opened) {
        if (reason) *reason = L"open";
        return false;
    }

    bool skip = false;
    if (g_format_ignore && IsClipboardFormatAvailable(g_format_ignore)) skip = true;
    if (!skip && g_format_priv_exclude &&
        IsClipboardFormatAvailable(g_format_priv_exclude)) {
        skip = true;
    }
    if (!skip && g_format_priv_viewer &&
        IsClipboardFormatAvailable(g_format_priv_viewer)) {
        skip = true;
    }
    if (!skip && g_format_can_include && IsClipboardFormatAvailable(g_format_can_include)) {
        DWORD include = 1;
        if (ReadDword(GetClipboardData(g_format_can_include), &include) &&
            include == 0) {
            skip = true;
        }
    }
    if (skip) {
        CloseClipboard();
        if (reason) *reason = L"private";
        return false;
    }

    ClipMeta meta;
    meta.time_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());

    // File list wins over its text shadow, as in Explorer.
    if (options.capture_files && IsClipboardFormatAvailable(CF_HDROP)) {
        if (g_format_drop_effect &&
            IsClipboardFormatAvailable(g_format_drop_effect)) {
            DWORD effect = 0;
            if (ReadDword(GetClipboardData(g_format_drop_effect), &effect) &&
                (effect & kDropEffectMove) != 0 &&
                (effect & kDropEffectCopy) == 0) {
                CloseClipboard();
                if (reason) *reason = L"cut";
                return false;
            }
        }
        const HANDLE data = GetClipboardData(CF_HDROP);
        const auto drop = static_cast<HDROP>(data);
        if (drop) {
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count && meta.files.size() < 512; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (!len) continue;
                std::wstring path(len + 1, L'\0');
                if (!DragQueryFileW(drop, i, path.data(), len + 1)) continue;
                path.resize(len);
                meta.files.push_back(std::move(path));
            }
        }
        if (!meta.files.empty()) {
            std::wstring joined;
            for (size_t i = 0; i < meta.files.size(); ++i) {
                if (i) joined.push_back(L'\n');
                joined += meta.files[i];
            }
            meta.kind = L"files";
            meta.sub = L"file";
            meta.file_count = static_cast<uint32_t>(meta.files.size());
            meta.text = joined;
            meta.preview = ClipPreview(joined, 120);
        }
    }

    std::vector<uint8_t> html_bytes;
    std::vector<uint8_t> rtf_bytes;
    if (meta.kind.empty() && options.capture_text) {
        std::wstring text;
        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            const HANDLE data = GetClipboardData(CF_UNICODETEXT);
            if (const auto* value =
                    static_cast<const wchar_t*>(GlobalLock(data))) {
                size_t len = 0;
                while (len < kMaxTextChars && value[len]) ++len;
                text.assign(value, len);
                GlobalUnlock(data);
            }
        }
        if (!text.empty()) {
            meta.kind = L"text";
            meta.sub = L"plain";
            meta.text = std::move(text);
        }
        if (g_format_html && IsClipboardFormatAvailable(g_format_html)) {
            if (ReadGlobalBytes(GetClipboardData(g_format_html), &html_bytes)) {
                meta.kind = L"rich";
                meta.sub = L"html";
            }
        }
        if (g_format_rtf && IsClipboardFormatAvailable(g_format_rtf)) {
            if (ReadGlobalBytes(GetClipboardData(g_format_rtf), &rtf_bytes)) {
                if (meta.kind.empty() || meta.kind == L"text") {
                    meta.kind = L"rich";
                }
                if (meta.sub == L"plain") meta.sub = L"rtf";
            }
        }
        if (meta.kind.empty() && !meta.text.empty()) meta.kind = L"text";
    }

    std::vector<uint8_t> png_bytes;
    if (meta.kind.empty() && options.capture_images) {
        if (g_format_png && IsClipboardFormatAvailable(g_format_png)) {
            ReadGlobalBytes(GetClipboardData(g_format_png), &png_bytes);
        }
        if (png_bytes.empty() && IsClipboardFormatAvailable(CF_DIB)) {
            std::vector<uint8_t> dib;
            if (ReadGlobalBytes(GetClipboardData(CF_DIB), &dib)) {
                png_bytes = DibToBmp(dib);
            }
        }
        if (!png_bytes.empty()) {
            const uint64_t limit =
                static_cast<uint64_t>(options.max_image_mb) * 1024ull * 1024ull;
            if (limit && png_bytes.size() > limit) {
                CloseClipboard();
                if (reason) *reason = L"image-too-big";
                return false;
            }
            meta.kind = L"image";
            meta.sub = L"image";
        }
    }

    CloseClipboard();
    if (meta.kind.empty()) {
        if (reason) *reason = L"unsupported";
        return false;
    }

    // Assets: compute the content id first, then write only what changed.
    std::vector<std::vector<uint8_t>> parts;
    if (!meta.text.empty()) parts.push_back(ToBytes(meta.text));
    if (!html_bytes.empty()) parts.push_back(html_bytes);
    if (!rtf_bytes.empty()) parts.push_back(rtf_bytes);
    if (!png_bytes.empty()) parts.push_back(png_bytes);
    meta.id = MakeId(meta.kind, parts);
    const std::wstring id = meta.id;
    meta.preview = meta.preview.empty() ? ClipPreview(meta.text, 120) : meta.preview;

    std::wstring relative;
    if (!meta.text.empty()) {
        std::vector<uint8_t> bytes = ToBytes(meta.text);
        meta.bytes += bytes.size();
        const bool inline_text =
            static_cast<uint32_t>(meta.text.size()) <= options.inline_chars;
        WriteClipAsset(L"payloads", id + L".txt", bytes, &relative);
        meta.text_file = relative;
        if (!inline_text) meta.text.clear();
    }
    if (!html_bytes.empty()) {
        meta.bytes += html_bytes.size();
        WriteClipAsset(L"payloads", id + L".html", html_bytes, &relative);
        meta.html_file = relative;
    }
    if (!rtf_bytes.empty()) {
        meta.bytes += rtf_bytes.size();
        WriteClipAsset(L"payloads", id + L".rtf", rtf_bytes, &relative);
        meta.rtf_file = relative;
    }
    if (!meta.files.empty()) {
        std::wstring joined;
        for (size_t i = 0; i < meta.files.size(); ++i) {
            if (i) joined.push_back(L'\n');
            joined += meta.files[i];
        }
        std::vector<uint8_t> bytes = ToBytes(joined);
        meta.bytes += bytes.size();
        WriteClipAsset(L"payloads", id + L".files", bytes, &relative);
        meta.files_file = relative;
    }
    if (!png_bytes.empty()) {
        if (!EncodeImageAssets(png_bytes, id, &meta.image_file,
                               &meta.thumb_file, &meta.img_w, &meta.img_h,
                               &meta.bytes)) {
            if (reason) *reason = L"image-decode";
            return false;
        }
        meta.preview = L"图片 " + std::to_wstring(meta.img_w) + L"×" +
                       std::to_wstring(meta.img_h);
    }

    // The URL / color probes are cheap; the plugin does the richer taxonomy.
    std::wstring trimmed = meta.text;
    while (!trimmed.empty() && iswspace(trimmed.front())) trimmed.erase(0, 1);
    while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();
    if (trimmed.rfind(L"http://", 0) == 0 || trimmed.rfind(L"https://", 0) == 0 ||
        trimmed.rfind(L"www.", 0) == 0) {
        meta.sub = L"url";
        meta.url = trimmed;
    } else if (ParseColorText(trimmed, &meta.color)) {
        meta.sub = L"color";
    } else if (meta.kind == L"text" && trimmed.find(L'\n') == std::wstring::npos &&
               trimmed.find(L'\\') != std::wstring::npos) {
        meta.sub = L"path";
    }

    RememberAsset(meta.id, meta.time_ms, meta.bytes, false);
    SaveAssetIndex();
    if (out) *out = std::move(meta);
    return true;
}

bool CaptureFileList(const std::vector<std::wstring>& paths,
                     uint32_t inline_chars, ClipMeta* out) {
    if (paths.empty()) return false;
    ClipMeta meta;
    meta.kind = L"files";
    meta.sub = L"file";
    meta.file_count = static_cast<uint32_t>(paths.size());
    meta.time_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    for (const std::wstring& path : paths) {
        if (path.empty()) continue;
        meta.files.push_back(path);
        if (!meta.text.empty()) meta.text.push_back(L'\n');
        meta.text += path;
    }
    meta.preview = ClipPreview(meta.text, 120);
    std::vector<std::vector<uint8_t>> parts{ToBytes(meta.text)};
    meta.id = MakeId(meta.kind, parts);
    std::wstring relative;
    const std::vector<uint8_t> text_bytes = ToBytes(meta.text);
    meta.bytes = text_bytes.size();
    WriteClipAsset(L"payloads", meta.id + L".txt", text_bytes, &relative);
    meta.text_file = relative;
    std::vector<uint8_t> files_bytes = ToBytes(meta.text);
    WriteClipAsset(L"payloads", meta.id + L".files", files_bytes, &relative);
    meta.files_file = relative;
    if (static_cast<uint32_t>(meta.text.size()) > inline_chars) {
        meta.text.clear();
    }
    RememberAsset(meta.id, meta.time_ms, meta.bytes, false);
    SaveAssetIndex();
    if (out) *out = std::move(meta);
    return true;
}

// ---- public: classification helpers ---------------------------------------

bool ParseColorText(const std::wstring& text, std::wstring* hex) {
    if (text.empty()) return false;
    auto hex_digit = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
    };
    if (text[0] == L'#') {
        const std::wstring body = text.substr(1);
        if (body.size() == 3 || body.size() == 4 || body.size() == 6 ||
            body.size() == 8) {
            for (wchar_t c : body) {
                if (hex_digit(c) < 0) return false;
            }
            std::wstring expanded;
            if (body.size() <= 4) {
                for (wchar_t c : body) {
                    expanded.push_back(c);
                    expanded.push_back(c);
                }
            } else {
                expanded = body;
            }
            if (expanded.size() == 8) {
                // CSS #RRGGBBAA -> #AARRGGBB for the swatch.
                std::wstring argb = L"#";
                argb += expanded.substr(6, 2);
                argb += expanded.substr(0, 6);
                *hex = argb;
            } else {
                *hex = L"#" + expanded.substr(0, 6);
            }
            return true;
        }
    }
    const std::wstring lower = [&] {
        std::wstring s = text;
        for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
        return s;
    }();
    if (lower.rfind(L"rgb(", 0) == 0 || lower.rfind(L"rgba(", 0) == 0) {
        const size_t open = lower.find(L'(');
        const size_t close = lower.find(L')');
        if (open == std::wstring::npos || close == std::wstring::npos) return false;
        std::wstring body = lower.substr(open + 1, close - open - 1);
        int values[4] = {0, 0, 0, 255};
        int count = 0;
        size_t start = 0;
        for (int i = 0; i < 4 && start <= body.size(); ++i) {
            const size_t comma = body.find(L',', start);
            std::wstring token =
                body.substr(start, comma == std::wstring::npos
                                        ? std::wstring::npos
                                        : comma - start);
            token.erase(std::remove_if(token.begin(), token.end(),
                                       [](wchar_t c) { return iswspace(c); }),
                        token.end());
            if (token.empty()) break;
            values[i] = std::clamp(_wtoi(token.c_str()), 0, 255);
            ++count;
            if (comma == std::wstring::npos) break;
            start = comma + 1;
        }
        if (count < 3) return false;
        wchar_t buffer[10] = {};
        swprintf_s(buffer, L"#%02X%02X%02X", values[0], values[1], values[2]);
        *hex = buffer;
        return true;
    }
    return false;
}

std::wstring ClipPreview(const std::wstring& text, uint32_t chars) {
    std::wstring line;
    line.reserve(std::min<size_t>(text.size(), chars + 16));
    bool space = false;
    for (wchar_t c : text) {
        const bool whitespace = c == L' ' || c == L'\t' || c == L'\r' ||
                                c == L'\n' || c == 0x3000;
        if (whitespace) {
            space = !line.empty();
            continue;
        }
        if (space) {
            line.push_back(L' ');
            space = false;
        }
        line.push_back(c);
        if (line.size() >= chars) break;
    }
    while (!line.empty() && line.back() == L' ') line.pop_back();
    if (line.empty()) return L"（空白）";
    if (line.size() >= chars) line += L"…";
    return line;
}

// ---- public: clipboard write -----------------------------------------------

void InitClipboardFormats() { EnsureClipboardFormats(); }

bool ClipboardWriteIsOurs() {
    EnsureClipboardFormats();
    return g_format_ignore && IsClipboardFormatAvailable(g_format_ignore);
}

bool ReadClipText(const ClipMeta& meta, std::wstring* text) {
    if (!meta.text.empty()) {
        if (text) *text = meta.text;
        return true;
    }
    std::vector<uint8_t> bytes;
    if (ReadClipPayload(meta.text_file, &bytes)) {
        if (text) *text = ToWide(std::string(bytes.begin(), bytes.end()));
        return true;
    }
    return false;
}

bool ReadClipFilePaths(const ClipMeta& meta, std::vector<std::wstring>* paths) {
    if (paths) paths->clear();
    std::vector<uint8_t> bytes;
    if (!ReadClipPayload(meta.files_file, &bytes)) return false;
    const std::wstring text = ToWide(std::string(bytes.begin(), bytes.end()));
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = text.find(L'\n', start);
        std::wstring path =
            text.substr(start, end == std::wstring::npos ? std::wstring::npos
                                                         : end - start);
        if (!path.empty()) {
            if (paths) paths->push_back(std::move(path));
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return paths && !paths->empty();
}

namespace {

bool SetClipboardBytes(UINT format, const std::vector<uint8_t>& bytes,
                       size_t extra = 0) {
    if (bytes.empty()) return true;
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes.size() + extra);
    if (!memory) return false;
    void* target = GlobalLock(memory);
    if (!target) {
        GlobalFree(memory);
        return false;
    }
    std::memcpy(target, bytes.data(), bytes.size());
    if (extra) std::memset(static_cast<uint8_t*>(target) + bytes.size(), 0, extra);
    GlobalUnlock(memory);
    if (!SetClipboardData(format, memory)) {
        GlobalFree(memory);
        return false;
    }
    return true;
}

bool SetClipboardText(const std::wstring& text) {
    if (text.empty()) return true;
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return false;
    void* target = GlobalLock(memory);
    if (!target) {
        GlobalFree(memory);
        return false;
    }
    std::memcpy(target, text.c_str(), bytes);
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_UNICODETEXT, memory)) {
        GlobalFree(memory);
        return false;
    }
    return true;
}

bool SetClipboardDropFiles(const std::vector<std::wstring>& files) {
    if (files.empty()) return false;
    size_t chars = 1;
    for (const auto& file : files) chars += file.size() + 1;
    const size_t header = sizeof(DROPFILES);
    const size_t bytes = header + chars * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return false;
    auto* drop = static_cast<DROPFILES*>(GlobalLock(memory));
    if (!drop) {
        GlobalFree(memory);
        return false;
    }
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    auto* cursor = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(drop) +
                                             header);
    for (const auto& file : files) {
        std::memcpy(cursor, file.c_str(), file.size() * sizeof(wchar_t));
        cursor += file.size();
        *cursor++ = L'\0';
    }
    *cursor = L'\0';
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_HDROP, memory)) {
        GlobalFree(memory);
        return false;
    }
    return true;
}

}  // namespace

bool WriteClipboardEntry(const ClipMeta& meta, bool plain_text) {
    EnsureClipboardFormats();
    std::wstring text;
    ReadClipText(meta, &text);
    std::vector<uint8_t> html, rtf;
    if (!plain_text) {
        ReadClipPayload(meta.html_file, &html);
        ReadClipPayload(meta.rtf_file, &rtf);
    }
    std::vector<std::wstring> files;
    if (meta.kind == L"files") ReadClipFilePaths(meta, &files);
    std::vector<uint8_t> png = PngFileBytes(meta);

    bool opened = false;
    for (int attempt = 0; attempt < 4 && !opened; ++attempt) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(8);
    }
    if (!opened) return false;
    EmptyClipboard();
    DWORD marker = 1;
    SetClipboardBytes(g_format_ignore,
                      std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&marker),
                                           reinterpret_cast<uint8_t*>(&marker) +
                                               sizeof(marker)));
    if (meta.kind == L"image") {
        SetClipboardBytes(g_format_png, png);
        const std::vector<uint8_t> dib = PngToDib(png);
        if (!dib.empty()) SetClipboardBytes(CF_DIB, dib);
        if (!text.empty()) SetClipboardText(text);
    } else if (meta.kind == L"files") {
        SetClipboardDropFiles(files);
        if (!text.empty()) SetClipboardText(text);
    } else {
        SetClipboardText(text);
        if (!html.empty()) SetClipboardBytes(g_format_html, html);
        if (!rtf.empty()) SetClipboardBytes(g_format_rtf, rtf);
    }
    CloseClipboard();
    return true;
}

bool SendPasteKey() {
    INPUT inputs[4] = {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CONTROL;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = 'V';
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = 'V';
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_CONTROL;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    return SendInput(4, inputs, sizeof(INPUT)) == 4;
}

bool OpenClipUrl(const ClipMeta& meta) {
    std::wstring url = meta.url;
    if (url.empty()) ReadClipText(meta, &url);
    if (url.empty()) return false;
    if (url.rfind(L"www.", 0) == 0) url = L"https://" + url;
    if (url.rfind(L"http://", 0) != 0 && url.rfind(L"https://", 0) != 0) {
        return false;
    }
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open",
                                                   url.c_str(), nullptr,
                                                   nullptr, SW_SHOWNORMAL)) > 32;
}

bool RevealClipInExplorer(const ClipMeta& meta) {
    std::vector<std::wstring> files;
    if (!ReadClipFilePaths(meta, &files) || files.empty()) {
        ReadClipText(meta, &files.emplace_back());
        if (files.size() == 1 && files[0].empty()) return false;
    }
    for (const std::wstring& file : files) {
        if (!FileExists(file)) continue;
        const std::wstring argument = L"/select,\"" + file + L"\"";
        reinterpret_cast<INT_PTR>(
            ShellExecuteW(nullptr, L"open", L"explorer.exe", argument.c_str(),
                          nullptr, SW_SHOWNORMAL));
        return true;
    }
    return false;
}

bool SaveClipImage(HWND owner, const ClipMeta& meta) {
    std::vector<uint8_t> bytes;
    if (!ReadClipPayload(meta.image_file, &bytes)) return false;
    wchar_t path[MAX_PATH] = L"clipboard.png";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"PNG 图片\0*.png\0所有文件\0*.*\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = static_cast<DWORD>(std::size(path));
    ofn.lpstrDefExt = L"png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) return false;
    return WriteFileBytes(path, bytes);
}

// ---- public: source app / title --------------------------------------------

void ForegroundApp(std::wstring* name, std::wstring* path) {
    if (name) name->clear();
    if (path) path->clear();
    const HWND hwnd = GetForegroundWindow();
    if (!hwnd) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return;
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return;
    wchar_t buffer[MAX_PATH * 2] = {};
    DWORD size = static_cast<DWORD>(std::size(buffer));
    if (QueryFullProcessImageNameW(process, 0, buffer, &size)) {
        const std::wstring full = buffer;
        if (path) *path = full;
        if (name) {
            std::wstring file = PathFileName(full);
            const size_t dot = file.rfind(L'.');
            if (dot != std::wstring::npos) file.resize(dot);
            *name = file;
        }
    }
    CloseHandle(process);
}

std::wstring TransformClipText(const std::wstring& text, ClipTransform kind) {
    if (text.empty()) return text;
    if (kind == ClipTransform::JsonPretty ||
        kind == ClipTransform::JsonMinify) {
        const std::wstring trimmed = [&] {
            size_t start = 0;
            size_t end = text.size();
            while (start < end && iswspace(text[start])) ++start;
            while (end > start && iswspace(text[end - 1])) --end;
            return text.substr(start, end - start);
        }();
        if (trimmed.size() < 2 ||
            !((trimmed.front() == L'{' && trimmed.back() == L'}') ||
              (trimmed.front() == L'[' && trimmed.back() == L']'))) {
            return text;
        }
        std::wstring out;
        out.reserve(text.size() + text.size() / 2);
        int indent = 0;
        bool in_string = false;
        bool escaped = false;
        auto newline = [&](int depth) {
            if (kind == ClipTransform::JsonPretty) {
                out.push_back(L'\n');
                out.append(static_cast<size_t>(depth) * 2, L' ');
            }
        };
        for (size_t i = 0; i < trimmed.size(); ++i) {
            const wchar_t c = trimmed[i];
            if (in_string) {
                out.push_back(c);
                if (escaped) {
                    escaped = false;
                } else if (c == L'\\') {
                    escaped = true;
                } else if (c == L'"') {
                    in_string = false;
                }
                continue;
            }
            if (c == L'"') {
                in_string = true;
                out.push_back(c);
                continue;
            }
            if (iswspace(c)) continue;
            if (c == L'{' || c == L'[') {
                out.push_back(c);
                const wchar_t next = i + 1 < trimmed.size() ? trimmed[i + 1] : 0;
                if (kind == ClipTransform::JsonPretty &&
                    !(next == L'}' || next == L']')) {
                    ++indent;
                    newline(indent);
                }
            } else if (c == L'}' || c == L']') {
                if (kind == ClipTransform::JsonPretty) {
                    const wchar_t prev = i > 0 ? trimmed[i - 1] : 0;
                    if (!(prev == L'{' || prev == L'[')) {
                        --indent;
                        newline(indent < 0 ? 0 : indent);
                    }
                }
                out.push_back(c);
            } else if (c == L',') {
                out.push_back(c);
                newline(indent);
            } else if (c == L':') {
                out.push_back(c);
                if (kind == ClipTransform::JsonPretty) out.push_back(L' ');
            } else {
                out.push_back(c);
            }
        }
        return out;
    }
    if (kind == ClipTransform::UntrackUrl) {
        const std::wstring trimmed = [&] {
            size_t start = 0, end = text.size();
            while (start < end && iswspace(text[start])) ++start;
            while (end > start && iswspace(text[end - 1])) --end;
            return text.substr(start, end - start);
        }();
        const size_t query = trimmed.find(L'?');
        if (query == std::wstring::npos ||
            (trimmed.rfind(L"http://", 0) != 0 &&
             trimmed.rfind(L"https://", 0) != 0)) {
            return text;
        }
        const std::wstring base = trimmed.substr(0, query);
        std::wstring tail = trimmed.substr(query + 1);
        const size_t hash = tail.find(L'#');
        std::wstring fragment;
        if (hash != std::wstring::npos) {
            fragment = tail.substr(hash);
            tail.resize(hash);
        }
        static const wchar_t* kTracking[] = {
            L"utm_", L"fbclid", L"gclid", L"msclkid", L"yclid", L"twclid",
            L"igshid", L"mc_cid", L"mc_eid", L"_hsenc", L"_hsmi", L"mkt_tok",
            L"spm", L"vd_source", L"unique_k", L"share_source",
            L"share_medium", L"share_plat", L"xsec_token", L"xsec_source",
            L"scene", L"srcid", L"chksm",
        };
        std::wstring kept;
        size_t start = 0;
        bool removed = false;
        while (start <= tail.size()) {
            size_t end = tail.find(L'&', start);
            std::wstring pair =
                tail.substr(start, end == std::wstring::npos ? std::wstring::npos
                                                             : end - start);
            const size_t eq = pair.find(L'=');
            const std::wstring key = pair.substr(0, eq);
            bool drop = false;
            for (const wchar_t* prefix : kTracking) {
                if (key.rfind(prefix, 0) == 0) {
                    drop = true;
                    break;
                }
            }
            if (drop) {
                removed = true;
            } else if (!pair.empty()) {
                if (!kept.empty()) kept.push_back(L'&');
                kept += pair;
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        if (!removed) return text;
        std::wstring out = base;
        if (!kept.empty()) out += L"?" + kept;
        out += fragment;
        return out;
    }
    if (kind == ClipTransform::MergePdfLines) {
        // Normalize, then join hard-wrapped lines while preserving blank-line
        // paragraph breaks, bullets and hyphenated English words.
        std::wstring normalized;
        normalized.reserve(text.size());
        for (wchar_t c : text) {
            if (c == L'\r') continue;
            normalized.push_back(c);
        }
        std::vector<std::wstring> lines;
        size_t start = 0;
        while (start <= normalized.size()) {
            size_t end = normalized.find(L'\n', start);
            std::wstring line = normalized.substr(
                start, end == std::wstring::npos ? std::wstring::npos
                                                 : end - start);
            while (!line.empty() && iswspace(line.front())) line.erase(0, 1);
            while (!line.empty() && iswspace(line.back())) line.pop_back();
            lines.push_back(std::move(line));
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        std::wstring out;
        bool previous_blank = false;
        bool content = false;
        for (const std::wstring& line : lines) {
            if (line.empty()) {
                if (content) previous_blank = true;
                continue;
            }
            if (previous_blank) {
                if (!out.empty()) out += L"\n\n";
                previous_blank = false;
                content = false;
            }
            if (!content) {
                out += line;
                content = true;
                continue;
            }
            const wchar_t prev = out.back();
            const wchar_t next = line.front();
            const bool bullet =
                line.size() >= 2 &&
                ((line[0] == L'-' || line[0] == L'*' || line[0] == 0x2022) &&
                 iswspace(line[1]));
            if (bullet) {
                out.push_back(L'\n');
                out += line;
                continue;
            }
            if (prev == L'-' && out.size() >= 2 &&
                ((out[out.size() - 2] >= L'a' && out[out.size() - 2] <= L'z') ||
                 (out[out.size() - 2] >= L'A' && out[out.size() - 2] <= L'Z')) &&
                next >= L'a' && next <= L'z') {
                out.pop_back();
                out += line;
                continue;
            }
            const auto cjk = [](wchar_t c) {
                return (c >= 0x2E80 && c <= 0x9FFF) ||
                       (c >= 0xAC00 && c <= 0xD7A3) ||
                       (c >= 0xF900 && c <= 0xFAFF) ||
                       (c >= 0xFF00 && c <= 0xFF60);
            };
            if (cjk(prev) && cjk(next)) {
                out += line;
            } else {
                out.push_back(L' ');
                out += line;
            }
        }
        return out;
    }
    return text;
}

std::wstring FetchUrlTitle(const std::wstring& url) {
    if (url.empty()) return {};
    // Never fetch private-looking links: credentials, signed CDN URLs, search
    // results, or anything with a query that looks like an auth token.
    const std::wstring lower = [&] {
        std::wstring s = url;
        for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
        return s;
    }();
    const wchar_t* blocked[] = {L"token=", L"sign=", L"signature=", L"auth=",
                                L"password=", L"session=", L"key=", L"@",
                                L"localhost", L"127.0.0.1"};
    for (const wchar_t* token : blocked) {
        if (lower.find(token) != std::wstring::npos) return {};
    }

    std::wstring wide = url;
    if (wide.rfind(L"www.", 0) == 0) wide = L"https://" + wide;
    HINTERNET session = WinHttpOpen(L"PIME clipboard title/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return {};
    WinHttpSetTimeouts(session, 2500, 2500, 2500, 2500);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = static_cast<DWORD>(std::size(host));
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) {
        WinHttpCloseHandle(session);
        return {};
    }
    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    if (!connect) {
        WinHttpCloseHandle(session);
        return {};
    }
    const DWORD flags = parts.nScheme == INTERNET_SCHEME_HTTPS
                            ? WINHTTP_FLAG_SECURE
                            : 0;
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", path, nullptr,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return {};
    }
    std::wstring title;
    if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0;
        DWORD status_size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE |
                                         WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
            std::string html;
            char buffer[4096];
            while (html.size() < 128 * 1024) {
                DWORD read = 0;
                if (!WinHttpReadData(request, buffer, sizeof(buffer), &read) ||
                    read == 0) {
                    break;
                }
                html.append(buffer, read);
            }
            size_t lt = 0;
            while ((lt = html.find("<title", lt)) != std::string::npos) {
                const size_t open = html.find('>', lt);
                if (open == std::string::npos) break;
                const size_t close = html.find("</title", open + 1);
                if (close == std::string::npos) break;
                std::string raw = html.substr(open + 1, close - open - 1);
                for (size_t i = 0; i < raw.size();) {
                    if (raw[i] == '\n' || raw[i] == '\r' || raw[i] == '\t') {
                        raw.replace(i, 1, " ");
                        continue;
                    }
                    ++i;
                }
                title = ToWide(raw);
                break;
            }
        }
    }
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    while (!title.empty() && iswspace(title.front())) title.erase(0, 1);
    while (!title.empty() && iswspace(title.back())) title.pop_back();
    if (title.size() > 200) title.resize(200);
    return title;
}

}  // namespace pimewin