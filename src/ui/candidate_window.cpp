#include "ui/candidate_window.h"

#include <d2d1helper.h>
#include <imm.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <unordered_set>

#include "common/log.h"
#include "common/win_util.h"

using Microsoft::WRL::ComPtr;

namespace pimewin {
namespace {

constexpr wchar_t kClassName[] = L"PimeCandidateWindow";
constexpr UINT_PTR kBadgeTimer = 1;
constexpr UINT_PTR kToastTimer = 2;
constexpr UINT_PTR kCopiedTimer = 3;
constexpr float kCardRadius = 11.0f;
constexpr float kClipWindowRadius = 8.5f;
constexpr float kShadowMargin = 14.0f;
constexpr float kChipWidth = 32.0f;
constexpr float kChipHeight = 26.0f;
constexpr float kArrowWidth = 24.0f;
constexpr float kItemGap = 4.0f;
constexpr float kMinVerticalWidth = 172.0f;
constexpr float kMaxUrlWidth = 560.0f;

// DeskBox-faithful Fluent 2 single-stream clipboard popup geometry (DIPs).
constexpr float kClipboardWidth = 392.0f;
constexpr float kClipboardHeight = 468.0f;
constexpr float kClipboardPadX = 10.0f;
constexpr float kClipboardTopChrome = 32.0f;
constexpr float kClipboardBarHeight = 28.0f;
constexpr float kClipboardHubBar = 25.0f;
constexpr float kClipboardPauseBanner = 28.0f;
constexpr float kClipboardQueueBanner = 38.0f;
constexpr float kClipboardMultiBar = 34.0f;
constexpr float kClipboardCardGap = 4.0f;
constexpr float kClipboardCompactGap = 3.5f;
constexpr int kClipboardWheelRows = 2;
constexpr size_t kMaxCachedThumbnails = 80;
constexpr size_t kMaxCachedAppIcons = 64;

// Hit kinds. Items use their absolute list index [0 .. 9999].
constexpr int kHitNone = -1000;
constexpr int kHitPinBase = 10000;
constexpr int kHitDeleteBase = 20000;
constexpr int kHitPreviewBase = 30000;
constexpr int kHitCopyBase = 35000;
constexpr int kHitQuickActBase = 37500;
constexpr int kHitTabBase = 40000;      // 40000 .. 40007
constexpr int kHitHubCatBase = 40020;   // 40020 .. 40024
constexpr int kHitClose = 40100;
constexpr int kHitClearQuery = 40101;
constexpr int kHitTogglePause = 40102;
constexpr int kHitClearUnpinned = 40103;
constexpr int kHitOpenSettings = 40104;
constexpr int kHitSearchBox = 40105;
constexpr int kHitScrollbar = 40106;
constexpr int kHitOpenSearch = 40107;
constexpr int kHitCreateNew = 40108;
constexpr int kHitToggleLayout = 40109;
constexpr int kHitUndo = 40110;
constexpr int kHitCloseSearch = 40111;
constexpr int kHitToggleQueue = 40112;
constexpr int kHitQueueNext = 40113;
constexpr int kHitQueueSkip = 40114;
constexpr int kHitQueueStop = 40115;
constexpr int kHitResumeBanner = 40116;
constexpr int kHitMultiMerge = 40120;
constexpr int kHitMultiMergeOpts = 40121;
constexpr int kHitMultiEnqueue = 40122;
constexpr int kHitMultiPin = 40123;
constexpr int kHitMultiDelete = 40124;
constexpr int kHitMultiExit = 40125;

constexpr int kHitPreviewBack = 40200;
constexpr int kHitPreviewAct0 = 40201;  // Paste
constexpr int kHitPreviewAct1 = 40202;  // Plain paste / OCR
constexpr int kHitPreviewAct2 = 40203;  // Copy
constexpr int kHitPreviewAct3 = 40204;  // More menu
constexpr int kHitPreviewNote = 40210;
constexpr int kHitPreviewEdit = 40211;
constexpr int kHitPreviewPin = 40212;
constexpr int kHitPreviewRevealSecret = 40213;
constexpr int kHitInsightPaste = 40215;
constexpr int kHitColorChip0 = 40220;
constexpr int kHitColorChip1 = 40221;
constexpr int kHitColorChip2 = 40222;

constexpr wchar_t kClipboardTabsText[kClipTabCount][8] = {
    L"全部", L"文本", L"代码", L"图片", L"链接", L"文件", L"收藏", L"百宝箱"};
// Segoe Fluent Icons / Segoe MDL2 Assets glyphs matching DeskBox tabs.
constexpr wchar_t kClipboardTabsGlyph[kClipTabCount][2] = {
    L"\uE71D", L"\uE8E4", L"\uE943", L"\uEB9F",
    L"\uE71B", L"\uE8B7", L"\uE718", L"\uE77B"};
constexpr int kHubCatCount = 5;
constexpr wchar_t kHubCatsText[kHubCatCount][8] = {
    L"全部", L"动态模板", L"常用短语", L"精选符号", L"颜文字"};
constexpr float kPi = 3.1415926535f;

struct Palette {
    D2D1_COLOR_F win_base;       // Mica/Acrylic base surface for clipboard popup
    D2D1_COLOR_F card;           // Elevated card surface (and IME strip card)
    D2D1_COLOR_F card_hover;     // Hovered card surface
    D2D1_COLOR_F card_stroke;    // Subtle hairline border for cards
    D2D1_COLOR_F surface;        // Subtle control fill
    D2D1_COLOR_F well_bg;        // Recessed code/image/search well
    D2D1_COLOR_F well_stroke;    // Recessed well border
    D2D1_COLOR_F overlay_bg;     // Opaque floating hover action strip surface
    D2D1_COLOR_F overlay_stroke; // Floating hover action strip border
    D2D1_COLOR_F border;         // Outer window stroke
    D2D1_COLOR_F text;           // Primary text
    D2D1_COLOR_F secondary;      // Secondary text
    D2D1_COLOR_F tertiary;       // Tertiary meta/timestamp/#slot text
    D2D1_COLOR_F accent;         // Fluent accent fill
    D2D1_COLOR_F accent_fg;      // Fluent accent text
    D2D1_COLOR_F accent_text;    // White text on solid accent fill
    D2D1_COLOR_F hover;          // Subtle button hover wash
    D2D1_COLOR_F gold;
    D2D1_COLOR_F danger;
    D2D1_COLOR_F success;
};

Palette PaletteFor(bool dark) {
    Palette p{};
    if (dark) {
        p.win_base = D2D1::ColorF(0x1C1E24, 0.988f);
        p.card = D2D1::ColorF(0x272A33, 0.975f);
        p.card_hover = D2D1::ColorF(0x303440, 0.985f);
        p.card_stroke = D2D1::ColorF(0xFFFFFF, 0.075f);
        p.surface = D2D1::ColorF(0xFFFFFF, 0.062f);
        p.well_bg = D2D1::ColorF(0x15171D, 0.92f);
        p.well_stroke = D2D1::ColorF(0xFFFFFF, 0.082f);
        p.overlay_bg = D2D1::ColorF(0x2E323D, 0.99f);
        p.overlay_stroke = D2D1::ColorF(0xFFFFFF, 0.16f);
        p.border = D2D1::ColorF(0xFFFFFF, 0.115f);
        p.text = D2D1::ColorF(0xF3F4F7);
        p.secondary = D2D1::ColorF(0xA6ABB8);
        p.tertiary = D2D1::ColorF(0x787F8E);
        p.accent = D2D1::ColorF(0x4CC2FF);
        p.accent_fg = D2D1::ColorF(0x60CDFF);
        p.accent_text = D2D1::ColorF(0x09111A);
        p.hover = D2D1::ColorF(0xFFFFFF, 0.085f);
        p.gold = D2D1::ColorF(0xFFB74D);
        p.danger = D2D1::ColorF(0xFF6B7A);
        p.success = D2D1::ColorF(0x4ADE80);
    } else {
        p.win_base = D2D1::ColorF(0xF2F4F8, 0.990f);
        p.card = D2D1::ColorF(0xFFFFFF, 0.990f);
        p.card_hover = D2D1::ColorF(0xFFFFFF, 1.0f);
        p.card_stroke = D2D1::ColorF(0x0F172A, 0.068f);
        p.surface = D2D1::ColorF(0x0F172A, 0.046f);
        p.well_bg = D2D1::ColorF(0xF5F6FA, 0.96f);
        p.well_stroke = D2D1::ColorF(0x0F172A, 0.075f);
        p.overlay_bg = D2D1::ColorF(0xFFFFFF, 0.99f);
        p.overlay_stroke = D2D1::ColorF(0x0F172A, 0.135f);
        p.border = D2D1::ColorF(0x0F172A, 0.115f);
        p.text = D2D1::ColorF(0x1A1C20);
        p.secondary = D2D1::ColorF(0x5A606E);
        p.tertiary = D2D1::ColorF(0x878D9B);
        p.accent = D2D1::ColorF(0x0067C0);
        p.accent_fg = D2D1::ColorF(0x005FB8);
        p.accent_text = D2D1::ColorF(0xFFFFFF);
        p.hover = D2D1::ColorF(0x0F172A, 0.056f);
        p.gold = D2D1::ColorF(0xD97706);
        p.danger = D2D1::ColorF(0xDC3A4B);
        p.success = D2D1::ColorF(0x16A34A);
    }
    return p;
}

bool IsAbsoluteDiskPath(const std::wstring& p) {
    return (p.size() > 2 && p[1] == L':' &&
            (p[2] == L'\\' || p[2] == L'/')) ||
           (p.size() > 2 && p[0] == L'\\' && p[1] == L'\\');
}

bool HasPreviewableImageExt(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= path.size()) return false;
    std::wstring ext = path.substr(dot + 1);
    for (wchar_t& c : ext) c = static_cast<wchar_t>(towlower(c));
    return ext == L"png" || ext == L"jpg" || ext == L"jpeg" ||
           ext == L"bmp" || ext == L"gif" || ext == L"webp";
}

std::wstring LeafNameOf(const std::wstring& path) {
    std::wstring clean = path;
    while (!clean.empty() &&
           (clean.back() == L'\\' || clean.back() == L'/')) {
        clean.pop_back();
    }
    const size_t pos = clean.find_last_of(L"\\/");
    return pos == std::wstring::npos ? clean : clean.substr(pos + 1);
}

std::wstring ParentLeafOf(const std::wstring& path) {
    std::wstring clean = path;
    while (!clean.empty() &&
           (clean.back() == L'\\' || clean.back() == L'/')) {
        clean.pop_back();
    }
    const size_t pos = clean.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    return LeafNameOf(clean.substr(0, pos));
}

bool TryResolveSinglePreviewImageFile(const ClipMeta& clip,
                                      std::wstring* out_path) {
    if (clip.kind != L"files") return false;
    if (clip.file_count > 1) return false;
    std::wstring candidate;
    if (!clip.files.empty()) {
        if (clip.files.size() != 1) return false;
        candidate = clip.files[0];
    } else if (!clip.text.empty() &&
               clip.text.find(L'\n') == std::wstring::npos &&
               IsAbsoluteDiskPath(clip.text)) {
        candidate = clip.text;
    } else if (!clip.files_file.empty()) {
        std::vector<std::wstring> paths;
        if (ReadClipFilePaths(clip, &paths) && paths.size() == 1) {
            candidate = paths[0];
        }
    }
    while (!candidate.empty() &&
           (candidate.back() == L'\r' || candidate.back() == L'\n' ||
            candidate.back() == L' ')) {
        candidate.pop_back();
    }
    if (!IsAbsoluteDiskPath(candidate) || !HasPreviewableImageExt(candidate)) {
        return false;
    }
    const DWORD attr = GetFileAttributesW(candidate.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES ||
        (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    if (out_path) *out_path = std::move(candidate);
    return true;
}

bool IsCodeEntry(const ClipMeta& clip, const std::wstring& tag) {
    if (clip.sub == L"code" || !clip.lang.empty()) return true;
    return tag == L"代码" || tag.rfind(L"代码·", 0) == 0 ||
           tag == L"C++" || tag == L"Python" || tag == L"JS/TS" ||
           tag == L"Rust" || tag == L"Go" || tag == L"JSON" ||
           tag == L"SQL" || tag == L"PowerShell" || tag == L"Shell" ||
           tag == L"HTML";
}

bool HasMeaningfulOcrPreview(const std::wstring& ocr) {
    size_t alnum_cnt = 0;
    size_t cjk_cnt = 0;
    for (wchar_t ch : ocr) {
        if (ch >= 0x2E80 && ch <= 0x9FFF) {
            ++cjk_cnt;
        } else if (std::iswalnum(ch)) {
            ++alnum_cnt;
        }
        if (cjk_cnt >= 2 || (cjk_cnt + alnum_cnt) >= 4) return true;
    }
    return false;
}

std::wstring FriendlyAppName(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring s = LeafNameOf(raw);
    if (s.size() > 4) {
        std::wstring tail = s.substr(s.size() - 4);
        for (wchar_t& c : tail) c = static_cast<wchar_t>(towlower(c));
        if (tail == L".exe") s.resize(s.size() - 4);
    }
    std::wstring low = s;
    for (wchar_t& c : low) c = static_cast<wchar_t>(towlower(c));
    if (low == L"code" || low == L"code - insiders") return L"VS Code";
    if (low == L"chrome") return L"Chrome";
    if (low == L"msedge") return L"Edge";
    if (low == L"firefox") return L"Firefox";
    if (low == L"explorer") return L"Explorer";
    if (low == L"windowsterminal" || low == L"wt") return L"Terminal";
    if (low == L"powershell" || low == L"pwsh") return L"PowerShell";
    if (low == L"cmd") return L"CMD";
    if (low == L"notepad") return L"记事本";
    if (low == L"wechat" || low == L"weixin") return L"微信";
    if (low == L"qq") return L"QQ";
    if (low == L"feishu" || low == L"lark") return L"飞书";
    if (low == L"dingtalk") return L"钉钉";
    if (low == L"devenv") return L"Visual Studio";
    if (low == L"idea64") return L"IntelliJ IDEA";
    if (low == L"pycharm64") return L"PyCharm";
    if (low == L"clion64") return L"CLion";
    if (low == L"obsidian") return L"Obsidian";
    if (!s.empty() && s[0] >= L'a' && s[0] <= L'z') {
        s[0] = static_cast<wchar_t>(s[0] - L'a' + L'A');
    }
    return s;
}

std::wstring FormatReadableUrl(const std::wstring& raw_url, size_t max_chars = 72) {
    std::wstring s = raw_url;
    while (!s.empty() && iswspace(s.front())) s.erase(0, 1);
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    if (s.rfind(L"https://", 0) == 0) s.erase(0, 8);
    else if (s.rfind(L"http://", 0) == 0) s.erase(0, 7);
    if (s.rfind(L"www.", 0) == 0) s.erase(0, 4);
    while (s.size() > 1 && s.back() == L'/') s.pop_back();
    if (s.size() > max_chars) {
        s.resize(max_chars);
        s += L"…";
    }
    return s;
}

std::wstring ExtractUrlHost(const std::wstring& raw_url) {
    std::wstring s = FormatReadableUrl(raw_url, 256);
    const size_t slash = s.find_first_of(L"/?#");
    if (slash != std::wstring::npos) s.resize(slash);
    return s;
}

std::wstring SemanticBadgeFor(const CandidateItem& item) {
    if (!item.clip_entry) return {};
    const ClipMeta& c = item.clip;
    if (item.comment == L"敏感") return L"已遮罩";
    if (c.kind == L"hub") {
        if (c.sub == L"template") return L"模板";
        if (c.sub == L"symbol") return L"符号";
        if (c.sub == L"kaomoji") return L"颜文字";
        if (c.sub == L"code") return !c.lang.empty() ? c.lang : L"代码";
        return L"常用语";
    }
    if (c.sub == L"code" || !c.lang.empty()) {
        return (!c.lang.empty() && c.lang != L"Code") ? c.lang : L"代码";
    }
    if (c.sub == L"url") return L"链接";
    if (c.sub == L"otp") {
        return !c.otp.empty() ? (L"验证码 " + c.otp) : L"验证码";
    }
    if (c.sub == L"math") return L"算式";
    if (c.sub == L"timestamp") return L"时间戳";
    if (c.sub == L"email") return L"邮箱";
    if (c.sub == L"ip") return L"端点";
    if (c.sub == L"template") return L"模板";
    if (c.kind == L"rich") return L"富文本";
    return {};
}

std::wstring QuickActionGlyphFor(const CandidateItem& item,
                                 bool is_image_card) {
    if (!item.clip_entry) return {};
    const ClipMeta& c = item.clip;
    if (c.sub == L"url" || !c.url.empty()) return L"\uE8A7";  // Open link
    if (is_image_card && c.kind == L"image") return L"\uE74E";  // Save image
    if (c.kind == L"files" && !c.missing) return L"\uEC50";  // Reveal Explorer
    if (!c.otp.empty() || c.sub == L"math" || c.sub == L"timestamp") {
        return L"\uE945";  // Quick copy computed insight / OTP
    }
    if (c.kind == L"rich") return L"\uE8E4";  // Copy clean plain text
    return {};
}

std::wstring SingleLineCollapsed(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    bool prev_ws = true;
    for (wchar_t c : s) {
        if (c == L'\r' || c == L'\n' || c == L'\t' || c == L' ') {
            if (!prev_ws) {
                out.push_back(L' ');
                prev_ws = true;
            }
        } else {
            out.push_back(c);
            prev_ws = false;
        }
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

D2D1_COLOR_F ParseHexColor(const std::wstring& hex, int* out_r = nullptr,
                           int* out_g = nullptr, int* out_b = nullptr,
                           int* out_a = nullptr) {
    std::wstring body = hex;
    if (!body.empty() && body[0] == L'#') body.erase(0, 1);
    auto val = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return 0;
    };
    int a = 255, r = 255, g = 255, b = 255;
    if (body.size() == 8) {
        a = val(body[0]) * 16 + val(body[1]);
        r = val(body[2]) * 16 + val(body[3]);
        g = val(body[4]) * 16 + val(body[5]);
        b = val(body[6]) * 16 + val(body[7]);
    } else if (body.size() == 6) {
        r = val(body[0]) * 16 + val(body[1]);
        g = val(body[2]) * 16 + val(body[3]);
        b = val(body[4]) * 16 + val(body[5]);
    } else if (body.size() == 3) {
        r = val(body[0]) * 17;
        g = val(body[1]) * 17;
        b = val(body[2]) * 17;
    }
    if (out_r) *out_r = r;
    if (out_g) *out_g = g;
    if (out_b) *out_b = b;
    if (out_a) *out_a = a;
    return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, a / 255.f);
}

std::wstring ColorSecondaryLabel(const std::wstring& primary,
                                 const std::wstring& hex) {
    int r = 0, g = 0, b = 0, a = 255;
    ParseHexColor(hex, &r, &g, &b, &a);
    wchar_t rgb[48] = {};
    if (a == 255) {
        swprintf_s(rgb, L"RGB(%d, %d, %d)", r, g, b);
    } else {
        swprintf_s(rgb, L"RGBA(%d, %d, %d, %.2f)", r, g, b, a / 255.0);
    }
    if (!primary.empty() && primary[0] == L'#') {
        return rgb;
    }
    wchar_t hbuf[16] = {};
    swprintf_s(hbuf, L"#%02X%02X%02X", r, g, b);
    return std::wstring(hbuf) + L" · " + rgb;
}

uint64_t CurrentFileTimeTicks() {
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER now_u{};
    now_u.LowPart = now_ft.dwLowDateTime;
    now_u.HighPart = now_ft.dwHighDateTime;
    return now_u.QuadPart;
}

int64_t LocalDaySerial(const SYSTEMTIME& st) {
    int y = static_cast<int>(st.wYear);
    const unsigned m = st.wMonth;
    const unsigned d = st.wDay;
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe);
}

// Concise DeskBox-style relative timestamp ("刚刚", "3m", "2h", "昨天", "12/28").
std::wstring FormatRelativeTime(uint64_t ms, uint64_t now_ticks = 0) {
    if (!ms) return {};
    const uint64_t then_ticks = ms * 10000ull + 116444736000000000ull;
    if (!now_ticks) now_ticks = CurrentFileTimeTicks();
    const int64_t seconds =
        now_ticks > then_ticks
            ? static_cast<int64_t>((now_ticks - then_ticks) / 10000000ull)
            : 0;
    if (seconds < 60) return L"刚刚";
    if (seconds < 3600) return std::to_wstring(seconds / 60) + L"m";
    if (seconds < 86400) return std::to_wstring(seconds / 3600) + L"h";

    ULARGE_INTEGER then_u{}, now_u{};
    then_u.QuadPart = then_ticks;
    now_u.QuadPart = now_ticks;
    FILETIME then_ft{then_u.LowPart, then_u.HighPart};
    FILETIME now_ft{now_u.LowPart, now_u.HighPart};
    FILETIME then_local{}, now_local{};
    SYSTEMTIME then_st{}, now_st{};
    if (!FileTimeToLocalFileTime(&then_ft, &then_local) ||
        !FileTimeToLocalFileTime(&now_ft, &now_local) ||
        !FileTimeToSystemTime(&then_local, &then_st) ||
        !FileTimeToSystemTime(&now_local, &now_st)) {
        return L"较早";
    }
    const int64_t day_diff = LocalDaySerial(now_st) - LocalDaySerial(then_st);
    if (day_diff == 1) return L"昨天";
    wchar_t buf[24] = {};
    if (then_st.wYear == now_st.wYear) {
        swprintf_s(buf, L"%02u/%02u", then_st.wMonth, then_st.wDay);
    } else {
        swprintf_s(buf, L"%02u/%02u/%02u", then_st.wYear % 100,
                   then_st.wMonth, then_st.wDay);
    }
    return buf;
}

std::wstring FormatByteCount(uint64_t bytes) {
    if (!bytes) return {};
    if (bytes < 1024) return std::to_wstring(bytes) + L" B";
    wchar_t buffer[32] = {};
    if (bytes < 1024 * 1024) {
        const double kb = bytes / 1024.0;
        if (kb >= 100.0) swprintf_s(buffer, L"%.0f KB", kb);
        else swprintf_s(buffer, L"%.1f KB", kb);
        return buffer;
    }
    swprintf_s(buffer, L"%.1f MB", bytes / (1024.0 * 1024.0));
    return buffer;
}

std::wstring BuildDeskBoxMetaText(const CandidateItem& item, bool show_source,
                                  const std::wstring& single_img_path) {
    if (!item.clip_entry) return {};
    const ClipMeta& c = item.clip;
    if (c.kind == L"hub") {
        return c.sub == L"template" ? L"实时动态展开" : std::wstring();
    }
    std::wstring app_part;
    if (show_source && !c.app.empty()) {
        app_part = FriendlyAppName(c.app);
    }

    std::wstring detail;
    if (c.missing) {
        detail = L"文件已缺失";
    } else if (item.comment == L"敏感") {
        detail.clear();
    } else if (c.kind == L"image") {
        if (c.img_w > 0 && c.img_h > 0) {
            detail = std::to_wstring(c.img_w) + L" × " +
                     std::to_wstring(c.img_h);
        } else {
            detail = L"PNG";
        }
        const std::wstring sz = FormatByteCount(c.bytes);
        if (!sz.empty()) detail += L" · " + sz;
    } else if (c.kind == L"files") {
        if (!single_img_path.empty()) {
            std::wstring ext = LeafNameOf(single_img_path);
            const size_t dot = ext.find_last_of(L'.');
            ext = (dot != std::wstring::npos) ? ext.substr(dot + 1) : L"IMG";
            for (wchar_t& ch : ext) ch = static_cast<wchar_t>(towupper(ch));
            detail = ext;
            const std::wstring sz = FormatByteCount(c.bytes);
            if (!sz.empty()) detail += L" · " + sz;
        } else if (c.file_count > 1) {
            detail = std::to_wstring(c.file_count) + L" 个文件";
            const std::wstring sz = FormatByteCount(c.bytes);
            if (!sz.empty()) detail += L" · " + sz;
        } else {
            const std::wstring folder =
                !c.text.empty() ? ParentLeafOf(c.text) : std::wstring();
            const std::wstring sz = FormatByteCount(c.bytes);
            if (!folder.empty() && !sz.empty()) detail = folder + L" · " + sz;
            else if (!folder.empty()) detail = folder;
            else detail = sz;
        }
    } else if (!c.color.empty() || c.sub == L"color") {
        detail.clear();
    } else if (c.sub == L"url" || !c.url.empty()) {
        detail = ExtractUrlHost(!c.url.empty() ? c.url : item.text);
    } else {
        const std::wstring& body = !c.text.empty() ? c.text : item.text;
        size_t lines = 1;
        for (wchar_t ch : body) {
            if (ch == L'\n') ++lines;
        }
        const size_t chars =
            !c.text.empty() ? c.text.size()
                            : std::max(item.text.size(),
                                       static_cast<size_t>(c.bytes / 2));
        if (lines > 1) {
            detail = std::to_wstring(lines) + L" 行 · " +
                     std::to_wstring(chars) + L" 字";
        } else if (chars >= 80) {
            detail = std::to_wstring(chars) + L" 字";
        }
    }

    if (!app_part.empty() && !detail.empty()) return app_part + L" · " + detail;
    return !app_part.empty() ? app_part : detail;
}

ComPtr<ID2D1StrokeStyle> MakeRoundStroke(ID2D1Factory* d2d) {
    ComPtr<ID2D1StrokeStyle> style;
    D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND);
    d2d->CreateStrokeStyle(props, nullptr, 0, &style);
    return style;
}

void DrawIconCross(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                   ID2D1StrokeStyle* stroke, float cx, float cy, float r,
                   const D2D1_COLOR_F& color, float width = 1.4f) {
    brush->SetColor(color);
    rt->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r),
                 brush, width, stroke);
    rt->DrawLine(D2D1::Point2F(cx + r, cy - r), D2D1::Point2F(cx - r, cy + r),
                 brush, width, stroke);
}

ComPtr<ID2D1PathGeometry> MakeStarGeo(ID2D1Factory* d2d, float outer_r,
                                      bool filled) {
    ComPtr<ID2D1PathGeometry> path;
    if (!d2d || FAILED(d2d->CreatePathGeometry(&path))) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(&sink))) return nullptr;
    const float inner_r = outer_r * 0.44f;
    for (int i = 0; i < 10; ++i) {
        const float angle = -kPi / 2.0f + i * (kPi / 5.0f);
        const float rad = (i % 2 == 0) ? outer_r : inner_r;
        const D2D1_POINT_2F pt =
            D2D1::Point2F(std::cos(angle) * rad, std::sin(angle) * rad);
        if (i == 0) {
            sink->BeginFigure(pt, filled ? D2D1_FIGURE_BEGIN_FILLED
                                         : D2D1_FIGURE_BEGIN_HOLLOW);
        } else {
            sink->AddLine(pt);
        }
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    return path;
}

ComPtr<ID2D1PathGeometry> MakePlayTriGeo(ID2D1Factory* d2d) {
    ComPtr<ID2D1PathGeometry> tri;
    if (!d2d || FAILED(d2d->CreatePathGeometry(&tri))) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(tri->Open(&sink))) return nullptr;
    sink->BeginFigure(D2D1::Point2F(-2.8f, -4.2f), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(4.0f, 0.0f));
    sink->AddLine(D2D1::Point2F(-2.8f, 4.2f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    return tri;
}

void DrawCheckerboard(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                      const D2D1_RECT_F& area, bool dark) {
    rt->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_ALIASED);
    const D2D1_COLOR_F c1 =
        dark ? D2D1::ColorF(0x2A2D35) : D2D1::ColorF(0xF0F2F6);
    const D2D1_COLOR_F c2 =
        dark ? D2D1::ColorF(0x1F2128) : D2D1::ColorF(0xE1E5ED);
    brush->SetColor(c1);
    rt->FillRectangle(area, brush);
    brush->SetColor(c2);
    constexpr float cell = 5.0f;
    int row = 0;
    for (float y = area.top; y < area.bottom; y += cell, ++row) {
        int col = 0;
        for (float x = area.left; x < area.right; x += cell, ++col) {
            if (((row + col) & 1) == 0) continue;
            rt->FillRectangle(
                D2D1::RectF(x, y, std::min(x + cell, area.right),
                            std::min(y + cell, area.bottom)),
                brush);
        }
    }
    rt->PopAxisAlignedClip();
}

void ApplyQueryHighlights(IDWriteTextLayout* layout, const std::wstring& text,
                          const std::wstring& query, ID2D1Brush* accent_brush) {
    if (!layout || text.empty() || query.empty() || !accent_brush) return;
    std::wstring q = query;
    if (!q.empty() && q[0] == L'/') q.erase(0, 1);
    std::wstring lower_text = text;
    for (wchar_t& c : lower_text) c = static_cast<wchar_t>(towlower(c));
    size_t i = 0;
    while (i < q.size()) {
        while (i < q.size() && iswspace(q[i])) ++i;
        if (i >= q.size()) break;
        const size_t start = i;
        while (i < q.size() && !iswspace(q[i])) ++i;
        std::wstring tok = q.substr(start, i - start);
        for (wchar_t& c : tok) c = static_cast<wchar_t>(towlower(c));
        if (tok.empty()) continue;
        size_t pos = 0;
        int hits = 0;
        while (hits < 8 &&
               (pos = lower_text.find(tok, pos)) != std::wstring::npos) {
            const DWRITE_TEXT_RANGE range{static_cast<UINT32>(pos),
                                          static_cast<UINT32>(tok.size())};
            layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, range);
            layout->SetDrawingEffect(accent_brush, range);
            pos += tok.size();
            ++hits;
        }
    }
}

bool IsIdentStart(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'_' ||
           c == L'$';
}

bool IsIdentCont(wchar_t c) {
    return IsIdentStart(c) || (c >= L'0' && c <= L'9');
}

bool IsCodeKeyword(const std::wstring& word) {
    static const std::unordered_set<std::wstring> kKeywords = {
        L"if",        L"else",      L"elif",     L"for",      L"while",
        L"do",        L"switch",    L"case",     L"break",    L"continue",
        L"return",    L"struct",    L"class",    L"enum",     L"namespace",
        L"using",     L"template",  L"typename", L"const",    L"constexpr",
        L"static",    L"inline",    L"virtual",  L"override", L"public",
        L"private",   L"protected", L"auto",     L"void",     L"int",
        L"bool",      L"float",     L"double",   L"char",     L"wchar_t",
        L"size_t",    L"uint32_t",  L"uint64_t", L"int32_t",  L"int64_t",
        L"nullptr",   L"true",      L"false",    L"new",      L"delete",
        L"sizeof",    L"def",       L"import",   L"from",     L"as",
        L"try",       L"except",    L"catch",    L"throw",    L"finally",
        L"with",      L"lambda",    L"yield",    L"async",    L"await",
        L"None",      L"True",      L"False",    L"function", L"var",
        L"let",       L"export",    L"default",  L"interface",L"type",
        L"typeof",    L"null",      L"undefined",L"fn",       L"pub",
        L"mut",       L"impl",      L"trait",    L"match",    L"use",
        L"mod",       L"where",     L"crate",    L"func",     L"package",
        L"defer",     L"go",        L"chan",     L"select",   L"SELECT",
        L"FROM",      L"WHERE",     L"JOIN",     L"LEFT",     L"INNER",
        L"ORDER",     L"GROUP",     L"BY",       L"LIMIT",    L"INSERT",
        L"INTO",      L"VALUES",    L"UPDATE",   L"SET",      L"DELETE",
        L"CREATE",    L"TABLE",     L"AND",      L"OR",       L"NOT",
        L"NULL",      L"AS",        L"ON",       L"IN",       L"DISTINCT",
        L"local",     L"then",      L"end",      L"elseif",   L"nil",
        L"param",     L"foreach",
    };
    return kKeywords.find(word) != kKeywords.end();
}

void ApplyCodeSyntaxHighlights(IDWriteTextLayout* layout,
                               const std::wstring& code,
                               ID2D1Brush* kw_brush, ID2D1Brush* str_brush,
                               ID2D1Brush* cmt_brush, ID2D1Brush* num_brush,
                               ID2D1Brush* pre_brush) {
    if (!layout || code.empty()) return;
    const size_t limit = std::min<size_t>(code.size(), 12000);
    size_t i = 0;
    while (i < limit) {
        const wchar_t c = code[i];
        if ((c == L'/' && i + 1 < limit && code[i + 1] == L'/') ||
            (c == L'-' && i + 1 < limit && code[i + 1] == L'-')) {
            const size_t start = i;
            while (i < limit && code[i] != L'\n') ++i;
            if (cmt_brush) {
                layout->SetDrawingEffect(
                    cmt_brush,
                    DWRITE_TEXT_RANGE{static_cast<UINT32>(start),
                                      static_cast<UINT32>(i - start)});
            }
            continue;
        }
        if (c == L'/' && i + 1 < limit && code[i + 1] == L'*') {
            const size_t start = i;
            i += 2;
            while (i + 1 < limit && !(code[i] == L'*' && code[i + 1] == L'/')) {
                ++i;
            }
            if (i + 1 < limit) i += 2;
            if (cmt_brush) {
                layout->SetDrawingEffect(
                    cmt_brush,
                    DWRITE_TEXT_RANGE{static_cast<UINT32>(start),
                                      static_cast<UINT32>(i - start)});
            }
            continue;
        }
        if (c == L'#' && (i == 0 || code[i - 1] == L'\n' ||
                          code[i - 1] == L' ' || code[i - 1] == L'\t')) {
            const size_t start = i;
            size_t w = i + 1;
            while (w < limit && (code[w] == L' ' || code[w] == L'\t')) ++w;
            std::wstring dir;
            while (w < limit && IsIdentStart(code[w]) && dir.size() < 12) {
                dir.push_back(code[w++]);
            }
            const bool is_cpp_pp =
                dir == L"include" || dir == L"define" || dir == L"pragma" ||
                dir == L"ifdef" || dir == L"ifndef" || dir == L"endif" ||
                dir == L"if" || dir == L"elif" || dir == L"else" ||
                dir == L"undef";
            while (i < limit && code[i] != L'\n') ++i;
            ID2D1Brush* b = is_cpp_pp ? pre_brush : cmt_brush;
            if (b) {
                layout->SetDrawingEffect(
                    b, DWRITE_TEXT_RANGE{static_cast<UINT32>(start),
                                         static_cast<UINT32>(i - start)});
            }
            continue;
        }
        if (c == L'@' && i + 1 < limit && IsIdentStart(code[i + 1])) {
            const size_t start = i++;
            while (i < limit && (IsIdentCont(code[i]) || code[i] == L'.')) ++i;
            if (pre_brush) {
                layout->SetDrawingEffect(
                    pre_brush,
                    DWRITE_TEXT_RANGE{static_cast<UINT32>(start),
                                      static_cast<UINT32>(i - start)});
            }
            continue;
        }
        if (c == L'"' || c == L'\'' || c == L'`') {
            const wchar_t quote = c;
            const size_t start = i++;
            while (i < limit) {
                if (code[i] == L'\\' && i + 1 < limit) {
                    i += 2;
                    continue;
                }
                if (code[i] == quote || (quote != L'`' && code[i] == L'\n')) {
                    if (code[i] == quote) ++i;
                    break;
                }
                ++i;
            }
            size_t look = i;
            while (look < limit && (code[look] == L' ' || code[look] == L'\t')) {
                ++look;
            }
            const bool is_json_key =
                (quote == L'"' && look < limit && code[look] == L':');
            ID2D1Brush* b = is_json_key ? pre_brush : str_brush;
            if (b) {
                const DWRITE_TEXT_RANGE rng{static_cast<UINT32>(start),
                                            static_cast<UINT32>(i - start)};
                layout->SetDrawingEffect(b, rng);
                if (is_json_key) {
                    layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, rng);
                }
            }
            continue;
        }
        if ((c >= L'0' && c <= L'9') &&
            (i == 0 || !IsIdentCont(code[i - 1]))) {
            const size_t start = i++;
            if (c == L'0' && i < limit &&
                (code[i] == L'x' || code[i] == L'X' || code[i] == L'b' ||
                 code[i] == L'B')) {
                ++i;
                while (i < limit &&
                       ((code[i] >= L'0' && code[i] <= L'9') ||
                        (code[i] >= L'a' && code[i] <= L'f') ||
                        (code[i] >= L'A' && code[i] <= L'F') ||
                        code[i] == L'_')) {
                    ++i;
                }
            } else {
                while (i < limit &&
                       ((code[i] >= L'0' && code[i] <= L'9') ||
                        code[i] == L'.' || code[i] == L'_' ||
                        code[i] == L'e' || code[i] == L'E' ||
                        code[i] == L'f' || code[i] == L'u' ||
                        code[i] == L'L')) {
                    ++i;
                }
            }
            if (num_brush) {
                layout->SetDrawingEffect(
                    num_brush,
                    DWRITE_TEXT_RANGE{static_cast<UINT32>(start),
                                      static_cast<UINT32>(i - start)});
            }
            continue;
        }
        if (IsIdentStart(c)) {
            const size_t start = i++;
            while (i < limit && IsIdentCont(code[i])) ++i;
            const std::wstring word = code.substr(start, i - start);
            if (kw_brush && IsCodeKeyword(word)) {
                const DWRITE_TEXT_RANGE rng{static_cast<UINT32>(start),
                                            static_cast<UINT32>(i - start)};
                layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, rng);
                layout->SetDrawingEffect(kw_brush, rng);
            }
            continue;
        }
        ++i;
    }
}

void RegisterWindowClass(HINSTANCE instance) {
    static std::once_flag once;
    std::call_once(once, [instance] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = CandidateWindow::WndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClassName;
        if (!RegisterClassExW(&wc)) {
            WriteLog(LogLevel::Error, "ui",
                     "RegisterClassEx failed " +
                         std::to_string(static_cast<long>(GetLastError())));
        }
    });
}

bool FontFamilyExists(IDWriteFactory* factory, const wchar_t* family) {
    if (!factory || !family) return false;
    ComPtr<IDWriteFontCollection> coll;
    if (FAILED(factory->GetSystemFontCollection(&coll)) || !coll) return false;
    UINT32 idx = 0;
    BOOL exists = FALSE;
    return SUCCEEDED(coll->FindFamilyName(family, &idx, &exists)) && exists;
}

ComPtr<IDWriteTextFormat> MakeFormat(IDWriteFactory* factory,
                                     const wchar_t* family, float size,
                                     DWRITE_TEXT_ALIGNMENT alignment,
                                     DWRITE_FONT_WEIGHT weight =
                                         DWRITE_FONT_WEIGHT_NORMAL) {
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(factory->CreateTextFormat(family, nullptr, weight,
                                         DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, size,
                                         L"zh-CN", &format))) {
        factory->CreateTextFormat(L"Segoe UI", nullptr, weight,
                                  DWRITE_FONT_STYLE_NORMAL,
                                  DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN",
                                  &format);
    }
    if (format) {
        format->SetTextAlignment(alignment);
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    return format;
}

float MeasureText(IDWriteFactory* factory, IDWriteTextFormat* format,
                  const std::wstring& text) {
    if (text.empty() || !format) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.c_str(),
                                         static_cast<UINT32>(text.size()),
                                         format, 2048.0f, 64.0f, &layout))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.widthIncludingTrailingWhitespace;
}

void ForcePopupForeground(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const HWND fg = GetForegroundWindow();
    if (fg == hwnd) {
        SetFocus(hwnd);
        return;
    }
    const DWORD cur_tid = GetCurrentThreadId();
    const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const bool attached =
        fg_tid && fg_tid != cur_tid && AttachThreadInput(cur_tid, fg_tid, TRUE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);
    if (attached) AttachThreadInput(cur_tid, fg_tid, FALSE);
}

}  // namespace

CandidateWindow::CandidateWindow() = default;

CandidateWindow::~CandidateWindow() { Destroy(); }

bool CandidateWindow::Create(Delegate* delegate) {
    delegate_ = delegate;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    com_initialized_ = SUCCEEDED(com);

    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                   d2d_.GetAddressOf());
    if (FAILED(hr)) {
        WriteLog(LogLevel::Error, "ui",
                 "D2D1CreateFactory " + std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf()));
    if (FAILED(hr)) {
        WriteLog(LogLevel::Error, "ui",
                 "DWriteCreateFactory " + std::to_string(static_cast<long>(hr)));
        return false;
    }
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(wic_.GetAddressOf()));
    if (FAILED(hr)) {
        WriteLog(LogLevel::Error, "ui",
                 "WIC factory " + std::to_string(static_cast<long>(hr)));
        return false;
    }

    CreateFormats();

    HINSTANCE instance = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&CandidateWindow::WndProc),
                       &instance);
    RegisterWindowClass(instance);
    hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kClassName, L"PIME", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance,
        this);
    if (!hwnd_) {
        WriteLog(LogLevel::Error, "ui",
                 "candidate window CreateWindowEx " +
                     std::to_string(static_cast<long>(GetLastError())));
        return false;
    }
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    ImmAssociateContext(hwnd_, nullptr);
    DragAcceptFiles(hwnd_, TRUE);
    dpi_ = SystemDpiForWindow(hwnd_);
    return true;
}

void CandidateWindow::ResetSyntaxBrushes() {
    syn_kw_brush_.Reset();
    syn_str_brush_.Reset();
    syn_cmt_brush_.Reset();
    syn_num_brush_.Reset();
    syn_pre_brush_.Reset();
}

void CandidateWindow::EnsureSyntaxBrushes() {
    if (!target_) return;
    if (syn_kw_brush_ && syn_brushes_dark_ == dark_) return;
    ResetSyntaxBrushes();
    syn_brushes_dark_ = dark_;
    if (dark_) {
        target_->CreateSolidColorBrush(D2D1::ColorF(0xFF7B72), &syn_kw_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0xA5D6FF), &syn_str_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0x8B949E), &syn_cmt_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0x79C0FF), &syn_num_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0xD2A8FF), &syn_pre_brush_);
    } else {
        target_->CreateSolidColorBrush(D2D1::ColorF(0xCF222E), &syn_kw_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0x0A3069), &syn_str_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0x6E7781), &syn_cmt_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0x0550AE), &syn_num_brush_);
        target_->CreateSolidColorBrush(D2D1::ColorF(0x8250DF), &syn_pre_brush_);
    }
}

void CandidateWindow::Destroy() {
    if (badge_timer_ && hwnd_) KillTimer(hwnd_, kBadgeTimer);
    if (toast_timer_ && hwnd_) KillTimer(hwnd_, kToastTimer);
    if (copied_timer_ && hwnd_) KillTimer(hwnd_, kCopiedTimer);
    badge_timer_ = 0;
    toast_timer_ = 0;
    copied_timer_ = 0;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    items_.clear();
    hits_.clear();
    layout_cache_.clear();
    clip_hl_cache_.clear();
    cand_diff_cache_.clear();
    star_filled_geo_.Reset();
    star_hollow_geo_.Reset();
    eye_geo_.Reset();
    play_tri_geo_.Reset();
    for (auto& b : backdrops_) {
        b.w = b.h = b.dpi = 0;
        b.bitmap.Reset();
    }
    caret_cache_valid_ = false;
    for (int i = 0; i < 9; ++i) {
        digit_label_layouts_h_[i].Reset();
        digit_label_layouts_v_[i].Reset();
        digit_label_widths_[i] = 0.0f;
    }
    thumbnails_.clear();
    wic_cache_.clear();
    wic_lru_.clear();
    app_icons_.clear();
    app_wic_cache_.clear();
    app_icon_failed_.clear();
    ResetSyntaxBrushes();
    brush_.Reset();
    hi_brush_.Reset();
    round_stroke_.Reset();
    target_.Reset();
    bound_dc_ = nullptr;
    bound_w_ = bound_h_ = bound_dpi_ = 0;
    if (old_bitmap_ && memory_dc_) SelectObject(memory_dc_, old_bitmap_);
    old_bitmap_ = nullptr;
    if (dib_) {
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    if (memory_dc_) {
        DeleteDC(memory_dc_);
        memory_dc_ = nullptr;
    }
    dib_bits_ = nullptr;
    cap_width_ = cap_height_ = 0;
    text_format_.Reset();
    text_bold_format_.Reset();
    text_wrap_format_.Reset();
    text_bold_wrap_format_.Reset();
    preedit_format_.Reset();
    preedit_wrap_format_.Reset();
    preedit_layout_.Reset();
    label_format_.Reset();
    comment_format_.Reset();
    center_small_format_.Reset();
    chip_format_.Reset();
    clip_format_.Reset();
    clip_compact_format_.Reset();
    clip_code_format_.Reset();
    clip_color_bold_format_.Reset();
    clip_slot_format_.Reset();
    clip_hub_symbol_format_.Reset();
    clip_search_format_.Reset();
    clip_tab_format_.Reset();
    clip_tab_active_format_.Reset();
    clip_title_format_.Reset();
    preview_body_format_.Reset();
    preview_code_format_.Reset();
    meta_format_.Reset();
    meta_small_format_.Reset();
    meta_center_format_.Reset();
    fluent_icon_10_.Reset();
    fluent_icon_11_.Reset();
    fluent_icon_12_.Reset();
    fluent_icon_24_.Reset();
    wic_.Reset();
    dwrite_.Reset();
    d2d_.Reset();
    if (com_initialized_) {
        CoUninitialize();
        com_initialized_ = false;
    }
}

float CandidateWindow::Scale() const {
    return static_cast<float>(dpi_) / 96.0f;
}

void CandidateWindow::InvalidateThumbnails() {
    thumbnails_.clear();
    wic_cache_.clear();
    wic_lru_.clear();
}

void CandidateWindow::FocusPopup() {
    if (!hwnd_ || !visible_ || !clipboard_) return;
    SetFocusableMode(true);
    standalone_focus_ = true;
    ForcePopupForeground(hwnd_);
}

void CandidateWindow::SetFocusableMode(bool focusable) {
    if (!hwnd_) return;
    if (focusable_applied_ && focusable_mode_ == focusable) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    const bool currently_noactivate = (ex & WS_EX_NOACTIVATE) != 0;
    bool changed = false;
    if (focusable && currently_noactivate) {
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE,
                          ex & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
        changed = true;
    } else if (!focusable && !currently_noactivate) {
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
        changed = true;
    }
    focusable_applied_ = true;
    focusable_mode_ = focusable;
    if (changed) {
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                         SWP_FRAMECHANGED);
    }
}

void CandidateWindow::SetDark(bool dark) {
    if (dark_ == dark) return;
    dark_ = dark;
    ResetSyntaxBrushes();
    if (visible_) Paint();
}

void CandidateWindow::SetStyle(bool vertical, uint32_t font_dip) {
    font_dip = std::clamp(font_dip, 12u, 24u);
    if (vertical == vertical_ && font_dip == font_dip_) return;
    const bool font_changed = (font_dip != font_dip_);
    vertical_ = vertical;
    font_dip_ = font_dip;
    if (font_changed) CreateFormats();
    if (!visible_) return;
    if (badge_) {
        ShowModeBadge(chinese_, caret_);
    } else if (url_) {
        ShowUrl(url_text_, caret_);
    } else if (clipboard_) {
        LayoutClipboard();
        Paint();
    } else {
        LayoutCandidates();
        ShowAt(caret_);
    }
}

void CandidateWindow::EnsureIconGeometries() {
    if (!d2d_) return;
    if (!star_filled_geo_) star_filled_geo_ = MakeStarGeo(d2d_.Get(), 4.6f, true);
    if (!star_hollow_geo_) star_hollow_geo_ = MakeStarGeo(d2d_.Get(), 4.6f, false);
    if (!play_tri_geo_) play_tri_geo_ = MakePlayTriGeo(d2d_.Get());
}

ComPtr<IDWriteTextLayout> CandidateWindow::CachedLayout(
    IDWriteTextFormat* format, const std::wstring& text, float max_w,
    float max_h, float* out_width, float* out_height) {
    if (!dwrite_ || !format || text.empty() || max_w <= 0.0f || max_h <= 0.0f) {
        if (out_width) *out_width = 0.0f;
        if (out_height) *out_height = 0.0f;
        return nullptr;
    }
    LayoutCacheKey key;
    key.format = format;
    key.w_q = static_cast<int32_t>(std::lround(max_w * 4.0f));
    key.h_q = static_cast<int32_t>(std::lround(max_h * 4.0f));
    key.text = text;
    const auto it = layout_cache_.find(key);
    if (it != layout_cache_.end()) {
        if (out_width) *out_width = it->second.width;
        if (out_height) *out_height = it->second.height;
        return it->second.layout;
    }
    ComPtr<IDWriteTextLayout> layout;
    const float q_w = static_cast<float>(key.w_q) * 0.25f;
    const float q_h = static_cast<float>(key.h_q) * 0.25f;
    if (FAILED(dwrite_->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, q_w, q_h,
            &layout))) {
        if (out_width) *out_width = 0.0f;
        if (out_height) *out_height = 0.0f;
        return nullptr;
    }
    float width = 0.0f;
    float height = 0.0f;
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(layout->GetMetrics(&m))) {
        width = m.widthIncludingTrailingWhitespace;
        height = m.height;
    }
    if (layout_cache_.size() >= 768) {
        layout_cache_.clear();
    }
    LayoutCacheEntry entry;
    entry.layout = layout;
    entry.width = width;
    entry.height = height;
    layout_cache_.emplace(std::move(key), std::move(entry));
    if (out_width) *out_width = width;
    if (out_height) *out_height = height;
    return layout;
}

void CandidateWindow::CreateFormats() {
    if (!dwrite_) return;
    layout_cache_.clear();
    clip_hl_cache_.clear();
    cand_diff_cache_.clear();
    preedit_layout_.Reset();
    for (int i = 0; i < 9; ++i) {
        digit_label_layouts_h_[i].Reset();
        digit_label_layouts_v_[i].Reset();
        digit_label_widths_[i] = 0.0f;
    }
    auto attach_ellipsis = [&](IDWriteTextFormat* fmt) {
        if (!fmt) return;
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(
                fmt, ellipsis.GetAddressOf()))) {
            fmt->SetTrimming(&trimming, ellipsis.Get());
        }
    };

    const wchar_t* mono_family =
        FontFamilyExists(dwrite_.Get(), L"Cascadia Mono") ? L"Cascadia Mono"
                                                          : L"Consolas";
    const wchar_t* icon_family = nullptr;
    if (FontFamilyExists(dwrite_.Get(), L"Segoe Fluent Icons")) {
        icon_family = L"Segoe Fluent Icons";
    } else if (FontFamilyExists(dwrite_.Get(), L"Segoe MDL2 Assets")) {
        icon_family = L"Segoe MDL2 Assets";
    }
    has_fluent_font_ = (icon_family != nullptr);
    const wchar_t* eff_icon = icon_family ? icon_family : L"Segoe UI Symbol";

    const float size = static_cast<float>(font_dip_);
    text_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", size,
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(text_format_.Get());
    text_bold_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", size,
                                   DWRITE_TEXT_ALIGNMENT_LEADING,
                                   DWRITE_FONT_WEIGHT_SEMI_BOLD);
    attach_ellipsis(text_bold_format_.Get());
    text_wrap_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", size,
                                   DWRITE_TEXT_ALIGNMENT_LEADING);
    if (text_wrap_format_) {
        text_wrap_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_CHARACTER);
        text_wrap_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        attach_ellipsis(text_wrap_format_.Get());
    }
    text_bold_wrap_format_ = MakeFormat(
        dwrite_.Get(), L"Microsoft YaHei UI", size,
        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    if (text_bold_wrap_format_) {
        text_bold_wrap_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_CHARACTER);
        text_bold_wrap_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        attach_ellipsis(text_bold_wrap_format_.Get());
    }
    preedit_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                 std::max(12.0f, size * 0.86f),
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_FONT_WEIGHT_MEDIUM);
    preedit_wrap_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                      std::max(12.0f, size * 0.86f),
                                      DWRITE_TEXT_ALIGNMENT_LEADING,
                                      DWRITE_FONT_WEIGHT_MEDIUM);
    if (preedit_wrap_format_) {
        preedit_wrap_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_CHARACTER);
        preedit_wrap_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    label_format_ = MakeFormat(dwrite_.Get(), L"Segoe UI",
                               std::max(10.5f, size * 0.78f),
                               DWRITE_TEXT_ALIGNMENT_CENTER,
                               DWRITE_FONT_WEIGHT_SEMI_BOLD);
    comment_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                 std::max(11.0f, size * 0.80f),
                                 DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(comment_format_.Get());
    center_small_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                      std::max(10.5f, size * 0.75f),
                                      DWRITE_TEXT_ALIGNMENT_CENTER,
                                      DWRITE_FONT_WEIGHT_MEDIUM);
    chip_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                              std::max(11.0f, size * 0.87f),
                              DWRITE_TEXT_ALIGNMENT_CENTER,
                              DWRITE_FONT_WEIGHT_SEMI_BOLD);

    // DeskBox Fluent 2 Clipboard typography
    clip_font_dip_ = 12.5f;
    clip_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                              clip_font_dip_, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (clip_format_) {
        clip_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        clip_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        attach_ellipsis(clip_format_.Get());
    }
    clip_compact_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                      12.2f, DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(clip_compact_format_.Get());

    clip_code_format_ = MakeFormat(dwrite_.Get(), mono_family, 11.4f,
                                   DWRITE_TEXT_ALIGNMENT_LEADING);
    if (clip_code_format_) {
        clip_code_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        clip_code_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        attach_ellipsis(clip_code_format_.Get());
    }
    clip_color_bold_format_ =
        MakeFormat(dwrite_.Get(), mono_family, 12.0f,
                   DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    attach_ellipsis(clip_color_bold_format_.Get());

    clip_slot_format_ = MakeFormat(dwrite_.Get(), mono_family, 10.0f,
                                   DWRITE_TEXT_ALIGNMENT_TRAILING);

    clip_hub_symbol_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                         13.5f, DWRITE_TEXT_ALIGNMENT_LEADING,
                                         DWRITE_FONT_WEIGHT_MEDIUM);
    if (clip_hub_symbol_format_) {
        clip_hub_symbol_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        clip_hub_symbol_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        attach_ellipsis(clip_hub_symbol_format_.Get());
    }
    clip_search_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                     12.0f, DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(clip_search_format_.Get());

    clip_tab_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 11.5f,
                                  DWRITE_TEXT_ALIGNMENT_CENTER,
                                  DWRITE_FONT_WEIGHT_NORMAL);
    clip_tab_active_format_ =
        MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 11.5f,
                   DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    clip_title_format_ =
        MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 12.0f,
                   DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    attach_ellipsis(clip_title_format_.Get());

    preview_body_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                      12.5f, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (preview_body_format_) {
        preview_body_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        preview_body_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    preview_code_format_ = MakeFormat(dwrite_.Get(), mono_family, 11.6f,
                                      DWRITE_TEXT_ALIGNMENT_LEADING);
    if (preview_code_format_) {
        preview_code_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        preview_code_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    meta_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 10.5f,
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(meta_format_.Get());
    meta_small_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 9.6f,
                                    DWRITE_TEXT_ALIGNMENT_CENTER,
                                    DWRITE_FONT_WEIGHT_MEDIUM);
    attach_ellipsis(meta_small_format_.Get());
    meta_center_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                     11.5f, DWRITE_TEXT_ALIGNMENT_CENTER,
                                     DWRITE_FONT_WEIGHT_MEDIUM);
    attach_ellipsis(meta_center_format_.Get());

    fluent_icon_10_ = MakeFormat(dwrite_.Get(), eff_icon, 10.5f,
                                 DWRITE_TEXT_ALIGNMENT_CENTER);
    fluent_icon_11_ = MakeFormat(dwrite_.Get(), eff_icon, 11.5f,
                                 DWRITE_TEXT_ALIGNMENT_CENTER);
    fluent_icon_12_ = MakeFormat(dwrite_.Get(), eff_icon, 12.5f,
                                 DWRITE_TEXT_ALIGNMENT_CENTER);
    fluent_icon_24_ = MakeFormat(dwrite_.Get(), eff_icon, 24.0f,
                                 DWRITE_TEXT_ALIGNMENT_CENTER);

    row_height_ = std::max(34.0f, std::ceil(size * 1.9f));

    if (label_format_) {
        const float h_box = row_height_ - 4.0f;
        const float v_box = row_height_ - 2.0f;
        for (int i = 0; i < 9; ++i) {
            const wchar_t ch[2] = {static_cast<wchar_t>(L'1' + i), L'\0'};
            if (SUCCEEDED(dwrite_->CreateTextLayout(
                    ch, 1, label_format_.Get(), 512.0f, h_box,
                    &digit_label_layouts_h_[i]))) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(digit_label_layouts_h_[i]->GetMetrics(&m))) {
                    digit_label_widths_[i] =
                        std::max(10.0f, m.widthIncludingTrailingWhitespace);
                    digit_label_layouts_h_[i]->SetMaxWidth(
                        digit_label_widths_[i]);
                }
            }
            if (SUCCEEDED(dwrite_->CreateTextLayout(
                    ch, 1, label_format_.Get(),
                    digit_label_widths_[i] > 0.0f ? digit_label_widths_[i]
                                                  : 512.0f,
                    v_box, &digit_label_layouts_v_[i]))) {
                if (digit_label_widths_[i] > 0.0f) {
                    digit_label_layouts_v_[i]->SetMaxWidth(
                        digit_label_widths_[i]);
                }
            }
        }
    }
}

void CandidateWindow::ShowCandidates(const std::vector<CandidateItem>& items,
                                     int page, bool has_prev, bool has_next,
                                     const RECT& caret, int selected,
                                     const std::wstring& preedit,
                                     uint32_t preedit_cursor,
                                     bool editing_preedit) {
    if (!hwnd_) return;
    SetFocusableMode(false);
    badge_ = false;
    url_ = false;
    clipboard_ = false;
    standalone_focus_ = false;
    preview_open_ = false;
    user_dragged_ = false;
    page_ = page;
    selected_ = selected;
    has_prev_ = has_prev;
    has_next_ = has_next;
    caret_ = caret;
    preedit_ = preedit;
    for (wchar_t& wc : preedit_) {
        if (wc == L'\n') wc = L'\u21B5';
        else if (wc == L'\t') wc = L'\u21E5';
    }
    preedit_cursor_ = preedit_cursor;
    editing_preedit_ = editing_preedit;
    if (badge_timer_) {
        KillTimer(hwnd_, kBadgeTimer);
        badge_timer_ = 0;
    }

    raw_items_ = items;
    for (CandidateItem& item : raw_items_) {
        for (wchar_t& wc : item.text) {
            if (wc == L'\n') wc = L'\u21B5';
            else if (wc == L'\t') wc = L'\u21E5';
        }
    }
    LayoutCandidates();
    ShowAt(caret);
}

void CandidateWindow::ShowUrl(const std::wstring& text, const RECT& caret) {
    if (!hwnd_) return;
    SetFocusableMode(false);
    badge_ = false;
    url_ = true;
    clipboard_ = false;
    standalone_focus_ = false;
    preview_open_ = false;
    preedit_.clear();
    preedit_cursor_ = 0;
    editing_preedit_ = false;
    caret_ = caret;
    if (badge_timer_) {
        KillTimer(hwnd_, kBadgeTimer);
        badge_timer_ = 0;
    }
    std::wstring shown = text;
    if (MeasureText(dwrite_.Get(), text_format_.Get(), shown) > kMaxUrlWidth) {
        size_t lo = 0;
        size_t hi = shown.size();
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (MeasureText(dwrite_.Get(), text_format_.Get(),
                            shown.substr(mid)) <= kMaxUrlWidth - 16.0f) {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        shown = L"…" + shown.substr(lo);
    }
    CandidateItem item;
    item.text = std::move(shown);
    item.label = L"网址";
    raw_items_.clear();
    raw_items_.push_back(std::move(item));
    page_ = 0;
    selected_ = -1;
    has_prev_ = false;
    has_next_ = false;
    hot_ = kHitNone;
    LayoutCandidates();
    ShowAt(caret);
}

void CandidateWindow::SetClipboardStyle(const ClipboardStyle& style) {
    if (style_.density == style.density &&
        style_.show_source == style.show_source &&
        style_.paused == style.paused &&
        style_.split_layout == style.split_layout &&
        std::memcmp(style_.tabs, style.tabs, sizeof(style_.tabs)) == 0) {
        return;
    }
    style_ = style;
    if (visible_ && clipboard_) {
        LayoutClipboard();
        ClampOriginToMonitor();
        Paint();
    }
}

void CandidateWindow::SetClipboardQueueState(bool active, int count,
                                             const std::wstring& head_preview) {
    if (queue_active_ == active && queue_count_ == count &&
        queue_head_preview_ == head_preview) {
        return;
    }
    queue_active_ = active;
    queue_count_ = count;
    queue_head_preview_ = head_preview;
    if (visible_ && clipboard_) {
        LayoutClipboard();
        Paint();
    }
}

void CandidateWindow::FlashClipboardCopied(const std::wstring& clip_id) {
    if (!hwnd_ || clip_id.empty()) return;
    just_copied_id_ = clip_id;
    if (copied_timer_) KillTimer(hwnd_, kCopiedTimer);
    copied_timer_ = SetTimer(hwnd_, kCopiedTimer, 900, nullptr);
    if (visible_ && clipboard_) Paint();
}

void CandidateWindow::ShowClipboard(const std::vector<CandidateItem>& items,
                                    const int tab_counts[kClipTabCount],
                                    const std::wstring& query, uint32_t filter,
                                    int selected, int first, const RECT& caret,
                                    bool standalone_focus,
                                    bool search_open, int hub_cat,
                                    int undo_count, bool multi_select_mode,
                                    int multi_count,
                                    bool scroll_to_selected) {
    if (!hwnd_) return;
    const bool anchored = visible_ && clipboard_;
    badge_ = false;
    url_ = false;
    clipboard_ = true;
    standalone_focus_ = standalone_focus;
    search_open_ = search_open || !query.empty();
    multi_select_mode_ = multi_select_mode;
    multi_count_ = multi_count;
    scroll_to_selected_ = scroll_to_selected;
    hub_cat_ = std::clamp(hub_cat, 0, kHubCatCount - 1);
    undo_count_ = std::max(0, undo_count);
    preedit_.clear();
    preedit_cursor_ = 0;
    editing_preedit_ = false;
    SetFocusableMode(standalone_focus);
    query_ = query;
    const uint32_t next_filter =
        filter >= static_cast<uint32_t>(kClipTabCount)
            ? static_cast<uint32_t>(kClipTabCount - 1)
            : filter;
    const bool filter_changed = (!anchored || next_filter != last_filter_);
    filter_ = next_filter;
    last_filter_ = next_filter;
    if (tab_counts) {
        for (int i = 0; i < kClipTabCount; ++i) tab_counts_[i] = tab_counts[i];
    }
    selected_ = selected;
    clipboard_first_ = first;
    caret_ = caret;
    page_ = 0;
    has_prev_ = false;
    has_next_ = false;
    if (badge_timer_) {
        KillTimer(hwnd_, kBadgeTimer);
        badge_timer_ = 0;
    }
    raw_items_ = items;
    if (preview_open_) {
        if (preview_index_ < 0 ||
            static_cast<size_t>(preview_index_) >= raw_items_.size() ||
            !raw_items_[preview_index_].clip_entry) {
            preview_open_ = false;
        } else {
            preview_meta_ = raw_items_[preview_index_].clip;
            preview_insight_ = EvaluateClipInsight(preview_meta_, preview_text_);
        }
    }
    LayoutClipboard();
    if (filter_changed) {
        EnsureActiveTabVisible();
        LayoutClipboard();
    }
    if (anchored) {
        ClampOriginToMonitor();
        Paint();
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE |
                         (standalone_focus_ ? 0u : SWP_NOACTIVATE));
    } else {
        user_dragged_ = false;
        tab_scroll_x_ = 0.0f;
        EnsureActiveTabVisible();
        LayoutClipboard();
        clipboard_opened_tick_ = GetTickCount64();
        GetCursorPos(&open_cursor_screen_);
        mouse_moved_since_open_ = false;
        hot_ = kHitNone;
        ShowAt(caret);
        if (standalone_focus_) {
            ForcePopupForeground(hwnd_);
        }
    }
}

void CandidateWindow::OpenClipboardPreview(int index, const ClipMeta& meta,
                                           const std::wstring& full_text) {
    if (!hwnd_ || !clipboard_) return;
    preview_open_ = true;
    preview_index_ = index;
    preview_meta_ = meta;
    preview_text_ = full_text;
    preview_files_.clear();
    if (meta.kind == L"files") {
        ReadClipFilePaths(meta, &preview_files_);
    }
    preview_insight_ = EvaluateClipInsight(meta, full_text);
    preview_secret_revealed_ = false;
    preview_scroll_ = 0.0f;
    preview_max_scroll_ = 0.0f;
    hot_ = kHitNone;
    LayoutClipboard();
    ClampOriginToMonitor();
    Paint();
}

void CandidateWindow::CloseClipboardPreview() {
    if (!preview_open_) return;
    preview_open_ = false;
    preview_scroll_ = 0.0f;
    preview_secret_revealed_ = false;
    hot_ = kHitNone;
    LayoutClipboard();
    ClampOriginToMonitor();
    Paint();
}

void CandidateWindow::ScrollClipboardPreview(int lines) {
    if (!preview_open_) return;
    const float next = std::clamp(
        preview_scroll_ + static_cast<float>(lines) * 24.0f, 0.0f,
        preview_max_scroll_);
    if (std::fabs(next - preview_scroll_) < 0.5f) return;
    preview_scroll_ = next;
    Paint();
}

void CandidateWindow::ShowClipboardToast(const std::wstring& text) {
    if (!hwnd_ || !visible_ || !clipboard_) return;
    toast_text_ = text;
    if (toast_timer_) KillTimer(hwnd_, kToastTimer);
    toast_timer_ = SetTimer(hwnd_, kToastTimer, 2000, nullptr);
    Paint();
}

float CandidateWindow::MeasureClipboardCardHeight(
    const CandidateItem& item, float card_w, bool compact_view,
    std::wstring* out_single_img_path) {
    std::wstring single_img;
    if (item.clip_entry && item.clip.kind == L"files") {
        TryResolveSinglePreviewImageFile(item.clip, &single_img);
    }
    if (out_single_img_path) *out_single_img_path = single_img;

    if (compact_view) {
        return 30.0f;
    }

    const ClipMeta& c = item.clip;
    const bool compact_den = (style_.density == 0);
    const bool relaxed_den = (style_.density == 2);
    const float pad_x = compact_den ? 9.0f : 10.0f;
    const float pad_v = compact_den ? 12.0f : 15.0f;  // top + bottom
    const float lead_w =
        multi_select_mode_ ? 24.0f : (item.queue_order > 0 ? 28.0f : 0.0f);
    const float content_w = std::max(120.0f, card_w - pad_x * 2.0f - lead_w);
    const float header_block = 20.0f;  // 16px micro-header + 4px gap

    const bool is_image_card =
        (c.kind == L"image") || !single_img.empty();
    const bool is_masked = (item.comment == L"敏感");
    const bool is_color = !is_masked && !is_image_card &&
                          (!c.color.empty() || c.sub == L"color");
    const bool is_code =
        !is_masked && !is_image_card && !is_color &&
        IsCodeEntry(c, item.comment);

    float body_h = 18.0f;
    if (is_image_card) {
        const float max_banner =
            compact_den ? 64.0f : (relaxed_den ? 128.0f : 96.0f);
        float banner_h = compact_den ? 58.0f : 82.0f;
        if (c.img_w > 0 && c.img_h > 0) {
            const float sc =
                std::min(content_w / static_cast<float>(c.img_w),
                         max_banner / static_cast<float>(c.img_h));
            const float natural_h = static_cast<float>(c.img_h) * std::min(1.0f, sc);
            banner_h = std::clamp(natural_h + 6.0f, 50.0f, max_banner);
        }
        body_h = banner_h;
        if (!single_img.empty() ||
            (!query_.empty() && HasMeaningfulOcrPreview(c.ocr))) {
            body_h += 17.0f;
        }
    } else if (is_color) {
        body_h = 23.0f;
    } else if (is_code) {
        const int max_lines = compact_den ? 2 : (relaxed_den ? 5 : 4);
        const float max_code_h = max_lines * 15.2f + 1.0f;
        const std::wstring& code_str =
            !item.text.empty() ? item.text : c.preview;
        float mh = 15.0f;
        CachedLayout(clip_code_format_.Get(), code_str,
                     std::max(60.0f, content_w - 16.0f), max_code_h, nullptr,
                     &mh);
        body_h = std::clamp(mh, 15.0f, max_code_h) + 10.0f;
    } else {
        const int max_lines = compact_den ? 1 : (relaxed_den ? 4 : 2);
        const float max_txt_h = max_lines * 17.0f + 2.0f;
        const bool has_prefix =
            is_masked || c.kind == L"files" || c.sub == L"path";
        const float text_w =
            std::max(60.0f, content_w - (has_prefix ? 17.0f : 0.0f));
        const bool is_url_with_title =
            !is_masked && (c.sub == L"url" || !c.url.empty()) &&
            !c.url_title.empty();
        const std::wstring& primary =
            is_url_with_title ? c.url_title : item.text;
        IDWriteTextFormat* fmt =
            (c.kind == L"hub" &&
             (c.sub == L"symbol" || c.sub == L"kaomoji") &&
             clip_hub_symbol_format_)
                ? clip_hub_symbol_format_.Get()
                : clip_format_.Get();
        float mh = 17.0f;
        CachedLayout(fmt, primary, text_w, max_txt_h, nullptr, &mh);
        body_h = std::clamp(mh, 16.5f, max_txt_h);
        if (is_url_with_title) {
            body_h += 16.0f;  // 1-line UrlSubtitleText below title
        }
    }

    const float min_card_h = compact_den ? 40.0f : 48.0f;
    return std::max(min_card_h, std::ceil(pad_v + header_block + body_h));
}

void CandidateWindow::EnsureActiveTabVisible() {
    if (tab_strip_rect_.right <= tab_strip_rect_.left) return;
    const float strip_w = tab_strip_rect_.right - tab_strip_rect_.left;
    float cx = 0.0f;
    float active_l = 0.0f;
    float active_r = 0.0f;
    for (int f = 0; f < kClipTabCount; ++f) {
        if (!style_.tabs[f]) continue;
        float tw = 0.0f;
        CachedLayout(clip_tab_active_format_.Get(), kClipboardTabsText[f],
                     200.0f, 28.0f, &tw);
        const float btn_w = std::ceil(tw + (has_fluent_font_ ? 32.0f : 18.0f));
        if (static_cast<uint32_t>(f) == filter_) {
            active_l = cx;
            active_r = cx + btn_w;
        }
        cx += btn_w + 2.0f;
    }
    const float total_w = std::max(0.0f, cx - 2.0f);
    tab_max_scroll_x_ = std::max(0.0f, total_w - strip_w);
    if (active_l < tab_scroll_x_) {
        tab_scroll_x_ = active_l;
    } else if (active_r > tab_scroll_x_ + strip_w) {
        tab_scroll_x_ = active_r - strip_w;
    }
    tab_scroll_x_ = std::clamp(tab_scroll_x_, 0.0f, tab_max_scroll_x_);
}

void CandidateWindow::LayoutClipboard() {
    items_.clear();
    hits_.clear();
    scrollbar_track_ = {};
    scrollbar_thumb_ = {};
    tab_strip_rect_ = {};
    list_viewport_rect_ = {};

    card_width_ = kClipboardWidth;
    card_height_ = kClipboardHeight;
    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;

    const float top = kShadowMargin;
    const float bottom = kShadowMargin + card_height_;
    const float left = kShadowMargin + kClipboardPadX;
    const float right = kShadowMargin + card_width_ - kClipboardPadX;

    // ---- Peek & Quick-Edit View Layout ----
    if (preview_open_) {
        HitBox back;
        back.kind = kHitPreviewBack;
        back.rect = D2D1::RectF(left, top + 6.0f, left + 56.0f, top + 28.0f);
        hits_.push_back(back);

        float rx = right;
        HitBox close;
        close.kind = kHitClose;
        close.rect = D2D1::RectF(rx - 24.0f, top + 5.0f, rx, top + 29.0f);
        hits_.push_back(close);
        rx -= 27.0f;

        HitBox pin_btn;
        pin_btn.kind = kHitPreviewPin;
        pin_btn.rect = D2D1::RectF(rx - 24.0f, top + 5.0f, rx, top + 29.0f);
        hits_.push_back(pin_btn);
        rx -= 27.0f;

        if (preview_meta_.kind != L"image") {
            HitBox edit_btn;
            edit_btn.kind = kHitPreviewEdit;
            edit_btn.rect =
                D2D1::RectF(rx - 40.0f, top + 6.0f, rx, top + 28.0f);
            hits_.push_back(edit_btn);
            rx -= 44.0f;
        }

        if (!raw_items_.empty() && preview_index_ >= 0 &&
            static_cast<size_t>(preview_index_) < raw_items_.size() &&
            raw_items_[preview_index_].comment == L"敏感") {
            HitBox rev_btn;
            rev_btn.kind = kHitPreviewRevealSecret;
            rev_btn.rect =
                D2D1::RectF(rx - 58.0f, top + 6.0f, rx, top + 28.0f);
            hits_.push_back(rev_btn);
        }

        // Clickable Note / Search Alias box (DeskBox TogglePeekFlyout style)
        float cur_y = top + 34.0f;
        HitBox note_box;
        note_box.kind = kHitPreviewNote;
        note_box.rect = D2D1::RectF(left, cur_y, right, cur_y + 26.0f);
        hits_.push_back(note_box);
        cur_y += 31.0f;

        if (preview_insight_.kind == ClipInsightKind::Color) {
            const float chip_top = cur_y + 26.0f;
            const float chip_gap = 5.0f;
            const float chip_w =
                ((right - left - 16.0f) - chip_gap * 2.0f) / 3.0f;
            const int cids[3] = {kHitColorChip0, kHitColorChip1,
                                 kHitColorChip2};
            for (int i = 0; i < 3; ++i) {
                if (preview_insight_.color_chips[i].empty()) continue;
                HitBox cb;
                cb.kind = cids[i];
                cb.rect = D2D1::RectF(
                    left + 8.0f + i * (chip_w + chip_gap), chip_top,
                    left + 8.0f + i * (chip_w + chip_gap) + chip_w,
                    chip_top + 22.0f);
                hits_.push_back(cb);
            }
            cur_y += 58.0f;
        } else if (preview_insight_.kind != ClipInsightKind::None &&
                   !preview_insight_.paste_value.empty()) {
            HitBox act;
            act.kind = kHitInsightPaste;
            act.rect =
                D2D1::RectF(right - 88.0f, cur_y + 5.0f, right - 6.0f,
                            cur_y + 27.0f);
            hits_.push_back(act);
            cur_y += 37.0f;
        }

        const float act_bottom = bottom - 10.0f;
        const float act_top = act_bottom - 28.0f;
        const float gap = 6.0f;
        const float btn_w = ((right - left) - gap * 3.0f) / 4.0f;
        const int act_ids[4] = {kHitPreviewAct0, kHitPreviewAct1,
                                kHitPreviewAct2, kHitPreviewAct3};
        for (int i = 0; i < 4; ++i) {
            HitBox btn;
            btn.kind = act_ids[i];
            btn.rect = D2D1::RectF(left + i * (btn_w + gap), act_top,
                                   left + i * (btn_w + gap) + btn_w, act_bottom);
            hits_.push_back(btn);
        }
        list_viewport_rect_ =
            D2D1::RectF(left, cur_y, right, act_top - 8.0f);
        return;
    }

    // ---- Top Popup Header (32 DIP) ----
    {
        const float btn_sz = 24.0f;
        const float btn_top = top + 5.0f;
        const float btn_bot = btn_top + btn_sz;
        float rx = right;

        HitBox close_btn;
        close_btn.kind = kHitClose;
        close_btn.rect = D2D1::RectF(rx - btn_sz, btn_top, rx, btn_bot);
        hits_.push_back(close_btn);
        rx -= (btn_sz + 2.0f);

        HitBox gear_btn;
        gear_btn.kind = kHitOpenSettings;
        gear_btn.rect = D2D1::RectF(rx - btn_sz, btn_top, rx, btn_bot);
        hits_.push_back(gear_btn);
        rx -= (btn_sz + 2.0f);

        HitBox pause_btn;
        pause_btn.kind = kHitTogglePause;
        pause_btn.rect = D2D1::RectF(rx - btn_sz, btn_top, rx, btn_bot);
        hits_.push_back(pause_btn);
        rx -= (btn_sz + 4.0f);

        if (undo_count_ > 0) {
            HitBox undo_btn;
            undo_btn.kind = kHitUndo;
            undo_btn.rect = D2D1::RectF(rx - 56.0f, btn_top + 1.0f, rx,
                                        btn_bot - 1.0f);
            hits_.push_back(undo_btn);
        }
    }

    // ---- Row 0: SelectorBar Filter Tabs + 3 Compact Icons, OR Search Bar ----
    float cur_y = top + kClipboardTopChrome;
    if (search_open_) {
        const float cancel_w = 44.0f;
        HitBox cancel_btn;
        cancel_btn.kind = kHitCloseSearch;
        cancel_btn.rect = D2D1::RectF(right - cancel_w, cur_y, right,
                                      cur_y + kClipboardBarHeight);
        hits_.push_back(cancel_btn);

        const float sb_right = right - cancel_w - 6.0f;
        if (!query_.empty()) {
            HitBox clr;
            clr.kind = kHitClearQuery;
            clr.rect = D2D1::RectF(sb_right - 24.0f, cur_y + 3.0f,
                                   sb_right - 2.0f,
                                   cur_y + kClipboardBarHeight - 3.0f);
            hits_.push_back(clr);
        }
        HitBox sb;
        sb.kind = kHitSearchBox;
        sb.rect = D2D1::RectF(left, cur_y,
                              sb_right - (query_.empty() ? 0.0f : 25.0f),
                              cur_y + kClipboardBarHeight);
        hits_.push_back(sb);
    } else {
        const float btn_sz = 26.0f;
        const float b_top = cur_y + 1.0f;
        const float b_bot = b_top + btn_sz;

        HitBox search_btn;
        search_btn.kind = kHitOpenSearch;
        search_btn.rect = D2D1::RectF(right - btn_sz, b_top, right, b_bot);
        hits_.push_back(search_btn);

        HitBox view_btn;
        view_btn.kind = kHitToggleLayout;
        view_btn.rect = D2D1::RectF(right - btn_sz * 2.0f - 2.0f, b_top,
                                    right - btn_sz - 2.0f, b_bot);
        hits_.push_back(view_btn);

        HitBox queue_btn;
        queue_btn.kind = kHitToggleQueue;
        queue_btn.rect = D2D1::RectF(right - btn_sz * 3.0f - 4.0f, b_top,
                                     right - btn_sz * 2.0f - 4.0f, b_bot);
        hits_.push_back(queue_btn);

        tab_strip_rect_ = D2D1::RectF(left, cur_y,
                                      right - btn_sz * 3.0f - 10.0f,
                                      cur_y + kClipboardBarHeight);

        int enabled = 0;
        for (int f = 0; f < kClipTabCount; ++f) {
            if (style_.tabs[f]) ++enabled;
        }
        if (enabled == 0) style_.tabs[0] = true;

        float tx = 0.0f;
        for (int f = 0; f < kClipTabCount; ++f) {
            if (!style_.tabs[f]) continue;
            float tw = 0.0f;
            CachedLayout(clip_tab_active_format_.Get(), kClipboardTabsText[f],
                         200.0f, 28.0f, &tw);
            const float btn_w =
                std::ceil(tw + (has_fluent_font_ ? 32.0f : 18.0f));
            tx += btn_w + 2.0f;
        }
        tab_max_scroll_x_ = std::max(
            0.0f, std::max(0.0f, tx - 2.0f) -
                      (tab_strip_rect_.right - tab_strip_rect_.left));
        tab_scroll_x_ = std::clamp(tab_scroll_x_, 0.0f, tab_max_scroll_x_);

        float draw_x = tab_strip_rect_.left - tab_scroll_x_;
        for (int f = 0; f < kClipTabCount; ++f) {
            if (!style_.tabs[f]) continue;
            float tw = 0.0f;
            CachedLayout(clip_tab_active_format_.Get(), kClipboardTabsText[f],
                         200.0f, 28.0f, &tw);
            const float btn_w =
                std::ceil(tw + (has_fluent_font_ ? 32.0f : 18.0f));
            const float cl = std::max(draw_x, tab_strip_rect_.left);
            const float cr = std::min(draw_x + btn_w, tab_strip_rect_.right);
            if (cr > cl + 4.0f) {
                HitBox tab;
                tab.kind = kHitTabBase + f;
                tab.rect = D2D1::RectF(cl, cur_y, cr,
                                       cur_y + kClipboardBarHeight);
                hits_.push_back(tab);
            }
            draw_x += btn_w + 2.0f;
        }
    }
    cur_y += kClipboardBarHeight;

    // ---- Optional Content Hub Sub-Category Bar ----
    if (filter_ == 7) {
        cur_y += 4.0f;
        HitBox new_btn;
        new_btn.kind = kHitCreateNew;
        new_btn.rect = D2D1::RectF(right - 50.0f, cur_y + 1.0f, right,
                                   cur_y + kClipboardHubBar - 1.0f);
        hits_.push_back(new_btn);

        float cx = left;
        for (int c = 0; c < kHubCatCount; ++c) {
            float tw = 0.0f;
            CachedLayout(meta_small_format_.Get(), kHubCatsText[c], 160.0f,
                         22.0f, &tw);
            const float cw = std::max(38.0f, std::ceil(tw + 14.0f));
            if (cx + cw > right - 54.0f) break;
            HitBox hb;
            hb.kind = kHitHubCatBase + c;
            hb.rect = D2D1::RectF(cx, cur_y + 1.0f, cx + cw,
                                  cur_y + kClipboardHubBar - 1.0f);
            hits_.push_back(hb);
            cx += cw + 5.0f;
        }
        cur_y += kClipboardHubBar;
    }

    // ---- Row 1: Subtle Interactive Status Banners ----
    if (style_.paused) {
        cur_y += 5.0f;
        HitBox res;
        res.kind = kHitResumeBanner;
        res.rect = D2D1::RectF(right - 46.0f, cur_y + 3.0f, right - 4.0f,
                               cur_y + kClipboardPauseBanner - 3.0f);
        hits_.push_back(res);
        cur_y += kClipboardPauseBanner;
    }
    if (queue_active_) {
        cur_y += 5.0f;
        const float mid_y = cur_y + kClipboardQueueBanner * 0.5f;
        HitBox q_stop;
        q_stop.kind = kHitQueueStop;
        q_stop.rect =
            D2D1::RectF(right - 26.0f, mid_y - 11.0f, right - 4.0f,
                        mid_y + 11.0f);
        hits_.push_back(q_stop);

        if (queue_count_ > 0) {
            HitBox q_skip;
            q_skip.kind = kHitQueueSkip;
            q_skip.rect = D2D1::RectF(right - 66.0f, mid_y - 11.0f,
                                      right - 28.0f, mid_y + 11.0f);
            hits_.push_back(q_skip);

            HitBox q_next;
            q_next.kind = kHitQueueNext;
            q_next.rect = D2D1::RectF(right - 138.0f, mid_y - 11.0f,
                                      right - 70.0f, mid_y + 11.0f);
            hits_.push_back(q_next);
        }
        cur_y += kClipboardQueueBanner;
    }

    // ---- Row 3: Multi-Select Bottom Action Bar (reserved from bottom) ----
    float list_bottom = bottom - 8.0f;
    if (multi_select_mode_) {
        const float mbar_bot = bottom - 8.0f;
        const float mbar_top = mbar_bot - kClipboardMultiBar;
        const float cy = (mbar_top + mbar_bot) * 0.5f;
        float rx = right - 6.0f;

        auto push_mbtn = [&](int kind, float w) {
            HitBox hb;
            hb.kind = kind;
            hb.rect = D2D1::RectF(rx - w, cy - 12.0f, rx, cy + 12.0f);
            hits_.push_back(hb);
            rx -= (w + 2.0f);
        };
        push_mbtn(kHitMultiExit, 24.0f);
        push_mbtn(kHitMultiDelete, 24.0f);
        push_mbtn(kHitMultiPin, 24.0f);
        push_mbtn(kHitMultiEnqueue, 24.0f);
        push_mbtn(kHitMultiMergeOpts, 20.0f);
        push_mbtn(kHitMultiMerge, 74.0f);

        list_bottom = mbar_top - 6.0f;
    }

    // ---- Row 2: Variable-Height Polymorphic Card Stream ----
    const float list_top = cur_y + 6.0f;
    list_viewport_rect_ = D2D1::RectF(left, list_top, right, list_bottom);
    const float avail_h = std::max(40.0f, list_bottom - list_top);

    // Filter real entries (skip synthetic placeholder rows when list is empty).
    int total = 0;
    for (const CandidateItem& it : raw_items_) {
        if (it.clip_entry) ++total;
    }
    if (total == 0) {
        rendered_first_.store(0, std::memory_order_relaxed);
        rendered_full_count_.store(1, std::memory_order_relaxed);
        return;
    }

    const int raw_total = static_cast<int>(raw_items_.size());
    selected_ = std::clamp(selected_, 0, raw_total - 1);
    clipboard_first_ = std::clamp(clipboard_first_, 0, raw_total - 1);

    const bool compact_view = !style_.split_layout;
    const float card_gap =
        compact_view ? kClipboardCompactGap : kClipboardCardGap;

    // Quick probe to see if total content overflows viewport (needs scrollbar).
    float probe_h = 0.0f;
    bool needs_scroll = (clipboard_first_ > 0);
    for (int idx = 0; !needs_scroll && idx < raw_total; ++idx) {
        if (!raw_items_[idx].clip_entry) continue;
        probe_h += MeasureClipboardCardHeight(raw_items_[idx], right - left,
                                              compact_view);
        if (idx > 0) probe_h += card_gap;
        if (probe_h > avail_h + 1.0f) needs_scroll = true;
    }

    const float card_right = needs_scroll ? (right - 7.5f) : right;
    const float card_w = card_right - left;

    int render_first = clipboard_first_;
    if (scroll_to_selected_) {
        if (selected_ < render_first) render_first = selected_;
        while (render_first < selected_) {
            float sum = 0.0f;
            for (int k = render_first; k <= selected_; ++k) {
                if (!raw_items_[k].clip_entry) continue;
                if (k > render_first) sum += card_gap;
                sum += MeasureClipboardCardHeight(raw_items_[k], card_w,
                                                  compact_view);
            }
            if (sum <= avail_h + 0.5f) break;
            ++render_first;
        }
    }
    // Pull render_first back near the bottom of the list so the last page is full.
    while (render_first > 0) {
        float tail_sum = 0.0f;
        for (int k = render_first - 1; k < raw_total; ++k) {
            if (!raw_items_[k].clip_entry) continue;
            if (k > render_first - 1) tail_sum += card_gap;
            tail_sum += MeasureClipboardCardHeight(raw_items_[k], card_w,
                                                   compact_view);
            if (tail_sum > avail_h + 0.5f) break;
        }
        if (tail_sum <= avail_h + 0.5f) {
            --render_first;
        } else {
            break;
        }
    }
    clipboard_first_ = render_first;

    float y = list_top;
    int full_count = 0;
    int slot_counter = 0;
    for (int index = render_first; index < raw_total && y < list_bottom - 2.0f;
         ++index) {
        if (!raw_items_[index].clip_entry) continue;
        std::wstring single_img;
        const float ch = MeasureClipboardCardHeight(
            raw_items_[index], card_w, compact_view, &single_img);
        ItemBox box;
        box.rect = D2D1::RectF(left, y, card_right, y + ch);
        box.item = raw_items_[index];
        box.index = index;
        box.single_image_path = std::move(single_img);
        ++slot_counter;
        box.quick_slot = (slot_counter <= 9) ? slot_counter : 0;

        if (y + ch <= list_bottom + 1.5f) {
            ++full_count;
        }

        // Top-right (Standard View) or Center-right (Compact View) hover
        // Quick-Action Strip buttons: [QuickAction][Peek/Edit][Copy][Pin][Delete]
        const bool is_hub = (box.item.clip.kind == L"hub");
        const bool is_img =
            (box.item.clip.kind == L"image") || !box.single_image_path.empty();
        const std::wstring qa_glyph = QuickActionGlyphFor(box.item, is_img);

        const float strip_top =
            compact_view ? ((box.rect.top + box.rect.bottom) * 0.5f - 11.0f)
                         : (box.rect.top + 4.0f);
        const float strip_bot = strip_top + 22.0f;
        if (strip_top >= list_top - 1.0f && strip_bot <= list_bottom + 2.0f) {
            float arx = box.rect.right - (compact_view ? 5.0f : 6.0f) - 1.0f;
            auto add_act = [&](int kind) {
                HitBox hb;
                hb.kind = kind;
                hb.rect = D2D1::RectF(arx - 22.0f, strip_top, arx, strip_bot);
                hits_.push_back(hb);
                arx -= 23.0f;
            };
            if (!is_hub) add_act(kHitDeleteBase + index);
            add_act(kHitPinBase + index);
            add_act(kHitCopyBase + index);
            add_act(kHitPreviewBase + index);
            if (!qa_glyph.empty()) add_act(kHitQuickActBase + index);
        }

        items_.push_back(std::move(box));
        y += ch + card_gap;
    }

    full_count = std::max(1, full_count);
    rendered_first_.store(render_first, std::memory_order_relaxed);
    rendered_full_count_.store(full_count, std::memory_order_relaxed);

    if (needs_scroll && !items_.empty()) {
        const float track_top = list_top + 2.0f;
        const float track_bottom = list_bottom - 2.0f;
        const float track_h = std::max(24.0f, track_bottom - track_top);
        const float total_f = static_cast<float>(std::max(1, raw_total));
        const float vis_f = static_cast<float>(full_count);
        const float thumb_h =
            std::clamp(track_h * (vis_f / total_f), 22.0f, track_h);
        const int max_first = std::max(1, raw_total - full_count);
        const float ratio = std::clamp(
            static_cast<float>(render_first) / static_cast<float>(max_first),
            0.0f, 1.0f);
        const float thumb_top = track_top + (track_h - thumb_h) * ratio;
        const float bar_x = right - 3.5f;
        scrollbar_track_ =
            D2D1::RectF(bar_x - 4.0f, track_top, right + 2.0f, track_bottom);
        scrollbar_thumb_ =
            D2D1::RectF(bar_x, thumb_top, bar_x + 3.0f, thumb_top + thumb_h);
        HitBox sb;
        sb.kind = kHitScrollbar;
        sb.rect = scrollbar_track_;
        hits_.push_back(sb);
    }
}

void CandidateWindow::CopyVisualGrid(std::vector<VisualSlot>* out_slots,
                                     int* out_rows,
                                     std::wstring* out_first_text) const {
    std::lock_guard<std::mutex> lock(grid_mutex_);
    if (out_slots) *out_slots = visual_grid_;
    if (out_rows) *out_rows = visual_row_count_;
    if (out_first_text) *out_first_text = visual_first_text_;
}

void CandidateWindow::LayoutCandidates() {
    items_.clear();
    hits_.clear();
    items_.reserve(raw_items_.size());
    preedit_layout_.Reset();
    preedit_wrapped_ = false;
    preedit_height_ = 0.0f;
    preedit_caret_x_ = -1.0f;
    preedit_caret_y_ = 0.0f;
    preedit_caret_h_ = 0.0f;
    preedit_scroll_x_ = 0.0f;
    preedit_scroll_y_ = 0.0f;
    arrows_in_footer_ = false;
    const float top = kShadowMargin;
    const float row = row_height_;
    const float box_h = vertical_ && !url_ ? (row - 2.0f) : (row - 4.0f);
    const float font_scale = static_cast<float>(font_dip_) / 15.0f;

    float work_w_dip = 1080.0f;
    {
        RECT wa = last_work_area_;
        if (!caret_cache_valid_ || wa.right <= wa.left) {
            const HMONITOR mon =
                MonitorFromRect(&caret_, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
        }
        if (wa.right > wa.left) {
            work_w_dip =
                static_cast<float>(wa.right - wa.left) / std::max(1.0f, Scale());
        }
    }
    const float max_card_w = std::clamp(work_w_dip - 36.0f, 440.0f, 1080.0f);
    const float max_item_text_w = std::max(220.0f, max_card_w - 88.0f);

    auto make_box = [&](const CandidateItem& item,
                        int idx) -> std::pair<ItemBox, float> {
        ItemBox box;
        box.item = item;
        box.box_height = box_h;
        if (!item.label.empty() && label_format_) {
            if (!url_ && item.label.size() == 1 && item.label[0] >= L'1' &&
                item.label[0] <= L'9') {
                const int d = item.label[0] - L'1';
                box.label_layout = (vertical_ && !url_)
                                       ? digit_label_layouts_v_[d]
                                       : digit_label_layouts_h_[d];
                box.label_width = digit_label_widths_[d];
            } else if (SUCCEEDED(dwrite_->CreateTextLayout(
                           item.label.c_str(),
                           static_cast<UINT32>(item.label.size()),
                           label_format_.Get(), 512.0f, box_h,
                           &box.label_layout))) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(box.label_layout->GetMetrics(&m))) {
                    box.label_width =
                        url_ ? m.widthIncludingTrailingWhitespace
                             : std::max(10.0f,
                                        m.widthIncludingTrailingWhitespace);
                    box.label_layout->SetMaxWidth(box.label_width);
                }
            }
        }
        if (!item.text.empty() && text_format_) {
            IDWriteTextFormat* tf =
                (idx == selected_ && text_bold_format_)
                    ? text_bold_format_.Get()
                    : text_format_.Get();
            box.text_layout = CachedLayout(tf, item.text, max_item_text_w, box_h,
                                           &box.text_width);
            if (!url_ && !vertical_ &&
                box.text_width >= max_item_text_w - 1.0f &&
                item.text.size() > 16) {
                IDWriteTextFormat* wtf =
                    (idx == selected_ && text_bold_wrap_format_)
                        ? text_bold_wrap_format_.Get()
                        : text_wrap_format_.Get();
                if (wtf) {
                    const float two_line_h = std::ceil(
                        box_h + static_cast<float>(font_dip_) * 1.48f);
                    float ww = 0.0f;
                    float wh = 0.0f;
                    ComPtr<IDWriteTextLayout> wlayout = CachedLayout(
                        wtf, item.text, max_item_text_w, two_line_h, &ww, &wh);
                    if (wlayout) {
                        box.text_layout = wlayout;
                        box.text_width = std::min(max_item_text_w, ww);
                        if (wh > static_cast<float>(font_dip_) * 1.62f) {
                            box.box_height =
                                std::max(box_h, std::ceil(wh + 6.0f));
                            box.wrapped_text = true;
                        }
                    }
                }
            }
            if (box.text_width > max_item_text_w) {
                box.text_width = max_item_text_w;
            }
        }
        if (!item.comment.empty() && comment_format_) {
            box.comment_layout =
                CachedLayout(comment_format_.Get(), item.comment, 320.0f, box_h,
                             &box.comment_width);
            if (box.comment_width > 320.0f) box.comment_width = 320.0f;
        }
        const float lw =
            item.label.empty()
                ? 0.0f
                : (url_ ? (box.label_width + 14.0f) : box.label_width);
        float width = 8.0f + lw +
                      (item.label.empty() ? 0.0f : (url_ ? 8.0f : 5.0f)) +
                      box.text_width + 8.0f;
        if (!item.comment.empty()) width += 6.0f + box.comment_width;
        return {std::move(box), width};
    };

    float preedit_offset = 0.0f;
    auto finalize_preedit_and_width = [&](float cands_raw_w, bool quantize_16) {
        if (url_ || preedit_.empty() || !preedit_format_) {
            const float quant_w =
                quantize_16 ? (std::ceil(cands_raw_w / 16.0f) * 16.0f)
                            : cands_raw_w;
            card_width_ = std::min(max_card_w, quant_w);
            return;
        }
        const float line_h =
            std::max(22.0f, std::ceil(static_cast<float>(font_dip_) * 1.42f));
        float single_pre_w = 0.0f;
        ComPtr<IDWriteTextLayout> single_layout = CachedLayout(
            preedit_format_.Get(), preedit_, 4096.0f, line_h, &single_pre_w);
        const float wrap_cap_w = std::min(
            max_card_w,
            std::max(cands_raw_w, std::round(580.0f * font_scale)));

        if (!preedit_wrap_format_ || single_pre_w + 22.0f <= wrap_cap_w) {
            const float raw_w =
                std::max(cands_raw_w, std::min(single_pre_w + 22.0f, max_card_w));
            card_width_ =
                std::min(max_card_w, std::ceil(raw_w / 16.0f) * 16.0f);
            preedit_layout_ = single_layout;
            preedit_height_ = preedit_layout_ ? line_h : 0.0f;
            preedit_wrapped_ = false;
        } else {
            card_width_ =
                std::min(max_card_w, std::ceil(wrap_cap_w / 16.0f) * 16.0f);
            const float avail_pre = std::max(120.0f, card_width_ - 20.0f);
            float wrapped_w = 0.0f;
            float wrapped_h = 0.0f;
            preedit_layout_ = CachedLayout(preedit_wrap_format_.Get(), preedit_,
                                           avail_pre, 4096.0f, &wrapped_w,
                                           &wrapped_h);
            if (preedit_layout_) {
                const float max_vis_h = std::ceil(line_h * 2.95f);
                preedit_height_ = std::clamp(std::ceil(wrapped_h + 5.0f),
                                             line_h, max_vis_h);
                preedit_wrapped_ = true;
            }
        }

        if (preedit_layout_ && preedit_height_ > 0.0f) {
            const UINT32 cur = std::min<UINT32>(
                preedit_cursor_, static_cast<UINT32>(preedit_.size()));
            FLOAT px = 0.0f, py = 0.0f;
            DWRITE_HIT_TEST_METRICS htm{};
            if (SUCCEEDED(preedit_layout_->HitTestTextPosition(
                    cur, FALSE, &px, &py, &htm))) {
                preedit_caret_x_ = px;
                preedit_caret_y_ = py;
                preedit_caret_h_ =
                    htm.height > 1.0f ? htm.height : (line_h - 6.0f);
            } else {
                preedit_caret_x_ = single_pre_w;
                preedit_caret_y_ = 0.0f;
                preedit_caret_h_ = line_h - 6.0f;
            }
            if (preedit_wrapped_) {
                const float vis_body_h =
                    std::max(line_h - 2.0f, preedit_height_ - 4.0f);
                if (preedit_caret_y_ + preedit_caret_h_ > vis_body_h) {
                    preedit_scroll_y_ =
                        (preedit_caret_y_ + preedit_caret_h_) - vis_body_h +
                        2.0f;
                }
            } else {
                const float avail_pre = std::max(80.0f, card_width_ - 20.0f);
                if (single_pre_w > avail_pre) {
                    const float margin = std::min(36.0f, avail_pre * 0.25f);
                    if (preedit_caret_x_ > avail_pre - margin) {
                        preedit_scroll_x_ = std::min(
                            single_pre_w - avail_pre + 6.0f,
                            preedit_caret_x_ - (avail_pre - margin));
                    }
                    if (preedit_scroll_x_ < 0.0f) preedit_scroll_x_ = 0.0f;
                }
            }
            preedit_offset = preedit_height_ + 3.0f;
        }
    };

    int total_visual_rows = 1;
    if (vertical_ && !url_) {
        float widest = kMinVerticalWidth;
        for (const auto& item : raw_items_) {
            const int idx = static_cast<int>(items_.size());
            auto [box, w] = make_box(item, idx);
            widest = std::max(widest, std::min(w, max_card_w - 12.0f));
            box.index = idx;
            box.row = idx;
            items_.push_back(std::move(box));
        }
        total_visual_rows = std::max(1, static_cast<int>(items_.size()));
        finalize_preedit_and_width(widest + 12.0f, true);
        widest = std::max(widest, card_width_ - 12.0f);

        const bool footer = has_prev_ || has_next_;
        const float footer_height = footer ? std::max(26.0f, row * 0.72f) : 0.0f;
        float y = top + preedit_offset + (preedit_offset > 0.0f ? 3.0f : 6.0f);
        for (auto& box : items_) {
            box.rect = D2D1::RectF(kShadowMargin + 6.0f, y + 1.0f,
                                   kShadowMargin + 6.0f + widest, y + row - 1.0f);
            y += row;
        }
        card_height_ = (y - top) + footer_height + 6.0f;
        if (footer) {
            arrows_in_footer_ = true;
            const float hit_top = y + 3.0f;
            const float hit_bottom = y + footer_height - 1.0f;
            float right = kShadowMargin + card_width_ - 6.0f;
            if (has_next_) {
                HitBox hit;
                hit.rect =
                    D2D1::RectF(right - kArrowWidth, hit_top, right, hit_bottom);
                hit.kind = -1;
                hits_.push_back(hit);
                right -= kArrowWidth + 2.0f;
            }
            if (has_prev_) {
                HitBox hit;
                hit.rect =
                    D2D1::RectF(right - kArrowWidth, hit_top, right, hit_bottom);
                hit.kind = -2;
                hits_.push_back(hit);
            }
        }
    } else {
        std::vector<std::pair<ItemBox, float>> measured;
        measured.reserve(raw_items_.size());
        float sum_w = 0.0f;
        float widest_item_w = 0.0f;
        for (size_t i = 0; i < raw_items_.size(); ++i) {
            auto pair = make_box(raw_items_[i], static_cast<int>(i));
            pair.second = std::min(pair.second, max_card_w - 16.0f);
            sum_w += pair.second;
            widest_item_w = std::max(widest_item_w, pair.second);
            measured.push_back(std::move(pair));
        }

        const bool has_arrows = !measured.empty() && (has_prev_ || has_next_);
        const float arrows_w =
            (has_prev_ ? kArrowWidth : 0.0f) +
            ((has_prev_ && has_next_) ? 1.0f : 0.0f) +
            (has_next_ ? kArrowWidth : 0.0f);
        const float arrows_reserve = has_arrows ? (9.0f + arrows_w) : 0.0f;
        const float gaps_w =
            measured.size() > 1
                ? static_cast<float>(measured.size() - 1) * kItemGap
                : 0.0f;
        const float single_row_need = 16.0f + sum_w + gaps_w + arrows_reserve;
        const float single_row_cap =
            std::min(max_card_w, std::round(660.0f * font_scale));

        float cands_raw_w = 0.0f;
        float cands_h = row + 4.0f;
        float arrow_rel_top = 4.0f;
        float arrow_rel_bottom = row;
        float inline_arrow_min_x = kShadowMargin + 8.0f;

        if (url_ || measured.size() <= 1 || single_row_need <= single_row_cap) {
            // Single-row compact horizontal strip.
            const float max_items_right =
                kShadowMargin + max_card_w - 8.0f - arrows_reserve;
            float x = kShadowMargin + 8.0f;
            float max_bh = row - 4.0f;
            for (size_t idx = 0; idx < measured.size(); ++idx) {
                ItemBox& box = measured[idx].first;
                float width = measured[idx].second;
                if (idx > 0 && x + 48.0f > max_items_right) break;
                if (x + width > max_items_right) {
                    width = std::max(48.0f, max_items_right - x);
                }
                const float bh = std::max(row - 4.0f, box.box_height);
                max_bh = std::max(max_bh, bh);
                box.rect = D2D1::RectF(x, 4.0f, x + width, 4.0f + bh);
                box.index = static_cast<int>(idx);
                box.row = 0;
                items_.push_back(std::move(box));
                x += width + kItemGap;
            }
            for (auto& b : items_) {
                const float bh = b.rect.bottom - b.rect.top;
                const float dy = (max_bh - bh) * 0.5f;
                b.rect.top = 4.0f + dy;
                b.rect.bottom = 4.0f + dy + bh;
            }
            const float items_end_x = items_.empty() ? x : (x - kItemGap);
            inline_arrow_min_x = items_end_x + 9.0f;
            arrow_rel_top = 4.0f;
            arrow_rel_bottom = 4.0f + max_bh;
            cands_raw_w =
                (has_arrows ? (inline_arrow_min_x + arrows_w) : items_end_x) +
                8.0f - kShadowMargin;
            cands_h = max_bh + 8.0f;
            total_visual_rows = 1;
        } else {
            // Multi-row flex-wrap layout (up to 3-4 rows on long sentences).
            const float wrap_target_w = std::min(
                max_card_w,
                std::max(std::round(580.0f * font_scale),
                         std::min(widest_item_w + 16.0f, max_card_w)));
            const float row_limit_x = kShadowMargin + wrap_target_w - 8.0f;
            struct RowSpan {
                size_t first = 0;
                size_t last = 0;
                float top_y = 0.0f;
                float height = 0.0f;
                float end_x = 0.0f;
            };
            std::vector<RowSpan> row_spans;
            float x = kShadowMargin + 8.0f;
            float rel_y = 4.0f;
            int cur_row = 0;
            float max_right = x;

            for (size_t idx = 0; idx < measured.size(); ++idx) {
                ItemBox& box = measured[idx].first;
                const float w = measured[idx].second;
                const float bh = std::max(row - 4.0f, box.box_height);
                if (idx > 0 && x + w > row_limit_x) {
                    rel_y += row_spans.back().height + 3.0f;
                    ++cur_row;
                    x = kShadowMargin + 8.0f;
                }
                if (row_spans.size() <= static_cast<size_t>(cur_row)) {
                    row_spans.push_back(RowSpan{idx, idx, rel_y, bh, x + w});
                } else {
                    RowSpan& rs = row_spans.back();
                    rs.last = idx;
                    rs.height = std::max(rs.height, bh);
                    rs.end_x = x + w;
                }
                box.index = static_cast<int>(idx);
                box.row = cur_row;
                box.rect = D2D1::RectF(x, rel_y, x + w, rel_y + bh);
                items_.push_back(std::move(box));
                max_right = std::max(max_right, x + w);
                x += w + kItemGap;
            }
            for (const RowSpan& rs : row_spans) {
                for (size_t k = rs.first; k <= rs.last; ++k) {
                    const float bh = items_[k].rect.bottom - items_[k].rect.top;
                    const float dy = (rs.height - bh) * 0.5f;
                    items_[k].rect.top = rs.top_y + dy;
                    items_[k].rect.bottom = rs.top_y + dy + bh;
                }
            }

            total_visual_rows = std::max(1, static_cast<int>(row_spans.size()));
            const RowSpan& last_rs = row_spans.back();
            if (has_arrows) {
                if (last_rs.end_x + arrows_reserve + 8.0f - kShadowMargin <=
                    max_card_w) {
                    inline_arrow_min_x = last_rs.end_x + 9.0f;
                    max_right =
                        std::max(max_right, inline_arrow_min_x + arrows_w);
                    arrow_rel_top = last_rs.top_y;
                    arrow_rel_bottom = last_rs.top_y + last_rs.height;
                    cands_h = last_rs.top_y + last_rs.height + 4.0f;
                } else {
                    arrows_in_footer_ = true;
                    const float footer_h = std::max(26.0f, row * 0.72f);
                    const float footer_y =
                        last_rs.top_y + last_rs.height + 4.0f;
                    arrow_rel_top = footer_y + 3.0f;
                    arrow_rel_bottom = footer_y + footer_h - 1.0f;
                    cands_h = footer_y + footer_h + 4.0f;
                }
            } else {
                cands_h = last_rs.top_y + last_rs.height + 4.0f;
            }
            cands_raw_w = max_right + 8.0f - kShadowMargin;
        }

        finalize_preedit_and_width(cands_raw_w, !url_);

        const float y_shift = top + preedit_offset;
        for (auto& box : items_) {
            box.rect.top += y_shift;
            box.rect.bottom += y_shift;
        }
        if (has_arrows) {
            const float right_anchor =
                kShadowMargin + card_width_ - 8.0f - arrows_w;
            float ax = arrows_in_footer_
                           ? right_anchor
                           : std::max(inline_arrow_min_x, right_anchor);
            if (has_prev_) {
                HitBox hit;
                hit.rect = D2D1::RectF(ax, y_shift + arrow_rel_top,
                                       ax + kArrowWidth,
                                       y_shift + arrow_rel_bottom);
                hit.kind = -2;
                hits_.push_back(hit);
                ax += kArrowWidth + 1.0f;
            }
            if (has_next_) {
                HitBox hit;
                hit.rect = D2D1::RectF(ax, y_shift + arrow_rel_top,
                                       ax + kArrowWidth,
                                       y_shift + arrow_rel_bottom);
                hit.kind = -1;
                hits_.push_back(hit);
            }
        }
        card_height_ = preedit_offset + cands_h;
    }

    {
        std::lock_guard<std::mutex> lock(grid_mutex_);
        visual_grid_.clear();
        visual_grid_.reserve(items_.size());
        for (const auto& box : items_) {
            visual_grid_.push_back(VisualSlot{
                box.row, (box.rect.left + box.rect.right) * 0.5f});
        }
        visual_first_text_ =
            items_.empty() ? std::wstring() : items_.front().item.text;
        visual_row_count_ = total_visual_rows;
    }

    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;
}

void CandidateWindow::ShowModeBadge(bool chinese, const RECT& caret) {
    if (!hwnd_) return;
    SetFocusableMode(false);
    badge_ = true;
    url_ = false;
    clipboard_ = false;
    standalone_focus_ = false;
    preview_open_ = false;
    preedit_.clear();
    preedit_cursor_ = 0;
    editing_preedit_ = false;
    chinese_ = chinese;
    items_.clear();
    hits_.clear();
    caret_ = caret;

    const float pad = 5.0f;
    const float top = kShadowMargin;
    chip_rect_ = D2D1::RectF(kShadowMargin + pad, top + pad,
                             kShadowMargin + pad + kChipWidth,
                             top + pad + kChipHeight);
    card_width_ = kChipWidth + pad * 2.0f;
    card_height_ = kChipHeight + pad * 2.0f;
    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;
    ShowAt(caret);
    badge_timer_ = SetTimer(hwnd_, kBadgeTimer, 900, nullptr);
}

void CandidateWindow::ShowAt(const RECT& caret) {
    const bool has_real_caret =
        (caret.left != 0 || caret.top != 0 || caret.right != 0 ||
         caret.bottom != 0);
    RECT work_area{};
    if (has_real_caret && caret_cache_valid_ &&
        caret.left == last_caret_.left &&
        caret.top == last_caret_.top && caret.right == last_caret_.right &&
        caret.bottom == last_caret_.bottom) {
        work_area = last_work_area_;
    } else {
        HMONITOR mon = nullptr;
        if (has_real_caret) {
            mon = MonitorFromRect(&caret, MONITOR_DEFAULTTONEAREST);
        } else {
            const HWND fg = GetForegroundWindow();
            if (fg && fg != hwnd_ && IsWindow(fg)) {
                mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
            }
            if (!mon) {
                POINT pt{};
                GetCursorPos(&pt);
                mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            }
        }
        UINT x_dpi = 96, y_dpi = 96;
        const UINT new_dpi =
            (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &x_dpi,
                                               &y_dpi)))
                ? x_dpi
                : 96;
        if (new_dpi != dpi_) {
            dpi_ = new_dpi;
            thumbnails_.clear();
            app_icons_.clear();
            if (clipboard_) LayoutClipboard();
        }
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        GetMonitorInfoW(mon, &monitor);
        work_area = monitor.rcWork;
        if (has_real_caret) {
            last_caret_ = caret;
            last_work_area_ = work_area;
            caret_cache_valid_ = true;
        }
    }
    const float scale = Scale();
    const UINT width = static_cast<UINT>(std::ceil(window_width_ * scale));
    const UINT height = static_cast<UINT>(std::ceil(window_height_ * scale));

    float x = 0.0f;
    float y = 0.0f;
    if (clipboard_ && !has_real_caret) {
        const float work_w =
            static_cast<float>(work_area.right - work_area.left);
        const float work_h =
            static_cast<float>(work_area.bottom - work_area.top);
        x = static_cast<float>(work_area.left) +
            (work_w - static_cast<float>(width)) * 0.5f;
        y = static_cast<float>(work_area.top) +
            (work_h - static_cast<float>(height)) * 0.38f;
    } else {
        const float gap = 6.0f * scale;
        x = static_cast<float>(caret.left);
        y = static_cast<float>(caret.bottom) + gap;
        if (y + height > work_area.bottom) {
            y = static_cast<float>(caret.top) - static_cast<float>(height) -
                gap;
        }
    }
    if (x + width > work_area.right) {
        x = static_cast<float>(work_area.right - width);
    }
    if (x < work_area.left) x = static_cast<float>(work_area.left);
    if (y < work_area.top) y = static_cast<float>(work_area.top);

    origin_x_ = static_cast<int>(std::lround(x));
    origin_y_ = static_cast<int>(std::lround(y));
    Paint();
    const UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE |
                           (standalone_focus_ ? 0u : SWP_NOACTIVATE) |
                           (!visible_ || standalone_focus_ ? SWP_SHOWWINDOW : 0u);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, swp_flags);
    if (const HWND prev = GetWindow(hwnd_, GW_HWNDPREV);
        prev && (GetWindowLongPtrW(prev, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    visible_ = true;
}

void CandidateWindow::ClampOriginToMonitor() {
    const float scale = Scale();
    const int width = static_cast<int>(std::ceil(window_width_ * scale));
    const int height = static_cast<int>(std::ceil(window_height_ * scale));
    POINT anchor{origin_x_ + width / 2, origin_y_ + height / 2};
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST),
                         &monitor)) {
        return;
    }
    if (origin_x_ + width > monitor.rcWork.right) {
        origin_x_ = monitor.rcWork.right - width;
    }
    if (origin_y_ + height > monitor.rcWork.bottom) {
        origin_y_ = monitor.rcWork.bottom - height;
    }
    if (origin_x_ < monitor.rcWork.left) origin_x_ = monitor.rcWork.left;
    if (origin_y_ < monitor.rcWork.top) origin_y_ = monitor.rcWork.top;
}

bool CandidateWindow::EnsureTargets(float width_dip, float height_dip) {
    const float scale = Scale();
    const UINT req_w =
        static_cast<UINT>(std::max(1.0f, std::ceil(width_dip * scale)));
    const UINT req_h =
        static_cast<UINT>(std::max(1.0f, std::ceil(height_dip * scale)));
    active_width_ = req_w;
    active_height_ = req_h;

    if (!target_) {
        D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_PREMULTIPLIED),
            static_cast<float>(dpi_), static_cast<float>(dpi_),
            D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
        if (FAILED(d2d_->CreateDCRenderTarget(&properties,
                                              target_.GetAddressOf()))) {
            return false;
        }
        target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        brush_.Reset();
        hi_brush_.Reset();
        ResetSyntaxBrushes();
        clip_hl_cache_.clear();
        cand_diff_cache_.clear();
        thumbnails_.clear();
        app_icons_.clear();
        for (auto& b : backdrops_) {
            b.w = b.h = b.dpi = 0;
            b.bitmap.Reset();
        }
        bound_dc_ = nullptr;
        bound_w_ = bound_h_ = 0;
        bound_dpi_ = dpi_;
    } else if (bound_dpi_ != dpi_) {
        target_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        bound_dpi_ = dpi_;
        bound_dc_ = nullptr;
    }

    if (!memory_dc_ || !dib_ || req_w > cap_width_ || req_h > cap_height_) {
        const UINT alloc_w = std::max(cap_width_, (req_w + 63u) & ~63u);
        const UINT alloc_h = std::max(cap_height_, (req_h + 63u) & ~63u);
        if (memory_dc_) {
            if (old_bitmap_) SelectObject(memory_dc_, old_bitmap_);
            old_bitmap_ = nullptr;
        } else {
            HDC screen = GetDC(nullptr);
            memory_dc_ = CreateCompatibleDC(screen);
            ReleaseDC(nullptr, screen);
            if (!memory_dc_) return false;
        }
        if (dib_) {
            DeleteObject(dib_);
            dib_ = nullptr;
        }
        dib_bits_ = nullptr;
        cap_width_ = cap_height_ = 0;
        bound_dc_ = nullptr;

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = static_cast<LONG>(alloc_w);
        info.bmiHeader.biHeight = -static_cast<LONG>(alloc_h);  // top-down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        dib_ = CreateDIBSection(memory_dc_, &info, DIB_RGB_COLORS, &dib_bits_,
                                nullptr, 0);
        if (!dib_ || !dib_bits_) return false;
        old_bitmap_ = SelectObject(memory_dc_, dib_);
        cap_width_ = alloc_w;
        cap_height_ = alloc_h;
    }

    if (bound_dc_ != memory_dc_ || bound_w_ != cap_width_ ||
        bound_h_ != cap_height_) {
        RECT full_rect{0, 0, static_cast<LONG>(cap_width_),
                       static_cast<LONG>(cap_height_)};
        if (FAILED(target_->BindDC(memory_dc_, &full_rect))) {
            bound_dc_ = nullptr;
            return false;
        }
        bound_dc_ = memory_dc_;
        bound_w_ = cap_width_;
        bound_h_ = cap_height_;
    }
    return true;
}

ID2D1Bitmap* CandidateWindow::Thumbnail(const std::wstring& path_or_rel,
                                        uint32_t max_edge) {
    if (path_or_rel.empty() || !wic_ || !target_) return nullptr;
    const std::wstring cache_key =
        std::to_wstring(max_edge) + L":" + path_or_rel;
    const auto d2d_it = thumbnails_.find(cache_key);
    if (d2d_it != thumbnails_.end()) return d2d_it->second.Get();

    ComPtr<IWICBitmap> wic_bmp;
    const auto wic_it = wic_cache_.find(cache_key);
    if (wic_it != wic_cache_.end()) {
        wic_bmp = wic_it->second;
    } else {
        const std::wstring path = IsAbsoluteDiskPath(path_or_rel)
                                      ? path_or_rel
                                      : ClipboardAssetPath(path_or_rel);
        if (!FileExists(path)) return nullptr;
        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(wic_->CreateDecoderFromFilename(
                path.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnLoad, &decoder))) {
            return nullptr;
        }
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;
        UINT w = 0, h = 0;
        if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return nullptr;
        ComPtr<IWICBitmapSource> src = frame;
        if (w > max_edge || h > max_edge) {
            const double scale =
                std::min(static_cast<double>(max_edge) / w,
                         static_cast<double>(max_edge) / h);
            const UINT sw = std::max(1u, static_cast<UINT>(w * scale));
            const UINT sh = std::max(1u, static_cast<UINT>(h * scale));
            ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(wic_->CreateBitmapScaler(&scaler)) &&
                SUCCEEDED(scaler->Initialize(
                    src.Get(), sw, sh, WICBitmapInterpolationModeFant))) {
                src = scaler;
            }
        }
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic_->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(
                src.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0,
                WICBitmapPaletteTypeCustom))) {
            return nullptr;
        }
        if (FAILED(wic_->CreateBitmapFromSource(
                converter.Get(), WICBitmapCacheOnLoad, &wic_bmp))) {
            return nullptr;
        }
        while (wic_lru_.size() >= kMaxCachedThumbnails) {
            const std::wstring evict = wic_lru_.front();
            wic_lru_.pop_front();
            wic_cache_.erase(evict);
            thumbnails_.erase(evict);
        }
        wic_cache_[cache_key] = wic_bmp;
        wic_lru_.push_back(cache_key);
    }

    ComPtr<ID2D1Bitmap> d2d_bmp;
    if (FAILED(target_->CreateBitmapFromWicBitmap(wic_bmp.Get(), nullptr,
                                                  &d2d_bmp))) {
        return nullptr;
    }
    thumbnails_[cache_key] = d2d_bmp;
    return d2d_bmp.Get();
}

ID2D1Bitmap* CandidateWindow::AppIcon(const std::wstring& app_path) {
    if (app_path.empty() || !wic_ || !target_) return nullptr;
    std::wstring key = app_path;
    for (wchar_t& c : key) c = static_cast<wchar_t>(towlower(c));

    const auto d2d_it = app_icons_.find(key);
    if (d2d_it != app_icons_.end()) return d2d_it->second.Get();
    if (app_icon_failed_.find(key) != app_icon_failed_.end()) return nullptr;

    ComPtr<IWICBitmap> wic_bmp;
    const auto wic_it = app_wic_cache_.find(key);
    if (wic_it != app_wic_cache_.end()) {
        wic_bmp = wic_it->second;
    } else {
        if (!FileExists(app_path)) {
            app_icon_failed_.insert(key);
            return nullptr;
        }
        SHFILEINFOW sfi{};
        if (!SHGetFileInfoW(app_path.c_str(), 0, &sfi, sizeof(sfi),
                            SHGFI_ICON | SHGFI_SMALLICON) ||
            !sfi.hIcon) {
            app_icon_failed_.insert(key);
            return nullptr;
        }
        ComPtr<IWICBitmap> raw_icon;
        const HRESULT hr_ico =
            wic_->CreateBitmapFromHICON(sfi.hIcon, &raw_icon);
        DestroyIcon(sfi.hIcon);
        if (FAILED(hr_ico) || !raw_icon) {
            app_icon_failed_.insert(key);
            return nullptr;
        }
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic_->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(
                raw_icon.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0,
                WICBitmapPaletteTypeCustom)) ||
            FAILED(wic_->CreateBitmapFromSource(
                converter.Get(), WICBitmapCacheOnLoad, &wic_bmp))) {
            app_icon_failed_.insert(key);
            return nullptr;
        }
        if (app_wic_cache_.size() >= kMaxCachedAppIcons) {
            app_wic_cache_.clear();
            app_icons_.clear();
        }
        app_wic_cache_[key] = wic_bmp;
    }

    ComPtr<ID2D1Bitmap> d2d_bmp;
    if (FAILED(target_->CreateBitmapFromWicBitmap(wic_bmp.Get(), nullptr,
                                                  &d2d_bmp))) {
        return nullptr;
    }
    app_icons_[key] = d2d_bmp;
    return d2d_bmp.Get();
}

void CandidateWindow::PaintClipboardPreview(ID2D1SolidColorBrush* brush) {
    const Palette palette = PaletteFor(dark_);
    EnsureSyntaxBrushes();
    if (!round_stroke_) round_stroke_ = MakeRoundStroke(d2d_.Get());
    EnsureIconGeometries();

    const float top = kShadowMargin;
    const float left = kShadowMargin + kClipboardPadX;
    const float right = kShadowMargin + card_width_ - kClipboardPadX;

    auto draw = [&](const std::wstring& text, IDWriteTextFormat* format,
                    D2D1_RECT_F box, const D2D1_COLOR_F& color) {
        if (text.empty() || !format || box.right <= box.left ||
            box.bottom <= box.top) {
            return;
        }
        ComPtr<IDWriteTextLayout> layout =
            CachedLayout(format, text, box.right - box.left,
                         box.bottom - box.top);
        if (!layout) return;
        brush->SetColor(color);
        target_->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(),
                                brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    // 1. Top Header: [← 返回] + AppIcon + Meta + [显示明文] + [编辑] + [Pin] + [✕]
    const D2D1_RECT_F back_r = D2D1::RectF(left, top + 6.0f, left + 56.0f,
                                           top + 28.0f);
    const bool back_hot = (hot_ == kHitPreviewBack);
    brush->SetColor(back_hot ? palette.hover : palette.card);
    target_->FillRoundedRectangle(D2D1::RoundedRect(back_r, 5.0f, 5.0f), brush);
    brush->SetColor(back_hot ? palette.accent : palette.card_stroke);
    target_->DrawRoundedRectangle(D2D1::RoundedRect(back_r, 5.0f, 5.0f), brush,
                                  1.0f);
    draw(L"‹ 返回", clip_tab_active_format_.Get(), back_r,
         back_hot ? palette.accent_fg : palette.text);

    float hdr_right = right;
    for (const HitBox& hb : hits_) {
        if (hb.kind == kHitClose || hb.kind == kHitPreviewPin ||
            hb.kind == kHitPreviewEdit || hb.kind == kHitPreviewRevealSecret) {
            hdr_right = std::min(hdr_right, hb.rect.left - 6.0f);
            const bool h = (hot_ == hb.kind);
            if (hb.kind == kHitClose || hb.kind == kHitPreviewPin) {
                if (h || (hb.kind == kHitPreviewPin && preview_meta_.pinned)) {
                    D2D1_COLOR_F bg =
                        (hb.kind == kHitPreviewPin && preview_meta_.pinned)
                            ? palette.accent
                            : palette.hover;
                    if (hb.kind == kHitPreviewPin && preview_meta_.pinned) {
                        bg.a = dark_ ? 0.20f : 0.12f;
                    }
                    brush->SetColor(bg);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 5.0f, 5.0f), brush);
                }
                if (hb.kind == kHitClose) {
                    if (has_fluent_font_) {
                        draw(L"\uE711", fluent_icon_10_.Get(), hb.rect,
                             h ? palette.text : palette.secondary);
                    } else {
                        DrawIconCross(target_.Get(), brush, round_stroke_.Get(),
                                      (hb.rect.left + hb.rect.right) * 0.5f,
                                      (hb.rect.top + hb.rect.bottom) * 0.5f,
                                      3.6f, h ? palette.text : palette.secondary);
                    }
                } else {
                    draw(has_fluent_font_ ? L"\uE718" : L"★",
                         fluent_icon_11_.Get(), hb.rect,
                         preview_meta_.pinned ? palette.accent_fg
                                              : (h ? palette.text
                                                   : palette.secondary));
                }
            } else {
                brush->SetColor(h ? palette.hover : palette.card);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                brush->SetColor(h ? palette.accent : palette.card_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush, 0.9f);
                const wchar_t* lbl =
                    hb.kind == kHitPreviewEdit
                        ? L"编辑"
                        : (preview_secret_revealed_ ? L"隐藏明文" : L"显示明文");
                draw(lbl, meta_small_format_.Get(), hb.rect,
                     h ? palette.accent_fg : palette.secondary);
            }
        }
    }

    float meta_x = back_r.right + 8.0f;
    if (style_.show_source && !preview_meta_.app_path.empty()) {
        if (ID2D1Bitmap* ico = AppIcon(preview_meta_.app_path)) {
            target_->DrawBitmap(
                ico, D2D1::RectF(meta_x, top + 10.0f, meta_x + 13.0f, top + 23.0f),
                1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            meta_x += 17.0f;
        }
    }
    CandidateItem dummy;
    dummy.clip_entry = true;
    dummy.clip = preview_meta_;
    std::wstring single_img;
    TryResolveSinglePreviewImageFile(preview_meta_, &single_img);
    std::wstring hdr_meta =
        BuildDeskBoxMetaText(dummy, style_.show_source, single_img);
    const std::wstring age = FormatRelativeTime(preview_meta_.time_ms);
    if (!age.empty()) {
        if (!hdr_meta.empty()) hdr_meta += L" · ";
        hdr_meta += age;
    }
    draw(hdr_meta, meta_format_.Get(),
         D2D1::RectF(meta_x, top + 6.0f, hdr_right, top + 28.0f),
         palette.secondary);

    // 2. Clickable Note / Search Alias Box (DeskBox TogglePeekFlyout style)
    for (const HitBox& hb : hits_) {
        if (hb.kind != kHitPreviewNote) continue;
        const bool nh = (hot_ == kHitPreviewNote);
        brush->SetColor(nh ? palette.card_hover : palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(hb.rect, 5.0f, 5.0f),
                                      brush);
        brush->SetColor(nh ? palette.accent : palette.card_stroke);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(hb.rect, 5.0f, 5.0f),
                                      brush, 1.0f);
        if (has_fluent_font_) {
            draw(L"\uE70F", fluent_icon_10_.Get(),
                 D2D1::RectF(hb.rect.left + 6.0f, hb.rect.top,
                             hb.rect.left + 22.0f, hb.rect.bottom),
                 !preview_meta_.note.empty() ? palette.accent_fg
                                             : palette.tertiary);
        }
        const std::wstring note_str =
            preview_meta_.note.empty()
                ? L"添加备注或搜索别名 (F2)…"
                : preview_meta_.note;
        draw(note_str, meta_format_.Get(),
             D2D1::RectF(hb.rect.left + (has_fluent_font_ ? 24.0f : 8.0f),
                         hb.rect.top, hb.rect.right - 8.0f, hb.rect.bottom),
             preview_meta_.note.empty() ? palette.tertiary : palette.text);
    }

    // 3. Optional Smart Insight Card
    if (preview_insight_.kind == ClipInsightKind::Color) {
        const float cy_top = top + 65.0f;
        const D2D1_RECT_F icard =
            D2D1::RectF(left, cy_top, right, cy_top + 53.0f);
        brush->SetColor(palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(icard, 6.0f, 6.0f),
                                      brush);
        brush->SetColor(palette.card_stroke);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(icard, 6.0f, 6.0f),
                                      brush, 1.0f);
        const D2D1_RECT_F sw =
            D2D1::RectF(left + 8.0f, cy_top + 5.0f, left + 36.0f, cy_top + 21.0f);
        DrawCheckerboard(target_.Get(), brush, sw, dark_);
        brush->SetColor(ParseHexColor(
            !preview_meta_.color.empty() ? preview_meta_.color
                                         : preview_insight_.color_chips[0]));
        target_->FillRoundedRectangle(D2D1::RoundedRect(sw, 4.0f, 4.0f), brush);
        draw(L"点击色值直接复制", meta_format_.Get(),
             D2D1::RectF(sw.right + 8.0f, cy_top + 4.0f, right - 8.0f,
                         cy_top + 22.0f),
             palette.secondary);
        const int cids[3] = {kHitColorChip0, kHitColorChip1, kHitColorChip2};
        for (const HitBox& hb : hits_) {
            for (int ci = 0; ci < 3; ++ci) {
                if (hb.kind != cids[ci]) continue;
                const bool ch_hot = (hot_ == hb.kind);
                brush->SetColor(ch_hot ? palette.accent : palette.well_bg);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.0f, 4.0f), brush);
                draw(preview_insight_.color_chips[ci], meta_small_format_.Get(),
                     hb.rect, ch_hot ? palette.accent_text : palette.text);
            }
        }
    } else if (preview_insight_.kind != ClipInsightKind::None &&
               !preview_insight_.paste_value.empty()) {
        const float cy_top = top + 65.0f;
        const D2D1_RECT_F icard =
            D2D1::RectF(left, cy_top, right, cy_top + 32.0f);
        D2D1_COLOR_F bg = palette.accent;
        bg.a = dark_ ? 0.14f : 0.08f;
        brush->SetColor(bg);
        target_->FillRoundedRectangle(D2D1::RoundedRect(icard, 6.0f, 6.0f),
                                      brush);
        float tr = right - 8.0f;
        for (const HitBox& hb : hits_) {
            if (hb.kind != kHitInsightPaste) continue;
            const bool ah = (hot_ == kHitInsightPaste);
            brush->SetColor(ah ? palette.accent : palette.card);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
            brush->SetColor(palette.accent);
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush, 0.9f);
            draw(preview_insight_.action_label.empty()
                     ? L"粘贴结果"
                     : preview_insight_.action_label,
                 meta_small_format_.Get(), hb.rect,
                 ah ? palette.accent_text : palette.accent_fg);
            tr = hb.rect.left - 6.0f;
        }
        draw(preview_insight_.badge + L"：" + preview_insight_.headline,
             meta_format_.Get(),
             D2D1::RectF(left + 8.0f, cy_top + 5.0f, tr, cy_top + 27.0f),
             palette.accent_fg);
    }

    // 4. Main Content Card
    const D2D1_RECT_F body_rect = list_viewport_rect_;
    const bool is_img =
        (preview_meta_.kind == L"image") || !single_img.empty();
    const bool is_code =
        !is_img && (preview_meta_.sub == L"code" || !preview_meta_.lang.empty() ||
                    preview_insight_.kind == ClipInsightKind::Jwt);

    brush->SetColor(is_code ? palette.well_bg : palette.card);
    target_->FillRoundedRectangle(D2D1::RoundedRect(body_rect, 6.5f, 6.5f),
                                  brush);
    brush->SetColor(palette.card_stroke);
    target_->DrawRoundedRectangle(D2D1::RoundedRect(body_rect, 6.5f, 6.5f),
                                  brush, 1.0f);

    if (is_img) {
        const bool has_ocr = !preview_meta_.ocr.empty();
        const float avail_h = body_rect.bottom - body_rect.top - 16.0f;
        const float img_h =
            has_ocr ? std::max(120.0f, avail_h * 0.56f) : avail_h;
        const D2D1_RECT_F img_area =
            D2D1::RectF(body_rect.left + 8.0f, body_rect.top + 8.0f,
                        body_rect.right - 8.0f, body_rect.top + 8.0f + img_h);
        brush->SetColor(palette.well_bg);
        target_->FillRoundedRectangle(D2D1::RoundedRect(img_area, 5.0f, 5.0f),
                                      brush);
        const std::wstring img_src =
            !single_img.empty()
                ? single_img
                : (!preview_meta_.image_file.empty() ? preview_meta_.image_file
                                                     : preview_meta_.thumb_file);
        if (ID2D1Bitmap* bmp = Thumbnail(img_src, 960)) {
            const D2D1_SIZE_F sz = bmp->GetSize();
            const float aw = img_area.right - img_area.left - 4.0f;
            const float ah = img_area.bottom - img_area.top - 4.0f;
            float w = aw, h = ah;
            if (sz.width > 0 && sz.height > 0) {
                const float sc =
                    std::min(1.0f, std::min(aw / sz.width, ah / sz.height));
                w = sz.width * sc;
                h = sz.height * sc;
            }
            const D2D1_RECT_F dst = D2D1::RectF(
                img_area.left + (img_area.right - img_area.left - w) * 0.5f,
                img_area.top + (img_area.bottom - img_area.top - h) * 0.5f,
                img_area.left + (img_area.right - img_area.left + w) * 0.5f,
                img_area.top + (img_area.bottom - img_area.top + h) * 0.5f);
            target_->DrawBitmap(bmp, dst, 1.0f,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        brush->SetColor(palette.well_stroke);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(img_area, 5.0f, 5.0f),
                                      brush, 0.9f);

        if (has_ocr) {
            const D2D1_RECT_F ocr_clip = D2D1::RectF(
                body_rect.left + 10.0f, img_area.bottom + 8.0f,
                body_rect.right - 12.0f, body_rect.bottom - 8.0f);
            ComPtr<IDWriteTextLayout> layout;
            if (preview_body_format_ &&
                SUCCEEDED(dwrite_->CreateTextLayout(
                    preview_meta_.ocr.c_str(),
                    static_cast<UINT32>(preview_meta_.ocr.size()),
                    preview_body_format_.Get(),
                    std::max(40.0f, ocr_clip.right - ocr_clip.left), 8000.0f,
                    &layout))) {
                DWRITE_TEXT_METRICS m{};
                layout->GetMetrics(&m);
                const float vis_h = ocr_clip.bottom - ocr_clip.top;
                preview_max_scroll_ = std::max(0.0f, m.height - vis_h);
                preview_scroll_ =
                    std::clamp(preview_scroll_, 0.0f, preview_max_scroll_);
                target_->PushAxisAlignedClip(
                    ocr_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                brush->SetColor(palette.text);
                target_->DrawTextLayout(
                    D2D1::Point2F(ocr_clip.left,
                                  ocr_clip.top - preview_scroll_),
                    layout.Get(), brush);
                target_->PopAxisAlignedClip();
            }
        } else {
            preview_max_scroll_ = 0.0f;
        }
    } else {
        const D2D1_RECT_F text_clip =
            D2D1::RectF(body_rect.left + 10.0f, body_rect.top + 8.0f,
                        body_rect.right - 12.0f, body_rect.bottom - 8.0f);
        std::wstring body;
        const bool is_masked_item =
            preview_index_ >= 0 &&
            static_cast<size_t>(preview_index_) < raw_items_.size() &&
            raw_items_[preview_index_].comment == L"敏感";
        if (is_masked_item && !preview_secret_revealed_) {
            body = raw_items_[preview_index_].text;
        } else if (preview_meta_.kind == L"files" && !preview_files_.empty()) {
            for (size_t fi = 0; fi < preview_files_.size(); ++fi) {
                if (fi > 0) body += L"\n";
                const bool exists =
                    GetFileAttributesW(preview_files_[fi].c_str()) !=
                    INVALID_FILE_ATTRIBUTES;
                body += (exists ? L"✓ " : L"✕ ") + preview_files_[fi];
            }
        } else if (preview_insight_.kind == ClipInsightKind::Jwt &&
                   !preview_insight_.paste_value.empty()) {
            body = L"// JWT 解码载荷:\n" + preview_insight_.paste_value +
                   L"\n\n// 原始 Token:\n" + preview_text_;
        } else {
            body = preview_text_.empty() ? preview_meta_.preview : preview_text_;
        }

        IDWriteTextFormat* fmt =
            (is_code || is_masked_item) && preview_code_format_
                ? preview_code_format_.Get()
                : preview_body_format_.Get();
        ComPtr<IDWriteTextLayout> layout;
        if (!body.empty() && fmt &&
            SUCCEEDED(dwrite_->CreateTextLayout(
                body.c_str(), static_cast<UINT32>(body.size()), fmt,
                std::max(40.0f, text_clip.right - text_clip.left), 18000.0f,
                &layout))) {
            if (is_code && !is_masked_item) {
                ApplyCodeSyntaxHighlights(
                    layout.Get(), body, syn_kw_brush_.Get(),
                    syn_str_brush_.Get(), syn_cmt_brush_.Get(),
                    syn_num_brush_.Get(), syn_pre_brush_.Get());
            }
            DWRITE_TEXT_METRICS metrics{};
            layout->GetMetrics(&metrics);
            const float visible_h = text_clip.bottom - text_clip.top;
            preview_max_scroll_ = std::max(0.0f, metrics.height - visible_h);
            preview_scroll_ =
                std::clamp(preview_scroll_, 0.0f, preview_max_scroll_);
            target_->PushAxisAlignedClip(text_clip,
                                         D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            brush->SetColor(palette.text);
            target_->DrawTextLayout(
                D2D1::Point2F(text_clip.left, text_clip.top - preview_scroll_),
                layout.Get(), brush);
            target_->PopAxisAlignedClip();

            if (preview_max_scroll_ > 0.5f && visible_h > 20.0f) {
                const float total_h = visible_h + preview_max_scroll_;
                const float thumb_h = std::clamp(
                    visible_h * (visible_h / total_h), 22.0f, visible_h);
                const float ratio = preview_scroll_ / preview_max_scroll_;
                const float ty = text_clip.top + ratio * (visible_h - thumb_h);
                const D2D1_RECT_F sb =
                    D2D1::RectF(body_rect.right - 6.0f, ty,
                                body_rect.right - 3.0f, ty + thumb_h);
                brush->SetColor(dark_ ? D2D1::ColorF(0xFFFFFF, 0.26f)
                                      : D2D1::ColorF(0x000000, 0.20f));
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(sb, 1.5f, 1.5f), brush);
            }
        }
    }

    // 5. Bottom 4-Button Action Bar
    const wchar_t* act1 =
        preview_meta_.kind == L"image" ? L"提取文字" : L"纯文本";
    const wchar_t* labels[4] = {L"粘贴 ↵", act1, L"仅复制", L"更多 ▾"};
    const int ids[4] = {kHitPreviewAct0, kHitPreviewAct1, kHitPreviewAct2,
                        kHitPreviewAct3};
    for (const HitBox& hb : hits_) {
        for (int i = 0; i < 4; ++i) {
            if (hb.kind != ids[i]) continue;
            const bool is_hot = (hot_ == ids[i]);
            if (i == 0) {
                D2D1_COLOR_F fill = palette.accent;
                if (is_hot) {
                    fill.r = std::min(1.0f, fill.r + 0.06f);
                    fill.g = std::min(1.0f, fill.g + 0.06f);
                    fill.b = std::min(1.0f, fill.b + 0.06f);
                }
                brush->SetColor(fill);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.5f, 5.5f), brush);
                draw(labels[i], clip_tab_active_format_.Get(), hb.rect,
                     palette.accent_text);
            } else {
                brush->SetColor(is_hot ? palette.card_hover : palette.card);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.5f, 5.5f), brush);
                brush->SetColor(is_hot ? palette.accent : palette.card_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.5f, 5.5f), brush, 1.0f);
                draw(labels[i], clip_tab_format_.Get(), hb.rect,
                     is_hot ? palette.accent_fg : palette.text);
            }
        }
    }
}

void CandidateWindow::PaintClipboard(ID2D1SolidColorBrush* brush) {
    if (preview_open_) {
        PaintClipboardPreview(brush);
        return;
    }

    const Palette palette = PaletteFor(dark_);
    EnsureSyntaxBrushes();
    if (!round_stroke_) round_stroke_ = MakeRoundStroke(d2d_.Get());
    EnsureIconGeometries();
    if (!hi_brush_) {
        target_->CreateSolidColorBrush(palette.accent_fg, &hi_brush_);
        clip_hl_cache_.clear();
        cand_diff_cache_.clear();
    } else {
        hi_brush_->SetColor(palette.accent_fg);
    }
    const ComPtr<ID2D1SolidColorBrush>& hi_brush = hi_brush_;
    const uint64_t frame_now_ticks = CurrentFileTimeTicks();

    const bool compact_view = !style_.split_layout;
    const float top = kShadowMargin;
    const float left = kShadowMargin + kClipboardPadX;
    const float right = kShadowMargin + card_width_ - kClipboardPadX;

    auto draw = [&](const std::wstring& text, IDWriteTextFormat* format,
                    D2D1_RECT_F box, const D2D1_COLOR_F& color) {
        if (text.empty() || !format || box.right <= box.left ||
            box.bottom <= box.top) {
            return;
        }
        ComPtr<IDWriteTextLayout> layout =
            CachedLayout(format, text, box.right - box.left,
                         box.bottom - box.top);
        if (!layout) return;
        brush->SetColor(color);
        target_->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(),
                                brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    auto draw_compact_icon_btn = [&](int hit_kind, const wchar_t* fluent_glyph,
                                     const wchar_t* fallback_txt,
                                     bool active_state,
                                     const D2D1_COLOR_F& active_color) {
        for (const HitBox& hb : hits_) {
            if (hb.kind != hit_kind) continue;
            const bool is_hot = (hot_ == hit_kind);
            if (active_state) {
                D2D1_COLOR_F bg = active_color;
                bg.a = dark_ ? 0.20f : 0.11f;
                brush->SetColor(bg);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.0f, 5.0f), brush);
            } else if (is_hot) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.0f, 5.0f), brush);
            }
            const D2D1_COLOR_F fg =
                active_state ? active_color
                             : (is_hot ? palette.text : palette.secondary);
            draw(has_fluent_font_ ? fluent_glyph : fallback_txt,
                 has_fluent_font_ ? fluent_icon_11_.Get()
                                  : meta_small_format_.Get(),
                 hb.rect, fg);
            break;
        }
    };

    // ---- 1. Top Window Header (PopupHeaderGrid style: Icon + "剪贴板" + micro-feedback + tools) ----
    {
        float title_x = left + 2.0f;
        if (has_fluent_font_) {
            draw(L"\uE77F", fluent_icon_12_.Get(),
                 D2D1::RectF(title_x, top + 5.0f, title_x + 16.0f, top + 29.0f),
                 palette.secondary);
            title_x += 20.0f;
        }
        draw(L"剪贴板", clip_title_format_.Get(),
             D2D1::RectF(title_x, top + 5.0f, title_x + 56.0f, top + 29.0f),
             palette.secondary);

        float tools_left = right - 82.0f;
        for (const HitBox& hb : hits_) {
            if (hb.kind == kHitUndo) {
                tools_left = hb.rect.left - 6.0f;
                const bool u_hot = (hot_ == kHitUndo);
                D2D1_COLOR_F ubg = palette.accent;
                ubg.a = u_hot ? (dark_ ? 0.24f : 0.15f)
                              : (dark_ ? 0.14f : 0.08f);
                brush->SetColor(ubg);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                draw(L"↶ 撤销", meta_small_format_.Get(), hb.rect,
                     palette.accent_fg);
            }
        }

        if (!toast_text_.empty()) {
            const float toast_l = title_x + 52.0f;
            const float toast_r = std::max(toast_l + 20.0f, tools_left);
            if (toast_r > toast_l + 24.0f) {
                draw(L"✓ " + toast_text_, meta_format_.Get(),
                     D2D1::RectF(toast_l, top + 5.0f, toast_r, top + 29.0f),
                     palette.accent_fg);
            }
        }

        draw_compact_icon_btn(kHitTogglePause,
                              style_.paused ? L"\uE768" : L"\uE769",
                              style_.paused ? L"▶" : L"⏸", style_.paused,
                              palette.gold);
        draw_compact_icon_btn(kHitOpenSettings, L"\uE713", L"⚙", false,
                              palette.accent_fg);
        draw_compact_icon_btn(kHitClose, L"\uE711", L"✕", false,
                              palette.danger);
    }

    // ---- 2. Row 0: SelectorBar Filter Tabs + [Queue][ViewMode][Search] OR Search Bar ----
    const float bar_y = top + kClipboardTopChrome;
    if (search_open_) {
        const float cancel_w = 44.0f;
        const D2D1_RECT_F cancel_r = D2D1::RectF(
            right - cancel_w, bar_y, right, bar_y + kClipboardBarHeight);
        const bool c_hot = (hot_ == kHitCloseSearch);
        if (c_hot) {
            brush->SetColor(palette.hover);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(cancel_r, 5.0f, 5.0f), brush);
        }
        draw(L"取消", clip_tab_format_.Get(), cancel_r,
             c_hot ? palette.text : palette.secondary);

        const float sb_right = right - cancel_w - 6.0f;
        const D2D1_RECT_F sb_rect =
            D2D1::RectF(left, bar_y, sb_right, bar_y + kClipboardBarHeight);
        brush->SetColor(palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(sb_rect, 5.0f, 5.0f),
                                      brush);
        brush->SetColor(palette.card_stroke);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(sb_rect, 5.0f, 5.0f),
                                      brush, 1.0f);
        // Fluent 2 TextBox bottom accent line
        brush->SetColor(palette.accent);
        target_->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(sb_rect.left + 2.0f, sb_rect.bottom - 1.8f,
                            sb_rect.right - 2.0f, sb_rect.bottom),
                0.9f, 0.9f),
            brush);

        if (has_fluent_font_) {
            draw(L"\uE721", fluent_icon_11_.Get(),
                 D2D1::RectF(left + 6.0f, bar_y, left + 24.0f,
                             bar_y + kClipboardBarHeight),
                 palette.accent_fg);
        }

        const float q_left = left + (has_fluent_font_ ? 26.0f : 10.0f);
        const float q_right =
            sb_right - (query_.empty() ? 8.0f : 26.0f);
        const bool empty = query_.empty();
        const wchar_t* ph = L"搜索剪贴板、代码、OCR（支持拼音首字母）…";
        draw(empty ? ph : query_, clip_search_format_.Get(),
             D2D1::RectF(q_left, bar_y, q_right,
                         bar_y + kClipboardBarHeight - 1.0f),
             empty ? palette.tertiary : palette.text);

        float qw = 0.0f;
        if (!empty) {
            CachedLayout(clip_search_format_.Get(), query_, 4096.0f, 32.0f,
                         &qw);
        }
        const float caret_x = std::min(q_left + qw + 1.0f, q_right - 1.0f);
        brush->SetColor(palette.accent);
        target_->DrawLine(D2D1::Point2F(caret_x, bar_y + 6.5f),
                          D2D1::Point2F(caret_x,
                                        bar_y + kClipboardBarHeight - 7.5f),
                          brush, 1.3f);

        if (!empty) {
            for (const HitBox& hb : hits_) {
                if (hb.kind != kHitClearQuery) continue;
                const bool ch = (hot_ == kHitClearQuery);
                if (ch) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 4.0f, 4.0f), brush);
                }
                draw(has_fluent_font_ ? L"\uE711" : L"✕",
                     has_fluent_font_ ? fluent_icon_10_.Get()
                                      : meta_small_format_.Get(),
                     hb.rect, ch ? palette.text : palette.tertiary);
                break;
            }
        }
    } else {
        // Horizontally scrollable Fluent 2 SelectorBar tabs
        if (tab_strip_rect_.right > tab_strip_rect_.left) {
            target_->PushAxisAlignedClip(tab_strip_rect_,
                                         D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            float tx = tab_strip_rect_.left - tab_scroll_x_;
            for (int f = 0; f < kClipTabCount; ++f) {
                if (!style_.tabs[f]) continue;
                float tw = 0.0f;
                CachedLayout(clip_tab_active_format_.Get(),
                             kClipboardTabsText[f], 200.0f, 28.0f, &tw);
                const float btn_w =
                    std::ceil(tw + (has_fluent_font_ ? 32.0f : 18.0f));
                const D2D1_RECT_F tab_r = D2D1::RectF(
                    tx, bar_y, tx + btn_w, bar_y + kClipboardBarHeight);
                const bool active = (static_cast<uint32_t>(f) == filter_);
                const bool tab_hot = (hot_ == kHitTabBase + f);

                if (active) {
                    brush->SetColor(palette.card);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(tab_r, 5.0f, 5.0f), brush);
                    brush->SetColor(palette.card_stroke);
                    target_->DrawRoundedRectangle(
                        D2D1::RoundedRect(tab_r, 5.0f, 5.0f), brush, 1.0f);
                } else if (tab_hot) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(tab_r, 5.0f, 5.0f), brush);
                }

                float lx = tab_r.left + 8.0f;
                if (has_fluent_font_) {
                    draw(kClipboardTabsGlyph[f], fluent_icon_11_.Get(),
                         D2D1::RectF(lx, tab_r.top, lx + 13.0f, tab_r.bottom),
                         active ? palette.accent_fg
                                : (tab_hot ? palette.text : palette.secondary));
                    lx += 16.0f;
                }
                draw(kClipboardTabsText[f],
                     active ? clip_tab_active_format_.Get()
                            : clip_tab_format_.Get(),
                     D2D1::RectF(lx, tab_r.top, tab_r.right - 7.0f,
                                 tab_r.bottom),
                     active ? palette.text
                            : (tab_hot ? palette.text : palette.secondary));

                // DeskBox signature 14 x 2.5 DIP bottom accent pill indicator
                if (active) {
                    const float mid = (tab_r.left + tab_r.right) * 0.5f;
                    const D2D1_RECT_F ind =
                        D2D1::RectF(mid - 7.0f, tab_r.bottom - 3.0f,
                                    mid + 7.0f, tab_r.bottom - 0.5f);
                    brush->SetColor(palette.accent);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(ind, 1.25f, 1.25f), brush);
                }
                tx += btn_w + 2.0f;
            }
            target_->PopAxisAlignedClip();
        }

        // Right 3 compact icon buttons: [PasteQueue] [Standard/Compact] [Search]
        draw_compact_icon_btn(kHitToggleQueue, L"\uE8B5", L"队列",
                              queue_active_, palette.accent_fg);
        draw_compact_icon_btn(kHitToggleLayout,
                              compact_view ? L"\uE8A1" : L"\uE8FD",
                              compact_view ? L"单" : L"卡", compact_view,
                              palette.accent_fg);
        draw_compact_icon_btn(kHitOpenSearch, L"\uE721", L"搜", false,
                              palette.accent_fg);
    }

    // ---- 2b. Optional Content Hub Sub-Bar ----
    if (filter_ == 7) {
        for (const HitBox& hb : hits_) {
            if (hb.kind >= kHitHubCatBase &&
                hb.kind < kHitHubCatBase + kHubCatCount) {
                const int c = hb.kind - kHitHubCatBase;
                const bool active = (c == hub_cat_);
                const bool ch_hot = (hot_ == hb.kind);
                if (active) {
                    D2D1_COLOR_F af = palette.accent;
                    af.a = dark_ ? 0.20f : 0.11f;
                    brush->SetColor(af);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 11.0f, 11.0f), brush);
                } else if (ch_hot) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 11.0f, 11.0f), brush);
                } else {
                    brush->SetColor(palette.card);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 11.0f, 11.0f), brush);
                    brush->SetColor(palette.card_stroke);
                    target_->DrawRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 11.0f, 11.0f), brush, 0.9f);
                }
                draw(kHubCatsText[c], meta_small_format_.Get(), hb.rect,
                     active ? palette.accent_fg
                            : (ch_hot ? palette.text : palette.secondary));
            } else if (hb.kind == kHitCreateNew) {
                const bool nh = (hot_ == kHitCreateNew);
                brush->SetColor(nh ? palette.hover : palette.card);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.0f, 5.0f), brush);
                brush->SetColor(nh ? palette.accent : palette.card_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.0f, 5.0f), brush, 0.9f);
                draw(L"+ 新建", meta_small_format_.Get(), hb.rect,
                     nh ? palette.accent_fg : palette.text);
            }
        }
    }

    // ---- 3. Row 1: Subtle Status Banners (Paused & PasteQueue) ----
    float banner_y = bar_y + kClipboardBarHeight +
                     (filter_ == 7 ? (4.0f + kClipboardHubBar) : 0.0f);
    if (style_.paused) {
        banner_y += 5.0f;
        const D2D1_RECT_F pbox =
            D2D1::RectF(left, banner_y, right, banner_y + kClipboardPauseBanner);
        D2D1_COLOR_F pfill = palette.gold;
        pfill.a = dark_ ? 0.16f : 0.11f;
        brush->SetColor(pfill);
        target_->FillRoundedRectangle(D2D1::RoundedRect(pbox, 6.0f, 6.0f),
                                      brush);
        if (has_fluent_font_) {
            draw(L"\uE7BA", fluent_icon_11_.Get(),
                 D2D1::RectF(left + 7.0f, pbox.top, left + 22.0f, pbox.bottom),
                 palette.gold);
        }
        draw(L"剪贴板记录已暂停", meta_format_.Get(),
             D2D1::RectF(left + (has_fluent_font_ ? 25.0f : 9.0f), pbox.top,
                         right - 52.0f, pbox.bottom),
             palette.text);
        for (const HitBox& hb : hits_) {
            if (hb.kind != kHitResumeBanner) continue;
            const bool rh = (hot_ == kHitResumeBanner);
            if (rh) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.0f, 4.0f), brush);
            }
            draw(L"恢复", clip_tab_active_format_.Get(), hb.rect,
                 palette.accent_fg);
            break;
        }
        banner_y += kClipboardPauseBanner;
    }

    if (queue_active_) {
        banner_y += 5.0f;
        const D2D1_RECT_F qbox =
            D2D1::RectF(left, banner_y, right, banner_y + kClipboardQueueBanner);
        brush->SetColor(palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(qbox, 6.0f, 6.0f),
                                      brush);
        D2D1_COLOR_F qbd = palette.accent;
        qbd.a = dark_ ? 0.35f : 0.25f;
        brush->SetColor(qbd);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(qbox, 6.0f, 6.0f),
                                      brush, 1.0f);
        if (has_fluent_font_) {
            draw(L"\uE8B5", fluent_icon_12_.Get(),
                 D2D1::RectF(left + 7.0f, qbox.top, left + 23.0f, qbox.bottom),
                 palette.accent_fg);
        }
        const float q_text_l = left + (has_fluent_font_ ? 26.0f : 9.0f);
        const float q_text_r =
            right - (queue_count_ > 0 ? 142.0f : 32.0f);
        const std::wstring q_title =
            queue_count_ > 0
                ? (L"连续粘贴队列 · 剩余 " + std::to_wstring(queue_count_) + L" 项")
                : L"连续粘贴队列已开启";
        const std::wstring q_sub =
            queue_count_ > 0
                ? queue_head_preview_
                : L"新复制的内容将按顺序自动加入队列";
        draw(q_title, meta_format_.Get(),
             D2D1::RectF(q_text_l, qbox.top + 3.0f, q_text_r,
                         qbox.top + 19.0f),
             palette.text);
        draw(q_sub, meta_format_.Get(),
             D2D1::RectF(q_text_l, qbox.top + 19.0f, q_text_r,
                         qbox.bottom - 3.0f),
             palette.tertiary);

        for (const HitBox& hb : hits_) {
            if (hb.kind == kHitQueueNext) {
                const bool nh = (hot_ == kHitQueueNext);
                D2D1_COLOR_F nb = palette.accent;
                nb.a = nh ? (dark_ ? 0.26f : 0.16f) : (dark_ ? 0.16f : 0.09f);
                brush->SetColor(nb);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                draw(L"粘贴下一项", meta_small_format_.Get(), hb.rect,
                     palette.accent_fg);
            } else if (hb.kind == kHitQueueSkip) {
                const bool sh = (hot_ == kHitQueueSkip);
                if (sh) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                }
                draw(L"跳过", meta_small_format_.Get(), hb.rect,
                     sh ? palette.text : palette.secondary);
            } else if (hb.kind == kHitQueueStop) {
                const bool xh = (hot_ == kHitQueueStop);
                if (xh) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                }
                draw(has_fluent_font_ ? L"\uE711" : L"✕",
                     has_fluent_font_ ? fluent_icon_10_.Get()
                                      : meta_small_format_.Get(),
                     hb.rect, xh ? palette.text : palette.tertiary);
            }
        }
    }

    // ---- 4. Row 2: Polymorphic Card Stream or DeskBox Empty State ----
    target_->PushAxisAlignedClip(list_viewport_rect_,
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (items_.empty()) {
        const float cy =
            (list_viewport_rect_.top + list_viewport_rect_.bottom) * 0.5f;
        const wchar_t* empty_glyph =
            !query_.empty() ? L"\uE721"
                            : (filter_ == 6 ? L"\uE718" : L"\uE77F");
        const wchar_t* empty_title =
            !query_.empty()
                ? L"没有匹配的剪贴板记录"
                : (filter_ == 6 ? L"暂无固定收藏条目" : L"剪贴板记录为空");
        if (has_fluent_font_) {
            draw(empty_glyph, fluent_icon_24_.Get(),
                 D2D1::RectF(left, cy - 34.0f, right, cy - 2.0f),
                 palette.tertiary);
        }
        draw(empty_title, meta_center_format_.Get(),
             D2D1::RectF(left + 16.0f, cy + 4.0f, right - 16.0f, cy + 28.0f),
             palette.secondary);
    }

    for (size_t i = 0; i < items_.size(); ++i) {
        const ItemBox& box = items_[i];
        const ClipMeta& c = box.item.clip;
        const bool selected = (box.index == selected_);
        const bool multi = box.item.clip_selected;
        const bool pin_hot = (hot_ == kHitPinBase + box.index);
        const bool del_hot = (hot_ == kHitDeleteBase + box.index);
        const bool prev_hot = (hot_ == kHitPreviewBase + box.index);
        const bool copy_hot = (hot_ == kHitCopyBase + box.index);
        const bool qa_hot = (hot_ == kHitQuickActBase + box.index);
        const bool hovered =
            (hot_ == box.index) || pin_hot || del_hot || prev_hot ||
            copy_hot || qa_hot;
        const bool is_hub = (c.kind == L"hub");
        const bool is_masked = (box.item.comment == L"敏感");
        const bool is_image_card =
            (c.kind == L"image") || !box.single_image_path.empty();
        const bool is_color = !is_masked && !is_image_card &&
                              (!c.color.empty() || c.sub == L"color");
        const bool is_code =
            !is_masked && !is_image_card && !is_color &&
            IsCodeEntry(c, box.item.comment);

        const D2D1_RECT_F card_r = box.rect;
        // Elevated Fluent 2 Card Surface (zero divider lines!)
        brush->SetColor(hovered ? palette.card_hover : palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(card_r, 6.0f, 6.0f),
                                      brush);
        if (selected || multi) {
            D2D1_COLOR_F wash = palette.accent;
            wash.a = dark_ ? 0.085f : 0.048f;
            brush->SetColor(wash);
            target_->FillRoundedRectangle(D2D1::RoundedRect(card_r, 6.0f, 6.0f),
                                          brush);
            D2D1_COLOR_F sel_bd = palette.accent;
            sel_bd.a = dark_ ? 0.58f : 0.46f;
            brush->SetColor(sel_bd);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(card_r, 6.0f, 6.0f),
                                          brush, 1.15f);
        } else {
            D2D1_COLOR_F st = palette.card_stroke;
            if (hovered) st.a = std::min(1.0f, st.a * 1.85f);
            brush->SetColor(st);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(card_r, 6.0f, 6.0f),
                                          brush, 1.0f);
        }

        // DeskBox CurrentClipboardIndicator: 3 x 14 DIP left accent pill
        const float card_cy = (card_r.top + card_r.bottom) * 0.5f;
        if (box.item.is_current_clip) {
            const float ph = compact_view ? 11.0f : 14.0f;
            const D2D1_RECT_F ind = D2D1::RectF(
                card_r.left + 1.5f, card_cy - ph * 0.5f,
                card_r.left + 4.5f, card_cy + ph * 0.5f);
            brush->SetColor(palette.accent);
            target_->FillRoundedRectangle(D2D1::RoundedRect(ind, 1.5f, 1.5f),
                                          brush);
        }

        const bool compact_den = (style_.density == 0);
        const bool relaxed_den = (style_.density == 2);
        const float pad_x = (compact_view || compact_den) ? 9.0f : 10.0f;
        const float pad_top =
            compact_view ? 5.0f : (compact_den ? 6.0f : 7.0f);
        float content_left = card_r.left + pad_x;
        const float content_right = card_r.right - pad_x;

        // Col 0: Multi-select numbered circle (1, 2, 3...) OR Paste Queue (#1)
        if (multi_select_mode_) {
            const float cx = content_left + 9.0f;
            if (multi && box.item.multi_order > 0) {
                brush->SetColor(palette.accent);
                target_->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(cx, card_cy), 8.5f, 8.5f),
                    brush);
                draw(std::to_wstring(box.item.multi_order),
                     meta_small_format_.Get(),
                     D2D1::RectF(cx - 9.0f, card_cy - 9.0f, cx + 9.0f,
                                 card_cy + 9.0f),
                     palette.accent_text);
            } else {
                brush->SetColor(palette.tertiary);
                target_->DrawEllipse(
                    D2D1::Ellipse(D2D1::Point2F(cx, card_cy), 8.0f, 8.0f),
                    brush, 1.2f);
            }
            content_left += 24.0f;
        } else if (box.item.queue_order > 0) {
            const D2D1_RECT_F qpill =
                D2D1::RectF(content_left, card_cy - 8.5f,
                            content_left + 22.0f, card_cy + 8.5f);
            D2D1_COLOR_F qbg = palette.accent;
            qbg.a = dark_ ? 0.22f : 0.12f;
            brush->SetColor(qbg);
            target_->FillRoundedRectangle(D2D1::RoundedRect(qpill, 4.0f, 4.0f),
                                          brush);
            draw(L"#" + std::to_wstring(box.item.queue_order),
                 meta_small_format_.Get(), qpill, palette.accent_fg);
            content_left += 28.0f;
        }

        if (compact_view) {
            // ---- Compact Single-Line View Card ----
            float right_lim = content_right;
            if (!hovered && (c.pinned || box.quick_slot > 0)) {
                if (box.quick_slot > 0) {
                    D2D1_COLOR_F sc = palette.tertiary;
                    sc.a *= 0.72f;
                    draw(L"#" + std::to_wstring(box.quick_slot),
                         clip_slot_format_.Get(),
                         D2D1::RectF(right_lim - 22.0f, card_r.top, right_lim,
                                     card_r.bottom),
                         sc);
                    right_lim -= 24.0f;
                }
                if (c.pinned) {
                    draw(has_fluent_font_ ? L"\uE718" : L"★",
                         has_fluent_font_ ? fluent_icon_10_.Get()
                                          : meta_small_format_.Get(),
                         D2D1::RectF(right_lim - 14.0f, card_r.top, right_lim,
                                     card_r.bottom),
                         palette.accent_fg);
                    right_lim -= 16.0f;
                }
                right_lim -= 4.0f;
            }

            float bx = content_left;
            if (is_image_card) {
                const D2D1_RECT_F thm_r =
                    D2D1::RectF(bx, card_cy - 9.0f, bx + 22.0f, card_cy + 9.0f);
                brush->SetColor(palette.well_bg);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(thm_r, 3.0f, 3.0f), brush);
                const std::wstring isrc =
                    !box.single_image_path.empty()
                        ? box.single_image_path
                        : (!c.thumb_file.empty() ? c.thumb_file : c.image_file);
                if (ID2D1Bitmap* bmp = Thumbnail(isrc, 96)) {
                    target_->DrawBitmap(bmp, thm_r, 1.0f,
                                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                }
                brush->SetColor(palette.well_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(thm_r, 3.0f, 3.0f), brush, 0.8f);
                bx += 28.0f;
                std::wstring img_lbl =
                    !box.single_image_path.empty()
                        ? LeafNameOf(box.single_image_path)
                        : ((c.img_w > 0 && c.img_h > 0)
                               ? (L"图片 · " + std::to_wstring(c.img_w) +
                                  L" × " + std::to_wstring(c.img_h))
                               : L"图片");
                draw(img_lbl, clip_compact_format_.Get(),
                     D2D1::RectF(bx, card_r.top, right_lim, card_r.bottom),
                     palette.text);
            } else if (is_color) {
                const D2D1_RECT_F sw_r =
                    D2D1::RectF(bx, card_cy - 7.5f, bx + 15.0f, card_cy + 7.5f);
                DrawCheckerboard(target_.Get(), brush, sw_r, dark_);
                brush->SetColor(ParseHexColor(c.color));
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(sw_r, 3.5f, 3.5f), brush);
                brush->SetColor(palette.well_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(sw_r, 3.5f, 3.5f), brush, 0.85f);
                bx += 21.0f;
                const std::wstring prim = SingleLineCollapsed(box.item.text);
                draw(prim + L"  " + ColorSecondaryLabel(prim, c.color),
                     clip_compact_format_.Get(),
                     D2D1::RectF(bx, card_r.top, right_lim, card_r.bottom),
                     palette.text);
            } else {
                const wchar_t* pfx = nullptr;
                if (is_masked) pfx = L"\uE72E";
                else if (c.kind == L"files" || c.sub == L"path") pfx = L"\uE8B7";
                else if (is_code) pfx = L"\uE943";
                else if (c.sub == L"url" || !c.url.empty()) pfx = L"\uE71B";
                if (pfx && has_fluent_font_) {
                    draw(pfx, fluent_icon_11_.Get(),
                         D2D1::RectF(bx, card_r.top, bx + 13.0f, card_r.bottom),
                         palette.secondary);
                    bx += 17.0f;
                }
                const std::wstring line = SingleLineCollapsed(
                    (!c.url_title.empty() && !is_masked) ? c.url_title
                                                         : box.item.text);
                draw(line, clip_compact_format_.Get(),
                     D2D1::RectF(bx, card_r.top, right_lim, card_r.bottom),
                     c.missing ? palette.danger : palette.text);
            }
        } else {
            // ---- Standard Polymorphic Card View ----
            const float hdr_top = card_r.top + pad_top;
            const float hdr_bot = hdr_top + 16.0f;

            // Right micro-header cluster: Pin + #1..#9 + RelativeTime
            // (Hidden cleanly when card is hovered -> zero body reflow!)
            float hdr_right_lim = content_right;
            if (!hovered) {
                const std::wstring rel_t =
                    (is_hub ? L"百宝箱"
                            : FormatRelativeTime(c.time_ms, frame_now_ticks));
                if (!rel_t.empty()) {
                    float tw = 0.0f;
                    CachedLayout(meta_format_.Get(), rel_t, 120.0f, 16.0f, &tw);
                    const float rw = std::ceil(tw + 2.0f);
                    draw(rel_t, meta_format_.Get(),
                         D2D1::RectF(hdr_right_lim - rw, hdr_top, hdr_right_lim,
                                     hdr_bot),
                         palette.tertiary);
                    hdr_right_lim -= (rw + 6.0f);
                }
                if (box.quick_slot > 0) {
                    const std::wstring sl =
                        L"#" + std::to_wstring(box.quick_slot);
                    D2D1_COLOR_F sc = palette.tertiary;
                    sc.a *= 0.68f;
                    draw(sl, clip_slot_format_.Get(),
                         D2D1::RectF(hdr_right_lim - 20.0f, hdr_top,
                                     hdr_right_lim, hdr_bot),
                         sc);
                    hdr_right_lim -= 24.0f;
                }
                if (c.pinned) {
                    draw(has_fluent_font_ ? L"\uE718" : L"★",
                         has_fluent_font_ ? fluent_icon_10_.Get()
                                          : meta_small_format_.Get(),
                         D2D1::RectF(hdr_right_lim - 13.0f, hdr_top,
                                     hdr_right_lim, hdr_bot),
                         palette.accent_fg);
                    hdr_right_lim -= 16.0f;
                }
            } else {
                // Leave room in header only (never in body!) for floating overlay
                hdr_right_lim -= 118.0f;
            }

            // Left micro-header cluster: 12x12 SourceAppIcon + SemanticBadge + OCR + Note + MetaText
            float hx = content_left;
            if (style_.show_source && !c.app_path.empty()) {
                if (ID2D1Bitmap* ico = AppIcon(c.app_path)) {
                    target_->DrawBitmap(
                        ico,
                        D2D1::RectF(hx, hdr_top + 2.0f, hx + 12.0f,
                                    hdr_top + 14.0f),
                        1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    hx += 17.0f;
                }
            }

            const std::wstring sem = SemanticBadgeFor(box.item);
            if (!sem.empty() && hx + 24.0f < hdr_right_lim) {
                float sw = 0.0f;
                CachedLayout(meta_small_format_.Get(), sem, 120.0f, 16.0f, &sw);
                const float pill_w =
                    std::min(hdr_right_lim - hx, std::ceil(sw + 9.0f));
                const D2D1_RECT_F pr =
                    D2D1::RectF(hx, hdr_top + 0.5f, hx + pill_w, hdr_bot - 0.5f);
                brush->SetColor(palette.surface);
                target_->FillRoundedRectangle(D2D1::RoundedRect(pr, 3.0f, 3.0f),
                                              brush);
                draw(sem, meta_small_format_.Get(), pr,
                     is_masked ? palette.gold : palette.secondary);
                hx += pill_w + 5.0f;
            }

            if (is_image_card && HasMeaningfulOcrPreview(c.ocr) &&
                hx + 26.0f < hdr_right_lim) {
                const D2D1_RECT_F or_r =
                    D2D1::RectF(hx, hdr_top + 0.5f, hx + 26.0f, hdr_bot - 0.5f);
                brush->SetColor(palette.surface);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(or_r, 3.0f, 3.0f), brush);
                draw(L"OCR", meta_small_format_.Get(), or_r, palette.secondary);
                hx += 31.0f;
            }

            if (!c.note.empty() && hx + 28.0f < hdr_right_lim) {
                float nw = 0.0f;
                CachedLayout(meta_small_format_.Get(), c.note, 112.0f, 16.0f,
                             &nw);
                const float pill_w = std::min(
                    {116.0f, hdr_right_lim - hx, std::ceil(nw + 10.0f)});
                const D2D1_RECT_F nr =
                    D2D1::RectF(hx, hdr_top + 0.5f, hx + pill_w, hdr_bot - 0.5f);
                D2D1_COLOR_F nbg = palette.accent;
                nbg.a = dark_ ? 0.16f : 0.09f;
                brush->SetColor(nbg);
                target_->FillRoundedRectangle(D2D1::RoundedRect(nr, 3.0f, 3.0f),
                                              brush);
                draw(c.note, meta_small_format_.Get(), nr, palette.accent_fg);
                hx += pill_w + 5.0f;
            }

            const std::wstring meta_txt = BuildDeskBoxMetaText(
                box.item, style_.show_source, box.single_image_path);
            if (!meta_txt.empty() && hx + 18.0f < hdr_right_lim) {
                draw(meta_txt, meta_format_.Get(),
                     D2D1::RectF(hx, hdr_top, hdr_right_lim, hdr_bot),
                     c.missing ? palette.danger : palette.tertiary);
            }

            // ---- Card Body Row (5 Polymorphic Templates) ----
            const float body_top = hdr_bot + 4.0f;
            const float pad_bot = compact_den ? 6.0f : 8.0f;
            const float body_bot = card_r.bottom - pad_bot;

            if (is_image_card) {
                // Template 1: Full-Width Hero Image Banner
                const bool has_caption =
                    !box.single_image_path.empty() ||
                    (!query_.empty() && HasMeaningfulOcrPreview(c.ocr));
                const float well_bot =
                    has_caption ? (body_bot - 17.0f) : body_bot;
                const D2D1_RECT_F well_r = D2D1::RectF(
                    content_left, body_top, content_right,
                    std::max(body_top + 36.0f, well_bot));
                brush->SetColor(palette.well_bg);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(well_r, 5.0f, 5.0f), brush);

                const std::wstring img_src =
                    !box.single_image_path.empty()
                        ? box.single_image_path
                        : (!c.image_file.empty() ? c.image_file : c.thumb_file);
                if (ID2D1Bitmap* bmp = Thumbnail(img_src, 420)) {
                    const D2D1_SIZE_F sz = bmp->GetSize();
                    const float aw = well_r.right - well_r.left - 4.0f;
                    const float ah = well_r.bottom - well_r.top - 4.0f;
                    float w = aw, h = ah;
                    if (sz.width > 0 && sz.height > 0) {
                        const float sc =
                            std::min(aw / sz.width, ah / sz.height);
                        w = sz.width * sc;
                        h = sz.height * sc;
                    }
                    const D2D1_RECT_F dst = D2D1::RectF(
                        well_r.left + (well_r.right - well_r.left - w) * 0.5f,
                        well_r.top + (well_r.bottom - well_r.top - h) * 0.5f,
                        well_r.left + (well_r.right - well_r.left + w) * 0.5f,
                        well_r.top + (well_r.bottom - well_r.top + h) * 0.5f);
                    target_->DrawBitmap(bmp, dst, 1.0f,
                                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else if (has_fluent_font_) {
                    draw(L"\uEB9F", fluent_icon_12_.Get(), well_r,
                         palette.tertiary);
                }
                brush->SetColor(palette.well_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(well_r, 5.0f, 5.0f), brush, 0.9f);

                if (has_caption) {
                    const std::wstring cap =
                        !box.single_image_path.empty()
                            ? LeafNameOf(box.single_image_path)
                            : SingleLineCollapsed(c.ocr);
                    draw(cap, meta_format_.Get(),
                         D2D1::RectF(content_left, well_r.bottom + 2.0f,
                                     content_right, body_bot + 1.0f),
                         palette.secondary);
                }
            } else if (is_color) {
                // Template 2: Color Swatch Card Body
                const D2D1_RECT_F sw_r = D2D1::RectF(
                    content_left, body_top + 0.5f, content_left + 22.0f,
                    body_top + 22.5f);
                DrawCheckerboard(target_.Get(), brush, sw_r, dark_);
                brush->SetColor(ParseHexColor(c.color));
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(sw_r, 5.0f, 5.0f), brush);
                brush->SetColor(palette.well_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(sw_r, 5.0f, 5.0f), brush, 0.9f);

                const std::wstring prim = SingleLineCollapsed(box.item.text);
                float pw = 0.0f;
                CachedLayout(clip_color_bold_format_.Get(), prim, 180.0f, 23.0f,
                             &pw);
                const float px = sw_r.right + 8.0f;
                draw(prim, clip_color_bold_format_.Get(),
                     D2D1::RectF(px, body_top, px + pw + 4.0f, body_top + 23.0f),
                     palette.text);
                const std::wstring sec = ColorSecondaryLabel(prim, c.color);
                if (px + pw + 12.0f < content_right) {
                    draw(sec, meta_format_.Get(),
                         D2D1::RectF(px + pw + 10.0f, body_top, content_right,
                                     body_top + 23.0f),
                         palette.tertiary);
                }
            } else if (is_code) {
                // Template 3: Recessed Monospace Code Well
                const D2D1_RECT_F well_r =
                    D2D1::RectF(content_left, body_top, content_right, body_bot);
                brush->SetColor(palette.well_bg);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(well_r, 4.5f, 4.5f), brush);
                brush->SetColor(palette.well_stroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(well_r, 4.5f, 4.5f), brush, 0.9f);

                const std::wstring& code_str =
                    !box.item.text.empty() ? box.item.text : c.preview;
                const D2D1_RECT_F code_box = D2D1::RectF(
                    well_r.left + 8.0f, well_r.top + 5.0f,
                    well_r.right - 8.0f, well_r.bottom - 5.0f);
                if (!code_str.empty() && clip_code_format_ &&
                    code_box.right > code_box.left &&
                    code_box.bottom > code_box.top) {
                    ComPtr<IDWriteTextLayout> layout;
                    LayoutCacheKey hkey;
                    hkey.format = clip_code_format_.Get();
                    hkey.w_q = static_cast<int32_t>(
                        std::lround((code_box.right - code_box.left) * 4.0f));
                    hkey.h_q = static_cast<int32_t>(
                        std::lround((code_box.bottom - code_box.top) * 4.0f));
                    hkey.text = code_str + (dark_ ? L"\x02D" : L"\x02L") + query_;
                    const auto hit = clip_hl_cache_.find(hkey);
                    if (hit != clip_hl_cache_.end()) {
                        layout = hit->second;
                    } else if (SUCCEEDED(dwrite_->CreateTextLayout(
                                   code_str.c_str(),
                                   static_cast<UINT32>(code_str.size()),
                                   clip_code_format_.Get(),
                                   static_cast<float>(hkey.w_q) * 0.25f,
                                   static_cast<float>(hkey.h_q) * 0.25f,
                                   &layout))) {
                        ApplyCodeSyntaxHighlights(
                            layout.Get(), code_str, syn_kw_brush_.Get(),
                            syn_str_brush_.Get(), syn_cmt_brush_.Get(),
                            syn_num_brush_.Get(), syn_pre_brush_.Get());
                        if (!query_.empty() && hi_brush) {
                            ApplyQueryHighlights(layout.Get(), code_str, query_,
                                                 hi_brush.Get());
                        }
                        if (clip_hl_cache_.size() >= 192) clip_hl_cache_.clear();
                        clip_hl_cache_.emplace(std::move(hkey), layout);
                    }
                    if (layout) {
                        brush->SetColor(palette.text);
                        target_->DrawTextLayout(
                            D2D1::Point2F(code_box.left, code_box.top),
                            layout.Get(), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }
            } else {
                // Template 4 & 5: Standard Text / Link (with UrlSubtitle) / Files / Hub
                float tx = content_left;
                const wchar_t* pfx = nullptr;
                if (is_masked) pfx = L"\uE72E";
                else if (c.kind == L"files" || c.sub == L"path") pfx = L"\uE8B7";
                if (pfx && has_fluent_font_) {
                    draw(pfx, fluent_icon_11_.Get(),
                         D2D1::RectF(tx, body_top + 1.0f, tx + 13.0f,
                                     body_top + 17.0f),
                         is_masked ? palette.gold : palette.secondary);
                    tx += 17.0f;
                }

                const bool is_url = !is_masked &&
                                    (c.sub == L"url" || !c.url.empty());
                const bool has_url_title = is_url && !c.url_title.empty();
                std::wstring shown_text =
                    has_url_title
                        ? c.url_title
                        : (is_url ? FormatReadableUrl(
                                        !c.url.empty() ? c.url : box.item.text,
                                        96)
                                  : box.item.text);

                const int max_lines = compact_den ? 1 : (relaxed_den ? 4 : 2);
                const float txt_bot =
                    has_url_title ? (body_bot - 16.0f) : body_bot;
                const float avail_w = std::max(40.0f, content_right - tx);
                const float avail_h =
                    std::min(max_lines * 17.0f + 2.0f,
                             std::max(16.0f, txt_bot - body_top + 2.0f));

                IDWriteTextFormat* row_fmt =
                    (is_hub && (c.sub == L"symbol" || c.sub == L"kaomoji") &&
                     clip_hub_symbol_format_)
                        ? clip_hub_symbol_format_.Get()
                        : clip_format_.Get();

                if (!shown_text.empty() && row_fmt) {
                    ComPtr<IDWriteTextLayout> layout;
                    if (query_.empty()) {
                        layout = CachedLayout(row_fmt, shown_text, avail_w,
                                              avail_h);
                    } else if (hi_brush) {
                        LayoutCacheKey hkey;
                        hkey.format = row_fmt;
                        hkey.w_q =
                            static_cast<int32_t>(std::lround(avail_w * 4.0f));
                        hkey.h_q =
                            static_cast<int32_t>(std::lround(avail_h * 4.0f));
                        hkey.text = shown_text + L"\x01" + query_;
                        const auto hit = clip_hl_cache_.find(hkey);
                        if (hit != clip_hl_cache_.end()) {
                            layout = hit->second;
                        } else if (SUCCEEDED(dwrite_->CreateTextLayout(
                                       shown_text.c_str(),
                                       static_cast<UINT32>(shown_text.size()),
                                       row_fmt,
                                       static_cast<float>(hkey.w_q) * 0.25f,
                                       static_cast<float>(hkey.h_q) * 0.25f,
                                       &layout))) {
                            ApplyQueryHighlights(layout.Get(), shown_text,
                                                 query_, hi_brush.Get());
                            if (clip_hl_cache_.size() >= 192) {
                                clip_hl_cache_.clear();
                            }
                            clip_hl_cache_.emplace(std::move(hkey), layout);
                        }
                    }
                    if (layout) {
                        brush->SetColor(c.missing ? palette.danger
                                                  : palette.text);
                        target_->DrawTextLayout(D2D1::Point2F(tx, body_top),
                                                layout.Get(), brush,
                                                D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                }

                if (has_url_title) {
                    const std::wstring sub_url = FormatReadableUrl(
                        !c.url.empty() ? c.url : box.item.text, 84);
                    draw(sub_url, meta_format_.Get(),
                         D2D1::RectF(tx, body_bot - 15.0f, content_right,
                                     body_bot + 1.0f),
                         palette.tertiary);
                }
            }
        }

        // ---- DeskBox Floating Hover Quick-Action Strip (Zero Reflow!) ----
        if (hovered) {
            const std::wstring qa_glyph =
                QuickActionGlyphFor(box.item, is_image_card);
            int btn_cnt = 3 + (!is_hub ? 1 : 0) + (!qa_glyph.empty() ? 1 : 0);
            const float strip_w = btn_cnt * 22.0f + (btn_cnt - 1) * 1.0f + 2.0f;
            const float strip_r = card_r.right - (compact_view ? 5.0f : 6.0f);
            const float strip_l = strip_r - strip_w;
            const float strip_t =
                compact_view ? (card_cy - 12.0f) : (card_r.top + 3.0f);
            const D2D1_RECT_F pill =
                D2D1::RectF(strip_l, strip_t, strip_r, strip_t + 24.0f);

            brush->SetColor(palette.overlay_bg);
            target_->FillRoundedRectangle(D2D1::RoundedRect(pill, 4.5f, 4.5f),
                                          brush);
            brush->SetColor(palette.overlay_stroke);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(pill, 4.5f, 4.5f),
                                          brush, 1.0f);

            const bool just_copied =
                !just_copied_id_.empty() && (c.id == just_copied_id_);

            auto paint_ov_btn = [&](int hit_kind, const wchar_t* glyph,
                                    const wchar_t* fb,
                                    const D2D1_COLOR_F& tint,
                                    bool active_tint) {
                for (const HitBox& hb : hits_) {
                    if (hb.kind != hit_kind) continue;
                    const bool bh = (hot_ == hit_kind);
                    if (bh) {
                        D2D1_COLOR_F hbg =
                            (hit_kind == kHitDeleteBase + box.index)
                                ? palette.danger
                                : palette.hover;
                        if (hit_kind == kHitDeleteBase + box.index) {
                            hbg.a = dark_ ? 0.22f : 0.13f;
                        }
                        brush->SetColor(hbg);
                        target_->FillRoundedRectangle(
                            D2D1::RoundedRect(hb.rect, 3.5f, 3.5f), brush);
                    }
                    const D2D1_COLOR_F fg =
                        active_tint
                            ? tint
                            : (bh ? ((hit_kind == kHitDeleteBase + box.index)
                                         ? palette.danger
                                         : palette.text)
                                  : palette.secondary);
                    draw(has_fluent_font_ ? glyph : fb,
                         has_fluent_font_ ? fluent_icon_10_.Get()
                                          : meta_small_format_.Get(),
                         hb.rect, fg);
                    break;
                }
            };

            if (!qa_glyph.empty()) {
                paint_ov_btn(kHitQuickActBase + box.index, qa_glyph.c_str(),
                             L"↗", palette.accent_fg, false);
            }
            paint_ov_btn(kHitPreviewBase + box.index, L"\uE70F", L"✎",
                         palette.accent_fg, false);
            paint_ov_btn(kHitCopyBase + box.index,
                         just_copied ? L"\uE73E" : L"\uE8C8",
                         just_copied ? L"✓" : L"⧉", palette.success,
                         just_copied);
            paint_ov_btn(kHitPinBase + box.index, L"\uE718", L"★",
                         palette.accent_fg, c.pinned);
            if (!is_hub) {
                paint_ov_btn(kHitDeleteBase + box.index, L"\uE74D", L"✕",
                             palette.danger, false);
            }
        }
    }

    target_->PopAxisAlignedClip();

    // ---- 5. Thin Fluent Interactive Scrollbar ----
    if (scrollbar_thumb_.bottom > scrollbar_thumb_.top) {
        const bool sb_hot = (hot_ == kHitScrollbar) || dragging_scrollbar_;
        D2D1_RECT_F thumb = scrollbar_thumb_;
        if (sb_hot) {
            thumb.left -= 1.0f;
            thumb.right += 0.5f;
        }
        brush->SetColor(sb_hot
                            ? palette.accent
                            : (dark_ ? D2D1::ColorF(0xFFFFFF, 0.24f)
                                     : D2D1::ColorF(0x000000, 0.20f)));
        target_->FillRoundedRectangle(D2D1::RoundedRect(thumb, 2.0f, 2.0f),
                                      brush);
    }

    // ---- 6. Row 3: DeskBox Multi-Select Bottom Action Bar ----
    if (multi_select_mode_) {
        const float mbar_bot = kShadowMargin + card_height_ - 8.0f;
        const float mbar_top = mbar_bot - kClipboardMultiBar;
        const D2D1_RECT_F mbar = D2D1::RectF(left, mbar_top, right, mbar_bot);
        brush->SetColor(palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(mbar, 6.0f, 6.0f),
                                      brush);
        brush->SetColor(palette.card_stroke);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(mbar, 6.0f, 6.0f),
                                      brush, 1.0f);

        draw(L"已选 " + std::to_wstring(multi_count_) + L" 项",
             clip_tab_active_format_.Get(),
             D2D1::RectF(left + 8.0f, mbar_top, left + 92.0f, mbar_bot),
             palette.text);

        const bool has_sel = (multi_count_ > 0);
        for (const HitBox& hb : hits_) {
            const bool bh = (hot_ == hb.kind);
            if (hb.kind == kHitMultiMerge) {
                if (bh && has_sel) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                }
                D2D1_COLOR_F fg =
                    has_sel ? palette.accent_fg : palette.tertiary;
                if (has_fluent_font_) {
                    draw(L"\uE8C8", fluent_icon_10_.Get(),
                         D2D1::RectF(hb.rect.left + 4.0f, hb.rect.top,
                                     hb.rect.left + 18.0f, hb.rect.bottom),
                         fg);
                    draw(L"合并复制", clip_tab_active_format_.Get(),
                         D2D1::RectF(hb.rect.left + 18.0f, hb.rect.top,
                                     hb.rect.right - 2.0f, hb.rect.bottom),
                         fg);
                } else {
                    draw(L"合并复制", clip_tab_active_format_.Get(), hb.rect,
                         fg);
                }
            } else if (hb.kind == kHitMultiMergeOpts) {
                if (bh && has_sel) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 4.0f, 4.0f), brush);
                }
                draw(has_fluent_font_ ? L"\uE70D" : L"▾",
                     has_fluent_font_ ? fluent_icon_10_.Get()
                                      : meta_small_format_.Get(),
                     hb.rect, has_sel ? palette.secondary : palette.tertiary);
            } else if (hb.kind == kHitMultiEnqueue ||
                       hb.kind == kHitMultiPin ||
                       hb.kind == kHitMultiDelete ||
                       hb.kind == kHitMultiExit) {
                const bool en = has_sel || (hb.kind == kHitMultiExit);
                if (bh && en) {
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                }
                const wchar_t* gl = L"\uE711";
                const wchar_t* fb = L"✕";
                if (hb.kind == kHitMultiEnqueue) { gl = L"\uE8B5"; fb = L"队"; }
                else if (hb.kind == kHitMultiPin) { gl = L"\uE718"; fb = L"★"; }
                else if (hb.kind == kHitMultiDelete) { gl = L"\uE74D"; fb = L"删"; }
                const D2D1_COLOR_F fg =
                    !en ? palette.tertiary
                        : ((bh && hb.kind == kHitMultiDelete)
                               ? palette.danger
                               : (bh ? palette.text : palette.secondary));
                draw(has_fluent_font_ ? gl : fb,
                     has_fluent_font_ ? fluent_icon_11_.Get()
                                      : meta_small_format_.Get(),
                     hb.rect, fg);
            }
        }
    }
}

void CandidateWindow::Paint() {
    if (!hwnd_) return;
    if (!EnsureTargets(window_width_, window_height_)) return;

    const Palette palette = PaletteFor(dark_);
    const float top = kShadowMargin;
    const float bottom = kShadowMargin + card_height_;
    const float radius = clipboard_ ? kClipWindowRadius : kCardRadius;
    const D2D1_ROUNDED_RECT card = D2D1::RoundedRect(
        D2D1::RectF(kShadowMargin, top, kShadowMargin + card_width_, bottom),
        radius, radius);

    int cached_bg = -1;
    for (int bi = 0; bi < 4; ++bi) {
        if (backdrops_[bi].bitmap && backdrops_[bi].w == active_width_ &&
            backdrops_[bi].h == active_height_ &&
            backdrops_[bi].dpi == dpi_ && backdrops_[bi].dark == dark_ &&
            backdrops_[bi].is_clip == clipboard_) {
            cached_bg = bi;
            break;
        }
    }

    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    const D2D1_RECT_F active_clip =
        D2D1::RectF(0.0f, 0.0f, window_width_, window_height_);
    target_->PushAxisAlignedClip(active_clip, D2D1_ANTIALIAS_MODE_ALIASED);
    target_->Clear(D2D1::ColorF(0, 0.0f));

    if (!brush_) {
        target_->CreateSolidColorBrush(D2D1::ColorF(0x000000), &brush_);
    }
    ID2D1SolidColorBrush* brush = brush_.Get();
    if (!brush) {
        target_->PopAxisAlignedClip();
        target_->EndDraw();
        return;
    }
    if (!round_stroke_) round_stroke_ = MakeRoundStroke(d2d_.Get());

    if (cached_bg >= 0) {
        const D2D1_RECT_F bmp_dst =
            D2D1::RectF(0.0f, 0.0f,
                        static_cast<float>(active_width_) / Scale(),
                        static_cast<float>(active_height_) / Scale());
        target_->DrawBitmap(backdrops_[cached_bg].bitmap.Get(), bmp_dst, 1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    } else {
        for (int i = 3; i >= 1; --i) {
            const float spread = static_cast<float>(i) * 2.9f;
            const float dy = static_cast<float>(i) * 1.7f;
            brush->SetColor(D2D1::ColorF(0x000000, dark_ ? 0.072f : 0.044f));
            D2D1_ROUNDED_RECT shadow = card;
            shadow.rect.left -= spread;
            shadow.rect.right += spread;
            shadow.rect.top -= spread * 0.45f - dy * 0.5f;
            shadow.rect.bottom += spread * 0.85f + dy;
            shadow.radiusX += spread * 0.45f;
            shadow.radiusY += spread * 0.45f;
            target_->FillRoundedRectangle(shadow, brush);
        }

        brush->SetColor(clipboard_ ? palette.win_base : palette.card);
        target_->FillRoundedRectangle(card, brush);
        D2D1_ROUNDED_RECT card_border = card;
        card_border.rect.left += 0.5f;
        card_border.rect.top += 0.5f;
        card_border.rect.right -= 0.5f;
        card_border.rect.bottom -= 0.5f;
        brush->SetColor(palette.border);
        target_->DrawRoundedRectangle(card_border, brush, 1.0f);

        ComPtr<ID2D1Bitmap> snap;
        const D2D1_BITMAP_PROPERTIES bprops = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_PREMULTIPLIED),
            static_cast<float>(dpi_), static_cast<float>(dpi_));
        if (SUCCEEDED(target_->CreateBitmap(
                D2D1::SizeU(active_width_, active_height_), bprops, &snap))) {
            const D2D1_RECT_U src_rect =
                D2D1::RectU(0, 0, active_width_, active_height_);
            const D2D1_POINT_2U dst_pt = D2D1::Point2U(0, 0);
            if (SUCCEEDED(snap->CopyFromRenderTarget(&dst_pt, target_.Get(),
                                                     &src_rect))) {
                CardBackdrop& slot = backdrops_[backdrop_next_];
                backdrop_next_ = (backdrop_next_ + 1) & 3;
                slot.w = active_width_;
                slot.h = active_height_;
                slot.dpi = dpi_;
                slot.dark = dark_;
                slot.is_clip = clipboard_;
                slot.bitmap = std::move(snap);
            }
        }
    }

    if (clipboard_) {
        PaintClipboard(brush);
    } else {
        if (badge_) {
            D2D1_ROUNDED_RECT chip = D2D1::RoundedRect(chip_rect_, 7.0f, 7.0f);
            brush->SetColor(palette.accent);
            target_->FillRoundedRectangle(chip, brush);
            const wchar_t* badge_str = chinese_ ? L"中" : L"英";
            if (chip_format_) {
                brush->SetColor(palette.accent_text);
                target_->DrawText(badge_str, 1, chip_format_.Get(), chip_rect_,
                                  brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        if (!badge_ && !url_ && preedit_layout_ && preedit_height_ > 0.0f) {
            const float px = kShadowMargin + 10.0f;
            const float py = top + 2.0f;
            if (editing_preedit_) {
                const D2D1_RECT_F pre_bg = D2D1::RectF(
                    kShadowMargin + 5.0f, top + 2.0f,
                    kShadowMargin + card_width_ - 5.0f,
                    top + preedit_height_ + 1.5f);
                D2D1_COLOR_F pfill = palette.accent;
                pfill.a = dark_ ? 0.16f : 0.085f;
                brush->SetColor(pfill);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(pre_bg, 5.5f, 5.5f), brush);
                D2D1_COLOR_F pstroke = palette.accent;
                pstroke.a = dark_ ? 0.42f : 0.28f;
                brush->SetColor(pstroke);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(pre_bg, 5.5f, 5.5f), brush, 0.9f);
            }
            const D2D1_RECT_F pre_clip = D2D1::RectF(
                kShadowMargin + 8.0f, top + 1.0f,
                kShadowMargin + card_width_ - 8.0f,
                top + preedit_height_ + 2.0f);
            target_->PushAxisAlignedClip(pre_clip,
                                         D2D1_ANTIALIAS_MODE_ALIASED);
            brush->SetColor(palette.text);
            const float draw_py =
                preedit_wrapped_ ? (py + 2.0f - preedit_scroll_y_) : py;
            target_->DrawTextLayout(
                D2D1::Point2F(px - preedit_scroll_x_, draw_py),
                preedit_layout_.Get(), brush);
            if (preedit_caret_x_ >= 0.0f) {
                const float cx =
                    std::clamp(px + preedit_caret_x_ - preedit_scroll_x_,
                               pre_clip.left + 1.2f, pre_clip.right - 1.2f);
                const float half_w = editing_preedit_ ? 1.15f : 0.7f;
                D2D1_RECT_F caret_bar{};
                if (preedit_wrapped_) {
                    const float cy_top = draw_py + preedit_caret_y_ +
                                         (editing_preedit_ ? 1.2f : 2.2f);
                    const float cy_bot =
                        draw_py + preedit_caret_y_ + preedit_caret_h_ -
                        (editing_preedit_ ? 1.2f : 2.2f);
                    caret_bar = D2D1::RectF(cx - half_w, cy_top, cx + half_w,
                                            std::max(cy_top + 8.0f, cy_bot));
                } else {
                    caret_bar = D2D1::RectF(
                        cx - half_w, py + (editing_preedit_ ? 2.8f : 4.2f),
                        cx + half_w,
                        py + preedit_height_ -
                            (editing_preedit_ ? 2.8f : 4.2f));
                }
                D2D1_COLOR_F cc = palette.accent;
                if (!editing_preedit_) cc.a = dark_ ? 0.42f : 0.36f;
                brush->SetColor(cc);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(caret_bar, half_w, half_w), brush);
            }
            target_->PopAxisAlignedClip();
            const float sep_y = std::floor(top + preedit_height_ + 2.0f) + 0.5f;
            brush->SetColor(palette.border);
            target_->DrawLine(
                D2D1::Point2F(kShadowMargin + 8.0f, sep_y),
                D2D1::Point2F(kShadowMargin + card_width_ - 8.0f, sep_y),
                brush, 0.75f);
        }

        for (size_t i = 0; i < items_.size(); ++i) {
            const ItemBox& box = items_[i];
            const bool is_selected = selected_ == static_cast<int>(i);
            const bool is_hot = hot_ == static_cast<int>(i);
            if (is_selected) {
                D2D1_COLOR_F fill = palette.accent;
                fill.a = editing_preedit_ ? (dark_ ? 0.10f : 0.055f)
                                          : (dark_ ? 0.24f : 0.13f);
                brush->SetColor(fill);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(box.rect, 6.5f, 6.5f), brush);
                if (editing_preedit_) {
                    D2D1_COLOR_F outline = palette.accent;
                    outline.a = dark_ ? 0.30f : 0.20f;
                    brush->SetColor(outline);
                    target_->DrawRoundedRectangle(
                        D2D1::RoundedRect(box.rect, 6.5f, 6.5f), brush, 0.85f);
                } else if (vertical_) {
                    brush->SetColor(palette.accent);
                    const D2D1_RECT_F bar = D2D1::RectF(
                        box.rect.left + 2.0f, box.rect.top + 5.5f,
                        box.rect.left + 5.0f, box.rect.bottom - 5.5f);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(bar, 1.5f, 1.5f), brush);
                }
            } else if (is_hot) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(box.rect, 6.5f, 6.5f), brush);
            }

            float x = box.rect.left + (vertical_ ? 10.0f : 7.0f);
            const float text_width = box.text_width;
            const float label_width = box.label_width;
            if (!box.item.label.empty()) {
                if (url_) {
                    const float pill_w = label_width + 12.0f;
                    const float cy = (box.rect.top + box.rect.bottom) * 0.5f;
                    const D2D1_RECT_F pill =
                        D2D1::RectF(x, cy - 10.0f, x + pill_w, cy + 10.0f);
                    D2D1_COLOR_F pf = palette.accent;
                    pf.a = dark_ ? 0.22f : 0.13f;
                    brush->SetColor(pf);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(pill, 5.0f, 5.0f), brush);
                    if (label_format_) {
                        brush->SetColor(palette.accent_fg);
                        target_->DrawText(
                            box.item.label.c_str(),
                            static_cast<UINT32>(box.item.label.size()),
                            label_format_.Get(), pill, brush,
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                    x += pill_w + 7.0f;
                } else {
                    brush->SetColor(is_selected ? palette.accent_fg
                                                : palette.secondary);
                    if (box.label_layout) {
                        target_->DrawTextLayout(D2D1::Point2F(x, box.rect.top),
                                                box.label_layout.Get(), brush);
                    } else if (label_format_) {
                        target_->DrawText(
                            box.item.label.c_str(),
                            static_cast<UINT32>(box.item.label.size()),
                            label_format_.Get(),
                            D2D1::RectF(x, box.rect.top, x + label_width,
                                        box.rect.bottom),
                            brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                    x += label_width + 4.0f;
                }
            }
            IDWriteTextLayout* body_layout = box.text_layout.Get();
            ComPtr<IDWriteTextLayout> diff_layout;
            if (!badge_ && !url_ && i > 0 && !items_[0].item.text.empty() &&
                box.item.text.size() >= 2 &&
                box.item.text.size() == items_[0].item.text.size() &&
                box.item.text != items_[0].item.text && dwrite_ &&
                text_format_) {
                const std::wstring& ref = items_[0].item.text;
                const std::wstring& cur = box.item.text;
                bool has_shared_cjk = false;
                bool has_diff = false;
                for (size_t ci = 0; ci < cur.size(); ++ci) {
                    if (cur[ci] == ref[ci]) {
                        if (cur[ci] >= 0x2E80) has_shared_cjk = true;
                    } else {
                        has_diff = true;
                    }
                }
                if (has_shared_cjk && has_diff) {
                    if (!hi_brush_) {
                        target_->CreateSolidColorBrush(palette.accent_fg,
                                                       &hi_brush_);
                        clip_hl_cache_.clear();
                        cand_diff_cache_.clear();
                    } else {
                        hi_brush_->SetColor(palette.accent_fg);
                    }
                    if (hi_brush_) {
                        IDWriteTextFormat* tf = nullptr;
                        if (box.wrapped_text) {
                            tf = (is_selected && text_bold_wrap_format_)
                                     ? text_bold_wrap_format_.Get()
                                     : text_wrap_format_.Get();
                        }
                        if (!tf) {
                            tf = (is_selected && text_bold_format_)
                                     ? text_bold_format_.Get()
                                     : text_format_.Get();
                        }
                        const float box_h =
                            std::max(16.0f, box.rect.bottom - box.rect.top);
                        const float max_w =
                            std::max(48.0f, box.text_width +
                                                (box.wrapped_text ? 2.0f : 8.0f));
                        LayoutCacheKey dkey;
                        dkey.format = tf;
                        dkey.w_q =
                            static_cast<int32_t>(std::lround(max_w * 4.0f));
                        dkey.h_q =
                            static_cast<int32_t>(std::lround(box_h * 4.0f));
                        dkey.text.reserve(cur.size() + 1 + ref.size());
                        dkey.text.append(cur);
                        dkey.text.push_back(box.wrapped_text ? L'\x02' : L'\x01');
                        dkey.text.append(ref);
                        const auto dit = cand_diff_cache_.find(dkey);
                        if (dit != cand_diff_cache_.end()) {
                            diff_layout = dit->second;
                        } else if (SUCCEEDED(dwrite_->CreateTextLayout(
                                       cur.c_str(),
                                       static_cast<UINT32>(cur.size()), tf,
                                       static_cast<float>(dkey.w_q) * 0.25f,
                                       static_cast<float>(dkey.h_q) * 0.25f,
                                       &diff_layout))) {
                            for (size_t ci = 0; ci < cur.size(); ++ci) {
                                if (cur[ci] != ref[ci]) {
                                    const DWRITE_TEXT_RANGE rng{
                                        static_cast<UINT32>(ci), 1u};
                                    diff_layout->SetFontWeight(
                                        DWRITE_FONT_WEIGHT_SEMI_BOLD, rng);
                                    diff_layout->SetDrawingEffect(
                                        hi_brush_.Get(), rng);
                                }
                            }
                            if (cand_diff_cache_.size() >= 256) {
                                cand_diff_cache_.clear();
                            }
                            cand_diff_cache_.emplace(std::move(dkey),
                                                     diff_layout);
                        }
                        if (diff_layout) body_layout = diff_layout.Get();
                    }
                }
            }
            if (body_layout) {
                brush->SetColor(palette.text);
                target_->DrawTextLayout(D2D1::Point2F(x, box.rect.top),
                                        body_layout, brush);
            }
            if (!box.item.comment.empty() && box.comment_layout) {
                brush->SetColor(palette.secondary);
                target_->DrawTextLayout(
                    D2D1::Point2F(x + text_width + 6.0f, box.rect.top),
                    box.comment_layout.Get(), brush);
            }
        }

        if (!hits_.empty()) {
            brush->SetColor(palette.border);
            if (vertical_ || arrows_in_footer_) {
                const float divider_y =
                    std::floor(hits_.front().rect.top - 4.0f) + 0.5f;
                target_->DrawLine(
                    D2D1::Point2F(kShadowMargin + 10.0f, divider_y),
                    D2D1::Point2F(kShadowMargin + card_width_ - 10.0f,
                                  divider_y),
                    brush, 1.0f);
            } else {
                const float divider_x =
                    std::floor(hits_.front().rect.left - 4.0f) + 0.5f;
                const float div_top = hits_.front().rect.top + 3.5f;
                const float div_bot = hits_.front().rect.bottom - 3.5f;
                target_->DrawLine(D2D1::Point2F(divider_x, div_top),
                                  D2D1::Point2F(divider_x,
                                                std::max(div_top + 4.0f, div_bot)),
                                  brush, 1.0f);
            }
            for (const HitBox& hit : hits_) {
                const bool hot = hot_ == hit.kind;
                if (hot) {
                    const D2D1_RECT_F pill = D2D1::RectF(
                        hit.rect.left + 1.0f, hit.rect.top + 2.0f,
                        hit.rect.right - 1.0f, hit.rect.bottom - 2.0f);
                    brush->SetColor(palette.hover);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(pill, 5.0f, 5.0f), brush);
                }
                brush->SetColor(hot ? palette.accent_fg : palette.secondary);
                const float cx = (hit.rect.left + hit.rect.right) / 2.0f;
                const float cy = (hit.rect.top + hit.rect.bottom) / 2.0f;
                const float sign = hit.kind == -2 ? -1.0f : 1.0f;
                const float w = 3.0f;
                target_->DrawLine(D2D1::Point2F(cx - w * sign, cy - 4.2f),
                                  D2D1::Point2F(cx + w * sign, cy), brush,
                                  1.65f, round_stroke_.Get());
                target_->DrawLine(D2D1::Point2F(cx + w * sign, cy),
                                  D2D1::Point2F(cx - w * sign, cy + 4.2f),
                                  brush, 1.65f, round_stroke_.Get());
            }
        }
    }

    target_->PopAxisAlignedClip();
    const HRESULT hr = target_->EndDraw();
    if (FAILED(hr)) {
        thumbnails_.clear();
        app_icons_.clear();
        clip_hl_cache_.clear();
        cand_diff_cache_.clear();
        for (auto& b : backdrops_) {
            b.w = b.h = b.dpi = 0;
            b.bitmap.Reset();
        }
        ResetSyntaxBrushes();
        brush_.Reset();
        hi_brush_.Reset();
        target_.Reset();
        bound_dc_ = nullptr;
        bound_w_ = bound_h_ = bound_dpi_ = 0;
        return;
    }

    POINT destination{origin_x_, origin_y_};
    SIZE window_size{static_cast<LONG>(active_width_),
                     static_cast<LONG>(active_height_)};
    POINT source{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &destination, &window_size, memory_dc_,
                        &source, 0, &blend, ULW_ALPHA);
}

int CandidateWindow::HitTest(int x, int y) const {
    if (url_) return kHitNone;
    const float scale = Scale();
    const D2D1_POINT_2F point{static_cast<float>(x) / scale,
                              static_cast<float>(y) / scale};
    auto inside = [&](const D2D1_RECT_F& rect) {
        return point.x >= rect.left && point.x <= rect.right &&
               point.y >= rect.top && point.y <= rect.bottom;
    };
    if (clipboard_) {
        for (const HitBox& hit : hits_) {
            if (inside(hit.rect)) return hit.kind;
        }
        if (!preview_open_ && inside(list_viewport_rect_)) {
            for (const ItemBox& item : items_) {
                if (inside(item.rect)) return item.index;
            }
        }
        return kHitNone;
    }
    if (badge_ && inside(chip_rect_)) return -100;
    for (const HitBox& hit : hits_) {
        if (inside(hit.rect)) return hit.kind;
    }
    for (size_t i = 0; i < items_.size(); ++i) {
        if (inside(items_[i].rect)) return static_cast<int>(i);
    }
    return kHitNone;
}

void CandidateWindow::UpdateHover(int hit, float dip_x) {
    (void)dip_x;
    if (hot_ == hit) return;
    hot_ = hit;
    Paint();
}

void CandidateWindow::Hide() {
    if (!hwnd_) return;
    if (badge_timer_) {
        KillTimer(hwnd_, kBadgeTimer);
        badge_timer_ = 0;
    }
    if (toast_timer_) {
        KillTimer(hwnd_, kToastTimer);
        toast_timer_ = 0;
    }
    if (copied_timer_) {
        KillTimer(hwnd_, kCopiedTimer);
        copied_timer_ = 0;
    }
    if (dragging_window_ || dragging_scrollbar_ || dragging_tabs_) {
        dragging_window_ = false;
        dragging_scrollbar_ = false;
        dragging_tabs_ = false;
        ReleaseCapture();
    }
    toast_text_.clear();
    just_copied_id_.clear();
    ignore_next_lbutton_up_ = false;
    suppress_next_tab_click_ = false;
    visible_ = false;
    badge_ = false;
    url_ = false;
    clipboard_ = false;
    standalone_focus_ = false;
    preview_open_ = false;
    user_dragged_ = false;
    SetFocusableMode(false);
    hot_ = kHitNone;
    ShowWindow(hwnd_, SW_HIDE);
}

LRESULT CALLBACK CandidateWindow::WndProc(HWND hwnd, UINT message,
                                          WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* self = reinterpret_cast<CandidateWindow*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->HandleMessage(hwnd, message, wparam, lparam);
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT CandidateWindow::HandleMessage(HWND hwnd, UINT message, WPARAM wparam,
                                       LPARAM lparam) {
    switch (message) {
        case WM_MOUSEACTIVATE:
            return standalone_focus_ ? MA_ACTIVATE : MA_NOACTIVATE;
        case WM_ACTIVATE:
            if (standalone_focus_ && visible_ && clipboard_ &&
                LOWORD(wparam) == WA_INACTIVE && !suppress_deactivate_close_ &&
                GetTickCount64() - clipboard_opened_tick_ >= 280) {
                if (delegate_) delegate_->OnClipboardClose();
                return 0;
            }
            break;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (visible_ && clipboard_ && delegate_) {
                const UINT vk = static_cast<UINT>(wparam);
                if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
                    vk == VK_LWIN || vk == VK_RWIN) {
                    return 0;
                }
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                const bool non_char =
                    ctrl || alt || vk == VK_ESCAPE || vk == VK_BACK ||
                    vk == VK_DELETE || vk == VK_RETURN || vk == VK_TAB ||
                    vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT ||
                    vk == VK_RIGHT || vk == VK_PRIOR || vk == VK_NEXT ||
                    vk == VK_HOME || vk == VK_END || vk == VK_F2 || vk == VK_F4;
                if (non_char) {
                    delegate_->OnClipboardStandaloneKey(vk, 0, ctrl, shift,
                                                        alt);
                    return 0;
                }
            }
            break;
        }
        case WM_SYSCHAR:
            if (visible_ && clipboard_) return 0;
            break;
        case WM_CHAR: {
            if (visible_ && clipboard_ && delegate_) {
                const wchar_t ch = static_cast<wchar_t>(wparam);
                if (ch >= 0x20 && ch != 0x7F) {
                    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                    if (!ctrl && !alt) {
                        delegate_->OnClipboardStandaloneKey(0, ch, ctrl, shift,
                                                            alt);
                        return 0;
                    }
                }
            }
            break;
        }
        case WM_MOUSEMOVE: {
            if (dragging_window_) {
                POINT cur{};
                GetCursorPos(&cur);
                origin_x_ =
                    drag_start_origin_.x + (cur.x - drag_start_cursor_.x);
                origin_y_ =
                    drag_start_origin_.y + (cur.y - drag_start_cursor_.y);
                user_dragged_ = true;
                SetWindowPos(hwnd_, nullptr, origin_x_, origin_y_, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            if (dragging_tabs_) {
                const float dip_x =
                    static_cast<float>(GET_X_LPARAM(lparam)) / Scale();
                const float dx = dip_x - tab_drag_start_x_;
                if (std::fabs(dx) >= 5.0f) {
                    suppress_next_tab_click_ = true;
                }
                if (suppress_next_tab_click_) {
                    tab_scroll_x_ = std::clamp(tab_drag_start_scroll_ - dx,
                                               0.0f, tab_max_scroll_x_);
                    LayoutClipboard();
                    Paint();
                }
                return 0;
            }
            if (dragging_scrollbar_ && delegate_ && !items_.empty()) {
                const float py =
                    static_cast<float>(GET_Y_LPARAM(lparam)) / Scale();
                const float track_h =
                    scrollbar_track_.bottom - scrollbar_track_.top;
                const float thumb_h =
                    scrollbar_thumb_.bottom - scrollbar_thumb_.top;
                const float usable = std::max(1.0f, track_h - thumb_h);
                const float ratio = std::clamp(
                    (py - scroll_drag_offset_ - scrollbar_track_.top) / usable,
                    0.0f, 1.0f);
                const int full_vis =
                    rendered_full_count_.load(std::memory_order_relaxed);
                const int max_first = std::max(
                    0, static_cast<int>(raw_items_.size()) - full_vis);
                delegate_->OnClipboardScrollTo(
                    static_cast<int>(std::lround(ratio * max_first)));
                return 0;
            }
            if (clipboard_ && !mouse_moved_since_open_) {
                POINT cur{};
                GetCursorPos(&cur);
                if (std::abs(cur.x - open_cursor_screen_.x) <= 2 &&
                    std::abs(cur.y - open_cursor_screen_.y) <= 2) {
                    return 0;
                }
                mouse_moved_since_open_ = true;
            }
            const int px = GET_X_LPARAM(lparam);
            const int py = GET_Y_LPARAM(lparam);
            const int hit = HitTest(px, py);
            UpdateHover(hit, static_cast<float>(px) / Scale());
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (!dragging_window_ && !dragging_scrollbar_ && !dragging_tabs_) {
                UpdateHover(kHitNone, 99999.0f);
            }
            return 0;
        case WM_SETCURSOR: {
            POINT point{};
            GetCursorPos(&point);
            ScreenToClient(hwnd_, &point);
            const int hit = HitTest(point.x, point.y);
            LPCWSTR cursor = IDC_ARROW;
            if (clipboard_) {
                if (hit == kHitSearchBox) cursor = IDC_IBEAM;
                else if (hit != kHitNone) cursor = IDC_HAND;
            } else if (hit >= -2 || hit == -100) {
                cursor = IDC_HAND;
            }
            SetCursor(LoadCursorW(nullptr, cursor));
            return TRUE;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            if (visible_ && delegate_) {
                const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                RECT bounds{};
                GetWindowRect(hwnd_, &bounds);
                if (PtInRect(&bounds, point)) {
                    POINT client_pt = point;
                    ScreenToClient(hwnd_, &client_pt);
                    const float dip_x =
                        static_cast<float>(client_pt.x) / Scale();
                    const float dip_y =
                        static_cast<float>(client_pt.y) / Scale();
                    const int raw = GET_WHEEL_DELTA_WPARAM(wparam);

                    // Horizontal wheel/scroll on DeskBox SelectorBar tab strip!
                    if (clipboard_ && !preview_open_ && !search_open_ &&
                        tab_max_scroll_x_ > 0.5f &&
                        dip_x >= tab_strip_rect_.left &&
                        dip_x <= tab_strip_rect_.right &&
                        dip_y >= tab_strip_rect_.top &&
                        dip_y <= tab_strip_rect_.bottom) {
                        const float delta =
                            (message == WM_MOUSEHWHEEL)
                                ? static_cast<float>(raw) * 0.45f
                                : static_cast<float>(-raw) * 0.45f;
                        tab_scroll_x_ = std::clamp(tab_scroll_x_ + delta, 0.0f,
                                                   tab_max_scroll_x_);
                        LayoutClipboard();
                        UpdateHover(HitTest(client_pt.x, client_pt.y), dip_x);
                        Paint();
                        return 0;
                    }
                    if (message == WM_MOUSEHWHEEL) return 0;

                    if (wheel_delta_ != 0 && (wheel_delta_ > 0) != (raw > 0)) {
                        wheel_delta_ = 0;
                    }
                    wheel_delta_ += raw;
                    const int notches = wheel_delta_ / WHEEL_DELTA;
                    if (notches != 0) {
                        wheel_delta_ -= notches * WHEEL_DELTA;
                        if (clipboard_) {
                            if (preview_open_) {
                                ScrollClipboardPreview(-notches * 3);
                            } else {
                                delegate_->OnClipboardScrolled(
                                    -notches * kClipboardWheelRows);
                                UpdateHover(HitTest(client_pt.x, client_pt.y),
                                            dip_x);
                            }
                        } else if (!badge_ && !url_) {
                            delegate_->OnPageRequested(notches > 0 ? -1 : 1);
                        }
                    }
                    return 0;
                }
            }
            break;
        case WM_LBUTTONDOWN: {
            if (clipboard_ && visible_) {
                const int lx = GET_X_LPARAM(lparam);
                const int ly = GET_Y_LPARAM(lparam);
                const float dip_x = static_cast<float>(lx) / Scale();
                const float dip_y = static_cast<float>(ly) / Scale();
                const int hit = HitTest(lx, ly);

                if (!preview_open_ && !search_open_ &&
                    tab_max_scroll_x_ > 0.5f &&
                    dip_x >= tab_strip_rect_.left &&
                    dip_x <= tab_strip_rect_.right &&
                    dip_y >= tab_strip_rect_.top &&
                    dip_y <= tab_strip_rect_.bottom) {
                    dragging_tabs_ = true;
                    suppress_next_tab_click_ = false;
                    tab_drag_start_x_ = dip_x;
                    tab_drag_start_scroll_ = tab_scroll_x_;
                    SetCapture(hwnd_);
                    return 0;
                }

                if (hit == kHitScrollbar && delegate_ && !items_.empty()) {
                    if (dip_y >= scrollbar_thumb_.top &&
                        dip_y <= scrollbar_thumb_.bottom) {
                        scroll_drag_offset_ = dip_y - scrollbar_thumb_.top;
                    } else {
                        scroll_drag_offset_ =
                            (scrollbar_thumb_.bottom - scrollbar_thumb_.top) /
                            2.0f;
                        const float track_h =
                            scrollbar_track_.bottom - scrollbar_track_.top;
                        const float thumb_h =
                            scrollbar_thumb_.bottom - scrollbar_thumb_.top;
                        const float ratio = std::clamp(
                            (dip_y - scroll_drag_offset_ -
                             scrollbar_track_.top) /
                                std::max(1.0f, track_h - thumb_h),
                            0.0f, 1.0f);
                        const int full_vis = rendered_full_count_.load(
                            std::memory_order_relaxed);
                        const int max_first = std::max(
                            0,
                            static_cast<int>(raw_items_.size()) - full_vis);
                        delegate_->OnClipboardScrollTo(
                            static_cast<int>(std::lround(ratio * max_first)));
                    }
                    dragging_scrollbar_ = true;
                    SetCapture(hwnd_);
                    Paint();
                    return 0;
                }
                if (hit == kHitNone &&
                    dip_y <= kShadowMargin + kClipboardTopChrome + 2.0f) {
                    GetCursorPos(&drag_start_cursor_);
                    drag_start_origin_ = {origin_x_, origin_y_};
                    dragging_window_ = true;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            if (!clipboard_ || !delegate_ || preview_open_) return 0;
            const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            if (hit >= 0 && hit < kHitPinBase) {
                ignore_next_lbutton_up_ = true;
                delegate_->OnClipboardClicked(hit, (wparam & MK_CONTROL) != 0,
                                              (wparam & MK_SHIFT) != 0, true);
            }
            return 0;
        }
        case WM_MBUTTONUP: {
            if (!clipboard_ || !delegate_ || preview_open_) return 0;
            const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            if (hit >= 0 && hit < kHitPinBase) {
                delegate_->OnClipboardClicked(hit, false, true, false);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (!delegate_) return 0;
            const int rx = GET_X_LPARAM(lparam);
            const int ry = GET_Y_LPARAM(lparam);
            const int hit = HitTest(rx, ry);
            POINT screen{rx, ry};
            ClientToScreen(hwnd_, &screen);
            if (!clipboard_) {
                if (!badge_ && !url_ && hit >= 0 &&
                    static_cast<size_t>(hit) < items_.size()) {
                    delegate_->OnCandidateContext(hit, screen);
                }
                return 0;
            }
            suppress_deactivate_close_ = true;
            if (preview_open_) {
                delegate_->OnClipboardContext(preview_index_, screen);
            } else if (hit >= 0 && hit < kHitPinBase) {
                delegate_->OnClipboardContext(hit, screen);
            } else if (hit >= kHitPinBase && hit < kHitTabBase) {
                int base = kHitPinBase;
                if (hit >= kHitQuickActBase) base = kHitQuickActBase;
                else if (hit >= kHitCopyBase) base = kHitCopyBase;
                else if (hit >= kHitPreviewBase) base = kHitPreviewBase;
                else if (hit >= kHitDeleteBase) base = kHitDeleteBase;
                delegate_->OnClipboardContext(hit - base, screen);
            } else {
                delegate_->OnClipboardContextEmpty(screen);
            }
            suppress_deactivate_close_ = false;
            return 0;
        }
        case WM_LBUTTONUP: {
            if (dragging_tabs_) {
                const bool was_pan = suppress_next_tab_click_;
                dragging_tabs_ = false;
                suppress_next_tab_click_ = false;
                ReleaseCapture();
                if (was_pan) return 0;
            }
            if (dragging_window_ || dragging_scrollbar_) {
                const bool was_sb = dragging_scrollbar_;
                dragging_window_ = false;
                dragging_scrollbar_ = false;
                ReleaseCapture();
                if (was_sb) Paint();
                return 0;
            }
            if (ignore_next_lbutton_up_) {
                ignore_next_lbutton_up_ = false;
                return 0;
            }
            const int lx = GET_X_LPARAM(lparam);
            const int ly = GET_Y_LPARAM(lparam);
            const int hit = HitTest(lx, ly);
            if (clipboard_) {
                if (!delegate_) return 0;
                const bool shift = (wparam & MK_SHIFT) != 0;
                const bool ctrl = (wparam & MK_CONTROL) != 0;

                if (hit >= 0 && hit < kHitPinBase) {
                    delegate_->OnClipboardClicked(hit, ctrl, shift, false);
                } else if (hit >= kHitPinBase && hit < kHitDeleteBase) {
                    delegate_->OnClipboardPin(hit - kHitPinBase);
                } else if (hit >= kHitDeleteBase && hit < kHitPreviewBase) {
                    delegate_->OnClipboardDelete(hit - kHitDeleteBase);
                } else if (hit >= kHitPreviewBase && hit < kHitCopyBase) {
                    delegate_->OnClipboardPreview(hit - kHitPreviewBase);
                } else if (hit >= kHitCopyBase && hit < kHitQuickActBase) {
                    delegate_->OnClipboardCopy(hit - kHitCopyBase, shift);
                } else if (hit >= kHitQuickActBase && hit < kHitTabBase) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardQuickAction(hit - kHitQuickActBase);
                    suppress_deactivate_close_ = false;
                } else if (hit >= kHitTabBase &&
                           hit < kHitTabBase + kClipTabCount) {
                    delegate_->OnClipboardFilter(hit - kHitTabBase);
                } else if (hit >= kHitHubCatBase &&
                           hit < kHitHubCatBase + kHubCatCount) {
                    delegate_->OnClipboardHubCategory(hit - kHitHubCatBase);
                } else if (hit == kHitClose) {
                    delegate_->OnClipboardClose();
                } else if (hit == kHitOpenSearch) {
                    delegate_->OnClipboardToggleSearch(true);
                } else if (hit == kHitCloseSearch) {
                    delegate_->OnClipboardToggleSearch(false);
                } else if (hit == kHitClearQuery) {
                    delegate_->OnClipboardClearQuery();
                } else if (hit == kHitSearchBox) {
                    FocusPopup();
                    delegate_->OnClipboardSearchBoxClicked();
                } else if (hit == kHitCreateNew) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardCreateNew();
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitToggleLayout) {
                    delegate_->OnClipboardToggleLayout();
                } else if (hit == kHitToggleQueue) {
                    delegate_->OnClipboardTogglePasteQueue();
                } else if (hit == kHitQueueNext) {
                    delegate_->OnClipboardQueueNext(shift);
                } else if (hit == kHitQueueSkip) {
                    delegate_->OnClipboardQueueSkip();
                } else if (hit == kHitQueueStop) {
                    delegate_->OnClipboardQueueStop();
                } else if (hit == kHitUndo) {
                    delegate_->OnClipboardUndo();
                } else if (hit == kHitTogglePause || hit == kHitResumeBanner) {
                    delegate_->OnClipboardTogglePause();
                } else if (hit == kHitClearUnpinned) {
                    delegate_->OnClipboardClearUnpinned();
                } else if (hit == kHitOpenSettings) {
                    delegate_->OnClipboardOpenSettings();
                } else if (hit == kHitMultiMerge || hit == kHitMultiMergeOpts) {
                    POINT anchor{lx, ly};
                    ClientToScreen(hwnd_, &anchor);
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardMultiMergeCopy(
                        hit == kHitMultiMergeOpts, anchor);
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitMultiEnqueue) {
                    delegate_->OnClipboardMultiEnqueue();
                } else if (hit == kHitMultiPin) {
                    delegate_->OnClipboardMultiPin();
                } else if (hit == kHitMultiDelete) {
                    delegate_->OnClipboardMultiDelete();
                } else if (hit == kHitMultiExit) {
                    delegate_->OnClipboardMultiExit();
                } else if (hit == kHitPreviewBack) {
                    CloseClipboardPreview();
                } else if (hit == kHitPreviewRevealSecret) {
                    preview_secret_revealed_ = !preview_secret_revealed_;
                    Paint();
                } else if (hit == kHitPreviewPin) {
                    delegate_->OnClipboardPin(preview_index_);
                } else if (hit == kHitPreviewNote || hit == kHitPreviewEdit) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardInspectorEdit(
                        preview_index_, hit == kHitPreviewNote);
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitInsightPaste) {
                    const std::wstring paste_val = preview_insight_.paste_value;
                    if (!paste_val.empty()) {
                        delegate_->OnClipboardPasteText(paste_val, ctrl);
                    }
                } else if (hit >= kHitColorChip0 && hit <= kHitColorChip2) {
                    const std::wstring chip =
                        preview_insight_.color_chips[hit - kHitColorChip0];
                    if (!chip.empty()) {
                        delegate_->OnClipboardPasteText(chip, true);
                    }
                } else if (hit >= kHitPreviewAct0 && hit <= kHitPreviewAct2) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardPreviewAction(preview_index_,
                                                        hit - kHitPreviewAct0);
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitPreviewAct3) {
                    POINT anchor{lx, ly};
                    for (const HitBox& hb : hits_) {
                        if (hb.kind == kHitPreviewAct3) {
                            anchor.x =
                                static_cast<LONG>(hb.rect.left * Scale());
                            anchor.y =
                                static_cast<LONG>(hb.rect.bottom * Scale());
                            break;
                        }
                    }
                    ClientToScreen(hwnd_, &anchor);
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardInspectorMore(preview_index_, anchor);
                    suppress_deactivate_close_ = false;
                }
                return 0;
            }
            if (hit >= 0 && delegate_) delegate_->OnCandidatePicked(hit);
            else if (hit == -2 && delegate_) delegate_->OnPageRequested(-1);
            else if (hit == -1 && delegate_) delegate_->OnPageRequested(1);
            else if (hit == -100 && delegate_ && !badge_) {
                delegate_->OnModeToggled();
            }
            return 0;
        }
        case WM_DROPFILES: {
            if (!clipboard_ || !delegate_) {
                DragFinish(reinterpret_cast<HDROP>(wparam));
                return 0;
            }
            const auto drop = reinterpret_cast<HDROP>(wparam);
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> paths;
            for (UINT i = 0; i < count; ++i) {
                const UINT length = DragQueryFileW(drop, i, nullptr, 0);
                if (!length) continue;
                std::wstring path(length + 1, L'\0');
                if (!DragQueryFileW(drop, i, path.data(), length + 1)) continue;
                path.resize(length);
                paths.push_back(std::move(path));
            }
            DragFinish(drop);
            delegate_->OnClipboardFilesDropped(paths);
            return 0;
        }
        case WM_TIMER:
            if (wparam == kBadgeTimer) {
                KillTimer(hwnd_, kBadgeTimer);
                badge_timer_ = 0;
                Hide();
            } else if (wparam == kToastTimer) {
                KillTimer(hwnd_, kToastTimer);
                toast_timer_ = 0;
                toast_text_.clear();
                if (visible_ && clipboard_) Paint();
            } else if (wparam == kCopiedTimer) {
                KillTimer(hwnd_, kCopiedTimer);
                copied_timer_ = 0;
                just_copied_id_.clear();
                if (visible_ && clipboard_) Paint();
            }
            return 0;
        case WM_DPICHANGED: {
            dpi_ = HIWORD(wparam);
            caret_cache_valid_ = false;
            thumbnails_.clear();
            app_icons_.clear();
            if (!visible_) return 0;
            if (clipboard_) {
                LayoutClipboard();
                Paint();
            } else {
                ShowAt(caret_);
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

}  // namespace pimewin
