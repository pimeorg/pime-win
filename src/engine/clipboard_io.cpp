#include "engine/clipboard_io.h"

#include <commdlg.h>
#include <roapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wincrypt.h>
#include <wincodec.h>
#include <winhttp.h>
#include <winstring.h>

#include <windows.foundation.collections.h>
#include <windows.foundation.h>
#include <windows.globalization.h>
#include <windows.graphics.imaging.h>
#include <Windows.Graphics.Imaging.Interop.h>
#include <windows.media.ocr.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <map>
#include <mutex>
#include <vector>

#include <wrl/client.h>
#include <wrl/implements.h>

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

uint64_t FileSizeOnDisk(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

// ---- flat record coding ----------------------------------------------------

bool Unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
           c == '~';
}

std::string PercentEncodeUtf8(const std::string& utf8) {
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

std::string PercentEncode(const std::wstring& text) {
    return PercentEncodeUtf8(ToUtf8(text));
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

uint64_t Fnv1a(const uint8_t* data, size_t size,
               uint64_t seed = 1469598103934665603ull) {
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

bool DecodeImage(const std::vector<uint8_t>& bytes, IWICImagingFactory* wic,
                 ComPtr<IWICBitmapSource>* source, UINT* width, UINT* height) {
    if (!wic || bytes.empty()) return false;
    std::vector<uint8_t> mutable_bytes = bytes;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(
            mutable_bytes.data(), static_cast<DWORD>(mutable_bytes.size())))) {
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
    ComPtr<IWICBitmapSource> converted;
    if (IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA)) {
        if (FAILED(frame.As(&converted))) return false;
    } else {
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic->CreateFormatConverter(&converter))) return false;
        if (FAILED(converter->Initialize(frame.Get(),
                                         GUID_WICPixelFormat32bppBGRA,
                                         WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom))) {
            return false;
        }
        if (FAILED(converter.As(&converted))) return false;
    }
    // Materialize into an owning in-memory bitmap before mutable_bytes and
    // stream go out of scope; WIC frame decoders read lazily from the stream.
    ComPtr<IWICBitmap> cached;
    if (FAILED(wic->CreateBitmapFromSource(
            converted.Get(), WICBitmapCacheOnLoad, &cached))) {
        return false;
    }
    if (FAILED(cached.As(source))) return false;
    if (width) *width = w;
    if (height) *height = h;
    return true;
}

bool ReadPngDimensionsOnDisk(const std::wstring& path, uint32_t* width,
                             uint32_t* height) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
            &decoder))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
    if (width) *width = w;
    if (height) *height = h;
    return true;
}

bool SavePng(IWICImagingFactory* wic, IWICBitmapSource* source,
             const std::wstring& path) {
    if (!wic || !source || path.empty()) return false;
    UINT w = 0, h = 0;
    if (FAILED(source->GetSize(&w, &h)) || !w || !h) return false;
    const std::wstring tmp_path = path + L".tmp";
    bool ok = false;
    {
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> properties;
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(wic->CreateStream(&stream)) &&
            SUCCEEDED(
                stream->InitializeFromFilename(tmp_path.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(
                wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
            SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(encoder->CreateNewFrame(&frame, &properties)) &&
            SUCCEEDED(frame->Initialize(properties.Get())) &&
            SUCCEEDED(frame->SetSize(w, h)) &&
            SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
            SUCCEEDED(frame->WriteSource(source, nullptr)) &&
            SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) {
            ok = true;
        }
    }
    if (!ok || FileSizeOnDisk(tmp_path) == 0) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }
    if (!MoveFileExW(tmp_path.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }
    return true;
}

bool SaveThumbnail(IWICImagingFactory* wic, IWICBitmapSource* source,
                   const std::wstring& path, uint32_t max_edge) {
    UINT w = 0, h = 0;
    if (FAILED(source->GetSize(&w, &h)) || !w || !h) return false;
    const double scale =
        std::min(1.0, std::min(static_cast<double>(max_edge) / w,
                               static_cast<double>(max_edge) / h));
    const UINT tw = std::max(1u, static_cast<UINT>(w * scale));
    const UINT th = std::max(1u, static_cast<UINT>(h * scale));
    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
    if (FAILED(scaler->Initialize(source, tw, th,
                                  WICBitmapInterpolationModeFant))) {
        return false;
    }
    return SavePng(wic, scaler.Get(), path);
}

std::vector<uint8_t> DibToBmp(const std::vector<uint8_t>& dib) {
    if (dib.size() < sizeof(BITMAPINFOHEADER)) return {};
    BITMAPINFOHEADER header{};
    std::memcpy(&header, dib.data(), sizeof(header));
    if (header.biSize < sizeof(BITMAPINFOHEADER) || header.biSize > dib.size()) {
        return {};
    }
    const uint64_t w = static_cast<uint64_t>(
        header.biWidth < 0 ? -static_cast<int64_t>(header.biWidth)
                           : static_cast<int64_t>(header.biWidth));
    const uint64_t h = static_cast<uint64_t>(
        header.biHeight < 0 ? -static_cast<int64_t>(header.biHeight)
                            : static_cast<int64_t>(header.biHeight));
    if (!w || !h || w > 32768 || h > 32768) return {};
    const uint64_t stride = ((w * header.biBitCount + 31ull) / 32ull) * 4ull;
    const uint64_t pixel_bytes = stride * h;

    uint32_t palette = 0;
    if (header.biBitCount <= 8) {
        palette = header.biClrUsed ? header.biClrUsed : (1u << header.biBitCount);
        palette *= 4;
    } else {
        if (header.biCompression == BI_BITFIELDS) {
            if (header.biSize == sizeof(BITMAPINFOHEADER)) {
                palette = 12;
            } else if ((header.biSizeImage > 0 &&
                        dib.size() == static_cast<size_t>(header.biSize) + 12 +
                                          header.biSizeImage) ||
                       (pixel_bytes > 0 &&
                        dib.size() >= static_cast<size_t>(header.biSize) + 12 +
                                          pixel_bytes &&
                        dib.size() < static_cast<size_t>(header.biSize) + 12 +
                                         pixel_bytes + 16)) {
                // Several Win32 CF_DIBV5 producers append 3 DWORD masks after
                // BITMAPV5HEADER even though masks already live inside the header.
                palette = 12;
            }
        }
        if (header.biClrUsed > 0 && header.biClrUsed <= 256 &&
            static_cast<size_t>(header.biSize) + palette +
                    static_cast<size_t>(header.biClrUsed) * 4 + pixel_bytes <=
                dib.size()) {
            palette += header.biClrUsed * 4;
        }
    }
    const size_t offset = 14 + header.biSize + palette;
    if (header.biSize + palette > dib.size()) return {};
    std::vector<uint8_t> bmp(14 + dib.size(), 0);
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
    const std::wstring img_rel = AssetRelative(L"images", id + L".png");
    const std::wstring thm_rel = AssetRelative(L"thumbs", id + L".png");
    const std::wstring image_path = ClipboardAssetPath(img_rel);
    const std::wstring thumb_path = ClipboardAssetPath(thm_rel);

    // Fast path: identical image content hash already materialized on disk.
    if (FileExists(image_path) && FileExists(thumb_path) &&
        ReadPngDimensionsOnDisk(image_path, width, height)) {
        *image_rel = img_rel;
        *thumb_rel = thm_rel;
        if (bytes) *bytes = FileSizeOnDisk(image_path);
        return true;
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICBitmapSource> source;
    UINT w = 0, h = 0;
    if (!DecodeImage(source_bytes, wic.Get(), &source, &w, &h)) return false;

    if (!EnsureDirectory(ClipboardAssetPath(L"images")) ||
        !EnsureDirectory(ClipboardAssetPath(L"thumbs"))) {
        return false;
    }
    if (!SavePng(wic.Get(), source.Get(), image_path)) return false;
    if (!SaveThumbnail(wic.Get(), source.Get(), thumb_path, 128)) return false;

    *image_rel = img_rel;
    *thumb_rel = thm_rel;
    if (width) *width = w;
    if (height) *height = h;
    if (bytes) *bytes = FileSizeOnDisk(image_path);
    return true;
}

std::vector<uint8_t> PngFileBytes(const ClipMeta& meta) {
    std::vector<uint8_t> bytes;
    if (!meta.image_file.empty()) {
        ReadClipPayload(meta.image_file, &bytes);
    }
    return bytes;
}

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
        std::memcpy(
            dib.data() + header_size + static_cast<size_t>(row) * stride,
            pixels.data() + static_cast<size_t>(h - 1 - row) * stride, stride);
    }
    return dib;
}

// ---- offline Windows 10/11 OCR (WRL ABI, zero exceptions) ------------------

bool IsFullwidthPunct(wchar_t ch) {
    return (ch >= 0x3000 && ch <= 0x303F) || (ch >= 0xFF00 && ch <= 0xFFEF);
}

bool IsCjkOrFullwidth(wchar_t ch) {
    return (ch >= 0x2E80 && ch <= 0x9FFF) || (ch >= 0x3040 && ch <= 0x30FF) ||
           (ch >= 0xAC00 && ch <= 0xD7AF) || (ch >= 0xF900 && ch <= 0xFAFF) ||
           IsFullwidthPunct(ch);
}

bool ShouldInsertOcrSpace(const std::wstring& prev, const std::wstring& curr) {
    if (prev.empty() || curr.empty()) return false;
    const wchar_t p = prev.back();
    const wchar_t c = curr.front();
    if (IsCjkOrFullwidth(p) || IsCjkOrFullwidth(c)) return false;
    if (IsFullwidthPunct(p) || IsFullwidthPunct(c)) return false;
    if (c == L'.' || c == L',' || c == L';' || c == L':' || c == L'!' ||
        c == L'?' || c == L')' || c == L']' || c == L'}') {
        return false;
    }
    if (p == L'(' || p == L'[' || p == L'{' || p == L'/' || p == L'\\') {
        return false;
    }
    return true;
}

using OcrResultOp = ABI::Windows::Foundation::IAsyncOperation<
    ABI::Windows::Media::Ocr::OcrResult*>;
using OcrCompletedHandler = ABI::Windows::Foundation::
    IAsyncOperationCompletedHandler<ABI::Windows::Media::Ocr::OcrResult*>;

class OcrWaitHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          OcrCompletedHandler, Microsoft::WRL::FtmBase> {
public:
    explicit OcrWaitHandler(HANDLE done) : done_(done) {}
    IFACEMETHODIMP Invoke(OcrResultOp*, AsyncStatus status) override {
        status_ = status;
        if (done_) SetEvent(done_);
        return S_OK;
    }
    AsyncStatus status() const { return status_; }

private:
    HANDLE done_ = nullptr;
    AsyncStatus status_ = AsyncStatus::Started;
};

std::wstring HStringToWide(HSTRING hs) {
    if (!hs) return {};
    UINT32 len = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(hs, &len);
    return (raw && len) ? std::wstring(raw, len) : std::wstring();
}

bool RunWindowsOcrOnFile(const std::wstring& image_path, std::wstring* out) {
    if (!out) return false;
    out->clear();
    if (!FileExists(image_path)) return false;

    const HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
    const bool uninit_ro = SUCCEEDED(ro);
    struct RoGuard {
        bool active;
        ~RoGuard() {
            if (active) RoUninitialize();
        }
    } guard{uninit_ro};

    HSTRING ocr_class = nullptr;
    const wchar_t* const kOcrClass = RuntimeClass_Windows_Media_Ocr_OcrEngine;
    if (FAILED(WindowsCreateString(kOcrClass,
                                   static_cast<UINT32>(wcslen(kOcrClass)),
                                   &ocr_class))) {
        return false;
    }
    ComPtr<ABI::Windows::Media::Ocr::IOcrEngineStatics> statics;
    const HRESULT fac_hr =
        RoGetActivationFactory(ocr_class, IID_PPV_ARGS(&statics));
    WindowsDeleteString(ocr_class);
    if (FAILED(fac_hr) || !statics) return false;

    UINT32 max_dim = 4096;
    statics->get_MaxImageDimension(&max_dim);
    if (max_dim == 0) max_dim = 4096;

    ComPtr<ABI::Windows::Media::Ocr::IOcrEngine> engine;
    statics->TryCreateFromUserProfileLanguages(&engine);
    if (!engine) {
        ComPtr<ABI::Windows::Foundation::Collections::IVectorView<
            ABI::Windows::Globalization::Language*>>
            langs;
        UINT32 lang_count = 0;
        if (SUCCEEDED(statics->get_AvailableRecognizerLanguages(&langs)) &&
            langs && SUCCEEDED(langs->get_Size(&lang_count)) && lang_count > 0) {
            ComPtr<ABI::Windows::Globalization::ILanguage> first_lang;
            if (SUCCEEDED(langs->GetAt(0, &first_lang)) && first_lang) {
                statics->TryCreateFromLanguage(first_lang.Get(), &engine);
            }
        }
    }
    if (!engine) return false;

    // Decode & scale via WIC, then wrap into ISoftwareBitmap via interop.
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(
            image_path.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnLoad, &decoder))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;

    ComPtr<IWICBitmapSource> src = frame;
    if (w > max_dim || h > max_dim) {
        const double scale = std::min(static_cast<double>(max_dim) / w,
                                      static_cast<double>(max_dim) / h);
        const UINT sw = std::max(1u, static_cast<UINT>(std::floor(w * scale)));
        const UINT sh = std::max(1u, static_cast<UINT>(std::floor(h * scale)));
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(src.Get(), sw, sh,
                                      WICBitmapInterpolationModeFant))) {
            return false;
        }
        src = scaler;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return false;
    }
    ComPtr<IWICBitmap> wic_bitmap;
    if (FAILED(wic->CreateBitmapFromSource(
            converter.Get(), WICBitmapCacheOnLoad, &wic_bitmap))) {
        return false;
    }

    ComPtr<ISoftwareBitmapNativeFactory> sb_factory;
    if (FAILED(CoCreateInstance(CLSID_SoftwareBitmapNativeFactory, nullptr,
                                CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&sb_factory))) ||
        !sb_factory) {
        return false;
    }
    ComPtr<ABI::Windows::Graphics::Imaging::ISoftwareBitmap> software_bmp;
    if (FAILED(sb_factory->CreateFromWICBitmap(
            wic_bitmap.Get(), TRUE, IID_PPV_ARGS(&software_bmp))) ||
        !software_bmp) {
        return false;
    }

    ComPtr<OcrResultOp> async_op;
    if (FAILED(engine->RecognizeAsync(software_bmp.Get(), &async_op)) ||
        !async_op) {
        return false;
    }

    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) return false;
    auto handler = Microsoft::WRL::Make<OcrWaitHandler>(event);
    if (!handler || FAILED(async_op->put_Completed(handler.Get()))) {
        CloseHandle(event);
        return false;
    }
    const DWORD waited = WaitForSingleObject(event, 8000);
    CloseHandle(event);
    if (waited != WAIT_OBJECT_0 ||
        handler->status() != AsyncStatus::Completed) {
        return false;
    }

    ComPtr<ABI::Windows::Media::Ocr::IOcrResult> result;
    if (FAILED(async_op->GetResults(&result)) || !result) return false;

    ComPtr<ABI::Windows::Foundation::Collections::IVectorView<
        ABI::Windows::Media::Ocr::OcrLine*>>
        lines;
    UINT32 line_count = 0;
    if (FAILED(result->get_Lines(&lines)) || !lines ||
        FAILED(lines->get_Size(&line_count)) || line_count == 0) {
        return false;
    }

    std::wstring formatted;
    for (UINT32 i = 0; i < line_count; ++i) {
        ComPtr<ABI::Windows::Media::Ocr::IOcrLine> line;
        if (FAILED(lines->GetAt(i, &line)) || !line) continue;
        ComPtr<ABI::Windows::Foundation::Collections::IVectorView<
            ABI::Windows::Media::Ocr::OcrWord*>>
            words;
        UINT32 word_count = 0;
        if (FAILED(line->get_Words(&words)) || !words ||
            FAILED(words->get_Size(&word_count)) || word_count == 0) {
            continue;
        }
        std::wstring line_str;
        std::wstring prev_word;
        for (UINT32 w_idx = 0; w_idx < word_count; ++w_idx) {
            ComPtr<ABI::Windows::Media::Ocr::IOcrWord> word;
            if (FAILED(words->GetAt(w_idx, &word)) || !word) continue;
            HSTRING hs = nullptr;
            if (FAILED(word->get_Text(&hs)) || !hs) continue;
            std::wstring token = HStringToWide(hs);
            WindowsDeleteString(hs);
            while (!token.empty() && iswspace(token.front())) token.erase(0, 1);
            while (!token.empty() && iswspace(token.back())) token.pop_back();
            if (token.empty()) continue;
            if (!prev_word.empty() && ShouldInsertOcrSpace(prev_word, token)) {
                line_str.push_back(L' ');
            }
            line_str += token;
            prev_word = std::move(token);
        }
        if (!line_str.empty()) {
            if (!formatted.empty()) formatted.push_back(L'\n');
            formatted += line_str;
        }
    }

    if (formatted.empty()) return false;
    *out = std::move(formatted);
    return true;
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
        if (!next(&id) || !next(&time) || !next(&pinned)) {
            continue;
        }
        size = line.substr(tab);
        AssetIndexEntry entry;
        entry.time_ms = _strtoui64(time.c_str(), nullptr, 10);
        entry.pinned = pinned == "1";
        entry.bytes = _strtoui64(size.c_str(), nullptr, 10);
        if (!id.empty()) g_assets[ToWide(id)] = entry;
    }
}

bool RemoveAssetFilesLocked(const std::wstring& id) {
    const std::wstring names[] = {
        L".txt", L".html", L".rtf", L".files", L".ocr.txt",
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
    Put(&f, "lang", meta.lang);
    Put(&f, "otp", meta.otp);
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
    Put(&f, "ocr", meta.ocr);
    PutNumber(&f, "hcat", meta.hcat);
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
    meta.lang = WideValue(fields, "lang");
    meta.otp = WideValue(fields, "otp");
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
    meta.ocr = WideValue(fields, "ocr");
    meta.hcat = U32Value(fields, "hcat");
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

bool ParseClipTabCounts(const ClipFields& fields, int* out_counts,
                        int max_slots) {
    if (!out_counts || max_slots <= 0) return false;
    const std::wstring tc = WideValue(fields, "tc");
    if (tc.empty()) return false;
    for (int i = 0; i < max_slots; ++i) out_counts[i] = -1;
    size_t start = 0;
    int idx = 0;
    while (idx < max_slots && start <= tc.size()) {
        const size_t comma = tc.find(L',', start);
        const std::wstring part =
            tc.substr(start, comma == std::wstring::npos ? std::wstring::npos
                                                         : comma - start);
        out_counts[idx++] = std::max(0, _wtoi(part.c_str()));
        if (comma == std::wstring::npos) break;
        start = comma + 1;
    }
    return idx >= 6;
}

void ParseClipListExtras(const ClipFields& fields, int* out_hub_cat,
                         int* out_undo_count) {
    if (out_hub_cat) {
        const std::string hc = Value(fields, "hc");
        *out_hub_cat = hc.empty() ? 0 : std::clamp(std::atoi(hc.c_str()), 0, 4);
    }
    if (out_undo_count) {
        const std::string undo = Value(fields, "undo");
        *out_undo_count =
            undo.empty() ? 0 : std::max(0, std::atoi(undo.c_str()));
    }
}

std::wstring ClipboardDir() {
    return PathJoin(DataDirectory(), L"clipboard");
}

std::wstring ClipboardAssetPath(const std::wstring& relative) {
    return PathJoin(ClipboardDir(), relative);
}

bool ClipboardAssetExists(const std::wstring& relative) {
    if (relative.empty()) return false;
    const std::wstring path = ClipboardAssetPath(relative);
    return FileExists(path) && FileSizeOnDisk(path) > 0;
}

bool ResolveClipAsset(const std::wstring& relative, std::wstring* absolute) {
    if (relative.empty()) return false;
    if (relative.find(L"..") != std::wstring::npos) return false;
    const std::wstring path = ClipboardAssetPath(relative);
    if (!FileExists(path) || FileSizeOnDisk(path) == 0) return false;
    if (absolute) *absolute = path;
    return true;
}

bool WriteClipAsset(const std::wstring& subdir, const std::wstring& name,
                    const std::vector<uint8_t>& bytes,
                    std::wstring* relative) {
    const std::wstring dir = ClipboardAssetPath(subdir);
    if (!EnsureDirectory(dir)) return false;
    const std::wstring rel = AssetRelative(subdir, name);
    const std::wstring full = ClipboardAssetPath(rel);
    if (!FileExists(full)) {
        if (!WriteFileBytes(full, bytes)) return false;
    }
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

namespace {

void SaveAssetsLocked() {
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

}  // namespace

void ClearUnpinnedClipAssets() {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    bool removed = false;
    for (auto it = g_assets.begin(); it != g_assets.end();) {
        if (!it->second.pinned) {
            RemoveAssetFilesLocked(it->first);
            it = g_assets.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) SaveAssetsLocked();
}

void SaveAssetIndex() {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    SaveAssetsLocked();
}

void RememberAsset(const std::wstring& id, uint64_t time_ms, uint64_t bytes,
                   bool pinned) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    AssetIndexEntry& entry = g_assets[id];
    if (!entry.time_ms) entry.time_ms = time_ms;
    entry.time_ms = std::max(entry.time_ms, time_ms);
    if (bytes) entry.bytes = bytes;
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
    if (!remove.empty()) SaveAssetsLocked();
}

void ClipboardCacheStats(uint32_t* entry_count, uint64_t* total_bytes) {
    std::lock_guard<std::mutex> lock(g_asset_mutex);
    LoadAssetsLocked();
    uint64_t sum = 0;
    for (const auto& entry : g_assets) sum += entry.second.bytes;
    if (entry_count) *entry_count = static_cast<uint32_t>(g_assets.size());
    if (total_bytes) *total_bytes = sum;
}

// ---- public: two-stage capture ---------------------------------------------

bool SnapshotClipboard(const CaptureOptions& options, ClipboardSnapshot* out,
                       std::wstring* reason) {
    EnsureClipboardFormats();
    if (reason) reason->clear();
    if (!out) return false;
    *out = ClipboardSnapshot{};

    bool opened = false;
    for (int attempt = 0; attempt < 3 && !opened; ++attempt) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(4);
    }
    if (!opened) {
        if (reason) *reason = L"open";
        return false;
    }

    out->sequence = GetClipboardSequenceNumber();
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
    if (!skip && g_format_can_include &&
        IsClipboardFormatAvailable(g_format_can_include)) {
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

    out->time_ms = static_cast<uint64_t>(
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
        const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        if (drop) {
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count && out->files.size() < 512; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (!len) continue;
                std::wstring path(len + 1, L'\0');
                if (!DragQueryFileW(drop, i, path.data(), len + 1)) continue;
                path.resize(len);
                out->files.push_back(std::move(path));
            }
        }
        if (!out->files.empty()) {
            out->kind = L"files";
            out->sub = L"file";
        }
    }

    if (out->kind.empty() && options.capture_text) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            const HANDLE data = GetClipboardData(CF_UNICODETEXT);
            if (const auto* value =
                    static_cast<const wchar_t*>(GlobalLock(data))) {
                size_t len = 0;
                while (len < kMaxTextChars && value[len]) ++len;
                out->text.assign(value, len);
                GlobalUnlock(data);
            }
        }
        if (!out->text.empty()) {
            out->kind = L"text";
            out->sub = L"plain";
        }
        if (g_format_html && IsClipboardFormatAvailable(g_format_html)) {
            if (ReadGlobalBytes(GetClipboardData(g_format_html),
                                &out->html_bytes)) {
                while (!out->html_bytes.empty() && out->html_bytes.back() == 0) {
                    out->html_bytes.pop_back();
                }
                if (!out->html_bytes.empty()) {
                    out->kind = L"rich";
                    out->sub = L"html";
                }
            }
        }
        if (g_format_rtf && IsClipboardFormatAvailable(g_format_rtf)) {
            if (ReadGlobalBytes(GetClipboardData(g_format_rtf),
                                &out->rtf_bytes)) {
                while (!out->rtf_bytes.empty() && out->rtf_bytes.back() == 0) {
                    out->rtf_bytes.pop_back();
                }
                if (!out->rtf_bytes.empty()) {
                    if (out->kind.empty() || out->kind == L"text") {
                        out->kind = L"rich";
                    }
                    if (out->sub == L"plain" || out->sub.empty()) {
                        out->sub = L"rtf";
                    }
                }
            }
        }
        if (out->kind.empty() && !out->text.empty()) out->kind = L"text";
    }

    if (out->kind.empty() && options.capture_images) {
        if (g_format_png && IsClipboardFormatAvailable(g_format_png)) {
            ReadGlobalBytes(GetClipboardData(g_format_png), &out->image_bytes);
        }
        if (out->image_bytes.empty() && IsClipboardFormatAvailable(CF_DIBV5)) {
            std::vector<uint8_t> dib;
            if (ReadGlobalBytes(GetClipboardData(CF_DIBV5), &dib)) {
                out->image_bytes = DibToBmp(dib);
            }
        }
        if (out->image_bytes.empty() && IsClipboardFormatAvailable(CF_DIB)) {
            std::vector<uint8_t> dib;
            if (ReadGlobalBytes(GetClipboardData(CF_DIB), &dib)) {
                out->image_bytes = DibToBmp(dib);
            }
        }
        if (!out->image_bytes.empty()) {
            const uint64_t limit =
                static_cast<uint64_t>(options.max_image_mb) * 1024ull * 1024ull;
            if (limit && out->image_bytes.size() > limit) {
                CloseClipboard();
                if (reason) *reason = L"image-too-big";
                return false;
            }
            out->kind = L"image";
            out->sub = L"image";
        }
    }

    CloseClipboard();
    if (out->kind.empty()) {
        if (reason) *reason = L"unsupported";
        return false;
    }
    return true;
}

bool MaterializeClipboardSnapshot(ClipboardSnapshot&& snapshot,
                                  const CaptureOptions& options,
                                  ClipMeta* out, std::wstring* reason) {
    if (snapshot.kind.empty()) {
        if (reason) *reason = L"unsupported";
        return false;
    }

    ClipMeta meta;
    meta.kind = snapshot.kind;
    meta.sub = snapshot.sub;
    meta.time_ms = snapshot.time_ms;
    meta.app = std::move(snapshot.app);
    meta.app_path = std::move(snapshot.app_path);
    meta.files = std::move(snapshot.files);
    meta.text = std::move(snapshot.text);

    if (meta.kind == L"files" && !meta.files.empty()) {
        std::wstring joined;
        for (size_t i = 0; i < meta.files.size(); ++i) {
            if (i) joined.push_back(L'\n');
            joined += meta.files[i];
        }
        meta.file_count = static_cast<uint32_t>(meta.files.size());
        meta.text = std::move(joined);
        meta.preview = ClipPreview(meta.text, 120);
    }

    std::vector<std::vector<uint8_t>> parts;
    if (!meta.text.empty()) parts.push_back(ToBytes(meta.text));
    if (!snapshot.html_bytes.empty()) parts.push_back(snapshot.html_bytes);
    if (!snapshot.rtf_bytes.empty()) parts.push_back(snapshot.rtf_bytes);
    if (!snapshot.image_bytes.empty()) parts.push_back(snapshot.image_bytes);
    meta.id = MakeId(meta.kind, parts);
    const std::wstring id = meta.id;

    // Classify URL / color / path BEFORE externalizing long text.
    std::wstring trimmed = meta.text;
    while (!trimmed.empty() && iswspace(trimmed.front())) trimmed.erase(0, 1);
    while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();
    if (!trimmed.empty()) {
        if (trimmed.find_first_of(L" \t\r\n") == std::wstring::npos &&
            (trimmed.rfind(L"http://", 0) == 0 ||
             trimmed.rfind(L"https://", 0) == 0 ||
             trimmed.rfind(L"www.", 0) == 0)) {
            meta.sub = L"url";
            meta.url = trimmed;
        } else if (ParseColorText(trimmed, &meta.color)) {
            meta.sub = L"color";
        } else if (meta.kind == L"text" &&
                   trimmed.find(L'\n') == std::wstring::npos &&
                   ((trimmed.size() >= 3 && iswalpha(trimmed[0]) &&
                     trimmed[1] == L':' &&
                     (trimmed[2] == L'\\' || trimmed[2] == L'/')) ||
                    trimmed.rfind(L"\\\\", 0) == 0)) {
            meta.sub = L"path";
        }
    }

    meta.preview =
        meta.preview.empty() ? ClipPreview(meta.text, 120) : meta.preview;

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
    if (!snapshot.html_bytes.empty()) {
        meta.bytes += snapshot.html_bytes.size();
        WriteClipAsset(L"payloads", id + L".html", snapshot.html_bytes,
                       &relative);
        meta.html_file = relative;
    }
    if (!snapshot.rtf_bytes.empty()) {
        meta.bytes += snapshot.rtf_bytes.size();
        WriteClipAsset(L"payloads", id + L".rtf", snapshot.rtf_bytes,
                       &relative);
        meta.rtf_file = relative;
    }
    if (!meta.files.empty()) {
        std::wstring joined;
        for (size_t i = 0; i < meta.files.size(); ++i) {
            if (i) joined.push_back(L'\n');
            joined += meta.files[i];
        }
        std::vector<uint8_t> bytes = ToBytes(joined);
        if (meta.bytes == 0) meta.bytes = bytes.size();
        WriteClipAsset(L"payloads", id + L".files", bytes, &relative);
        meta.files_file = relative;
    }
    if (!snapshot.image_bytes.empty()) {
        if (!EncodeImageAssets(snapshot.image_bytes, id, &meta.image_file,
                               &meta.thumb_file, &meta.img_w, &meta.img_h,
                               &meta.bytes)) {
            if (reason) *reason = L"image-decode";
            return false;
        }
        meta.preview = L"图片 " + std::to_wstring(meta.img_w) + L"×" +
                       std::to_wstring(meta.img_h);
        // Reuse cached OCR immediately if this image was seen before.
        std::vector<uint8_t> cached_ocr;
        if (ReadClipPayload(AssetRelative(L"payloads", id + L".ocr.txt"),
                            &cached_ocr) &&
            !cached_ocr.empty()) {
            meta.ocr = ToWide(std::string(cached_ocr.begin(), cached_ocr.end()));
        }
    }

    RememberAsset(meta.id, meta.time_ms, meta.bytes, false);
    SaveAssetIndex();
    if (out) *out = std::move(meta);
    return true;
}

bool CaptureClipboard(const CaptureOptions& options, ClipMeta* out,
                      std::wstring* reason) {
    ClipboardSnapshot snapshot;
    if (!SnapshotClipboard(options, &snapshot, reason)) return false;
    return MaterializeClipboardSnapshot(std::move(snapshot), options, out,
                                        reason);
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
    WriteClipAsset(L"payloads", meta.id + L".files", text_bytes, &relative);
    meta.files_file = relative;
    if (static_cast<uint32_t>(meta.text.size()) > inline_chars) {
        meta.text.clear();
    }
    RememberAsset(meta.id, meta.time_ms, meta.bytes, false);
    SaveAssetIndex();
    if (out) *out = std::move(meta);
    return true;
}

// ---- public: offline image OCR ---------------------------------------------

bool ExtractClipImageOcr(const ClipMeta& meta, std::wstring* out_text) {
    if (!out_text) return false;
    out_text->clear();
    if (!meta.ocr.empty()) {
        *out_text = meta.ocr;
        return true;
    }
    if (meta.id.empty() || meta.image_file.empty()) return false;
    const std::wstring cache_rel =
        AssetRelative(L"payloads", meta.id + L".ocr.txt");
    std::vector<uint8_t> cached;
    if (ReadClipPayload(cache_rel, &cached) && !cached.empty()) {
        *out_text = ToWide(std::string(cached.begin(), cached.end()));
        return !out_text->empty();
    }
    std::wstring abs_image;
    if (!ResolveClipAsset(meta.image_file, &abs_image)) return false;
    std::wstring extracted;
    if (!RunWindowsOcrOnFile(abs_image, &extracted) || extracted.empty()) {
        return false;
    }
    const std::vector<uint8_t> utf8 = ToBytes(extracted);
    std::wstring saved_rel;
    WriteClipAsset(L"payloads", meta.id + L".ocr.txt", utf8, &saved_rel);
    *out_text = std::move(extracted);
    return true;
}

// ---- public: classification helpers ---------------------------------------

bool ParseColorText(const std::wstring& raw_text, std::wstring* hex) {
    if (!hex) return false;
    size_t head = 0;
    size_t tail = raw_text.size();
    while (head < tail && iswspace(raw_text[head])) ++head;
    while (tail > head &&
           (iswspace(raw_text[tail - 1]) || raw_text[tail - 1] == L';')) {
        --tail;
    }
    if (head >= tail) return false;
    const std::wstring text = raw_text.substr(head, tail - head);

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
                    expanded.push_back(static_cast<wchar_t>(towupper(c)));
                    expanded.push_back(static_cast<wchar_t>(towupper(c)));
                }
            } else {
                for (wchar_t c : body) {
                    expanded.push_back(static_cast<wchar_t>(towupper(c)));
                }
            }
            if (expanded.size() == 8) {
                // CSS #RRGGBBAA -> #AARRGGBB for the swatch.
                *hex = L"#" + expanded.substr(6, 2) + expanded.substr(0, 6);
            } else {
                *hex = L"#" + expanded.substr(0, 6);
            }
            return true;
        }
    }

    std::wstring lower = text;
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
    const size_t open = lower.find(L'(');
    const size_t close = lower.rfind(L')');
    if (open == std::wstring::npos || close == std::wstring::npos ||
        close != lower.size() - 1) {
        return false;
    }

    auto split_args = [](const std::wstring& body) {
        std::vector<std::wstring> tokens;
        size_t i = 0;
        while (i < body.size()) {
            while (i < body.size() &&
                   (iswspace(body[i]) || body[i] == L',' || body[i] == L'/')) {
                ++i;
            }
            if (i >= body.size()) break;
            const size_t start = i;
            while (i < body.size() && !iswspace(body[i]) && body[i] != L',' &&
                   body[i] != L'/') {
                ++i;
            }
            tokens.push_back(body.substr(start, i - start));
        }
        return tokens;
    };
    auto parse_alpha = [](const std::wstring& tok) -> int {
        const double v = _wtof(tok.c_str());
        if (!tok.empty() && tok.back() == L'%') {
            return std::clamp(
                static_cast<int>(std::lround((v * 255.0) / 100.0)), 0, 255);
        }
        if (v <= 1.0) {
            return std::clamp(static_cast<int>(std::lround(v * 255.0)), 0, 255);
        }
        return std::clamp(static_cast<int>(std::lround(v)), 0, 255);
    };
    auto format_argb = [](int r, int g, int b, int a) {
        wchar_t buf[12] = {};
        if (a < 255) {
            swprintf_s(buf, L"#%02X%02X%02X%02X", a, r, g, b);
        } else {
            swprintf_s(buf, L"#%02X%02X%02X", r, g, b);
        }
        return std::wstring(buf);
    };

    const std::wstring fn = lower.substr(0, open);
    const std::vector<std::wstring> args =
        split_args(lower.substr(open + 1, close - open - 1));
    if ((fn == L"rgb" || fn == L"rgba") && args.size() >= 3) {
        auto chan = [](const std::wstring& tok) {
            const double v = _wtof(tok.c_str());
            if (!tok.empty() && tok.back() == L'%') {
                return std::clamp(
                    static_cast<int>(std::lround((v * 255.0) / 100.0)), 0, 255);
            }
            return std::clamp(static_cast<int>(std::lround(v)), 0, 255);
        };
        const int r = chan(args[0]);
        const int g = chan(args[1]);
        const int b = chan(args[2]);
        const int a = args.size() >= 4 ? parse_alpha(args[3]) : 255;
        *hex = format_argb(r, g, b, a);
        return true;
    }
    if ((fn == L"hsl" || fn == L"hsla") && args.size() >= 3) {
        double h = std::fmod(_wtof(args[0].c_str()), 360.0);
        if (h < 0) h += 360.0;
        const double s = std::clamp(_wtof(args[1].c_str()) / 100.0, 0.0, 1.0);
        const double l = std::clamp(_wtof(args[2].c_str()) / 100.0, 0.0, 1.0);
        const double c = (1.0 - std::fabs(2.0 * l - 1.0)) * s;
        const double x = c * (1.0 - std::fabs(std::fmod(h / 60.0, 2.0) - 1.0));
        const double m = l - c / 2.0;
        double r1 = 0, g1 = 0, b1 = 0;
        if (h < 60) {
            r1 = c; g1 = x;
        } else if (h < 120) {
            r1 = x; g1 = c;
        } else if (h < 180) {
            g1 = c; b1 = x;
        } else if (h < 240) {
            g1 = x; b1 = c;
        } else if (h < 300) {
            r1 = x; b1 = c;
        } else {
            r1 = c; b1 = x;
        }
        const int r = std::clamp(static_cast<int>(std::lround((r1 + m) * 255.0)), 0, 255);
        const int g = std::clamp(static_cast<int>(std::lround((g1 + m) * 255.0)), 0, 255);
        const int b = std::clamp(static_cast<int>(std::lround((b1 + m) * 255.0)), 0, 255);
        const int a = args.size() >= 4 ? parse_alpha(args[3]) : 255;
        *hex = format_argb(r, g, b, a);
        return true;
    }
    return false;
}

std::wstring ClipPreview(const std::wstring& text, uint32_t chars) {
    std::wstring line;
    line.reserve(std::min<size_t>(text.size(), chars + 16));
    bool space = false;
    bool truncated = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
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
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size()) {
            line.push_back(text[++i]);
        }
        if (line.size() >= chars) {
            truncated = (i + 1 < text.size());
            break;
        }
    }
    while (!line.empty() && line.back() == L' ') line.pop_back();
    if (line.empty()) return L"（空白）";
    if (truncated) line += L"…";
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
    if (!meta.preview.empty() && meta.kind != L"image") {
        if (text) *text = meta.preview;
        return true;
    }
    return false;
}

bool ReadClipFilePaths(const ClipMeta& meta, std::vector<std::wstring>* paths) {
    if (paths) paths->clear();
    if (!meta.files.empty()) {
        if (paths) *paths = meta.files;
        return true;
    }
    std::vector<uint8_t> bytes;
    if (!ReadClipPayload(meta.files_file, &bytes)) return false;
    const std::wstring text = ToWide(std::string(bytes.begin(), bytes.end()));
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = text.find(L'\n', start);
        std::wstring path =
            text.substr(start, end == std::wstring::npos ? std::wstring::npos
                                                         : end - start);
        if (!path.empty() && path.back() == L'\r') path.pop_back();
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
    if (extra) {
        std::memset(static_cast<uint8_t*>(target) + bytes.size(), 0, extra);
    }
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
    auto* cursor = reinterpret_cast<wchar_t*>(
        reinterpret_cast<uint8_t*>(drop) + header);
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

std::wstring ReadCurrentOsClipboardText() {
    std::wstring result;
    bool opened = false;
    for (int attempt = 0; attempt < 4 && !opened; ++attempt) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(4);
    }
    if (!opened) return result;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        const HANDLE data = GetClipboardData(CF_UNICODETEXT);
        if (const auto* value = static_cast<const wchar_t*>(GlobalLock(data))) {
            size_t len = 0;
            while (len < 65536 && value[len]) ++len;
            result.assign(value, len);
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return result;
}

bool HasClipTemplateVars(const std::wstring& text) {
    const size_t open = text.find(L"{{");
    return open != std::wstring::npos &&
           text.find(L"}}", open + 2) != std::wstring::npos;
}

std::wstring ExpandClipTemplate(const std::wstring& tpl,
                                const std::wstring& clipboard_override) {
    if (!HasClipTemplateVars(tpl)) return tpl;

    SYSTEMTIME local{};
    GetLocalTime(&local);
    static const wchar_t* const kWeekdays[7] = {
        L"星期日", L"星期一", L"星期二", L"星期三",
        L"星期四", L"星期五", L"星期六",
    };

    wchar_t date_buf[32] = {};
    swprintf_s(date_buf, L"%04u-%02u-%02u", local.wYear, local.wMonth,
               local.wDay);
    wchar_t date_zh_buf[32] = {};
    swprintf_s(date_zh_buf, L"%04u年%u月%u日", local.wYear, local.wMonth,
               local.wDay);
    wchar_t time_buf[32] = {};
    swprintf_s(time_buf, L"%02u:%02u:%02u", local.wHour, local.wMinute,
               local.wSecond);
    wchar_t dt_buf[64] = {};
    swprintf_s(dt_buf, L"%s %s", date_buf, time_buf);

    TIME_ZONE_INFORMATION tzi{};
    const DWORD tz_id = GetTimeZoneInformation(&tzi);
    LONG bias_min = tzi.Bias;
    if (tz_id == TIME_ZONE_ID_DAYLIGHT) bias_min += tzi.DaylightBias;
    else if (tz_id == TIME_ZONE_ID_STANDARD) bias_min += tzi.StandardBias;
    const LONG offset_min = -bias_min;
    const wchar_t sign = offset_min >= 0 ? L'+' : L'-';
    const LONG abs_off = offset_min >= 0 ? offset_min : -offset_min;
    wchar_t iso_buf[64] = {};
    swprintf_s(iso_buf, L"%sT%s%c%02ld:%02ld", date_buf, time_buf, sign,
               abs_off / 60, abs_off % 60);

    const uint64_t unix_sec = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());

    bool clip_loaded = !clipboard_override.empty();
    std::wstring clip_val = clipboard_override;

    auto make_uuid = []() {
        GUID g{};
        CoCreateGuid(&g);
        wchar_t u[48] = {};
        swprintf_s(
            u,
            L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2],
            g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        return std::wstring(u);
    };

    std::wstring out;
    out.reserve(tpl.size() + 64);
    size_t pos = 0;
    while (pos < tpl.size()) {
        const size_t open = tpl.find(L"{{", pos);
        if (open == std::wstring::npos) {
            out.append(tpl, pos, std::wstring::npos);
            break;
        }
        out.append(tpl, pos, open - pos);
        const size_t close = tpl.find(L"}}", open + 2);
        if (close == std::wstring::npos) {
            out.append(tpl, open, std::wstring::npos);
            break;
        }
        const std::wstring key = tpl.substr(open + 2, close - (open + 2));
        if (key == L"date") {
            out += date_buf;
        } else if (key == L"date_zh") {
            out += date_zh_buf;
        } else if (key == L"time") {
            out += time_buf;
        } else if (key == L"datetime") {
            out += dt_buf;
        } else if (key == L"weekday") {
            out += kWeekdays[local.wDayOfWeek % 7];
        } else if (key == L"iso") {
            out += iso_buf;
        } else if (key == L"unix") {
            out += std::to_wstring(unix_sec);
        } else if (key == L"uuid") {
            out += make_uuid();
        } else if (key == L"clipboard") {
            if (!clip_loaded) {
                clip_val = ReadCurrentOsClipboardText();
                clip_loaded = true;
            }
            // Guard against recursive template self-expansion
            if (HasClipTemplateVars(clip_val)) {
                out += L"（剪贴板内容）";
            } else {
                out += clip_val;
            }
        } else {
            out.append(tpl, open, close + 2 - open);
        }
        pos = close + 2;
    }
    return out;
}

namespace {

// Safe recursive-descent math expression evaluator (+ - * / % ^, parens, 0x hex).
struct MathParser {
    const wchar_t* p = nullptr;
    bool ok = true;
    int depth = 0;

    void SkipWs() {
        while (*p == L' ' || *p == L'\t') ++p;
    }

    double ParseExpr() {
        double v = ParseTerm();
        for (;;) {
            SkipWs();
            if (*p == L'+') {
                ++p;
                v += ParseTerm();
            } else if (*p == L'-') {
                ++p;
                v -= ParseTerm();
            } else {
                break;
            }
        }
        return v;
    }

    double ParseTerm() {
        double v = ParsePower();
        for (;;) {
            SkipWs();
            if (*p == L'*') {
                ++p;
                v *= ParsePower();
            } else if (*p == L'/') {
                ++p;
                const double r = ParsePower();
                if (std::fabs(r) < 1e-15) {
                    ok = false;
                    return 0.0;
                }
                v /= r;
            } else if (*p == L'%') {
                ++p;
                const double r = ParsePower();
                if (std::fabs(r) < 1e-15) {
                    ok = false;
                    return 0.0;
                }
                v = std::fmod(v, r);
            } else {
                break;
            }
        }
        return v;
    }

    double ParsePower() {
        double base = ParseUnary();
        SkipWs();
        if (*p == L'^') {
            ++p;
            if (++depth > 24) {
                ok = false;
                return 0.0;
            }
            const double exp = ParsePower();
            --depth;
            base = std::pow(base, exp);
        }
        return base;
    }

    double ParseUnary() {
        SkipWs();
        if (*p == L'+') {
            ++p;
            return ParseUnary();
        }
        if (*p == L'-') {
            ++p;
            return -ParseUnary();
        }
        if (*p == L'(') {
            ++p;
            if (++depth > 24) {
                ok = false;
                return 0.0;
            }
            const double v = ParseExpr();
            --depth;
            SkipWs();
            if (*p != L')') {
                ok = false;
                return 0.0;
            }
            ++p;
            return v;
        }
        wchar_t* end = nullptr;
        if (p[0] == L'0' && (p[1] == L'x' || p[1] == L'X')) {
            const unsigned long long hv = std::wcstoull(p, &end, 16);
            if (end == p) {
                ok = false;
                return 0.0;
            }
            p = end;
            return static_cast<double>(hv);
        }
        const double v = std::wcstod(p, &end);
        if (end == p) {
            ok = false;
            return 0.0;
        }
        p = end;
        return v;
    }
};

bool TryEvaluateMath(const std::wstring& raw, std::wstring* result_out,
                     std::wstring* hex_detail) {
    if (raw.size() < 3 || raw.size() > 128 ||
        raw.find(L'\n') != std::wstring::npos) {
        return false;
    }
    std::wstring expr = raw;
    while (!expr.empty() && iswspace(expr.front())) expr.erase(0, 1);
    while (!expr.empty() && (iswspace(expr.back()) || expr.back() == L'=')) {
        expr.pop_back();
    }
    if (expr.size() < 3) return false;
    // Reject ISO dates like 2026-12-30 or phone-like hyphenated strings
    if (expr.size() == 10 && expr[4] == L'-' && expr[7] == L'-') return false;
    bool has_op = false;
    bool has_digit = false;
    for (size_t i = 0; i < expr.size(); ++i) {
        const wchar_t c = expr[i];
        if (c >= L'0' && c <= L'9') has_digit = true;
        if (c == L'+' || c == L'*' || c == L'/' || c == L'%' || c == L'^' ||
            (c == L'-' && i > 0)) {
            has_op = true;
        }
    }
    if (!has_op || !has_digit) return false;

    MathParser parser;
    parser.p = expr.c_str();
    const double val = parser.ParseExpr();
    parser.SkipWs();
    if (!parser.ok || *parser.p != L'\0' || !std::isfinite(val)) return false;

    const double rounded = std::round(val);
    if (std::fabs(val - rounded) < 1e-9 &&
        std::fabs(rounded) <= 9007199254740992.0) {
        const long long iv = static_cast<long long>(rounded);
        *result_out = std::to_wstring(iv);
        if (hex_detail && iv >= 0 && iv <= 0xFFFFFFFFll) {
            wchar_t hbuf[32] = {};
            swprintf_s(hbuf, L"HEX: 0x%llX",
                       static_cast<unsigned long long>(iv));
            *hex_detail = hbuf;
        }
    } else {
        wchar_t fbuf[64] = {};
        swprintf_s(fbuf, L"%.8f", val);
        std::wstring s = fbuf;
        while (!s.empty() && s.back() == L'0') s.pop_back();
        if (!s.empty() && s.back() == L'.') s.pop_back();
        *result_out = std::move(s);
    }
    return true;
}

bool TryDecodeBase64Utf8(const std::wstring& b64, bool url_safe,
                         std::wstring* out_wide) {
    if (b64.size() < 8 || b64.size() > 8192) return false;
    std::wstring norm;
    norm.reserve(b64.size() + 4);
    for (wchar_t c : b64) {
        if (c == L'-' && url_safe) norm.push_back(L'+');
        else if (c == L'_' && url_safe) norm.push_back(L'/');
        else if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
                 (c >= L'0' && c <= L'9') || c == L'+' || c == L'/' ||
                 c == L'=') {
            norm.push_back(c);
        } else {
            return false;
        }
    }
    while (norm.size() % 4 != 0) norm.push_back(L'=');
    DWORD len = 0;
    if (!CryptStringToBinaryW(norm.c_str(), static_cast<DWORD>(norm.size()),
                              CRYPT_STRING_BASE64, nullptr, &len, nullptr,
                              nullptr) ||
        len == 0) {
        return false;
    }
    std::vector<BYTE> bytes(len);
    if (!CryptStringToBinaryW(norm.c_str(), static_cast<DWORD>(norm.size()),
                              CRYPT_STRING_BASE64, bytes.data(), &len, nullptr,
                              nullptr)) {
        return false;
    }
    // Strictly require valid UTF-8 with printable characters (no random binary)
    const int wlen = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        reinterpret_cast<const char*>(bytes.data()), static_cast<int>(len),
        nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring wide(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                        reinterpret_cast<const char*>(bytes.data()),
                        static_cast<int>(len), wide.data(), wlen);
    int printable = 0;
    for (wchar_t c : wide) {
        if (c == 0 || (c < 0x20 && c != L'\n' && c != L'\r' && c != L'\t') ||
            (c >= 0x7F && c < 0xA0)) {
            return false;
        }
        if (!iswspace(c)) ++printable;
    }
    if (printable < 2) return false;
    *out_wide = std::move(wide);
    return true;
}

std::wstring ExtractInlineOtp(const std::wstring& text) {
    if (text.size() < 4 || text.size() > 600) return {};
    std::wstring lower = text;
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
    static const wchar_t* const kKeywords[] = {
        L"验证码",            L"校验码",       L"动态码",     L"确认码",
        L"授权码",            L"安全码",       L"随机码",     L"verification code",
        L"security code",     L"auth code",    L"login code", L"passcode",
        L"one-time password", L"otp:",         L"otp ",       L"code is ",
        L"code:",
    };
    size_t kw_pos = std::wstring::npos;
    for (const wchar_t* kw : kKeywords) {
        const size_t p = lower.find(kw);
        if (p != std::wstring::npos && (kw_pos == std::wstring::npos || p < kw_pos)) {
            kw_pos = p;
        }
    }
    if (kw_pos == std::wstring::npos) return {};

    auto scan_digits = [&](size_t from, size_t to) -> std::wstring {
        for (size_t i = from; i < to;) {
            if (text[i] < L'0' || text[i] > L'9') {
                ++i;
                continue;
            }
            size_t j = i;
            while (j < text.size() && text[j] >= L'0' && text[j] <= L'9') ++j;
            const size_t len = j - i;
            const bool prev_alnum =
                i > 0 && iswalnum(text[i - 1]) != 0;
            const bool next_alnum =
                j < text.size() && iswalnum(text[j]) != 0;
            // Skip durations like "5分钟" / "10min" or years followed by "-"/"年"
            const bool is_duration =
                j < text.size() &&
                (text[j] == L'分' || text[j] == L'秒' || text[j] == L'小' ||
                 text[j] == L'年' || text[j] == L'月' || text[j] == L'-');
            if (len >= 4 && len <= 8 && !prev_alnum && !next_alnum &&
                !is_duration) {
                return text.substr(i, len);
            }
            i = j;
        }
        return {};
    };

    // Prefer digits appearing right after the OTP keyword, then fall back to prefix
    std::wstring code = scan_digits(kw_pos, text.size());
    if (code.empty() && kw_pos > 0) code = scan_digits(0, kw_pos);
    return code;
}

}  // namespace

ClipInsight EvaluateClipInsight(const ClipMeta& meta,
                                const std::wstring& full_text) {
    ClipInsight out;
    if (meta.kind == L"files") return out;
    if (meta.kind == L"image" && full_text.empty() && meta.ocr.empty()) {
        return out;
    }

    const std::wstring& body =
        !full_text.empty()
            ? full_text
            : (meta.kind == L"image"
                   ? meta.ocr
                   : (!meta.text.empty() ? meta.text : meta.preview));
    if (body.empty()) return out;

    std::wstring trimmed = body;
    while (!trimmed.empty() && iswspace(trimmed.front())) trimmed.erase(0, 1);
    while (!trimmed.empty() && iswspace(trimmed.back())) trimmed.pop_back();
    if (trimmed.empty()) return out;

    // 1. Live Template preview ({{date}}, {{time}}, {{clipboard}}, ...)
    if (meta.sub == L"template" || HasClipTemplateVars(trimmed)) {
        const std::wstring expanded = ExpandClipTemplate(body);
        out.kind = ClipInsightKind::Template;
        out.badge = L"动态模板实时预览";
        out.headline = expanded;
        out.detail = L"粘贴时自动按当前系统时间 / 剪贴板实时展开";
        out.action_label = L"粘贴展开内容";
        out.paste_value = expanded;
        return out;
    }

    // 2. Color Space multi-format chips (#HEX / RGB / HSL)
    std::wstring argb_hex = meta.color;
    if (argb_hex.empty() && meta.sub == L"color") {
        ParseColorText(trimmed, &argb_hex);
    }
    if (!argb_hex.empty() || ParseColorText(trimmed, &argb_hex)) {
        std::wstring h = argb_hex;
        if (!h.empty() && h[0] == L'#') h.erase(0, 1);
        auto hv = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return 0;
        };
        int a = 255, r = 0, g = 0, b = 0;
        if (h.size() == 8) {
            a = hv(h[0]) * 16 + hv(h[1]);
            r = hv(h[2]) * 16 + hv(h[3]);
            g = hv(h[4]) * 16 + hv(h[5]);
            b = hv(h[6]) * 16 + hv(h[7]);
        } else if (h.size() == 6) {
            r = hv(h[0]) * 16 + hv(h[1]);
            g = hv(h[2]) * 16 + hv(h[3]);
            b = hv(h[4]) * 16 + hv(h[5]);
        }
        wchar_t hex_css[16] = {};
        if (a < 255) swprintf_s(hex_css, L"#%02X%02X%02X%02X", r, g, b, a);
        else swprintf_s(hex_css, L"#%02X%02X%02X", r, g, b);

        wchar_t rgb_css[48] = {};
        if (a < 255) {
            swprintf_s(rgb_css, L"rgba(%d, %d, %d, %.2f)", r, g, b, a / 255.0);
        } else {
            swprintf_s(rgb_css, L"rgb(%d, %d, %d)", r, g, b);
        }

        const double rf = r / 255.0, gf = g / 255.0, bf = b / 255.0;
        const double cmax = std::max({rf, gf, bf});
        const double cmin = std::min({rf, gf, bf});
        const double delta = cmax - cmin;
        double hue = 0.0;
        if (delta > 1e-6) {
            if (cmax == rf) hue = 60.0 * std::fmod((gf - bf) / delta, 6.0);
            else if (cmax == gf) hue = 60.0 * (((bf - rf) / delta) + 2.0);
            else hue = 60.0 * (((rf - gf) / delta) + 4.0);
            if (hue < 0.0) hue += 360.0;
        }
        const double light = (cmax + cmin) * 0.5;
        const double sat =
            delta < 1e-6 ? 0.0 : delta / (1.0 - std::fabs(2.0 * light - 1.0));
        wchar_t hsl_css[48] = {};
        swprintf_s(hsl_css, L"hsl(%d, %d%%, %d%%)",
                   static_cast<int>(std::lround(hue)),
                   static_cast<int>(std::lround(sat * 100.0)),
                   static_cast<int>(std::lround(light * 100.0)));

        out.kind = ClipInsightKind::Color;
        out.badge = L"色彩格式一键转换";
        out.color_chips[0] = hex_css;
        out.color_chips[1] = rgb_css;
        out.color_chips[2] = hsl_css;
        out.headline = std::wstring(hex_css) + L"  ·  " + rgb_css;
        out.detail = hsl_css;
        out.action_label = L"粘贴 HEX";
        out.paste_value = hex_css;
        return out;
    }

    // 3. Extracted OTP / Verification Code
    const std::wstring otp_code =
        !meta.otp.empty() ? meta.otp : ExtractInlineOtp(trimmed);
    if (!otp_code.empty()) {
        out.kind = ClipInsightKind::Otp;
        out.badge = L"智能提取验证码";
        out.headline = otp_code;
        out.detail = L"已剥离短信前后缀，点击直接输入纯数字验证码";
        out.action_label = L"粘贴验证码";
        out.paste_value = otp_code;
        return out;
    }

    // 4. Unix Timestamp (10s or 13ms) -> Local & UTC DateTime
    if (trimmed.size() == 10 || trimmed.size() == 13) {
        bool all_digits = true;
        for (wchar_t c : trimmed) {
            if (c < L'0' || c > L'9') {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            uint64_t ts = _wcstoui64(trimmed.c_str(), nullptr, 10);
            const bool is_ms = trimmed.size() == 13;
            const uint64_t sec = is_ms ? (ts / 1000ull) : ts;
            if (sec >= 946684800ull && sec <= 4102444800ull) {
                const uint64_t ticks =
                    sec * 10000000ull + 116444736000000000ull;
                ULARGE_INTEGER ui{};
                ui.QuadPart = ticks;
                FILETIME utc_ft{ui.LowPart, ui.HighPart};
                FILETIME loc_ft{};
                SYSTEMTIME utc_st{}, loc_st{};
                FileTimeToSystemTime(&utc_ft, &utc_st);
                FileTimeToLocalFileTime(&utc_ft, &loc_ft);
                FileTimeToSystemTime(&loc_ft, &loc_st);
                wchar_t loc_buf[64] = {}, utc_buf[64] = {};
                swprintf_s(loc_buf, L"%04u-%02u-%02u %02u:%02u:%02u",
                           loc_st.wYear, loc_st.wMonth, loc_st.wDay,
                           loc_st.wHour, loc_st.wMinute, loc_st.wSecond);
                swprintf_s(utc_buf, L"UTC: %04u-%02u-%02u %02u:%02u:%02uZ",
                           utc_st.wYear, utc_st.wMonth, utc_st.wDay,
                           utc_st.wHour, utc_st.wMinute, utc_st.wSecond);
                out.kind = ClipInsightKind::Timestamp;
                out.badge = is_ms ? L"毫秒时间戳解析" : L"秒级时间戳解析";
                out.headline = loc_buf;
                out.detail = utc_buf;
                out.action_label = L"粘贴日期时间";
                out.paste_value = loc_buf;
                return out;
            }
        }
    }

    // 5. Math / Hex expression evaluation
    {
        std::wstring math_res, math_hex;
        if (TryEvaluateMath(trimmed, &math_res, &math_hex)) {
            out.kind = ClipInsightKind::Math;
            out.badge = L"算式即时求值";
            out.headline = L"= " + math_res;
            out.detail = math_hex.empty() ? L"支持四则、乘方(^)、括号与 0x 十六进制"
                                          : math_hex;
            out.action_label = L"粘贴结果";
            out.paste_value = math_res;
            return out;
        }
    }

    // 6. Clean URL (Tracking parameter stripper)
    if (meta.sub == L"url" || trimmed.rfind(L"http://", 0) == 0 ||
        trimmed.rfind(L"https://", 0) == 0 ||
        trimmed.rfind(L"www.", 0) == 0) {
        if (trimmed.find_first_of(L" \t\r\n") == std::wstring::npos) {
            const std::wstring clean =
                TransformClipText(trimmed, ClipTransform::UntrackUrl);
            if (clean != trimmed) {
                out.kind = ClipInsightKind::CleanUrl;
                out.badge = L"链接追踪净化";
                out.headline = clean;
                out.detail = L"已自动剥离 utm / spm / vd_source 等推广参数";
                out.action_label = L"粘贴纯净链接";
                out.paste_value = clean;
                return out;
            }
        }
    }

    // 7. JWT offline payload decode (eyJ...)
    if (trimmed.rfind(L"eyJ", 0) == 0 &&
        trimmed.find_first_of(L" \t\r\n") == std::wstring::npos) {
        const size_t dot1 = trimmed.find(L'.');
        const size_t dot2 =
            dot1 != std::wstring::npos ? trimmed.find(L'.', dot1 + 1)
                                       : std::wstring::npos;
        if (dot1 != std::wstring::npos && dot2 != std::wstring::npos) {
            std::wstring payload;
            if (TryDecodeBase64Utf8(trimmed.substr(dot1 + 1, dot2 - dot1 - 1),
                                    true, &payload)) {
                const std::wstring pretty =
                    TransformClipText(payload, ClipTransform::JsonPretty);
                out.kind = ClipInsightKind::Jwt;
                out.badge = L"JWT 令牌载荷解码";
                out.headline = ClipPreview(pretty, 96);
                out.detail = L"本地离线解码 JSON Payload（未联网）";
                out.action_label = L"粘贴解码 JSON";
                out.paste_value = pretty;
                return out;
            }
        }
    }

    // 8. Pure Base64 printable UTF-8 preview
    if (trimmed.size() >= 16 && trimmed.size() <= 2048 &&
        trimmed.find_first_of(L" \t\r\n") == std::wstring::npos &&
        trimmed.rfind(L"http", 0) != 0) {
        std::wstring decoded;
        if (TryDecodeBase64Utf8(trimmed, false, &decoded)) {
            out.kind = ClipInsightKind::Base64;
            out.badge = L"Base64 解码预览";
            out.headline = ClipPreview(decoded, 96);
            out.detail = L"检测到可读 UTF-8 Base64 文本";
            out.action_label = L"粘贴解码文本";
            out.paste_value = decoded;
            return out;
        }
    }

    return out;
}

bool WriteClipboardPlainText(const std::wstring& text) {
    EnsureClipboardFormats();
    bool opened = false;
    for (int attempt = 0; attempt < 15 && !opened; ++attempt) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(10);
    }
    if (!opened) return false;
    EmptyClipboard();
    DWORD marker = 1;
    SetClipboardBytes(g_format_ignore,
                      std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&marker),
                                           reinterpret_cast<uint8_t*>(&marker) +
                                               sizeof(marker)));
    const bool ok = SetClipboardText(text);
    CloseClipboard();
    return ok;
}

bool WriteClipboardEntry(const ClipMeta& meta, bool plain_text) {
    EnsureClipboardFormats();
    std::wstring text;
    ReadClipText(meta, &text);
    const bool is_tpl =
        (meta.sub == L"template" || HasClipTemplateVars(text));
    if (is_tpl) {
        // Read current clipboard BEFORE EmptyClipboard() so {{clipboard}} works!
        const std::wstring prev_clip = ReadCurrentOsClipboardText();
        text = ExpandClipTemplate(text, prev_clip);
    }
    std::vector<uint8_t> html;
    std::vector<uint8_t> rtf;
    if (!plain_text && !is_tpl && meta.kind == L"rich") {
        if (!meta.html_file.empty()) ReadClipPayload(meta.html_file, &html);
        if (!meta.rtf_file.empty()) ReadClipPayload(meta.rtf_file, &rtf);
    }
    std::vector<std::wstring> files;
    if (meta.kind == L"files") ReadClipFilePaths(meta, &files);
    std::vector<uint8_t> png = PngFileBytes(meta);
    if (meta.kind == L"image" && !plain_text && png.empty() && text.empty()) {
        return false;
    }

    bool opened = false;
    for (int attempt = 0; attempt < 15 && !opened; ++attempt) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(10);
    }
    if (!opened) return false;
    EmptyClipboard();
    DWORD marker = 1;
    SetClipboardBytes(g_format_ignore,
                      std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&marker),
                                           reinterpret_cast<uint8_t*>(&marker) +
                                               sizeof(marker)));
    bool wrote = false;
    if (meta.kind == L"image") {
        if (plain_text && !meta.ocr.empty()) {
            wrote = SetClipboardText(meta.ocr);
        } else {
            if (!png.empty()) {
                wrote = SetClipboardBytes(g_format_png, png) || wrote;
                const std::vector<uint8_t> dib = PngToDib(png);
                if (!dib.empty()) {
                    wrote = SetClipboardBytes(CF_DIB, dib) || wrote;
                }
            }
            if (!text.empty()) wrote = SetClipboardText(text) || wrote;
        }
    } else if (meta.kind == L"files") {
        if (!plain_text && !files.empty()) {
            wrote = SetClipboardDropFiles(files) || wrote;
        }
        if (!text.empty()) wrote = SetClipboardText(text) || wrote;
    } else {
        wrote = SetClipboardText(text);
        if (!html.empty()) {
            while (!html.empty() && html.back() == 0) html.pop_back();
            if (!html.empty()) SetClipboardBytes(g_format_html, html, 1);
        }
        if (!rtf.empty()) {
            while (!rtf.empty() && rtf.back() == 0) rtf.pop_back();
            if (!rtf.empty()) SetClipboardBytes(g_format_rtf, rtf, 1);
        }
    }
    CloseClipboard();
    return wrote;
}

bool SendPasteKey() {
    std::vector<INPUT> inputs;
    inputs.reserve(16);
    auto push_key = [&](WORD vk, DWORD flags) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = flags;
        inputs.push_back(in);
    };

    // Release any held modifiers so Shift+Paste, Ctrl+Click, or hotkey
    // invocation never synthesizes a wrong chord or gets stuck. Right-Ctrl,
    // Right-Alt (AltGr), and Win keys require KEYEVENTF_EXTENDEDKEY.
    struct ModKey {
        WORD vk;
        DWORD ext;
    };
    const ModKey release_vks[] = {
        {VK_LSHIFT, 0},
        {VK_RSHIFT, 0},
        {VK_LMENU, 0},
        {VK_RMENU, KEYEVENTF_EXTENDEDKEY},
        {VK_LWIN, KEYEVENTF_EXTENDEDKEY},
        {VK_RWIN, KEYEVENTF_EXTENDEDKEY},
        {VK_LCONTROL, 0},
        {VK_RCONTROL, KEYEVENTF_EXTENDEDKEY},
    };
    for (const ModKey& mod : release_vks) {
        if ((GetAsyncKeyState(mod.vk) & 0x8000) != 0) {
            push_key(mod.vk, KEYEVENTF_KEYUP | mod.ext);
        }
    }

    push_key(VK_CONTROL, 0);
    push_key('V', 0);
    push_key('V', KEYEVENTF_KEYUP);
    push_key(VK_CONTROL, KEYEVENTF_KEYUP);

    return SendInput(static_cast<UINT>(inputs.size()), inputs.data(),
                     sizeof(INPUT)) == inputs.size();
}

bool OpenClipUrl(const ClipMeta& meta) {
    std::wstring url = meta.url;
    if (url.empty()) ReadClipText(meta, &url);
    while (!url.empty() && iswspace(url.front())) url.erase(0, 1);
    while (!url.empty() && iswspace(url.back())) url.pop_back();
    if (url.empty()) return false;
    if (url.rfind(L"www.", 0) == 0) url = L"https://" + url;
    if (url.rfind(L"http://", 0) != 0 && url.rfind(L"https://", 0) != 0) {
        return false;
    }
    return reinterpret_cast<INT_PTR>(ShellExecuteW(
               nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) >
           32;
}

bool RevealClipInExplorer(const ClipMeta& meta) {
    std::vector<std::wstring> files;
    if (!ReadClipFilePaths(meta, &files) || files.empty()) {
        std::wstring single;
        ReadClipText(meta, &single);
        while (!single.empty() && iswspace(single.front())) single.erase(0, 1);
        while (!single.empty() && iswspace(single.back())) single.pop_back();
        if (single.empty()) return false;
        files.push_back(std::move(single));
    }
    for (const std::wstring& file : files) {
        const DWORD attrs = GetFileAttributesW(file.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) continue;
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

// ---- public: source app / transforms / title -------------------------------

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

namespace {

bool LooksLikeListLine(const std::wstring& line) {
    if (line.size() >= 2 &&
        (line[0] == L'-' || line[0] == L'*' || line[0] == 0x2022 ||
         line[0] == 0x25AA || line[0] == 0x25CF) &&
        iswspace(line[1])) {
        return true;
    }
    size_t i = 0;
    if (!line.empty() && (line[0] == L'(' || line[0] == 0xFF08)) ++i;
    const size_t digits_start = i;
    while (i < line.size() && line[i] >= L'0' && line[i] <= L'9') ++i;
    if (i > digits_start && i < line.size()) {
        const wchar_t mark = line[i];
        if ((mark == L'.' || mark == L')' || mark == 0x3001 || mark == 0xFF09) &&
            (i + 1 >= line.size() || iswspace(line[i + 1]) ||
             IsCjkOrFullwidth(line[i + 1]))) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::wstring TransformClipText(const std::wstring& text, ClipTransform kind) {
    if (text.empty()) return text;
    auto trim_ws = [](const std::wstring& s) {
        size_t start = 0, end = s.size();
        while (start < end && iswspace(s[start])) ++start;
        while (end > start && iswspace(s[end - 1])) --end;
        return s.substr(start, end - start);
    };

    if (kind == ClipTransform::JsonPretty ||
        kind == ClipTransform::JsonMinify) {
        const std::wstring trimmed = trim_ws(text);
        if (trimmed.size() < 2 ||
            !((trimmed.front() == L'{' && trimmed.back() == L'}') ||
              (trimmed.front() == L'[' && trimmed.back() == L']'))) {
            return text;
        }
        // Strip non-string whitespace first so empty container checks (`{}`/`[]`)
        // work reliably even when the input was already multi-line indented.
        std::wstring compact;
        compact.reserve(trimmed.size());
        bool in_str = false;
        bool esc = false;
        for (wchar_t c : trimmed) {
            if (in_str) {
                compact.push_back(c);
                if (esc) esc = false;
                else if (c == L'\\') esc = true;
                else if (c == L'"') in_str = false;
            } else if (c == L'"') {
                in_str = true;
                compact.push_back(c);
            } else if (!iswspace(c)) {
                compact.push_back(c);
            }
        }
        if (kind == ClipTransform::JsonMinify) return compact;

        std::wstring out;
        out.reserve(compact.size() + compact.size() / 2);
        int indent = 0;
        in_str = false;
        esc = false;
        auto newline = [&](int depth) {
            out.push_back(L'\n');
            out.append(static_cast<size_t>(std::max(0, depth)) * 2, L' ');
        };
        for (size_t i = 0; i < compact.size(); ++i) {
            const wchar_t c = compact[i];
            if (in_str) {
                out.push_back(c);
                if (esc) esc = false;
                else if (c == L'\\') esc = true;
                else if (c == L'"') in_str = false;
                continue;
            }
            if (c == L'"') {
                in_str = true;
                out.push_back(c);
                continue;
            }
            if (c == L'{' || c == L'[') {
                out.push_back(c);
                const wchar_t next = i + 1 < compact.size() ? compact[i + 1] : 0;
                if (!(next == L'}' || next == L']')) {
                    ++indent;
                    newline(indent);
                }
            } else if (c == L'}' || c == L']') {
                const wchar_t prev = i > 0 ? compact[i - 1] : 0;
                if (!(prev == L'{' || prev == L'[')) {
                    --indent;
                    newline(indent);
                }
                out.push_back(c);
            } else if (c == L',') {
                out.push_back(c);
                newline(indent);
            } else if (c == L':') {
                out.push_back(L':');
                out.push_back(L' ');
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    if (kind == ClipTransform::UntrackUrl) {
        const std::wstring trimmed = trim_ws(text);
        const size_t query = trimmed.find(L'?');
        if (query == std::wstring::npos ||
            (trimmed.rfind(L"http://", 0) != 0 &&
             trimmed.rfind(L"https://", 0) != 0 &&
             trimmed.rfind(L"www.", 0) != 0)) {
            return text;
        }
        const std::wstring base = trimmed.substr(0, query);
        std::wstring lower_base = base;
        for (wchar_t& c : lower_base) c = static_cast<wchar_t>(towlower(c));
        const bool media_host =
            lower_base.find(L"youtube.com") != std::wstring::npos ||
            lower_base.find(L"youtu.be") != std::wstring::npos ||
            lower_base.find(L"spotify.com") != std::wstring::npos ||
            lower_base.find(L"music.163.com") != std::wstring::npos;

        std::wstring tail = trimmed.substr(query + 1);
        const size_t hash = tail.find(L'#');
        std::wstring fragment;
        if (hash != std::wstring::npos) {
            fragment = tail.substr(hash);
            tail.resize(hash);
        }
        static const wchar_t* kPrefixes[] = {
            L"utm_", L"spm", L"share_", L"xsec_", L"sharer_shareinfo",
        };
        static const wchar_t* kExact[] = {
            L"fbclid",       L"gclid",         L"dclid",       L"msclkid",
            L"yclid",        L"twclid",        L"igshid",      L"mc_cid",
            L"mc_eid",       L"_hsenc",        L"_hsmi",       L"mkt_tok",
            L"vero_id",      L"oly_anon_id",   L"oly_enc_id",  L"rb_clickid",
            L"s_kwcid",      L"wickedid",      L"from_spmid",  L"vd_source",
            L"unique_k",     L"buvid",         L"is_story_h5", L"xhsshare",
            L"tt_from",      L"chksm",         L"mpshare",     L"scene",
            L"srcid",        L"ascene",        L"wx_header",   L"poc_token",
            L"abtest_cookie",
        };
        std::wstring kept;
        size_t start = 0;
        bool removed = false;
        while (start <= tail.size()) {
            const size_t end = tail.find(L'&', start);
            const std::wstring pair = tail.substr(
                start, end == std::wstring::npos ? std::wstring::npos
                                                 : end - start);
            const size_t eq = pair.find(L'=');
            std::wstring key = pair.substr(0, eq);
            for (wchar_t& c : key) c = static_cast<wchar_t>(towlower(c));
            bool drop = false;
            for (const wchar_t* prefix : kPrefixes) {
                if (key.rfind(prefix, 0) == 0) {
                    drop = true;
                    break;
                }
            }
            if (!drop) {
                for (const wchar_t* exact : kExact) {
                    if (key == exact) {
                        drop = true;
                        break;
                    }
                }
            }
            if (!drop && media_host &&
                (key == L"si" || key == L"pp" || key == L"feature")) {
                drop = true;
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
        std::wstring normalized;
        normalized.reserve(text.size());
        for (wchar_t c : text) {
            if (c != L'\r') normalized.push_back(c);
        }
        std::vector<std::wstring> lines;
        size_t start = 0;
        while (start <= normalized.size()) {
            const size_t end = normalized.find(L'\n', start);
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
            if (LooksLikeListLine(line)) {
                out.push_back(L'\n');
                out += line;
                continue;
            }
            const wchar_t prev = out.back();
            const wchar_t next = line.front();
            if (prev == L'-' && out.size() >= 2 &&
                ((out[out.size() - 2] >= L'a' && out[out.size() - 2] <= L'z') ||
                 (out[out.size() - 2] >= L'A' && out[out.size() - 2] <= L'Z')) &&
                next >= L'a' && next <= L'z') {
                out.pop_back();
                out += line;
                continue;
            }
            if (IsCjkOrFullwidth(prev) && IsCjkOrFullwidth(next)) {
                out += line;
            } else {
                out.push_back(L' ');
                out += line;
            }
        }
        return out;
    }

    if (kind == ClipTransform::CleanWhitespace) {
        std::wstring normalized;
        normalized.reserve(text.size());
        for (wchar_t c : text) {
            if (c != L'\r') normalized.push_back(c);
        }
        std::wstring out;
        int blank_run = 0;
        size_t start = 0;
        while (start <= normalized.size()) {
            const size_t end = normalized.find(L'\n', start);
            std::wstring line = normalized.substr(
                start, end == std::wstring::npos ? std::wstring::npos
                                                 : end - start);
            while (!line.empty() && (line.back() == L' ' || line.back() == L'\t')) {
                line.pop_back();
            }
            if (line.empty()) {
                if (!out.empty()) ++blank_run;
            } else {
                if (!out.empty()) {
                    out.push_back(L'\n');
                    if (blank_run > 0) out.push_back(L'\n');
                }
                blank_run = 0;
                out += line;
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return out;
    }

    if (kind == ClipTransform::PanguSpacing) {
        auto is_cjk = [](wchar_t ch) {
            return (ch >= 0x4E00 && ch <= 0x9FFF) ||
                   (ch >= 0x3400 && ch <= 0x4DBF) ||
                   (ch >= 0x3040 && ch <= 0x30FF) ||
                   (ch >= 0xAC00 && ch <= 0xD7AF);
        };
        auto is_alnum_ascii = [](wchar_t ch) {
            return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                   (ch >= L'0' && ch <= L'9');
        };
        std::wstring out;
        out.reserve(text.size() + text.size() / 6);
        for (size_t i = 0; i < text.size(); ++i) {
            const wchar_t c = text[i];
            if (!out.empty()) {
                const wchar_t p = out.back();
                if ((is_cjk(p) && is_alnum_ascii(c)) ||
                    (is_alnum_ascii(p) && is_cjk(c))) {
                    out.push_back(L' ');
                }
            }
            out.push_back(c);
        }
        return out;
    }

    if (kind == ClipTransform::SortUniqueLines) {
        std::vector<std::wstring> lines;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t end = text.find(L'\n', start);
            std::wstring line = text.substr(
                start, end == std::wstring::npos ? std::wstring::npos
                                                 : end - start);
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            while (!line.empty() &&
                   (line.back() == L' ' || line.back() == L'\t')) {
                line.pop_back();
            }
            if (!line.empty()) lines.push_back(std::move(line));
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        if (lines.empty()) return text;
        std::sort(lines.begin(), lines.end());
        lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
        std::wstring out;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i) out.push_back(L'\n');
            out += lines[i];
        }
        return out;
    }

    if (kind == ClipTransform::NamingCycle) {
        const std::wstring trimmed = trim_ws(text);
        if (trimmed.empty() || trimmed.find(L'\n') != std::wstring::npos) {
            return text;
        }
        std::vector<std::wstring> words;
        std::wstring cur;
        bool has_under = false, has_dash = false, has_upper = false,
             has_lower = false;
        for (size_t i = 0; i < trimmed.size(); ++i) {
            const wchar_t c = trimmed[i];
            if (c == L'_' || c == L'-' || iswspace(c)) {
                if (c == L'_') has_under = true;
                if (c == L'-') has_dash = true;
                if (!cur.empty()) {
                    words.push_back(std::move(cur));
                    cur.clear();
                }
                continue;
            }
            if (c >= L'A' && c <= L'Z') {
                has_upper = true;
                if (!cur.empty() &&
                    ((trimmed[i - 1] >= L'a' && trimmed[i - 1] <= L'z') ||
                     (i + 1 < trimmed.size() && trimmed[i + 1] >= L'a' &&
                      trimmed[i + 1] <= L'z'))) {
                    words.push_back(std::move(cur));
                    cur.clear();
                }
            } else if (c >= L'a' && c <= L'z') {
                has_lower = true;
            }
            cur.push_back(static_cast<wchar_t>(towlower(c)));
        }
        if (!cur.empty()) words.push_back(std::move(cur));
        if (words.size() < 2) return text;

        // Cycle: snake_case -> camelCase -> PascalCase -> kebab-case -> UPPER_SNAKE_CASE -> snake_case
        std::wstring out;
        if (has_under && !has_upper) {
            // snake_case -> camelCase
            out = words[0];
            for (size_t i = 1; i < words.size(); ++i) {
                std::wstring w = words[i];
                if (!w.empty()) w[0] = static_cast<wchar_t>(towupper(w[0]));
                out += w;
            }
        } else if (!has_under && !has_dash && !trimmed.empty() &&
                   trimmed[0] >= L'a' && trimmed[0] <= L'z') {
            // camelCase -> PascalCase
            for (std::wstring w : words) {
                if (!w.empty()) w[0] = static_cast<wchar_t>(towupper(w[0]));
                out += w;
            }
        } else if (!has_under && !has_dash && has_upper && has_lower) {
            // PascalCase -> kebab-case
            for (size_t i = 0; i < words.size(); ++i) {
                if (i) out.push_back(L'-');
                out += words[i];
            }
        } else if (has_dash) {
            // kebab-case -> UPPER_SNAKE_CASE
            for (size_t i = 0; i < words.size(); ++i) {
                if (i) out.push_back(L'_');
                for (wchar_t c : words[i]) {
                    out.push_back(static_cast<wchar_t>(towupper(c)));
                }
            }
        } else {
            // UPPER_SNAKE_CASE (or space-separated) -> snake_case
            for (size_t i = 0; i < words.size(); ++i) {
                if (i) out.push_back(L'_');
                out += words[i];
            }
        }
        return out;
    }

    if (kind == ClipTransform::MarkdownCode) {
        std::wstring body = text;
        while (!body.empty() && (body.back() == L'\r' || body.back() == L'\n')) {
            body.pop_back();
        }
        return L"```\n" + body + L"\n```";
    }

    if (kind == ClipTransform::MarkdownQuote) {
        std::wstring out;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t end = text.find(L'\n', start);
            std::wstring line = text.substr(
                start, end == std::wstring::npos ? std::wstring::npos
                                                 : end - start);
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (start > 0) out.push_back(L'\n');
            out += line.empty() ? L">" : (L"> " + line);
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return out;
    }

    if (kind == ClipTransform::ExtractUrls) {
        std::vector<std::wstring> urls;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t h1 = text.find(L"https://", pos);
            size_t h2 = text.find(L"http://", pos);
            size_t hit = std::min(h1, h2);
            if (hit == std::wstring::npos) break;
            size_t end = hit;
            while (end < text.size() && !iswspace(text[end]) &&
                   text[end] != L'"' && text[end] != L'\'' &&
                   text[end] != L'<' && text[end] != L'>' &&
                   text[end] != L')' && text[end] != L']' &&
                   text[end] != 0x3001 && text[end] != 0xFF0C &&
                   text[end] != 0xFF09) {
                ++end;
            }
            while (end > hit && (text[end - 1] == L'.' ||
                                 text[end - 1] == L',' ||
                                 text[end - 1] == L';')) {
                --end;
            }
            std::wstring u = text.substr(hit, end - hit);
            if (u.size() > 10 &&
                std::find(urls.begin(), urls.end(), u) == urls.end()) {
                urls.push_back(std::move(u));
            }
            pos = std::max(hit + 7, end);
        }
        if (urls.empty()) return text;
        std::wstring out;
        for (size_t i = 0; i < urls.size(); ++i) {
            if (i) out.push_back(L'\n');
            out += urls[i];
        }
        return out;
    }

    if (kind == ClipTransform::ExtractNumbers) {
        std::vector<std::wstring> nums;
        size_t i = 0;
        while (i < text.size()) {
            if (text[i] >= L'0' && text[i] <= L'9') {
                const size_t s = i;
                while (i < text.size() &&
                       ((text[i] >= L'0' && text[i] <= L'9') ||
                        (text[i] == L'.' && i + 1 < text.size() &&
                         text[i + 1] >= L'0' && text[i + 1] <= L'9'))) {
                    ++i;
                }
                nums.push_back(text.substr(s, i - s));
            } else {
                ++i;
            }
        }
        if (nums.empty()) return text;
        // Prefer 4-8 digit OTP when a verification keyword appears in text
        for (const std::wstring& tok : nums) {
            if (tok.size() >= 4 && tok.size() <= 8 &&
                tok.find(L'.') == std::wstring::npos &&
                (text.find(L"验证码") != std::wstring::npos ||
                 text.find(L"校验码") != std::wstring::npos ||
                 text.find(L"动态码") != std::wstring::npos ||
                 text.find(L"code") != std::wstring::npos ||
                 text.find(L"Code") != std::wstring::npos)) {
                return tok;
            }
        }
        std::wstring out;
        for (size_t k = 0; k < nums.size(); ++k) {
            if (k) out.push_back(L'\n');
            out += nums[k];
        }
        return out;
    }

    if (kind == ClipTransform::ToUpper || kind == ClipTransform::ToLower) {
        const DWORD flag =
            kind == ClipTransform::ToUpper ? LCMAP_UPPERCASE : LCMAP_LOWERCASE;
        const int needed = LCMapStringEx(
            LOCALE_NAME_INVARIANT, flag, text.c_str(),
            static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr, 0);
        if (needed <= 0) return text;
        std::wstring out(static_cast<size_t>(needed), L'\0');
        LCMapStringEx(LOCALE_NAME_INVARIANT, flag, text.c_str(),
                      static_cast<int>(text.size()), out.data(), needed,
                      nullptr, nullptr, 0);
        return out;
    }

    if (kind == ClipTransform::Base64Encode) {
        const std::string utf8 = ToUtf8(text);
        if (utf8.empty()) return text;
        DWORD chars = 0;
        const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
        if (!CryptBinaryToStringW(
                reinterpret_cast<const BYTE*>(utf8.data()),
                static_cast<DWORD>(utf8.size()), flags, nullptr, &chars) ||
            chars == 0) {
            return text;
        }
        std::wstring out(chars, L'\0');
        if (!CryptBinaryToStringW(
                reinterpret_cast<const BYTE*>(utf8.data()),
                static_cast<DWORD>(utf8.size()), flags, out.data(), &chars)) {
            return text;
        }
        while (!out.empty() && out.back() == L'\0') out.pop_back();
        return out;
    }

    if (kind == ClipTransform::Base64Decode) {
        const std::wstring trimmed = trim_ws(text);
        if (trimmed.empty()) return text;
        DWORD bytes_len = 0;
        if (!CryptStringToBinaryW(trimmed.c_str(),
                                  static_cast<DWORD>(trimmed.size()),
                                  CRYPT_STRING_BASE64, nullptr, &bytes_len,
                                  nullptr, nullptr) ||
            bytes_len == 0) {
            return text;
        }
        std::vector<BYTE> decoded(bytes_len);
        if (!CryptStringToBinaryW(trimmed.c_str(),
                                  static_cast<DWORD>(trimmed.size()),
                                  CRYPT_STRING_BASE64, decoded.data(),
                                  &bytes_len, nullptr, nullptr)) {
            return text;
        }
        const std::string raw(reinterpret_cast<const char*>(decoded.data()),
                              bytes_len);
        const std::wstring wide = ToWide(raw);
        return wide.empty() ? text : wide;
    }

    if (kind == ClipTransform::UrlEncode) {
        return ToWide(PercentEncode(text));
    }

    if (kind == ClipTransform::UrlDecode) {
        return PercentDecode(ToUtf8(text));
    }

    return text;
}

std::wstring FetchUrlTitle(const std::wstring& url) {
    if (url.empty()) return {};
    const std::wstring lower = [&] {
        std::wstring s = url;
        for (wchar_t& c : s) c = static_cast<wchar_t>(towlower(c));
        return s;
    }();
    const wchar_t* blocked[] = {L"token=",     L"sign=",      L"signature=",
                                L"auth=",      L"password=",  L"session=",
                                L"key=",       L"@",          L"localhost",
                                L"127.0.0.1"};
    for (const wchar_t* token : blocked) {
        if (lower.find(token) != std::wstring::npos) return {};
    }

    std::wstring wide = url;
    if (wide.rfind(L"www.", 0) == 0) wide = L"https://" + wide;
    HINTERNET session = WinHttpOpen(
        L"PIME clipboard title/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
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
    const DWORD flags =
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(
        connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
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
        WinHttpQueryHeaders(
            request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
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
