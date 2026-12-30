#include "ui/candidate_window.h"

#include <d2d1helper.h>
#include <imm.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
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
constexpr float kCardRadius = 11.0f;
constexpr float kShadowMargin = 14.0f;
constexpr float kChipWidth = 32.0f;
constexpr float kChipHeight = 26.0f;
constexpr float kArrowWidth = 24.0f;
constexpr float kItemGap = 4.0f;
constexpr float kMinVerticalWidth = 172.0f;
constexpr float kMaxUrlWidth = 560.0f;

// Clipboard & Content Hub workspace geometry (DIPs).
constexpr float kClipboardSplitWidth = 692.0f;
constexpr float kClipboardCompactWidth = 428.0f;
constexpr float kClipboardMasterRightOffset = 368.0f;
constexpr float kClipboardInspectorLeftOffset = 378.0f;
constexpr float kClipboardMinSplitBodyHeight = 332.0f;
constexpr float kClipboardHeader = 42.0f;
constexpr float kClipboardTabs = 30.0f;
constexpr float kClipboardHubBar = 26.0f;
constexpr float kClipboardFooter = 26.0f;
constexpr float kClipboardPauseBanner = 22.0f;
constexpr float kPreviewBodyHeight = 286.0f;
constexpr float kPreviewActionsHeight = 36.0f;
constexpr int kClipboardWheelRows = 3;
constexpr size_t kMaxCachedThumbnails = 72;

// Hit kinds. Items use their absolute list index [0 .. 999].
constexpr int kHitNone = -1000;
constexpr int kHitPinBase = 10000;
constexpr int kHitDeleteBase = 20000;
constexpr int kHitPreviewBase = 30000;
constexpr int kHitTabBase = 40000;      // 40000 .. 40007
constexpr int kHitHubCatBase = 40020;   // 40020 .. 40024
constexpr int kHitClose = 40100;
constexpr int kHitClearQuery = 40101;
constexpr int kHitTogglePause = 40102;
constexpr int kHitClearUnpinned = 40103;
constexpr int kHitOpenSettings = 40104;
constexpr int kHitSearchBox = 40105;
constexpr int kHitScrollbar = 40106;
constexpr int kHitToggleDigitMode = 40107;
constexpr int kHitCreateNew = 40108;
constexpr int kHitToggleLayout = 40109;
constexpr int kHitUndo = 40110;

constexpr int kHitPreviewBack = 40200;
constexpr int kHitPreviewAct0 = 40201;  // Paste
constexpr int kHitPreviewAct1 = 40202;  // Plain paste / OCR
constexpr int kHitPreviewAct2 = 40203;  // Copy
constexpr int kHitPreviewAct3 = 40204;  // Primary extra / More menu
constexpr int kHitInspectorNote = 40210;
constexpr int kHitInspectorEdit = 40211;
constexpr int kHitInspectorPin = 40212;
constexpr int kHitInsightPaste = 40215;
constexpr int kHitColorChip0 = 40220;
constexpr int kHitColorChip1 = 40221;
constexpr int kHitColorChip2 = 40222;

constexpr wchar_t kClipboardTabsText[kClipTabCount][8] = {
    L"全部", L"文本", L"代码", L"图片", L"链接", L"文件", L"收藏", L"百宝箱"};
constexpr int kHubCatCount = 5;
constexpr wchar_t kHubCatsText[kHubCatCount][8] = {
    L"全部", L"动态模板", L"常用短语", L"精选符号", L"颜文字"};
constexpr float kPi = 3.1415926535f;

float ClipboardRowHeight(uint32_t density) {
    if (density == 0) return 38.0f;
    if (density == 2) return 80.0f;
    return 62.0f;
}

int ClipboardMaxRows(uint32_t density) {
    if (density == 0) return 9;
    if (density == 2) return 5;
    return 6;
}

uint32_t ClipboardPreviewLines(uint32_t density) {
    if (density == 0) return 1;
    if (density == 2) return 3;
    return 2;
}

struct Palette {
    D2D1_COLOR_F card;
    D2D1_COLOR_F surface;
    D2D1_COLOR_F code_surface;
    D2D1_COLOR_F border;
    D2D1_COLOR_F text;
    D2D1_COLOR_F secondary;
    D2D1_COLOR_F accent;
    D2D1_COLOR_F accent_text;
    D2D1_COLOR_F hover;
    D2D1_COLOR_F gold;
    D2D1_COLOR_F danger;
    D2D1_COLOR_F success;
};

Palette PaletteFor(bool dark) {
    Palette p{};
    if (dark) {
        p.card = D2D1::ColorF(0x1E2026, 0.988f);
        p.surface = D2D1::ColorF(0xFFFFFF, 0.055f);
        p.code_surface = D2D1::ColorF(0x14161B, 0.85f);
        p.border = D2D1::ColorF(0xFFFFFF, 0.11f);
        p.text = D2D1::ColorF(0xF3F4F7);
        p.secondary = D2D1::ColorF(0x9CA0AC);
        p.accent = D2D1::ColorF(0x5B95FF);
        p.accent_text = D2D1::ColorF(0xFFFFFF);
        p.hover = D2D1::ColorF(0xFFFFFF, 0.085f);
        p.gold = D2D1::ColorF(0xFFB74D);
        p.danger = D2D1::ColorF(0xFF6B7A);
        p.success = D2D1::ColorF(0x4ADE80);
    } else {
        p.card = D2D1::ColorF(0xFCFDFE, 0.992f);
        p.surface = D2D1::ColorF(0x0F172A, 0.042f);
        p.code_surface = D2D1::ColorF(0xF1F5F9, 0.92f);
        p.border = D2D1::ColorF(0x0F172A, 0.105f);
        p.text = D2D1::ColorF(0x181A20);
        p.secondary = D2D1::ColorF(0x646B7A);
        p.accent = D2D1::ColorF(0x2B68FF);
        p.accent_text = D2D1::ColorF(0xFFFFFF);
        p.hover = D2D1::ColorF(0x0F172A, 0.058f);
        p.gold = D2D1::ColorF(0xD97706);
        p.danger = D2D1::ColorF(0xDC3A4B);
        p.success = D2D1::ColorF(0x16A34A);
    }
    return p;
}

bool IsCodeEntry(const ClipMeta& clip, const std::wstring& tag) {
    if (clip.sub == L"code" || !clip.lang.empty()) return true;
    return tag == L"代码" || tag == L"C++" || tag == L"Python" ||
           tag == L"JS/TS" || tag == L"Rust" || tag == L"Go" ||
           tag == L"JSON" || tag == L"SQL" || tag == L"PowerShell" ||
           tag == L"Shell" || tag == L"HTML";
}

D2D1_COLOR_F TagColorFor(const std::wstring& tag, bool dark,
                         const Palette& palette) {
    if (tag == L"敏感") return dark ? D2D1::ColorF(0xFFB74D) : D2D1::ColorF(0xD97706);
    if (tag == L"验证码") return dark ? D2D1::ColorF(0x34D399) : D2D1::ColorF(0x059669);
    if (tag == L"算式" || tag == L"时间戳" || tag == L"IP") {
        return dark ? D2D1::ColorF(0x38BDF8) : D2D1::ColorF(0x0284C7);
    }
    if (tag == L"模板") return dark ? D2D1::ColorF(0xFBBF24) : D2D1::ColorF(0xB45309);
    if (tag == L"常用语") return dark ? D2D1::ColorF(0x818CF8) : D2D1::ColorF(0x4F46E5);
    if (tag == L"符号" || tag == L"颜文字") {
        return dark ? D2D1::ColorF(0xF472B6) : D2D1::ColorF(0xDB2777);
    }
    if (tag == L"代码" || tag == L"C++" || tag == L"Python" ||
        tag == L"JS/TS" || tag == L"Rust" || tag == L"Go" || tag == L"JSON" ||
        tag == L"SQL" || tag == L"PowerShell" || tag == L"Shell" ||
        tag == L"HTML") {
        return dark ? D2D1::ColorF(0xB388FF) : D2D1::ColorF(0x7C3AED);
    }
    if (tag == L"颜色") return dark ? D2D1::ColorF(0xF48FB1) : D2D1::ColorF(0xDB2777);
    if (tag == L"文件" || tag == L"路径") {
        return dark ? D2D1::ColorF(0x4DB6AC) : D2D1::ColorF(0x0D9488);
    }
    if (tag.rfind(L"图片", 0) == 0) {
        return dark ? D2D1::ColorF(0x4FC3F7) : D2D1::ColorF(0x0284C7);
    }
    if (tag == L"富文本") return dark ? D2D1::ColorF(0x9FA8DA) : D2D1::ColorF(0x4F46E5);
    if (tag == L"邮箱") return dark ? D2D1::ColorF(0x81C784) : D2D1::ColorF(0x16A34A);
    return palette.accent;
}

D2D1_COLOR_F ParseHexColor(const std::wstring& hex) {
    std::wstring body = hex;
    if (!body.empty() && body[0] == L'#') body.erase(0, 1);
    auto val = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return 0;
    };
    if (body.size() == 8) {
        const int a = val(body[0]) * 16 + val(body[1]);
        const int r = val(body[2]) * 16 + val(body[3]);
        const int g = val(body[4]) * 16 + val(body[5]);
        const int b = val(body[6]) * 16 + val(body[7]);
        return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, a / 255.f);
    }
    if (body.size() == 6) {
        const int r = val(body[0]) * 16 + val(body[1]);
        const int g = val(body[2]) * 16 + val(body[3]);
        const int b = val(body[4]) * 16 + val(body[5]);
        return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f);
    }
    return D2D1::ColorF(0xFFFFFF);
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
    // Civil date to serial day count (Howard Hinnant algorithm).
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

std::wstring FormatRelativeTime(uint64_t ms, uint64_t now_ticks = 0) {
    if (!ms) return {};
    const uint64_t then_ticks = ms * 10000ull + 116444736000000000ull;
    if (!now_ticks) now_ticks = CurrentFileTimeTicks();
    const int64_t seconds =
        now_ticks > then_ticks
            ? static_cast<int64_t>((now_ticks - then_ticks) / 10000000ull)
            : 0;
    if (seconds < 60) return L"刚刚";
    if (seconds < 3600) return std::to_wstring(seconds / 60) + L" 分钟前";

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
        if (seconds < 86400) return std::to_wstring(seconds / 3600) + L" 小时前";
        return L"较早";
    }
    wchar_t buf[32] = {};
    const int64_t day_diff = LocalDaySerial(now_st) - LocalDaySerial(then_st);
    if (day_diff <= 0) {
        swprintf_s(buf, L"今天 %02u:%02u", then_st.wHour, then_st.wMinute);
        return buf;
    }
    if (day_diff == 1) {
        swprintf_s(buf, L"昨天 %02u:%02u", then_st.wHour, then_st.wMinute);
        return buf;
    }
    if (day_diff == 2) {
        return L"前天";
    }
    if (then_st.wYear == now_st.wYear) {
        return std::to_wstring(then_st.wMonth) + L"月" +
               std::to_wstring(then_st.wDay) + L"日";
    }
    swprintf_s(buf, L"%04u-%02u-%02u", then_st.wYear, then_st.wMonth,
               then_st.wDay);
    return buf;
}

std::wstring FormatByteCount(uint64_t bytes) {
    if (!bytes) return {};
    if (bytes < 1024) return std::to_wstring(bytes) + L" B";
    wchar_t buffer[32] = {};
    if (bytes < 1024 * 1024) {
        swprintf_s(buffer, L"%.1f KB", bytes / 1024.0);
        return buffer;
    }
    swprintf_s(buffer, L"%.1f MB", bytes / (1024.0 * 1024.0));
    return buffer;
}

// ---- Direct2D vector icon primitives ---------------------------------------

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
                   const D2D1_COLOR_F& color, float width = 1.5f) {
    brush->SetColor(color);
    rt->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r),
                 brush, width, stroke);
    rt->DrawLine(D2D1::Point2F(cx + r, cy - r), D2D1::Point2F(cx - r, cy + r),
                 brush, width, stroke);
}

void DrawIconPlus(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                  ID2D1StrokeStyle* stroke, float cx, float cy, float r,
                  const D2D1_COLOR_F& color, float width = 1.5f) {
    brush->SetColor(color);
    rt->DrawLine(D2D1::Point2F(cx - r, cy), D2D1::Point2F(cx + r, cy), brush,
                 width, stroke);
    rt->DrawLine(D2D1::Point2F(cx, cy - r), D2D1::Point2F(cx, cy + r), brush,
                 width, stroke);
}

void DrawIconLayoutSplit(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                         ID2D1StrokeStyle* stroke, float cx, float cy,
                         bool split_active, const D2D1_COLOR_F& color) {
    brush->SetColor(color);
    const D2D1_RECT_F outer =
        D2D1::RectF(cx - 5.4f, cy - 4.2f, cx + 5.4f, cy + 4.2f);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(outer, 1.4f, 1.4f), brush, 1.25f,
                             stroke);
    if (split_active) {
        rt->DrawLine(D2D1::Point2F(cx + 0.4f, cy - 4.0f),
                     D2D1::Point2F(cx + 0.4f, cy + 4.0f), brush, 1.2f, stroke);
    } else {
        rt->DrawLine(D2D1::Point2F(cx - 3.2f, cy - 1.4f),
                     D2D1::Point2F(cx + 3.2f, cy - 1.4f), brush, 1.15f, stroke);
        rt->DrawLine(D2D1::Point2F(cx - 3.2f, cy + 1.4f),
                     D2D1::Point2F(cx + 3.2f, cy + 1.4f), brush, 1.15f, stroke);
    }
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

ComPtr<ID2D1PathGeometry> MakeEyeGeo(ID2D1Factory* d2d, float rx) {
    ComPtr<ID2D1PathGeometry> path;
    if (!d2d || FAILED(d2d->CreatePathGeometry(&path))) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(&sink))) return nullptr;
    const float ry = rx * 0.62f;
    sink->BeginFigure(D2D1::Point2F(-rx, 0.0f), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddQuadraticBezier(
        D2D1::QuadraticBezierSegment(D2D1::Point2F(0.0f, -ry * 1.6f),
                                     D2D1::Point2F(rx, 0.0f)));
    sink->AddQuadraticBezier(
        D2D1::QuadraticBezierSegment(D2D1::Point2F(0.0f, ry * 1.6f),
                                     D2D1::Point2F(-rx, 0.0f)));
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

void DrawIconStar(ID2D1PathGeometry* geo, ID2D1RenderTarget* rt,
                  ID2D1SolidColorBrush* brush, ID2D1StrokeStyle* stroke,
                  float cx, float cy, bool filled, const D2D1_COLOR_F& color) {
    if (!geo) return;
    brush->SetColor(color);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(cx, cy));
    if (filled) {
        rt->FillGeometry(geo, brush);
    } else {
        rt->DrawGeometry(geo, brush, 1.35f, stroke);
    }
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
}

void DrawIconEye(ID2D1PathGeometry* geo, ID2D1RenderTarget* rt,
                 ID2D1SolidColorBrush* brush, ID2D1StrokeStyle* stroke,
                 float cx, float cy, const D2D1_COLOR_F& color) {
    if (!geo) return;
    brush->SetColor(color);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(cx, cy));
    rt->DrawGeometry(geo, brush, 1.3f, stroke);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.9f, 1.9f), brush);
}

void DrawIconTrash(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                   ID2D1StrokeStyle* stroke, float cx, float cy,
                   const D2D1_COLOR_F& color) {
    brush->SetColor(color);
    rt->DrawLine(D2D1::Point2F(cx - 4.4f, cy - 3.0f),
                 D2D1::Point2F(cx + 4.4f, cy - 3.0f), brush, 1.2f, stroke);
    rt->DrawLine(D2D1::Point2F(cx - 1.7f, cy - 4.4f),
                 D2D1::Point2F(cx + 1.7f, cy - 4.4f), brush, 1.2f, stroke);
    rt->DrawRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(cx - 3.4f, cy - 2.6f, cx + 3.4f, cy + 4.4f), 1.2f, 1.2f),
        brush, 1.2f, stroke);
    rt->DrawLine(D2D1::Point2F(cx - 1.2f, cy - 0.6f),
                 D2D1::Point2F(cx - 1.2f, cy + 2.4f), brush, 1.1f, stroke);
    rt->DrawLine(D2D1::Point2F(cx + 1.2f, cy - 0.6f),
                 D2D1::Point2F(cx + 1.2f, cy + 2.4f), brush, 1.1f, stroke);
}

void DrawIconPausePlay(ID2D1PathGeometry* play_geo, ID2D1RenderTarget* rt,
                       ID2D1SolidColorBrush* brush, float cx, float cy,
                       bool paused, const D2D1_COLOR_F& color) {
    brush->SetColor(color);
    if (!paused) {
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(cx - 3.4f, cy - 4.0f, cx - 1.2f, cy + 4.0f), 0.9f,
                0.9f),
            brush);
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(cx + 1.2f, cy - 4.0f, cx + 3.4f, cy + 4.0f), 0.9f,
                0.9f),
            brush);
    } else if (play_geo) {
        rt->SetTransform(D2D1::Matrix3x2F::Translation(cx, cy));
        rt->FillGeometry(play_geo, brush);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }
}

void DrawIconGear(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                  ID2D1StrokeStyle* stroke, float cx, float cy,
                  const D2D1_COLOR_F& color) {
    brush->SetColor(color);
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.9f, 2.9f), brush,
                    1.25f);
    for (int i = 0; i < 6; ++i) {
        const float a = i * (kPi / 3.0f);
        rt->DrawLine(
            D2D1::Point2F(cx + std::cos(a) * 3.3f, cy + std::sin(a) * 3.3f),
            D2D1::Point2F(cx + std::cos(a) * 4.8f, cy + std::sin(a) * 4.8f),
            brush, 1.3f, stroke);
    }
}

void DrawIconFolder(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                    float cx, float cy, const D2D1_COLOR_F& color) {
    brush->SetColor(color);
    rt->DrawRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(cx - 6.0f, cy - 3.2f, cx + 6.0f, cy + 4.6f), 1.6f, 1.6f),
        brush, 1.25f);
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(cx - 6.0f, cy - 5.0f, cx - 0.8f, cy - 2.5f), 1.2f, 1.2f),
        brush);
}

void DrawCheckerboard(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                      const D2D1_RECT_F& area, bool dark) {
    rt->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_ALIASED);
    const D2D1_COLOR_F c1 =
        dark ? D2D1::ColorF(0x32343C) : D2D1::ColorF(0xEEF0F4);
    const D2D1_COLOR_F c2 =
        dark ? D2D1::ColorF(0x25272E) : D2D1::ColorF(0xDCE0E8);
    brush->SetColor(c1);
    rt->FillRectangle(area, brush);
    brush->SetColor(c2);
    constexpr float cell = 6.0f;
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
        // Line comment // or --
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
        // Block comment /* ... */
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
        // #directive or #comment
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
        // Decorator / attribute @name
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
        // Strings "...", '...', `...`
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
        // Numbers / Hex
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
        // Identifiers & Keywords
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
    inspector_body_layout_.Reset();
    inspector_layout_key_.clear();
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
    badge_timer_ = 0;
    toast_timer_ = 0;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    items_.clear();
    hits_.clear();
    inspector_hits_.clear();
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
    preedit_format_.Reset();
    preedit_layout_.Reset();
    label_format_.Reset();
    comment_format_.Reset();
    center_small_format_.Reset();
    chip_format_.Reset();
    clip_format_.Reset();
    clip_code_format_.Reset();
    clip_hub_symbol_format_.Reset();
    clip_search_format_.Reset();
    clip_tab_format_.Reset();
    preview_body_format_.Reset();
    preview_code_format_.Reset();
    meta_format_.Reset();
    meta_center_format_.Reset();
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
    if (!star_filled_geo_) star_filled_geo_ = MakeStarGeo(d2d_.Get(), 4.8f, true);
    if (!star_hollow_geo_) star_hollow_geo_ = MakeStarGeo(d2d_.Get(), 4.8f, false);
    if (!eye_geo_) eye_geo_ = MakeEyeGeo(d2d_.Get(), 5.2f);
    if (!play_tri_geo_) play_tri_geo_ = MakePlayTriGeo(d2d_.Get());
}

ComPtr<IDWriteTextLayout> CandidateWindow::CachedLayout(
    IDWriteTextFormat* format, const std::wstring& text, float max_w,
    float max_h, float* out_width) {
    if (!dwrite_ || !format || text.empty() || max_w <= 0.0f || max_h <= 0.0f) {
        if (out_width) *out_width = 0.0f;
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
        return it->second.layout;
    }
    ComPtr<IDWriteTextLayout> layout;
    const float q_w = static_cast<float>(key.w_q) * 0.25f;
    const float q_h = static_cast<float>(key.h_q) * 0.25f;
    if (FAILED(dwrite_->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, q_w, q_h,
            &layout))) {
        if (out_width) *out_width = 0.0f;
        return nullptr;
    }
    float width = 0.0f;
    DWRITE_TEXT_METRICS m{};
    if (SUCCEEDED(layout->GetMetrics(&m))) {
        width = m.widthIncludingTrailingWhitespace;
    }
    if (layout_cache_.size() >= 640) {
        layout_cache_.clear();
    }
    LayoutCacheEntry entry;
    entry.layout = layout;
    entry.width = width;
    layout_cache_.emplace(std::move(key), std::move(entry));
    if (out_width) *out_width = width;
    return layout;
}

void CandidateWindow::CreateFormats() {
    if (!dwrite_) return;
    layout_cache_.clear();
    clip_hl_cache_.clear();
    cand_diff_cache_.clear();
    inspector_body_layout_.Reset();
    inspector_layout_key_.clear();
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
    const float size = static_cast<float>(font_dip_);
    text_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", size,
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(text_format_.Get());
    text_bold_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", size,
                                   DWRITE_TEXT_ALIGNMENT_LEADING,
                                   DWRITE_FONT_WEIGHT_SEMI_BOLD);
    attach_ellipsis(text_bold_format_.Get());
    preedit_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                 std::max(12.0f, size * 0.86f),
                                 DWRITE_TEXT_ALIGNMENT_LEADING,
                                 DWRITE_FONT_WEIGHT_MEDIUM);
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
    clip_font_dip_ = std::clamp(size * 0.80f, 11.5f, 13.0f);
    clip_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                              clip_font_dip_, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (clip_format_) {
        clip_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        clip_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        attach_ellipsis(clip_format_.Get());
    }
    clip_code_format_ = MakeFormat(dwrite_.Get(), L"Consolas", 11.2f,
                                   DWRITE_TEXT_ALIGNMENT_LEADING);
    if (clip_code_format_) {
        clip_code_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        clip_code_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        attach_ellipsis(clip_code_format_.Get());
    }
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
                                     11.5f, DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(clip_search_format_.Get());
    clip_tab_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 10.8f,
                                  DWRITE_TEXT_ALIGNMENT_CENTER,
                                  DWRITE_FONT_WEIGHT_MEDIUM);
    preview_body_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                      std::clamp(size * 0.84f, 12.0f, 13.5f),
                                      DWRITE_TEXT_ALIGNMENT_LEADING);
    if (preview_body_format_) {
        preview_body_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        preview_body_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    preview_code_format_ = MakeFormat(dwrite_.Get(), L"Consolas", 11.5f,
                                      DWRITE_TEXT_ALIGNMENT_LEADING);
    if (preview_code_format_) {
        preview_code_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        preview_code_format_->SetParagraphAlignment(
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    }
    meta_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", 10.5f,
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    attach_ellipsis(meta_format_.Get());
    meta_center_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                     10.5f, DWRITE_TEXT_ALIGNMENT_CENTER,
                                     DWRITE_FONT_WEIGHT_MEDIUM);
    attach_ellipsis(meta_center_format_.Get());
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
    preedit_cursor_ = preedit_cursor;
    editing_preedit_ = editing_preedit;
    if (badge_timer_) {
        KillTimer(hwnd_, kBadgeTimer);
        badge_timer_ = 0;
    }

    raw_items_ = items;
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
    if (style_.split_layout && preview_open_) {
        preview_open_ = false;
    }
    if (visible_ && clipboard_) {
        LayoutClipboard();
        ClampOriginToMonitor();
        Paint();
    }
}

void CandidateWindow::SyncInspectorData() {
    inspector_valid_ = false;
    if (raw_items_.empty()) {
        inspector_cached_id_.clear();
        inspector_text_.clear();
        inspector_files_.clear();
        inspector_insight_ = {};
        inspector_body_layout_.Reset();
        inspector_layout_key_.clear();
        return;
    }
    if (inspected_index_ < 0 ||
        static_cast<size_t>(inspected_index_) >= raw_items_.size() ||
        !raw_items_[inspected_index_].clip_entry) {
        inspected_index_ = std::clamp(
            selected_, 0, static_cast<int>(raw_items_.size()) - 1);
    }
    if (inspected_index_ < 0 ||
        static_cast<size_t>(inspected_index_) >= raw_items_.size() ||
        !raw_items_[inspected_index_].clip_entry) {
        inspector_cached_id_.clear();
        inspector_text_.clear();
        inspector_files_.clear();
        inspector_insight_ = {};
        inspector_body_layout_.Reset();
        inspector_layout_key_.clear();
        return;
    }

    const ClipMeta& meta = raw_items_[inspected_index_].clip;
    inspector_meta_ = meta;
    inspector_valid_ = true;

    if (meta.id == inspector_cached_id_ &&
        meta.note == inspector_cached_note_ &&
        meta.ocr.size() == inspector_cached_ocr_len_ &&
        meta.bytes == inspector_cached_bytes_) {
        return;
    }

    inspector_cached_id_ = meta.id;
    inspector_cached_note_ = meta.note;
    inspector_cached_ocr_len_ = meta.ocr.size();
    inspector_cached_bytes_ = meta.bytes;
    inspector_scroll_ = 0.0f;
    inspector_max_scroll_ = 0.0f;
    inspector_body_layout_.Reset();
    inspector_layout_key_.clear();
    inspector_text_.clear();
    inspector_files_.clear();

    if (meta.kind == L"files") {
        ReadClipFilePaths(meta, &inspector_files_);
        ReadClipText(meta, &inspector_text_);
    } else if (meta.kind != L"image") {
        if (!ReadClipText(meta, &inspector_text_)) {
            inspector_text_ = meta.text.empty() ? meta.preview : meta.text;
        }
    }
    inspector_insight_ = EvaluateClipInsight(meta, inspector_text_);
}

void CandidateWindow::BuildInspectorHits(float insp_left, float insp_top,
                                         float insp_right, float insp_bottom) {
    inspector_hits_.clear();
    inspector_pane_left_ = insp_left;
    inspector_pane_rect_ =
        D2D1::RectF(insp_left, insp_top, insp_right, insp_bottom);
    if (!inspector_valid_) return;

    // Top mini-buttons in Inspector header: [备注] [编辑] [★]
    float rx = insp_right - 6.0f;
    const float hdr_top = insp_top + 6.0f;
    const float hdr_bottom = hdr_top + 20.0f;

    HitBox pin_btn;
    pin_btn.kind = kHitInspectorPin;
    pin_btn.rect = D2D1::RectF(rx - 22.0f, hdr_top, rx, hdr_bottom);
    inspector_hits_.push_back(pin_btn);
    rx -= 26.0f;

    if (inspector_meta_.kind != L"image") {
        HitBox edit_btn;
        edit_btn.kind = kHitInspectorEdit;
        edit_btn.rect = D2D1::RectF(rx - 36.0f, hdr_top, rx, hdr_bottom);
        inspector_hits_.push_back(edit_btn);
        rx -= 40.0f;
    }

    HitBox note_btn;
    note_btn.kind = kHitInspectorNote;
    note_btn.rect = D2D1::RectF(rx - 36.0f, hdr_top, rx, hdr_bottom);
    inspector_hits_.push_back(note_btn);

    // Smart Insight interactive chips/button
    float cur_y = insp_top + 30.0f;
    if (inspector_insight_.kind == ClipInsightKind::Color) {
        const float card_l = insp_left + 8.0f;
        const float card_r = insp_right - 8.0f;
        const float chip_top = cur_y + 30.0f;
        const float chip_gap = 5.0f;
        const float chip_w = ((card_r - card_l - 16.0f) - chip_gap * 2.0f) / 3.0f;
        const int cids[3] = {kHitColorChip0, kHitColorChip1, kHitColorChip2};
        for (int i = 0; i < 3; ++i) {
            if (inspector_insight_.color_chips[i].empty()) continue;
            HitBox cb;
            cb.kind = cids[i];
            cb.rect = D2D1::RectF(card_l + 8.0f + i * (chip_w + chip_gap),
                                  chip_top,
                                  card_l + 8.0f + i * (chip_w + chip_gap) +
                                      chip_w,
                                  chip_top + 22.0f);
            inspector_hits_.push_back(cb);
        }
    } else if (inspector_insight_.kind != ClipInsightKind::None &&
               !inspector_insight_.paste_value.empty()) {
        const float card_r = insp_right - 8.0f;
        HitBox act;
        act.kind = kHitInsightPaste;
        act.rect =
            D2D1::RectF(card_r - 86.0f, cur_y + 6.0f, card_r - 6.0f,
                        cur_y + 28.0f);
        inspector_hits_.push_back(act);
    }

    // Bottom 4-button action bar inside Inspector
    const float act_bottom = insp_bottom - 6.0f;
    const float act_top = act_bottom - 27.0f;
    const float left = insp_left + 6.0f;
    const float right = insp_right - 6.0f;
    const float gap = 5.0f;
    const float btn_w = ((right - left) - gap * 3.0f) / 4.0f;
    const int act_ids[4] = {kHitPreviewAct0, kHitPreviewAct1, kHitPreviewAct2,
                            kHitPreviewAct3};
    for (int i = 0; i < 4; ++i) {
        HitBox btn;
        btn.kind = act_ids[i];
        btn.rect = D2D1::RectF(left + i * (btn_w + gap), act_top,
                               left + i * (btn_w + gap) + btn_w, act_bottom);
        inspector_hits_.push_back(btn);
    }
}

void CandidateWindow::ShowClipboard(const std::vector<CandidateItem>& items,
                                    const int tab_counts[kClipTabCount],
                                    const std::wstring& query, uint32_t filter,
                                    int selected, int first, const RECT& caret,
                                    bool standalone_focus,
                                    bool digit_search_mode, int hub_cat,
                                    int undo_count) {
    if (!hwnd_) return;
    const bool anchored = visible_ && clipboard_;
    const bool sel_changed = (selected != selected_);
    badge_ = false;
    url_ = false;
    clipboard_ = true;
    standalone_focus_ = standalone_focus;
    digit_search_mode_ = digit_search_mode;
    hub_cat_ = std::clamp(hub_cat, 0, kHubCatCount - 1);
    undo_count_ = std::max(0, undo_count);
    preedit_.clear();
    preedit_cursor_ = 0;
    editing_preedit_ = false;
    SetFocusableMode(standalone_focus);
    query_ = query;
    filter_ = filter >= static_cast<uint32_t>(kClipTabCount)
                  ? static_cast<uint32_t>(kClipTabCount - 1)
                  : filter;
    if (tab_counts) {
        for (int i = 0; i < kClipTabCount; ++i) tab_counts_[i] = tab_counts[i];
    }
    selected_ = selected;
    if (!anchored || sel_changed) {
        inspected_index_ = selected_;
    }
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
        if (style_.split_layout || preview_index_ < 0 ||
            static_cast<size_t>(preview_index_) >= raw_items_.size() ||
            !raw_items_[preview_index_].clip_entry) {
            preview_open_ = false;
        } else {
            preview_meta_ = raw_items_[preview_index_].clip;
            preview_insight_ = EvaluateClipInsight(preview_meta_, preview_text_);
        }
    }
    SyncInspectorData();
    LayoutClipboard();
    if (anchored) {
        ClampOriginToMonitor();
        Paint();
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE |
                         (standalone_focus_ ? 0u : SWP_NOACTIVATE));
    } else {
        user_dragged_ = false;
        clipboard_opened_tick_ = GetTickCount64();
        ShowAt(caret);
        if (standalone_focus_) {
            ForcePopupForeground(hwnd_);
        }
    }
}

void CandidateWindow::OpenClipboardPreview(int index, const ClipMeta& meta,
                                           const std::wstring& full_text) {
    if (!hwnd_ || !clipboard_) return;
    if (style_.split_layout) {
        inspected_index_ = index;
        SyncInspectorData();
        LayoutClipboard();
        Paint();
        return;
    }
    preview_open_ = true;
    preview_index_ = index;
    preview_meta_ = meta;
    preview_text_ = full_text;
    preview_insight_ = EvaluateClipInsight(meta, full_text);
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
    hot_ = kHitNone;
    LayoutClipboard();
    ClampOriginToMonitor();
    Paint();
}

void CandidateWindow::ScrollClipboardPreview(int lines) {
    if (preview_open_) {
        const float next = std::clamp(
            preview_scroll_ + static_cast<float>(lines) * 22.0f, 0.0f,
            preview_max_scroll_);
        if (std::fabs(next - preview_scroll_) < 0.5f) return;
        preview_scroll_ = next;
        Paint();
        return;
    }
    if (style_.split_layout) {
        ScrollClipboardInspector(lines, false);
    }
}

void CandidateWindow::ScrollClipboardInspector(int lines, bool wrap_at_end) {
    if (!clipboard_ || !style_.split_layout || preview_open_) return;
    if (inspector_max_scroll_ <= 0.5f) return;
    float next = inspector_scroll_ + static_cast<float>(lines) * 22.0f;
    if (wrap_at_end && lines > 0 &&
        inspector_scroll_ >= inspector_max_scroll_ - 1.0f) {
        next = 0.0f;
    } else {
        next = std::clamp(next, 0.0f, inspector_max_scroll_);
    }
    if (std::fabs(next - inspector_scroll_) < 0.5f) return;
    inspector_scroll_ = next;
    Paint();
}

void CandidateWindow::ShowClipboardToast(const std::wstring& text) {
    if (!hwnd_ || !visible_ || !clipboard_) return;
    toast_text_ = text;
    if (toast_timer_) KillTimer(hwnd_, kToastTimer);
    toast_timer_ = SetTimer(hwnd_, kToastTimer, 2200, nullptr);
    Paint();
}

void CandidateWindow::LayoutClipboard() {
    items_.clear();
    hits_.clear();
    inspector_hits_.clear();
    scrollbar_track_ = {};
    scrollbar_thumb_ = {};

    const bool split = style_.split_layout && !preview_open_;
    const float panel_w =
        split ? kClipboardSplitWidth : kClipboardCompactWidth;
    const float top = kShadowMargin;
    const float left = kShadowMargin + 8.0f;
    const float right = kShadowMargin + panel_w - 8.0f;

    if (preview_open_) {
        HitBox back;
        back.kind = kHitPreviewBack;
        back.rect = D2D1::RectF(left, top + 8.0f, left + 58.0f,
                                top + kClipboardHeader - 8.0f);
        hits_.push_back(back);

        HitBox close;
        close.kind = kHitClose;
        close.rect = D2D1::RectF(right - 24.0f, top + 9.0f, right,
                                 top + kClipboardHeader - 9.0f);
        hits_.push_back(close);

        if (preview_insight_.kind == ClipInsightKind::Color) {
            const float body_top = top + kClipboardHeader;
            const float chip_top = body_top + 34.0f;
            const float chip_gap = 6.0f;
            const float chip_w =
                ((right - left - 20.0f) - chip_gap * 2.0f) / 3.0f;
            const int cids[3] = {kHitColorChip0, kHitColorChip1,
                                 kHitColorChip2};
            for (int i = 0; i < 3; ++i) {
                if (preview_insight_.color_chips[i].empty()) continue;
                HitBox cb;
                cb.kind = cids[i];
                cb.rect = D2D1::RectF(
                    left + 10.0f + i * (chip_w + chip_gap), chip_top,
                    left + 10.0f + i * (chip_w + chip_gap) + chip_w,
                    chip_top + 22.0f);
                hits_.push_back(cb);
            }
        } else if (preview_insight_.kind != ClipInsightKind::None &&
                   !preview_insight_.paste_value.empty()) {
            const float body_top = top + kClipboardHeader;
            HitBox act;
            act.kind = kHitInsightPaste;
            act.rect = D2D1::RectF(right - 92.0f, body_top + 10.0f,
                                   right - 10.0f, body_top + 32.0f);
            hits_.push_back(act);
        }

        const float act_top = top + kClipboardHeader + kPreviewBodyHeight + 5.0f;
        const float act_bottom = act_top + 28.0f;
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

        card_width_ = panel_w;
        card_height_ = kClipboardHeader + kPreviewBodyHeight +
                       kPreviewActionsHeight + kClipboardFooter;
        window_width_ = card_width_ + kShadowMargin * 2.0f;
        window_height_ = card_height_ + kShadowMargin * 2.0f;
        return;
    }

    const int total = static_cast<int>(raw_items_.size());
    const float row = ClipboardRowHeight(style_.density);
    const int max_rows = ClipboardMaxRows(style_.density);
    const int rows = std::max(1, std::min(total, max_rows));
    if (selected_ < 0) selected_ = 0;
    if (selected_ >= total) selected_ = total > 0 ? total - 1 : 0;
    const int max_first = std::max(0, total - rows);
    clipboard_first_ = std::clamp(clipboard_first_, 0, max_first);

    const float banner = style_.paused ? kClipboardPauseBanner : 0.0f;
    const float hub_bar = (filter_ == 7) ? kClipboardHubBar : 0.0f;
    const float body_top =
        top + kClipboardHeader + banner + kClipboardTabs + hub_bar + 3.0f;
    const float list_pane_right =
        split ? (kShadowMargin + kClipboardMasterRightOffset) : right;
    const float row_right =
        total > rows ? (list_pane_right - 9.0f) : list_pane_right;
    const float raw_list_h = rows * row;
    const float body_h =
        split ? std::max(raw_list_h, kClipboardMinSplitBodyHeight) : raw_list_h;

    for (int i = 0; i < rows && clipboard_first_ + i < total; ++i) {
        const int index = clipboard_first_ + i;
        ItemBox box;
        box.rect = D2D1::RectF(left, body_top + i * row, row_right,
                               body_top + (i + 1) * row);
        box.item = raw_items_[index];
        box.index = index;
        if (box.item.clip_entry) {
            const float cy = (box.rect.top + box.rect.bottom) / 2.0f;
            float act_rx = box.rect.right - 2.0f;

            HitBox pin;
            pin.kind = kHitPinBase + index;
            pin.rect = D2D1::RectF(act_rx - 20.0f, cy - 10.0f, act_rx,
                                   cy + 10.0f);
            hits_.push_back(pin);
            act_rx -= 22.0f;

            if (box.item.clip.kind != L"hub") {
                HitBox del;
                del.kind = kHitDeleteBase + index;
                del.rect = D2D1::RectF(act_rx - 20.0f, cy - 10.0f, act_rx,
                                       cy + 10.0f);
                hits_.push_back(del);
                act_rx -= 22.0f;
            }

            if (!split) {
                HitBox prev;
                prev.kind = kHitPreviewBase + index;
                prev.rect = D2D1::RectF(act_rx - 20.0f, cy - 10.0f, act_rx,
                                        cy + 10.0f);
                hits_.push_back(prev);
            }
        }
        items_.push_back(std::move(box));
    }

    if (total > rows && !items_.empty()) {
        const float track_top = body_top + 3.0f;
        const float track_bottom =
            body_top + static_cast<float>(items_.size()) * row - 3.0f;
        const float track_h = std::max(20.0f, track_bottom - track_top);
        const float total_f = static_cast<float>(total);
        const float vis_f = static_cast<float>(rows);
        const float thumb_h = std::max(22.0f, track_h * (vis_f / total_f));
        const float ratio =
            max_first > 0
                ? std::clamp(static_cast<float>(clipboard_first_) /
                                 static_cast<float>(max_first),
                             0.0f, 1.0f)
                : 0.0f;
        const float thumb_top = track_top + (track_h - thumb_h) * ratio;
        const float bar_x = list_pane_right - 5.5f;
        scrollbar_track_ =
            D2D1::RectF(bar_x - 3.5f, track_top, bar_x + 5.5f, track_bottom);
        scrollbar_thumb_ =
            D2D1::RectF(bar_x, thumb_top, bar_x + 3.5f, thumb_top + thumb_h);
        HitBox sb;
        sb.kind = kHitScrollbar;
        sb.rect = scrollbar_track_;
        hits_.push_back(sb);
    }

    // 8-Tab segmented bar.
    const float tab_y = top + kClipboardHeader + banner;
    int enabled = 0;
    for (int f = 0; f < kClipTabCount; ++f) {
        if (style_.tabs[f]) ++enabled;
    }
    if (enabled == 0) {
        style_.tabs[0] = true;
        enabled = 1;
    }
    const float tab_w = (right - left) / static_cast<float>(enabled);
    int slot = 0;
    for (int f = 0; f < kClipTabCount; ++f) {
        if (!style_.tabs[f]) continue;
        HitBox tab;
        tab.kind = kHitTabBase + f;
        tab.rect = D2D1::RectF(left + slot * tab_w, tab_y + 1.0f,
                               left + (slot + 1) * tab_w,
                               tab_y + kClipboardTabs - 1.0f);
        hits_.push_back(tab);
        ++slot;
    }

    // Content Hub sub-category bar (when 百宝箱 tab is active).
    if (filter_ == 7) {
        const float hc_y = tab_y + kClipboardTabs;
        const float chip_gap = 6.0f;
        float cx = left;
        for (int c = 0; c < kHubCatCount; ++c) {
            float tw = 0.0f;
            CachedLayout(clip_tab_format_.Get(), kHubCatsText[c], 200.0f, 22.0f,
                         &tw);
            const float cw = std::max(42.0f, tw + 18.0f);
            HitBox hb;
            hb.kind = kHitHubCatBase + c;
            hb.rect =
                D2D1::RectF(cx, hc_y + 2.0f, cx + cw, hc_y + kClipboardHubBar - 2.0f);
            hits_.push_back(hb);
            cx += cw + chip_gap;
        }
    }

    // Header toolbar buttons (spaced cleanly with destructive Trash isolated).
    const float btn_sz = 24.0f;
    const float btn_top = top + (kClipboardHeader - btn_sz) * 0.5f;
    const float btn_bottom = btn_top + btn_sz;

    const float close_l = right - btn_sz;
    const float settings_l = close_l - 4.0f - btn_sz;
    const float clear_l = settings_l - 8.0f - btn_sz;
    const float pause_l = clear_l - 8.0f - btn_sz;
    const float layout_l = pause_l - 4.0f - btn_sz;
    const float new_w = split ? 54.0f : btn_sz;
    const float new_l = layout_l - 5.0f - new_w;
    const float search_right = new_l - 8.0f;

    // Digit-mode toggle pill inside right side of search box.
    const float mode_pill_w = 32.0f;
    const float clear_q_w = query_.empty() ? 0.0f : 22.0f;
    const float mode_pill_r = search_right - 4.0f - clear_q_w;
    const float mode_pill_l = mode_pill_r - mode_pill_w;

    if (!query_.empty()) {
        HitBox clear_q;
        clear_q.kind = kHitClearQuery;
        clear_q.rect = D2D1::RectF(search_right - 23.0f, top + 9.0f,
                                   search_right - 3.0f,
                                   top + kClipboardHeader - 9.0f);
        hits_.push_back(clear_q);
    }

    HitBox digit_pill;
    digit_pill.kind = kHitToggleDigitMode;
    digit_pill.rect = D2D1::RectF(mode_pill_l, top + 9.0f, mode_pill_r,
                                  top + kClipboardHeader - 9.0f);
    hits_.push_back(digit_pill);

    HitBox search_hit;
    search_hit.kind = kHitSearchBox;
    search_hit.rect = D2D1::RectF(left, top + 7.0f, mode_pill_l - 2.0f,
                                  top + kClipboardHeader - 7.0f);
    hits_.push_back(search_hit);

    HitBox new_btn;
    new_btn.kind = kHitCreateNew;
    new_btn.rect = D2D1::RectF(new_l, btn_top, new_l + new_w, btn_bottom);
    hits_.push_back(new_btn);

    HitBox layout_btn;
    layout_btn.kind = kHitToggleLayout;
    layout_btn.rect =
        D2D1::RectF(layout_l, btn_top, layout_l + btn_sz, btn_bottom);
    hits_.push_back(layout_btn);

    HitBox pause_btn;
    pause_btn.kind = kHitTogglePause;
    pause_btn.rect =
        D2D1::RectF(pause_l, btn_top, pause_l + btn_sz, btn_bottom);
    hits_.push_back(pause_btn);

    HitBox clear_btn;
    clear_btn.kind = kHitClearUnpinned;
    clear_btn.rect =
        D2D1::RectF(clear_l, btn_top, clear_l + btn_sz, btn_bottom);
    hits_.push_back(clear_btn);

    HitBox settings_btn;
    settings_btn.kind = kHitOpenSettings;
    settings_btn.rect =
        D2D1::RectF(settings_l, btn_top, settings_l + btn_sz, btn_bottom);
    hits_.push_back(settings_btn);

    HitBox close_btn;
    close_btn.kind = kHitClose;
    close_btn.rect =
        D2D1::RectF(close_l, btn_top, close_l + btn_sz, btn_bottom);
    hits_.push_back(close_btn);

    card_width_ = panel_w;
    card_height_ = kClipboardHeader + banner + kClipboardTabs + hub_bar + 4.0f +
                   body_h + kClipboardFooter;

    if (undo_count_ > 0) {
        const float footer_y = top + card_height_ - kClipboardFooter;
        HitBox undo_btn;
        undo_btn.kind = kHitUndo;
        undo_btn.rect = D2D1::RectF(right - 88.0f, footer_y + 3.0f, right,
                                    footer_y + kClipboardFooter - 3.0f);
        hits_.push_back(undo_btn);
    }

    if (split) {
        const float insp_l = kShadowMargin + kClipboardInspectorLeftOffset;
        const float insp_b = top + card_height_ - kClipboardFooter - 4.0f;
        BuildInspectorHits(insp_l, body_top, right, insp_b);
    }

    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;
}

void CandidateWindow::LayoutCandidates() {
    items_.clear();
    hits_.clear();
    inspector_hits_.clear();
    items_.reserve(raw_items_.size());
    preedit_layout_.Reset();
    preedit_height_ = 0.0f;
    preedit_caret_x_ = -1.0f;
    preedit_scroll_x_ = 0.0f;
    const float top = kShadowMargin;
    const float row = row_height_;
    const float box_h = vertical_ && !url_ ? (row - 2.0f) : (row - 4.0f);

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

    float preedit_w = 0.0f;
    float preedit_offset = 0.0f;
    if (!url_ && !preedit_.empty() && preedit_format_) {
        preedit_height_ =
            std::max(22.0f, std::ceil(static_cast<float>(font_dip_) * 1.42f));
        preedit_layout_ = CachedLayout(preedit_format_.Get(), preedit_, 4096.0f,
                                       preedit_height_, &preedit_w);
        if (preedit_layout_) {
            const UINT32 cur = std::min<UINT32>(
                preedit_cursor_, static_cast<UINT32>(preedit_.size()));
            FLOAT px = 0.0f, py = 0.0f;
            DWRITE_HIT_TEST_METRICS htm{};
            if (SUCCEEDED(preedit_layout_->HitTestTextPosition(
                    cur, FALSE, &px, &py, &htm))) {
                preedit_caret_x_ = px;
            } else {
                preedit_caret_x_ = preedit_w;
            }
            preedit_offset = preedit_height_ + 3.0f;
        } else {
            preedit_height_ = 0.0f;
        }
    }

    auto make_box = [&](const CandidateItem& item,
                        int idx) -> std::pair<ItemBox, float> {
        ItemBox box;
        box.item = item;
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

    if (vertical_ && !url_) {
        float widest = kMinVerticalWidth;
        for (const auto& item : raw_items_) {
            const int idx = static_cast<int>(items_.size());
            auto [box, w] = make_box(item, idx);
            widest = std::max(widest, std::min(w, max_card_w - 12.0f));
            box.index = idx;
            items_.push_back(std::move(box));
        }
        const bool footer = has_prev_ || has_next_;
        const float footer_height = footer ? std::max(26.0f, row * 0.72f) : 0.0f;
        if (preedit_offset > 0.0f) {
            widest = std::max(widest,
                              std::min(preedit_w + 14.0f, max_card_w - 12.0f));
        }
        float y = top + preedit_offset + (preedit_offset > 0.0f ? 3.0f : 6.0f);
        for (auto& box : items_) {
            box.rect = D2D1::RectF(kShadowMargin + 6.0f, y + 1.0f,
                                   kShadowMargin + 6.0f + widest, y + row - 1.0f);
            y += row;
        }
        const float quant_v_w = std::ceil((widest + 12.0f) / 16.0f) * 16.0f;
        card_width_ = std::min(quant_v_w, max_card_w);
        card_height_ = (y - top) + footer_height + 6.0f;
        if (footer) {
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
        const float c_top = top + preedit_offset;
        const float bottom = c_top + row + 4.0f;
        const float arrows_reserve =
            (!raw_items_.empty() && (has_prev_ || has_next_))
                ? (5.0f + (has_prev_ ? (kArrowWidth + 1.0f) : 0.0f) +
                   (has_next_ ? kArrowWidth : 0.0f))
                : 0.0f;
        const float max_items_right =
            kShadowMargin + max_card_w - 8.0f - arrows_reserve;
        float x = kShadowMargin + 8.0f;
        for (const auto& item : raw_items_) {
            const int idx = static_cast<int>(items_.size());
            auto [box, width] = make_box(item, idx);
            if (idx > 0 && x + 48.0f > max_items_right) break;
            if (x + width > max_items_right) {
                width = std::max(48.0f, max_items_right - x);
            }
            box.rect = D2D1::RectF(x, c_top + 4.0f, x + width, bottom - 4.0f);
            box.index = idx;
            items_.push_back(std::move(box));
            x += width + kItemGap;
        }
        if (!items_.empty() && (has_prev_ || has_next_)) {
            x += 5.0f;
            if (has_prev_) {
                HitBox hit;
                hit.rect = D2D1::RectF(x, c_top + 4.0f, x + kArrowWidth,
                                       bottom - 4.0f);
                hit.kind = -2;
                hits_.push_back(hit);
                x += kArrowWidth + 1.0f;
            }
            if (has_next_) {
                HitBox hit;
                hit.rect = D2D1::RectF(x, c_top + 4.0f, x + kArrowWidth,
                                       bottom - 4.0f);
                hit.kind = -1;
                hits_.push_back(hit);
                x += kArrowWidth;
            }
        } else if (!items_.empty()) {
            x -= kItemGap;
        }
        const float pre_need =
            preedit_offset > 0.0f ? std::min(preedit_w + 22.0f, max_card_w) : 0.0f;
        const float raw_card_w = std::max(x + 8.0f - kShadowMargin, pre_need);
        const float quant_card_w =
            url_ ? raw_card_w : (std::ceil(raw_card_w / 16.0f) * 16.0f);
        card_width_ = std::min(max_card_w, quant_card_w);
        card_height_ = preedit_offset + row + 4.0f;
    }

    if (preedit_height_ > 0.0f && preedit_caret_x_ >= 0.0f) {
        const float avail_pre = std::max(80.0f, card_width_ - 20.0f);
        if (preedit_w > avail_pre) {
            const float margin = std::min(36.0f, avail_pre * 0.25f);
            if (preedit_caret_x_ > avail_pre - margin) {
                preedit_scroll_x_ = std::min(
                    preedit_w - avail_pre + 6.0f,
                    preedit_caret_x_ - (avail_pre - margin));
            }
            if (preedit_scroll_x_ < 0.0f) preedit_scroll_x_ = 0.0f;
        }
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
    inspector_hits_.clear();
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
    RECT work_area{};
    if (caret_cache_valid_ && caret.left == last_caret_.left &&
        caret.top == last_caret_.top && caret.right == last_caret_.right &&
        caret.bottom == last_caret_.bottom) {
        work_area = last_work_area_;
    } else {
        const HMONITOR mon = MonitorFromRect(&caret, MONITOR_DEFAULTTONEAREST);
        UINT x_dpi = 96, y_dpi = 96;
        const UINT new_dpi =
            (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &x_dpi,
                                               &y_dpi)))
                ? x_dpi
                : 96;
        if (new_dpi != dpi_) {
            dpi_ = new_dpi;
            thumbnails_.clear();
        }
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        GetMonitorInfoW(mon, &monitor);
        work_area = monitor.rcWork;
        last_caret_ = caret;
        last_work_area_ = work_area;
        caret_cache_valid_ = true;
    }
    const float scale = Scale();
    const UINT width = static_cast<UINT>(std::ceil(window_width_ * scale));
    const UINT height = static_cast<UINT>(std::ceil(window_height_ * scale));

    const float gap = 6.0f * scale;
    float x = static_cast<float>(caret.left);
    float y = static_cast<float>(caret.bottom) + gap;
    if (y + height > work_area.bottom) {
        y = static_cast<float>(caret.top) - static_cast<float>(height) - gap;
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

ID2D1Bitmap* CandidateWindow::Thumbnail(const std::wstring& relative,
                                        bool full_res) {
    if (relative.empty() || !wic_ || !target_) return nullptr;
    const std::wstring cache_key = (full_res ? L"full:" : L"thm:") + relative;
    const auto d2d_it = thumbnails_.find(cache_key);
    if (d2d_it != thumbnails_.end()) return d2d_it->second.Get();

    ComPtr<IWICBitmap> wic_bmp;
    const auto wic_it = wic_cache_.find(cache_key);
    if (wic_it != wic_cache_.end()) {
        wic_bmp = wic_it->second;
    } else {
        const std::wstring path = ClipboardAssetPath(relative);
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
        const UINT max_edge = full_res ? 960u : 192u;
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

void CandidateWindow::PaintClipboardInspectorPane(
    ID2D1SolidColorBrush* brush, const D2D1_RECT_F& pane_rect) {
    const Palette palette = PaletteFor(dark_);
    EnsureSyntaxBrushes();
    EnsureIconGeometries();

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

    // Subtle inspector card surface
    brush->SetColor(palette.surface);
    target_->FillRoundedRectangle(D2D1::RoundedRect(pane_rect, 8.0f, 8.0f),
                                  brush);
    brush->SetColor(palette.border);
    target_->DrawRoundedRectangle(D2D1::RoundedRect(pane_rect, 8.0f, 8.0f),
                                  brush, 0.9f);

    if (!inspector_valid_) {
        draw(L"选择或悬停左侧任意条目\n即可实时检视全文、代码高亮、OCR 与智能运算结果",
             meta_center_format_.Get(),
             D2D1::RectF(pane_rect.left + 16.0f,
                         (pane_rect.top + pane_rect.bottom) * 0.5f - 28.0f,
                         pane_rect.right - 16.0f,
                         (pane_rect.top + pane_rect.bottom) * 0.5f + 28.0f),
             palette.secondary);
        return;
    }

    const ClipMeta& meta = inspector_meta_;
    const float left = pane_rect.left + 8.0f;
    const float right = pane_rect.right - 8.0f;

    // 1. Inspector Header: metadata + [备注] [编辑] [★]
    std::wstring hdr;
    if (meta.kind == L"hub") {
        hdr = L"百宝箱";
        if (meta.hcat >= 1 && meta.hcat < kHubCatCount) {
            hdr += std::wstring(L" · ") + kHubCatsText[meta.hcat];
        }
    } else {
        if (!meta.app.empty()) hdr += meta.app;
        const std::wstring age = FormatRelativeTime(meta.time_ms);
        if (!age.empty()) {
            if (!hdr.empty()) hdr += L" · ";
            hdr += age;
        }
    }
    if (meta.kind == L"image" && meta.img_w) {
        if (!hdr.empty()) hdr += L" · ";
        hdr += std::to_wstring(meta.img_w) + L"×" + std::to_wstring(meta.img_h);
    } else if (!inspector_text_.empty()) {
        size_t lines_cnt = 1;
        for (wchar_t c : inspector_text_) {
            if (c == L'\n') ++lines_cnt;
        }
        if (!hdr.empty()) hdr += L" · ";
        hdr += std::to_wstring(inspector_text_.size()) + L"字/" +
               std::to_wstring(lines_cnt) + L"行";
    }
    if (!meta.lang.empty()) {
        hdr = meta.lang + L" · " + hdr;
    }

    float hdr_btn_left = pane_rect.right - 6.0f;
    for (const HitBox& hb : inspector_hits_) {
        if (hb.kind == kHitInspectorNote || hb.kind == kHitInspectorEdit ||
            hb.kind == kHitInspectorPin) {
            hdr_btn_left = std::min(hdr_btn_left, hb.rect.left);
            const bool is_hot = hot_ == hb.kind;
            brush->SetColor(is_hot ? palette.hover : palette.card);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
            brush->SetColor(is_hot ? palette.accent : palette.border);
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush, 0.85f);
            if (hb.kind == kHitInspectorPin) {
                DrawIconStar(
                    meta.pinned ? star_filled_geo_.Get()
                                : star_hollow_geo_.Get(),
                    target_.Get(), brush, round_stroke_.Get(),
                    (hb.rect.left + hb.rect.right) * 0.5f,
                    (hb.rect.top + hb.rect.bottom) * 0.5f, meta.pinned,
                    meta.pinned ? palette.gold
                                : (is_hot ? palette.accent : palette.secondary));
            } else {
                const wchar_t* lbl =
                    hb.kind == kHitInspectorNote ? L"备注" : L"编辑";
                draw(lbl, clip_tab_format_.Get(), hb.rect,
                     is_hot ? palette.accent : palette.secondary);
            }
        }
    }
    draw(hdr, meta_format_.Get(),
         D2D1::RectF(left, pane_rect.top + 6.0f, hdr_btn_left - 6.0f,
                     pane_rect.top + 26.0f),
         palette.secondary);

    float cur_y = pane_rect.top + 30.0f;

    // 2. Smart Contextual Insight Card
    if (inspector_insight_.kind == ClipInsightKind::Color) {
        const D2D1_RECT_F icard =
            D2D1::RectF(left, cur_y, right, cur_y + 58.0f);
        D2D1_COLOR_F bg = palette.accent;
        bg.a = dark_ ? 0.13f : 0.07f;
        brush->SetColor(bg);
        target_->FillRoundedRectangle(D2D1::RoundedRect(icard, 6.5f, 6.5f),
                                      brush);
        D2D1_COLOR_F bd = palette.accent;
        bd.a = dark_ ? 0.35f : 0.22f;
        brush->SetColor(bd);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(icard, 6.5f, 6.5f),
                                      brush, 0.9f);

        const D2D1_RECT_F sw =
            D2D1::RectF(left + 8.0f, cur_y + 6.0f, left + 42.0f, cur_y + 24.0f);
        DrawCheckerboard(target_.Get(), brush, sw, dark_);
        brush->SetColor(ParseHexColor(
            !meta.color.empty() ? meta.color
                                : inspector_insight_.color_chips[0]));
        target_->FillRoundedRectangle(D2D1::RoundedRect(sw, 4.0f, 4.0f), brush);
        brush->SetColor(palette.border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(sw, 4.0f, 4.0f), brush,
                                      0.9f);
        draw(L"色彩空间 · 点击任意格式即复制/粘贴", meta_format_.Get(),
             D2D1::RectF(sw.right + 8.0f, cur_y + 6.0f, right - 8.0f,
                         cur_y + 24.0f),
             palette.text);

        const int cids[3] = {kHitColorChip0, kHitColorChip1, kHitColorChip2};
        for (const HitBox& hb : inspector_hits_) {
            for (int ci = 0; ci < 3; ++ci) {
                if (hb.kind != cids[ci]) continue;
                const bool ch_hot = hot_ == hb.kind;
                brush->SetColor(ch_hot ? palette.accent : palette.card);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush);
                brush->SetColor(ch_hot ? palette.accent : palette.border);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 4.5f, 4.5f), brush, 0.85f);
                draw(inspector_insight_.color_chips[ci], clip_tab_format_.Get(),
                     hb.rect, ch_hot ? palette.accent_text : palette.text);
            }
        }
        cur_y += 63.0f;
    } else if (inspector_insight_.kind != ClipInsightKind::None) {
        const bool has_detail = !inspector_insight_.detail.empty();
        const float card_h = has_detail ? 50.0f : 36.0f;
        const D2D1_RECT_F icard =
            D2D1::RectF(left, cur_y, right, cur_y + card_h);
        D2D1_COLOR_F bg = palette.accent;
        bg.a = dark_ ? 0.14f : 0.075f;
        brush->SetColor(bg);
        target_->FillRoundedRectangle(D2D1::RoundedRect(icard, 6.5f, 6.5f),
                                      brush);
        D2D1_COLOR_F bd = palette.accent;
        bd.a = dark_ ? 0.38f : 0.24f;
        brush->SetColor(bd);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(icard, 6.5f, 6.5f),
                                      brush, 0.9f);

        float text_r = right - 8.0f;
        for (const HitBox& hb : inspector_hits_) {
            if (hb.kind == kHitInsightPaste) {
                text_r = hb.rect.left - 6.0f;
                const bool act_hot = hot_ == kHitInsightPaste;
                D2D1_COLOR_F af = palette.accent;
                if (act_hot) {
                    af.r = std::min(1.0f, af.r + 0.08f);
                    af.g = std::min(1.0f, af.g + 0.08f);
                    af.b = std::min(1.0f, af.b + 0.08f);
                }
                brush->SetColor(af);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.0f, 5.0f), brush);
                draw(inspector_insight_.action_label.empty()
                         ? L"粘贴结果"
                         : inspector_insight_.action_label,
                     clip_tab_format_.Get(), hb.rect, palette.accent_text);
            }
        }

        const std::wstring head =
            L"✦ " + inspector_insight_.badge + L"：" +
            inspector_insight_.headline;
        draw(head, meta_format_.Get(),
             D2D1::RectF(left + 8.0f, cur_y + 5.0f, text_r, cur_y + 23.0f),
             palette.accent);
        if (has_detail) {
            draw(inspector_insight_.detail, meta_format_.Get(),
                 D2D1::RectF(left + 8.0f, cur_y + 25.0f, right - 8.0f,
                             cur_y + 45.0f),
                 palette.secondary);
        }
        cur_y += card_h + 5.0f;
    }

    if (!meta.note.empty()) {
        draw(L"备注：" + meta.note, meta_format_.Get(),
             D2D1::RectF(left + 2.0f, cur_y, right - 2.0f, cur_y + 17.0f),
             palette.gold);
        cur_y += 19.0f;
    } else if (!meta.url_title.empty()) {
        draw(L"标题：" + meta.url_title, meta_format_.Get(),
             D2D1::RectF(left + 2.0f, cur_y, right - 2.0f, cur_y + 17.0f),
             palette.accent);
        cur_y += 19.0f;
    }

    // 3. Main Content Viewport (above 4-button action bar)
    const float body_bottom = pane_rect.bottom - 38.0f;
    const D2D1_RECT_F body_rect =
        D2D1::RectF(left, cur_y, right, std::max(cur_y + 32.0f, body_bottom));

    if (meta.kind == L"image") {
        const bool has_ocr = !meta.ocr.empty();
        const float total_h = body_rect.bottom - body_rect.top;
        const float img_h =
            has_ocr ? std::max(110.0f, total_h * 0.58f) : total_h;
        const D2D1_RECT_F img_area =
            D2D1::RectF(body_rect.left, body_rect.top, body_rect.right,
                        body_rect.top + img_h);
        DrawCheckerboard(target_.Get(), brush, img_area, dark_);
        ID2D1Bitmap* bmp = Thumbnail(
            !meta.image_file.empty() ? meta.image_file : meta.thumb_file, true);
        if (bmp) {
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
        brush->SetColor(palette.border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(img_area, 6.0f, 6.0f),
                                      brush, 0.9f);

        if (has_ocr) {
            const D2D1_RECT_F ocr_card = D2D1::RectF(
                body_rect.left, img_area.bottom + 5.0f, body_rect.right,
                body_rect.bottom);
            brush->SetColor(palette.card);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(ocr_card, 6.0f, 6.0f), brush);
            brush->SetColor(palette.border);
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(ocr_card, 6.0f, 6.0f), brush, 0.85f);

            const std::wstring ocr_body = L"OCR 文字：\n" + meta.ocr;
            const D2D1_RECT_F ocr_clip = D2D1::RectF(
                ocr_card.left + 7.0f, ocr_card.top + 5.0f,
                ocr_card.right - 9.0f, ocr_card.bottom - 5.0f);
            ComPtr<IDWriteTextLayout> layout;
            if (preview_body_format_ &&
                SUCCEEDED(dwrite_->CreateTextLayout(
                    ocr_body.c_str(), static_cast<UINT32>(ocr_body.size()),
                    preview_body_format_.Get(),
                    std::max(40.0f, ocr_clip.right - ocr_clip.left), 8000.0f,
                    &layout))) {
                DWRITE_TEXT_METRICS m{};
                layout->GetMetrics(&m);
                const float vis_h = ocr_clip.bottom - ocr_clip.top;
                inspector_max_scroll_ = std::max(0.0f, m.height - vis_h);
                inspector_scroll_ =
                    std::clamp(inspector_scroll_, 0.0f, inspector_max_scroll_);
                target_->PushAxisAlignedClip(
                    ocr_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                brush->SetColor(palette.text);
                target_->DrawTextLayout(
                    D2D1::Point2F(ocr_clip.left,
                                  ocr_clip.top - inspector_scroll_),
                    layout.Get(), brush);
                target_->PopAxisAlignedClip();
            }
        } else {
            inspector_max_scroll_ = 0.0f;
        }
    } else {
        const bool is_code =
            meta.sub == L"code" || !meta.lang.empty() ||
            inspector_insight_.kind == ClipInsightKind::Jwt;
        brush->SetColor(is_code ? palette.code_surface : palette.card);
        target_->FillRoundedRectangle(D2D1::RoundedRect(body_rect, 6.5f, 6.5f),
                                      brush);
        brush->SetColor(palette.border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(body_rect, 6.5f, 6.5f),
                                      brush, 0.85f);

        const D2D1_RECT_F text_clip = D2D1::RectF(
            body_rect.left + 8.0f, body_rect.top + 7.0f,
            body_rect.right - 10.0f, body_rect.bottom - 7.0f);
        const float max_w = std::max(40.0f, text_clip.right - text_clip.left);
        const int32_t w_q = static_cast<int32_t>(std::lround(max_w * 4.0f));

        std::wstring display_body;
        if (meta.kind == L"files" && !inspector_files_.empty()) {
            for (size_t fi = 0; fi < inspector_files_.size(); ++fi) {
                if (fi > 0) display_body += L"\n";
                const bool exists =
                    GetFileAttributesW(inspector_files_[fi].c_str()) !=
                    INVALID_FILE_ATTRIBUTES;
                display_body +=
                    (exists ? L"[✓] " : L"[缺失] ") + inspector_files_[fi];
            }
        } else if (inspector_insight_.kind == ClipInsightKind::Jwt &&
                   !inspector_insight_.paste_value.empty()) {
            display_body = L"// JWT 解码载荷 (JSON):\n" +
                           inspector_insight_.paste_value + L"\n\n// 原始 Token:\n" +
                           inspector_text_;
        } else {
            display_body =
                inspector_text_.empty() ? meta.preview : inspector_text_;
        }

        const std::wstring lkey =
            meta.id + L"|" + std::to_wstring(display_body.size()) +
            (is_code ? L"|C" : L"|T");
        if (!inspector_body_layout_ || inspector_layout_key_ != lkey ||
            inspector_layout_w_q_ != w_q || inspector_layout_dark_ != dark_) {
            inspector_body_layout_.Reset();
            IDWriteTextFormat* fmt =
                is_code && preview_code_format_
                    ? preview_code_format_.Get()
                    : preview_body_format_.Get();
            if (!display_body.empty() && fmt &&
                SUCCEEDED(dwrite_->CreateTextLayout(
                    display_body.c_str(),
                    static_cast<UINT32>(display_body.size()), fmt,
                    static_cast<float>(w_q) * 0.25f, 24000.0f,
                    &inspector_body_layout_))) {
                if (is_code) {
                    ApplyCodeSyntaxHighlights(
                        inspector_body_layout_.Get(), display_body,
                        syn_kw_brush_.Get(), syn_str_brush_.Get(),
                        syn_cmt_brush_.Get(), syn_num_brush_.Get(),
                        syn_pre_brush_.Get());
                }
                inspector_layout_key_ = lkey;
                inspector_layout_w_q_ = w_q;
                inspector_layout_dark_ = dark_;
            }
        }

        if (inspector_body_layout_) {
            DWRITE_TEXT_METRICS m{};
            inspector_body_layout_->GetMetrics(&m);
            const float vis_h = text_clip.bottom - text_clip.top;
            inspector_max_scroll_ = std::max(0.0f, m.height - vis_h);
            inspector_scroll_ =
                std::clamp(inspector_scroll_, 0.0f, inspector_max_scroll_);

            target_->PushAxisAlignedClip(text_clip,
                                         D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            brush->SetColor(palette.text);
            target_->DrawTextLayout(
                D2D1::Point2F(text_clip.left,
                              text_clip.top - inspector_scroll_),
                inspector_body_layout_.Get(), brush);
            target_->PopAxisAlignedClip();

            if (inspector_max_scroll_ > 0.5f && vis_h > 20.0f) {
                const float total_h = vis_h + inspector_max_scroll_;
                const float thumb_h =
                    std::clamp(vis_h * (vis_h / total_h), 22.0f, vis_h);
                const float ratio = inspector_scroll_ / inspector_max_scroll_;
                const float ty = text_clip.top + ratio * (vis_h - thumb_h);
                const D2D1_RECT_F sb =
                    D2D1::RectF(body_rect.right - 6.0f, ty,
                                body_rect.right - 2.8f, ty + thumb_h);
                brush->SetColor(dark_ ? D2D1::ColorF(0xFFFFFF, 0.28f)
                                      : D2D1::ColorF(0x000000, 0.22f));
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(sb, 1.6f, 1.6f), brush);
            }
        }
    }

    // 4. Bottom 4-button contextual action bar
    const wchar_t* act1 = meta.kind == L"image" ? L"提取文字" : L"纯文本";
    const wchar_t* act3 = L"转换/更多 ▾";
    if (meta.kind == L"image") act3 = L"另存/更多 ▾";
    else if (meta.kind == L"files") act3 = L"定位/更多 ▾";
    const wchar_t* labels[4] = {L"粘贴 ↵", act1, L"仅复制", act3};
    const int ids[4] = {kHitPreviewAct0, kHitPreviewAct1, kHitPreviewAct2,
                        kHitPreviewAct3};

    for (const HitBox& hb : inspector_hits_) {
        for (int i = 0; i < 4; ++i) {
            if (hb.kind != ids[i]) continue;
            const bool is_hot = hot_ == ids[i];
            if (i == 0) {
                D2D1_COLOR_F fill = palette.accent;
                if (is_hot) {
                    fill.r = std::min(1.0f, fill.r + 0.08f);
                    fill.g = std::min(1.0f, fill.g + 0.08f);
                    fill.b = std::min(1.0f, fill.b + 0.08f);
                }
                brush->SetColor(fill);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.5f, 5.5f), brush);
                draw(labels[i], clip_tab_format_.Get(), hb.rect,
                     palette.accent_text);
            } else {
                brush->SetColor(is_hot ? palette.hover : palette.card);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.5f, 5.5f), brush);
                brush->SetColor(is_hot ? palette.accent : palette.border);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 5.5f, 5.5f), brush, 0.9f);
                draw(labels[i], clip_tab_format_.Get(), hb.rect,
                     is_hot ? palette.accent : palette.text);
            }
        }
    }
}

void CandidateWindow::PaintClipboardPreview(ID2D1SolidColorBrush* brush) {
    const Palette palette = PaletteFor(dark_);
    EnsureSyntaxBrushes();
    if (!round_stroke_) round_stroke_ = MakeRoundStroke(d2d_.Get());
    const ComPtr<ID2D1StrokeStyle>& round_stroke = round_stroke_;
    const float top = kShadowMargin;
    const float left = kShadowMargin + 8.0f;
    const float right = kShadowMargin + card_width_ - 8.0f;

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

    const D2D1_RECT_F back_rect = D2D1::RectF(
        left, top + 8.0f, left + 58.0f, top + kClipboardHeader - 8.0f);
    brush->SetColor(hot_ == kHitPreviewBack ? palette.hover : palette.surface);
    target_->FillRoundedRectangle(D2D1::RoundedRect(back_rect, 5.5f, 5.5f),
                                  brush);
    brush->SetColor(hot_ == kHitPreviewBack ? palette.accent : palette.border);
    target_->DrawRoundedRectangle(D2D1::RoundedRect(back_rect, 5.5f, 5.5f),
                                  brush, 1.0f);
    const D2D1_COLOR_F back_fg =
        hot_ == kHitPreviewBack ? palette.accent : palette.text;
    const float back_cy = (back_rect.top + back_rect.bottom) * 0.5f;
    const float chev_x = back_rect.left + 12.0f;
    brush->SetColor(back_fg);
    target_->DrawLine(D2D1::Point2F(chev_x + 2.5f, back_cy - 3.2f),
                      D2D1::Point2F(chev_x - 1.2f, back_cy), brush, 1.4f,
                      round_stroke.Get());
    target_->DrawLine(D2D1::Point2F(chev_x - 1.2f, back_cy),
                      D2D1::Point2F(chev_x + 2.5f, back_cy + 3.2f), brush, 1.4f,
                      round_stroke.Get());
    draw(L"返回", clip_tab_format_.Get(),
         D2D1::RectF(back_rect.left + 16.0f, back_rect.top,
                     back_rect.right - 4.0f, back_rect.bottom),
         back_fg);

    std::wstring header_meta;
    if (!preview_meta_.lang.empty()) header_meta += preview_meta_.lang;
    if (!preview_meta_.app.empty()) {
        if (!header_meta.empty()) header_meta += L" · ";
        header_meta += preview_meta_.app;
    }
    const std::wstring age = FormatRelativeTime(preview_meta_.time_ms);
    if (!age.empty()) {
        if (!header_meta.empty()) header_meta += L" · ";
        header_meta += age;
    }
    if (preview_meta_.kind == L"image" && preview_meta_.img_w) {
        if (!header_meta.empty()) header_meta += L" · ";
        header_meta += std::to_wstring(preview_meta_.img_w) + L"×" +
                       std::to_wstring(preview_meta_.img_h);
    } else if (!preview_text_.empty()) {
        size_t line_cnt = 1;
        for (wchar_t c : preview_text_) {
            if (c == L'\n') ++line_cnt;
        }
        if (!header_meta.empty()) header_meta += L" · ";
        header_meta += std::to_wstring(preview_text_.size()) + L" 字 / " +
                       std::to_wstring(line_cnt) + L" 行";
    }
    draw(header_meta, meta_format_.Get(),
         D2D1::RectF(left + 66.0f, top + 6.0f, right - 28.0f,
                     top + kClipboardHeader - 6.0f),
         palette.secondary);

    const D2D1_RECT_F close_rect = D2D1::RectF(
        right - 24.0f, top + 9.0f, right, top + kClipboardHeader - 9.0f);
    if (hot_ == kHitClose) {
        brush->SetColor(palette.hover);
        target_->FillRoundedRectangle(D2D1::RoundedRect(close_rect, 5.0f, 5.0f),
                                      brush);
    }
    DrawIconCross(target_.Get(), brush, round_stroke.Get(),
                  (close_rect.left + close_rect.right) / 2.0f,
                  (close_rect.top + close_rect.bottom) / 2.0f, 3.8f,
                  hot_ == kHitClose ? palette.text : palette.secondary, 1.4f);

    const bool is_code = preview_meta_.sub == L"code" ||
                         !preview_meta_.lang.empty() ||
                         preview_insight_.kind == ClipInsightKind::Jwt;
    const D2D1_RECT_F body_rect =
        D2D1::RectF(left, top + kClipboardHeader, right,
                    top + kClipboardHeader + kPreviewBodyHeight);
    brush->SetColor(is_code ? palette.code_surface : palette.surface);
    target_->FillRoundedRectangle(D2D1::RoundedRect(body_rect, 8.0f, 8.0f),
                                  brush);
    brush->SetColor(palette.border);
    target_->DrawRoundedRectangle(D2D1::RoundedRect(body_rect, 8.0f, 8.0f),
                                  brush, 1.0f);

    if (preview_meta_.kind == L"image") {
        const bool has_ocr = !preview_meta_.ocr.empty();
        const float img_h = has_ocr ? 182.0f : (kPreviewBodyHeight - 16.0f);
        const D2D1_RECT_F img_area =
            D2D1::RectF(body_rect.left + 8.0f, body_rect.top + 8.0f,
                        body_rect.right - 8.0f, body_rect.top + 8.0f + img_h);
        DrawCheckerboard(target_.Get(), brush, img_area, dark_);
        ID2D1Bitmap* bmp = Thumbnail(
            !preview_meta_.image_file.empty() ? preview_meta_.image_file
                                              : preview_meta_.thumb_file,
            true);
        if (bmp) {
            const D2D1_SIZE_F sz = bmp->GetSize();
            const float aw = img_area.right - img_area.left;
            const float ah = img_area.bottom - img_area.top;
            float w = aw, h = ah;
            if (sz.width > 0 && sz.height > 0) {
                const float sc =
                    std::min(1.0f, std::min(aw / sz.width, ah / sz.height));
                w = sz.width * sc;
                h = sz.height * sc;
            }
            const D2D1_RECT_F dst = D2D1::RectF(
                img_area.left + (aw - w) / 2.0f, img_area.top + (ah - h) / 2.0f,
                img_area.left + (aw + w) / 2.0f,
                img_area.top + (ah + h) / 2.0f);
            target_->DrawBitmap(bmp, dst, 1.0f,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
        brush->SetColor(palette.border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(img_area, 6.0f, 6.0f),
                                      brush, 1.0f);
        if (has_ocr) {
            draw(L"OCR 识别文字：" + preview_meta_.ocr, clip_format_.Get(),
                 D2D1::RectF(body_rect.left + 10.0f, img_area.bottom + 6.0f,
                             body_rect.right - 10.0f, body_rect.bottom - 6.0f),
                 palette.text);
        }
        preview_max_scroll_ = 0.0f;
    } else {
        float inner_top = body_rect.top + 8.0f;
        if (preview_insight_.kind == ClipInsightKind::Color) {
            const D2D1_RECT_F sw = D2D1::RectF(
                body_rect.left + 10.0f, inner_top, body_rect.left + 44.0f,
                inner_top + 20.0f);
            DrawCheckerboard(target_.Get(), brush, sw, dark_);
            brush->SetColor(ParseHexColor(
                !preview_meta_.color.empty()
                    ? preview_meta_.color
                    : preview_insight_.color_chips[0]));
            target_->FillRoundedRectangle(D2D1::RoundedRect(sw, 4.0f, 4.0f),
                                          brush);
            draw(L"点击色值胶囊直接复制：", meta_format_.Get(),
                 D2D1::RectF(sw.right + 8.0f, inner_top,
                             body_rect.right - 10.0f, inner_top + 20.0f),
                 palette.secondary);
            const float chip_top = body_rect.top + 34.0f;
            const float chip_gap = 6.0f;
            const float chip_w =
                ((right - left - 20.0f) - chip_gap * 2.0f) / 3.0f;
            const int cids[3] = {kHitColorChip0, kHitColorChip1,
                                 kHitColorChip2};
            for (int i = 0; i < 3; ++i) {
                if (preview_insight_.color_chips[i].empty()) continue;
                const D2D1_RECT_F cb = D2D1::RectF(
                    left + 10.0f + i * (chip_w + chip_gap), chip_top,
                    left + 10.0f + i * (chip_w + chip_gap) + chip_w,
                    chip_top + 22.0f);
                const bool ch_hot = hot_ == cids[i];
                brush->SetColor(ch_hot ? palette.accent : palette.card);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(cb, 4.5f, 4.5f), brush);
                brush->SetColor(ch_hot ? palette.accent : palette.border);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(cb, 4.5f, 4.5f), brush, 0.85f);
                draw(preview_insight_.color_chips[i], clip_tab_format_.Get(),
                     cb, ch_hot ? palette.accent_text : palette.text);
            }
            inner_top = chip_top + 28.0f;
        } else if (preview_insight_.kind != ClipInsightKind::None) {
            float tr = body_rect.right - 10.0f;
            if (!preview_insight_.paste_value.empty()) {
                const D2D1_RECT_F ab = D2D1::RectF(
                    right - 92.0f, body_rect.top + 10.0f, right - 10.0f,
                    body_rect.top + 32.0f);
                const bool ah = hot_ == kHitInsightPaste;
                brush->SetColor(ah ? palette.accent : palette.card);
                target_->FillRoundedRectangle(D2D1::RoundedRect(ab, 5.0f, 5.0f),
                                              brush);
                brush->SetColor(palette.accent);
                target_->DrawRoundedRectangle(D2D1::RoundedRect(ab, 5.0f, 5.0f),
                                              brush, 0.9f);
                draw(preview_insight_.action_label.empty()
                         ? L"粘贴结果"
                         : preview_insight_.action_label,
                     clip_tab_format_.Get(), ab,
                     ah ? palette.accent_text : palette.accent);
                tr = ab.left - 8.0f;
            }
            draw(L"✦ " + preview_insight_.badge + L"：" +
                     preview_insight_.headline,
                 meta_format_.Get(),
                 D2D1::RectF(body_rect.left + 10.0f, inner_top, tr,
                             inner_top + 22.0f),
                 palette.accent);
            inner_top += 26.0f;
        }
        if (!preview_meta_.note.empty()) {
            draw(L"备注：" + preview_meta_.note, meta_format_.Get(),
                 D2D1::RectF(body_rect.left + 10.0f, inner_top,
                             body_rect.right - 10.0f, inner_top + 18.0f),
                 palette.gold);
            inner_top += 20.0f;
        }

        const D2D1_RECT_F text_clip =
            D2D1::RectF(body_rect.left + 10.0f, inner_top,
                        body_rect.right - 14.0f, body_rect.bottom - 10.0f);
        const std::wstring& body =
            preview_text_.empty() ? preview_meta_.preview : preview_text_;
        IDWriteTextFormat* fmt =
            is_code && preview_code_format_
                ? preview_code_format_.Get()
                : preview_body_format_.Get();
        ComPtr<IDWriteTextLayout> layout;
        if (!body.empty() && fmt &&
            SUCCEEDED(dwrite_->CreateTextLayout(
                body.c_str(), static_cast<UINT32>(body.size()), fmt,
                std::max(40.0f, text_clip.right - text_clip.left), 16000.0f,
                &layout))) {
            if (is_code) {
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
                    visible_h * (visible_h / total_h), 24.0f, visible_h);
                const float ratio = preview_scroll_ / preview_max_scroll_;
                const float ty = text_clip.top + ratio * (visible_h - thumb_h);
                const D2D1_RECT_F sb =
                    D2D1::RectF(body_rect.right - 7.5f, ty,
                                body_rect.right - 4.0f, ty + thumb_h);
                brush->SetColor(dark_ ? D2D1::ColorF(0xFFFFFF, 0.28f)
                                      : D2D1::ColorF(0x000000, 0.22f));
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(sb, 1.75f, 1.75f), brush);
            }
        }
    }

    const wchar_t* act1 =
        preview_meta_.kind == L"image" ? L"提取文字" : L"纯文本";
    const wchar_t* act3 = L"转换/更多 ▾";
    const wchar_t* labels[4] = {L"粘贴 ↵", act1, L"仅复制", act3};
    const int ids[4] = {kHitPreviewAct0, kHitPreviewAct1, kHitPreviewAct2,
                        kHitPreviewAct3};
    const float act_top = top + kClipboardHeader + kPreviewBodyHeight + 5.0f;
    const float gap = 6.0f;
    const float btn_w = ((right - left) - gap * 3.0f) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        const D2D1_RECT_F b =
            D2D1::RectF(left + i * (btn_w + gap), act_top,
                        left + i * (btn_w + gap) + btn_w, act_top + 28.0f);
        const bool is_hot = hot_ == ids[i];
        if (i == 0) {
            D2D1_COLOR_F fill = palette.accent;
            if (is_hot) {
                fill.r = std::min(1.0f, fill.r + 0.08f);
                fill.g = std::min(1.0f, fill.g + 0.08f);
                fill.b = std::min(1.0f, fill.b + 0.08f);
            }
            brush->SetColor(fill);
            target_->FillRoundedRectangle(D2D1::RoundedRect(b, 6.0f, 6.0f),
                                          brush);
            draw(labels[i], clip_tab_format_.Get(), b, palette.accent_text);
        } else {
            brush->SetColor(is_hot ? palette.hover : palette.surface);
            target_->FillRoundedRectangle(D2D1::RoundedRect(b, 6.0f, 6.0f),
                                          brush);
            brush->SetColor(is_hot ? palette.accent : palette.border);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(b, 6.0f, 6.0f),
                                          brush, 1.0f);
            draw(labels[i], clip_tab_format_.Get(), b,
                 is_hot ? palette.accent : palette.text);
        }
    }

    const float footer_y = top + card_height_ - kClipboardFooter;
    const std::wstring footer =
        !toast_text_.empty()
            ? (L"✓ " + toast_text_)
            : L"↑↓/滚轮 滚动 · Enter 粘贴 · Shift+↵ 纯文本 · Space/Esc 返回列表";
    draw(footer, meta_format_.Get(),
         D2D1::RectF(left, footer_y + 2.0f, right,
                     footer_y + kClipboardFooter - 2.0f),
         !toast_text_.empty() ? palette.accent : palette.secondary);
}

void CandidateWindow::PaintClipboard(ID2D1SolidColorBrush* brush) {
    if (preview_open_) {
        PaintClipboardPreview(brush);
        return;
    }

    const Palette palette = PaletteFor(dark_);
    if (!round_stroke_) round_stroke_ = MakeRoundStroke(d2d_.Get());
    EnsureIconGeometries();
    const ComPtr<ID2D1StrokeStyle>& round_stroke = round_stroke_;
    if (!hi_brush_) {
        target_->CreateSolidColorBrush(palette.accent, &hi_brush_);
        clip_hl_cache_.clear();
        cand_diff_cache_.clear();
    } else {
        hi_brush_->SetColor(palette.accent);
    }
    const ComPtr<ID2D1SolidColorBrush>& hi_brush = hi_brush_;
    const uint64_t frame_now_ticks = CurrentFileTimeTicks();

    const bool split = style_.split_layout;
    const float top = kShadowMargin;
    const float left = kShadowMargin + 8.0f;
    const float right = kShadowMargin + card_width_ - 8.0f;
    const float row_h = ClipboardRowHeight(style_.density);
    const uint32_t lines = ClipboardPreviewLines(style_.density);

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

    // 1. Search Header + Spaced Action Toolbar
    {
        const float btn_sz = 24.0f;
        const float btn_top = top + (kClipboardHeader - btn_sz) * 0.5f;
        const float btn_bottom = btn_top + btn_sz;

        const float close_l = right - btn_sz;
        const float settings_l = close_l - 4.0f - btn_sz;
        const float clear_l = settings_l - 8.0f - btn_sz;
        const float pause_l = clear_l - 8.0f - btn_sz;
        const float layout_l = pause_l - 4.0f - btn_sz;
        const float new_w = split ? 54.0f : btn_sz;
        const float new_l = layout_l - 5.0f - new_w;
        const float search_right = new_l - 8.0f;

        const float cy = top + kClipboardHeader * 0.5f;
        const bool empty = query_.empty();
        const bool has_focus = (GetForegroundWindow() == hwnd_);
        const D2D1_RECT_F search_box = D2D1::RectF(
            left, top + 7.0f, search_right, top + kClipboardHeader - 7.0f);
        brush->SetColor(palette.surface);
        target_->FillRoundedRectangle(D2D1::RoundedRect(search_box, 7.0f, 7.0f),
                                      brush);
        D2D1_COLOR_F sb_border = palette.border;
        if (!empty || has_focus) {
            sb_border = palette.accent;
            sb_border.a = !empty ? 0.80f : 0.50f;
        } else if (hot_ == kHitSearchBox) {
            sb_border = palette.accent;
            sb_border.a = 0.40f;
        }
        brush->SetColor(sb_border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(search_box, 7.0f, 7.0f),
                                      brush, 1.0f);

        // Magnifier icon
        brush->SetColor((!empty || has_focus) ? palette.accent
                                              : palette.secondary);
        target_->DrawEllipse(
            D2D1::Ellipse(D2D1::Point2F(left + 12.0f, cy - 1.0f), 3.8f, 3.8f),
            brush, 1.35f);
        target_->DrawLine(D2D1::Point2F(left + 14.8f, cy + 1.8f),
                          D2D1::Point2F(left + 17.9f, cy + 4.9f), brush, 1.35f,
                          round_stroke.Get());

        const float mode_pill_w = 32.0f;
        const float clear_q_w = empty ? 0.0f : 22.0f;
        const float mode_pill_r = search_right - 4.0f - clear_q_w;
        const float mode_pill_l = mode_pill_r - mode_pill_w;

        const float query_left = left + 24.0f;
        const float query_right = mode_pill_l - 4.0f;
        const wchar_t* placeholder =
            filter_ == 7
                ? L"搜索百宝箱模板 / 短语 / 符号 / 拼音首字母…"
                : (digit_search_mode_
                       ? L"数字搜索模式 (0-9 直接检索)…"
                       : L"搜索历史、代码、OCR、百宝箱（支持拼音首字母）…");
        draw(empty ? placeholder : query_, clip_search_format_.Get(),
             D2D1::RectF(query_left, top + 7.0f, query_right,
                         top + kClipboardHeader - 7.0f),
             empty ? palette.secondary : palette.text);

        if (!empty || has_focus) {
            float qw = 0.0f;
            if (!empty) {
                CachedLayout(clip_search_format_.Get(), query_, 4096.0f, 64.0f,
                             &qw);
            }
            const float caret_x =
                std::min(query_left + qw + 1.2f, query_right - 1.0f);
            if (!empty) {
                brush->SetColor(palette.accent);
                target_->DrawLine(
                    D2D1::Point2F(caret_x, top + 12.5f),
                    D2D1::Point2F(caret_x, top + kClipboardHeader - 12.5f),
                    brush, 1.35f);
            }
        }

        // Clickable [1-9] / [0-9] digit-mode chip
        const D2D1_RECT_F mode_rect = D2D1::RectF(
            mode_pill_l, top + 10.0f, mode_pill_r, top + kClipboardHeader - 10.0f);
        const bool mode_hot = hot_ == kHitToggleDigitMode;
        if (digit_search_mode_) {
            D2D1_COLOR_F mf = palette.accent;
            mf.a = dark_ ? 0.26f : 0.16f;
            brush->SetColor(mf);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(mode_rect, 4.0f, 4.0f), brush);
            draw(L"0-9", clip_tab_format_.Get(), mode_rect, palette.accent);
        } else {
            brush->SetColor(mode_hot ? palette.hover : palette.card);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(mode_rect, 4.0f, 4.0f), brush);
            brush->SetColor(mode_hot ? palette.accent : palette.border);
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(mode_rect, 4.0f, 4.0f), brush, 0.8f);
            draw(L"1-9", clip_tab_format_.Get(), mode_rect,
                 mode_hot ? palette.accent : palette.secondary);
        }

        if (!empty) {
            const D2D1_RECT_F clr_rect = D2D1::RectF(
                search_right - 23.0f, top + 9.0f, search_right - 3.0f,
                top + kClipboardHeader - 9.0f);
            if (hot_ == kHitClearQuery) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(clr_rect, 4.5f, 4.5f), brush);
            }
            DrawIconCross(target_.Get(), brush, round_stroke.Get(),
                          (clr_rect.left + clr_rect.right) / 2.0f,
                          (clr_rect.top + clr_rect.bottom) / 2.0f, 3.1f,
                          hot_ == kHitClearQuery ? palette.text
                                                 : palette.secondary,
                          1.3f);
        }

        auto draw_tool_bg = [&](int hit_id, D2D1_RECT_F r, bool active_tint,
                                const D2D1_COLOR_F& tint) {
            if (active_tint) {
                D2D1_COLOR_F f = tint;
                f.a = dark_ ? 0.22f : 0.14f;
                brush->SetColor(f);
                target_->FillRoundedRectangle(D2D1::RoundedRect(r, 5.5f, 5.5f),
                                              brush);
            } else if (hot_ == hit_id) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(D2D1::RoundedRect(r, 5.5f, 5.5f),
                                              brush);
            }
        };

        // [+ 新建] button
        const D2D1_RECT_F new_r =
            D2D1::RectF(new_l, btn_top, new_l + new_w, btn_bottom);
        const bool new_hot = hot_ == kHitCreateNew;
        brush->SetColor(new_hot ? palette.hover : palette.surface);
        target_->FillRoundedRectangle(D2D1::RoundedRect(new_r, 5.5f, 5.5f),
                                      brush);
        brush->SetColor(new_hot ? palette.accent : palette.border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(new_r, 5.5f, 5.5f),
                                      brush, 0.9f);
        if (split) {
            draw(L"+ 新建", clip_tab_format_.Get(), new_r,
                 new_hot ? palette.accent : palette.text);
        } else {
            DrawIconPlus(target_.Get(), brush, round_stroke.Get(),
                         (new_r.left + new_r.right) * 0.5f,
                         (new_r.top + new_r.bottom) * 0.5f, 4.0f,
                         new_hot ? palette.accent : palette.text, 1.45f);
        }

        // [双栏/单列] layout toggle
        const D2D1_RECT_F layout_r =
            D2D1::RectF(layout_l, btn_top, layout_l + btn_sz, btn_bottom);
        draw_tool_bg(kHitToggleLayout, layout_r, split, palette.accent);
        DrawIconLayoutSplit(
            target_.Get(), brush, round_stroke.Get(),
            (layout_r.left + layout_r.right) * 0.5f,
            (layout_r.top + layout_r.bottom) * 0.5f, split,
            split ? palette.accent
                  : (hot_ == kHitToggleLayout ? palette.text
                                              : palette.secondary));

        // Pause / Resume
        const D2D1_RECT_F pause_r =
            D2D1::RectF(pause_l, btn_top, pause_l + btn_sz, btn_bottom);
        draw_tool_bg(kHitTogglePause, pause_r, style_.paused, palette.gold);
        DrawIconPausePlay(
            play_tri_geo_.Get(), target_.Get(), brush,
            (pause_r.left + pause_r.right) / 2.0f,
            (pause_r.top + pause_r.bottom) / 2.0f, style_.paused,
            style_.paused ? palette.gold
                          : (hot_ == kHitTogglePause ? palette.text
                                                     : palette.secondary));

        // Subtle separator isolating Clear Trash button
        brush->SetColor(palette.border);
        target_->DrawLine(D2D1::Point2F(clear_l - 4.0f, btn_top + 4.0f),
                          D2D1::Point2F(clear_l - 4.0f, btn_bottom - 4.0f),
                          brush, 0.85f);

        // Clear unpinned Trash
        const D2D1_RECT_F clear_r =
            D2D1::RectF(clear_l, btn_top, clear_l + btn_sz, btn_bottom);
        draw_tool_bg(kHitClearUnpinned, clear_r, false, palette.danger);
        DrawIconTrash(target_.Get(), brush, round_stroke.Get(),
                      (clear_r.left + clear_r.right) / 2.0f,
                      (clear_r.top + clear_r.bottom) / 2.0f,
                      hot_ == kHitClearUnpinned ? palette.danger
                                                : palette.secondary);

        brush->SetColor(palette.border);
        target_->DrawLine(D2D1::Point2F(settings_l - 4.0f, btn_top + 4.0f),
                          D2D1::Point2F(settings_l - 4.0f, btn_bottom - 4.0f),
                          brush, 0.85f);

        // Settings gear
        const D2D1_RECT_F gear_r =
            D2D1::RectF(settings_l, btn_top, settings_l + btn_sz, btn_bottom);
        draw_tool_bg(kHitOpenSettings, gear_r, false, palette.accent);
        DrawIconGear(target_.Get(), brush, round_stroke.Get(),
                     (gear_r.left + gear_r.right) / 2.0f,
                     (gear_r.top + gear_r.bottom) / 2.0f,
                     hot_ == kHitOpenSettings ? palette.text
                                              : palette.secondary);

        // Close cross
        const D2D1_RECT_F close_r =
            D2D1::RectF(close_l, btn_top, close_l + btn_sz, btn_bottom);
        draw_tool_bg(kHitClose, close_r, false, palette.danger);
        DrawIconCross(target_.Get(), brush, round_stroke.Get(),
                      (close_r.left + close_r.right) / 2.0f,
                      (close_r.top + close_r.bottom) / 2.0f, 3.8f,
                      hot_ == kHitClose ? palette.text : palette.secondary,
                      1.4f);
    }

    const float banner = style_.paused ? kClipboardPauseBanner : 0.0f;
    if (style_.paused) {
        const D2D1_RECT_F box = D2D1::RectF(
            left, top + kClipboardHeader, right, top + kClipboardHeader + banner);
        D2D1_COLOR_F fill = palette.gold;
        fill.a = dark_ ? 0.16f : 0.11f;
        brush->SetColor(fill);
        target_->FillRoundedRectangle(D2D1::RoundedRect(box, 5.0f, 5.0f),
                                      brush);
        draw(L"记录已暂停 · 点击顶栏 ▶ 恢复，现有历史与百宝箱仍可检索粘贴",
             meta_format_.Get(),
             D2D1::RectF(left + 8.0f, box.top, right - 6.0f, box.bottom),
             palette.gold);
    }

    // 2. 8-Tab Segmented Bar with Live Counts on All Non-Zero Tabs
    {
        const float tab_y = top + kClipboardHeader + banner;
        const D2D1_RECT_F strip_bg = D2D1::RectF(
            left, tab_y + 1.0f, right, tab_y + kClipboardTabs - 2.0f);
        brush->SetColor(palette.surface);
        target_->FillRoundedRectangle(D2D1::RoundedRect(strip_bg, 6.5f, 6.5f),
                                      brush);

        int enabled = 0;
        for (int f = 0; f < kClipTabCount; ++f) {
            if (style_.tabs[f]) ++enabled;
        }
        if (enabled == 0) enabled = 1;
        const float tab_w = (right - left) / static_cast<float>(enabled);
        int slot = 0;
        for (int f = 0; f < kClipTabCount; ++f) {
            if (!style_.tabs[f] && !(enabled == 1 && f == 0)) continue;
            const bool active = static_cast<uint32_t>(f) == filter_;
            const bool tab_hot = hot_ == kHitTabBase + f;
            const float x0 = left + slot * tab_w;
            const float x1 = left + (slot + 1) * tab_w;
            const D2D1_RECT_F pill = D2D1::RectF(
                x0 + 2.0f, tab_y + 3.0f, x1 - 2.0f, tab_y + kClipboardTabs - 4.0f);
            if (active) {
                brush->SetColor(dark_ ? D2D1::ColorF(0xFFFFFF, 0.13f)
                                      : D2D1::ColorF(0xFFFFFF, 0.97f));
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(pill, 5.0f, 5.0f), brush);
                brush->SetColor(palette.border);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(pill, 5.0f, 5.0f), brush, 0.9f);
            } else if (tab_hot) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(pill, 5.0f, 5.0f), brush);
            }

            std::wstring label = kClipboardTabsText[f];
            if (tab_counts_[f] > 0 || (active && tab_counts_[f] == 0)) {
                const std::wstring cstr =
                    tab_counts_[f] > 99
                        ? L" 99+"
                        : (L" " + std::to_wstring(tab_counts_[f]));
                if (split || active || (tab_w >= 54.0f && label.size() <= 2)) {
                    label += cstr;
                }
            }
            D2D1_COLOR_F tab_color =
                active ? palette.accent
                       : (tab_hot ? palette.text : palette.secondary);
            if (!active && !tab_hot && tab_counts_[f] == 0) {
                tab_color.a *= 0.50f;
            }
            draw(label, clip_tab_format_.Get(), pill, tab_color);
            ++slot;
        }
    }

    // 2b. Content Hub Sub-Category Chips (when 百宝箱 tab is active)
    if (filter_ == 7) {
        for (const HitBox& hb : hits_) {
            if (hb.kind < kHitHubCatBase ||
                hb.kind >= kHitHubCatBase + kHubCatCount) {
                continue;
            }
            const int c = hb.kind - kHitHubCatBase;
            const bool active = (c == hub_cat_);
            const bool ch_hot = (hot_ == hb.kind);
            if (active) {
                D2D1_COLOR_F af = palette.accent;
                af.a = dark_ ? 0.22f : 0.12f;
                brush->SetColor(af);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 10.0f, 10.0f), brush);
                brush->SetColor(palette.accent);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 10.0f, 10.0f), brush, 0.9f);
            } else {
                brush->SetColor(ch_hot ? palette.hover : palette.surface);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 10.0f, 10.0f), brush);
                brush->SetColor(palette.border);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(hb.rect, 10.0f, 10.0f), brush, 0.8f);
            }
            draw(kHubCatsText[c], clip_tab_format_.Get(), hb.rect,
                 active ? palette.accent
                        : (ch_hot ? palette.text : palette.secondary));
        }
    }

    // 3. Master List Rows
    for (size_t i = 0; i < items_.size(); ++i) {
        const ItemBox& box = items_[i];
        const bool selected = box.index == selected_;
        const bool inspected = split && box.index == inspected_index_;
        const bool multi = box.item.clip_selected;
        const bool pin_hot = hot_ == kHitPinBase + box.index;
        const bool del_hot = hot_ == kHitDeleteBase + box.index;
        const bool prev_hot = hot_ == kHitPreviewBase + box.index;
        const bool hovered =
            hot_ == box.index || pin_hot || del_hot || prev_hot;
        const bool entry = box.item.clip_entry;
        const bool is_hub = entry && box.item.clip.kind == L"hub";
        const bool is_code =
            entry && IsCodeEntry(box.item.clip, box.item.comment);

        const D2D1_RECT_F card_r =
            D2D1::RectF(box.rect.left + 1.0f, box.rect.top + 1.5f,
                        box.rect.right - 1.0f, box.rect.bottom - 1.5f);
        if (entry && (selected || multi || hovered || inspected)) {
            D2D1_COLOR_F fill = palette.accent;
            fill.a = (selected || multi)
                         ? (dark_ ? 0.21f : 0.11f)
                         : (inspected ? (dark_ ? 0.12f : 0.065f)
                                      : (dark_ ? 0.085f : 0.045f));
            brush->SetColor(fill);
            target_->FillRoundedRectangle(D2D1::RoundedRect(card_r, 7.5f, 7.5f),
                                          brush);
            if (selected || multi || inspected) {
                D2D1_COLOR_F stroke_c = palette.accent;
                stroke_c.a = (selected || multi) ? (dark_ ? 0.48f : 0.32f)
                                                 : (dark_ ? 0.26f : 0.18f);
                brush->SetColor(stroke_c);
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(card_r, 7.5f, 7.5f), brush, 1.0f);
            }
        } else if (is_code && style_.density != 0) {
            brush->SetColor(palette.code_surface);
            target_->FillRoundedRectangle(D2D1::RoundedRect(card_r, 7.5f, 7.5f),
                                          brush);
        }

        if (entry && box.item.clip.pinned) {
            brush->SetColor(palette.gold);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(card_r.left + 2.0f, card_r.top + 6.0f,
                                card_r.left + 4.2f, card_r.bottom - 6.0f),
                    1.1f, 1.1f),
                brush);
        }

        const float row_top = box.rect.top;
        const float row_bottom = box.rect.bottom;
        const float row_cy = (row_top + row_bottom) / 2.0f;
        float x = box.rect.left + 7.0f;

        // Keycap slot badge 1-9 (or multi-select check dot).
        if (entry && multi) {
            brush->SetColor(palette.accent);
            target_->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(x + 7.5f, row_cy), 7.0f, 7.0f),
                brush);
            draw(L"✓", clip_tab_format_.Get(),
                 D2D1::RectF(x, row_cy - 8.0f, x + 15.0f, row_cy + 8.0f),
                 palette.accent_text);
            x += 20.0f;
        } else if (entry && i < 9) {
            const D2D1_RECT_F cap =
                D2D1::RectF(x, row_cy - 8.0f, x + 16.0f, row_cy + 8.0f);
            brush->SetColor(selected ? palette.accent : palette.surface);
            target_->FillRoundedRectangle(D2D1::RoundedRect(cap, 4.0f, 4.0f),
                                          brush);
            draw(std::to_wstring(i + 1), clip_tab_format_.Get(), cap,
                 selected ? palette.accent_text : palette.secondary);
            x += 21.0f;
        } else if (entry) {
            x += 4.0f;
        }

        // Leading visual: wide aspect-fit image banner, color swatch, or folder tile.
        const bool compact = style_.density == 0;
        if (entry && box.item.clip.kind == L"image") {
            const float vh = std::min(row_h - 10.0f, compact ? 28.0f : 44.0f);
            const float vw = compact ? 44.0f : 72.0f;
            const D2D1_RECT_F area = D2D1::RectF(
                x, row_top + (row_h - vh) * 0.5f, x + vw,
                row_top + (row_h + vh) * 0.5f);
            DrawCheckerboard(target_.Get(), brush, area, dark_);
            ID2D1Bitmap* bitmap = Thumbnail(
                !box.item.clip.thumb_file.empty() ? box.item.clip.thumb_file
                                                  : box.item.clip.image_file,
                false);
            if (bitmap) {
                const D2D1_SIZE_F size = bitmap->GetSize();
                float w = vw, h = vh;
                if (size.width > 0 && size.height > 0) {
                    const float sc = std::min(vw / size.width, vh / size.height);
                    w = size.width * sc;
                    h = size.height * sc;
                }
                const D2D1_RECT_F dst = D2D1::RectF(
                    area.left + (vw - w) * 0.5f, area.top + (vh - h) * 0.5f,
                    area.left + (vw + w) * 0.5f, area.top + (vh + h) * 0.5f);
                target_->DrawBitmap(bitmap, dst, 1.0f,
                                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
            brush->SetColor(palette.border);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(area, 4.5f, 4.5f),
                                          brush, 0.9f);
            x += vw + 8.0f;
        } else if (entry && !box.item.clip.color.empty()) {
            const float visual = std::min(row_h - 12.0f, 28.0f);
            const D2D1_RECT_F area = D2D1::RectF(
                x, row_top + (row_h - visual) * 0.5f, x + visual,
                row_top + (row_h + visual) * 0.5f);
            DrawCheckerboard(target_.Get(), brush, area, dark_);
            brush->SetColor(ParseHexColor(box.item.clip.color));
            target_->FillRoundedRectangle(D2D1::RoundedRect(area, 5.0f, 5.0f),
                                          brush);
            brush->SetColor(palette.border);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(area, 5.0f, 5.0f),
                                          brush, 0.9f);
            x += visual + 7.0f;
        } else if (entry && box.item.clip.kind == L"files") {
            const float visual = std::min(row_h - 12.0f, 28.0f);
            const D2D1_RECT_F area = D2D1::RectF(
                x, row_top + (row_h - visual) * 0.5f, x + visual,
                row_top + (row_h + visual) * 0.5f);
            const D2D1_COLOR_F teal =
                dark_ ? D2D1::ColorF(0x4DB6AC) : D2D1::ColorF(0x0D9488);
            D2D1_COLOR_F fill = teal;
            fill.a = dark_ ? 0.18f : 0.11f;
            brush->SetColor(fill);
            target_->FillRoundedRectangle(D2D1::RoundedRect(area, 5.0f, 5.0f),
                                          brush);
            DrawIconFolder(target_.Get(), brush,
                           (area.left + area.right) * 0.5f,
                           (area.top + area.bottom) * 0.5f, teal);
            x += visual + 7.0f;
        }

        const float hover_icons_w =
            split ? (is_hub ? 26.0f : 48.0f) : (is_hub ? 48.0f : 68.0f);
        const float actions_reserve =
            !entry ? 8.0f
                   : (hovered ? hover_icons_w
                              : (box.item.clip.pinned ? 24.0f : 8.0f));
        const float text_right = box.rect.right - actions_reserve;

        // Semantic type pill + multi-line preview
        float text_x = x;
        const float single_line_h =
            is_code ? 14.5f : (clip_font_dip_ * 1.32f);
        if (!box.item.comment.empty()) {
            const D2D1_COLOR_F tag_c =
                TagColorFor(box.item.comment, dark_, palette);
            float raw_tag_w = 0.0f;
            CachedLayout(clip_tab_format_.Get(), box.item.comment, 512.0f,
                         24.0f, &raw_tag_w);
            const float tag_w = std::max(26.0f, raw_tag_w + 8.0f);
            const float pill_top = compact ? (row_cy - 8.0f) : (row_top + 4.5f);
            const D2D1_RECT_F pill_r =
                D2D1::RectF(x, pill_top, x + tag_w, pill_top + 16.0f);
            D2D1_COLOR_F pfill = tag_c;
            pfill.a = dark_ ? 0.20f : 0.11f;
            brush->SetColor(pfill);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(pill_r, 4.0f, 4.0f), brush);
            draw(box.item.comment, clip_tab_format_.Get(), pill_r, tag_c);
            text_x += tag_w + 5.0f;
        }

        const float meta_h = compact ? 0.0f : 13.5f;
        const float text_top =
            entry ? (compact ? (row_cy - single_line_h * 0.5f - 0.5f)
                             : (row_top + 4.5f))
                  : row_top + (row_h - 18.0f) * 0.5f;
        const float text_max_h =
            std::max(16.0f, row_h - (entry ? (meta_h + 7.5f) : 6.0f));
        const float text_h =
            std::min(text_max_h, lines * single_line_h + 3.0f);

        std::wstring shown_text = box.item.text;
        if (entry && box.item.clip.kind == L"image") {
            if (!box.item.clip.ocr.empty()) {
                shown_text = box.item.clip.ocr;
            }
        }
        IDWriteTextFormat* row_fmt = clip_format_.Get();
        if (is_code && clip_code_format_) {
            row_fmt = clip_code_format_.Get();
        } else if (is_hub &&
                   (box.item.clip.sub == L"symbol" ||
                    box.item.clip.sub == L"kaomoji") &&
                   clip_hub_symbol_format_) {
            row_fmt = clip_hub_symbol_format_.Get();
        }

        if (!shown_text.empty() && row_fmt) {
            const float avail_w = std::max(24.0f, text_right - text_x);
            ComPtr<IDWriteTextLayout> layout;
            if (entry && query_.empty()) {
                layout = CachedLayout(row_fmt, shown_text, avail_w, text_h);
            } else if (entry && hi_brush) {
                LayoutCacheKey hkey;
                hkey.format = row_fmt;
                hkey.w_q = static_cast<int32_t>(std::lround(avail_w * 4.0f));
                hkey.h_q = static_cast<int32_t>(std::lround(text_h * 4.0f));
                hkey.text.reserve(shown_text.size() + 1 + query_.size());
                hkey.text.append(shown_text);
                hkey.text.push_back(L'\x01');
                hkey.text.append(query_);
                const auto hit = clip_hl_cache_.find(hkey);
                if (hit != clip_hl_cache_.end()) {
                    layout = hit->second;
                } else if (SUCCEEDED(dwrite_->CreateTextLayout(
                               shown_text.c_str(),
                               static_cast<UINT32>(shown_text.size()), row_fmt,
                               static_cast<float>(hkey.w_q) * 0.25f,
                               static_cast<float>(hkey.h_q) * 0.25f,
                               &layout))) {
                    ApplyQueryHighlights(layout.Get(), shown_text, query_,
                                         hi_brush.Get());
                    if (clip_hl_cache_.size() >= 160) clip_hl_cache_.clear();
                    clip_hl_cache_.emplace(std::move(hkey), layout);
                }
            } else if (SUCCEEDED(dwrite_->CreateTextLayout(
                           shown_text.c_str(),
                           static_cast<UINT32>(shown_text.size()), row_fmt,
                           avail_w, text_h, &layout))) {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            if (layout) {
                brush->SetColor(entry ? (box.item.clip.missing ? palette.danger
                                                               : palette.text)
                                      : palette.secondary);
                target_->DrawTextLayout(
                    D2D1::Point2F(text_x, text_top), layout.Get(), brush,
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Metadata line
        if (entry && !compact) {
            std::wstring meta;
            meta.reserve(64);
            auto add_bit = [&](const std::wstring& s) {
                if (s.empty()) return;
                if (!meta.empty()) meta += L" · ";
                meta += s;
            };
            if (is_hub) {
                add_bit(box.item.clip.note);
                if (box.item.clip.sub == L"template") {
                    add_bit(L"实时动态展开");
                }
            } else {
                if (box.item.clip.missing) add_bit(L"缓存已缺失");
                if (!box.item.clip.otp.empty()) {
                    add_bit(L"验证码 " + box.item.clip.otp);
                }
                if (style_.show_source && !box.item.clip.app.empty()) {
                    add_bit(box.item.clip.app);
                }
                add_bit(
                    FormatRelativeTime(box.item.clip.time_ms, frame_now_ticks));
                if (box.item.clip.kind == L"image" && box.item.clip.img_w) {
                    add_bit(std::to_wstring(box.item.clip.img_w) + L"×" +
                            std::to_wstring(box.item.clip.img_h));
                } else if (box.item.clip.kind == L"files" &&
                           box.item.clip.file_count) {
                    add_bit(std::to_wstring(box.item.clip.file_count) +
                            L" 个文件");
                } else {
                    add_bit(FormatByteCount(box.item.clip.bytes));
                }
                if (box.item.clip.use > 1) {
                    add_bit(L"复用 " + std::to_wstring(box.item.clip.use) +
                            L" 次");
                }
                if (!box.item.clip.note.empty()) {
                    add_bit(box.item.clip.note);
                } else if (!box.item.clip.url_title.empty()) {
                    add_bit(box.item.clip.url_title);
                }
            }
            if (!meta.empty()) {
                draw(meta, meta_format_.Get(),
                     D2D1::RectF(x, row_bottom - meta_h - 2.0f, text_right,
                                 row_bottom - 1.5f),
                     palette.secondary);
            }
        }

        // Trailing action icons
        if (entry) {
            float act_rx = box.rect.right - 2.0f;
            const D2D1_RECT_F pin_r =
                D2D1::RectF(act_rx - 20.0f, row_cy - 10.0f, act_rx,
                            row_cy + 10.0f);
            act_rx -= 22.0f;

            D2D1_RECT_F del_r{};
            if (!is_hub) {
                del_r = D2D1::RectF(act_rx - 20.0f, row_cy - 10.0f, act_rx,
                                    row_cy + 10.0f);
                act_rx -= 22.0f;
            }
            const D2D1_RECT_F prev_r =
                D2D1::RectF(act_rx - 20.0f, row_cy - 10.0f, act_rx,
                            row_cy + 10.0f);

            if (hovered) {
                if (!split) {
                    if (prev_hot) {
                        D2D1_COLOR_F pf = palette.accent;
                        pf.a = dark_ ? 0.22f : 0.12f;
                        brush->SetColor(pf);
                        target_->FillRoundedRectangle(
                            D2D1::RoundedRect(prev_r, 4.5f, 4.5f), brush);
                    }
                    DrawIconEye(eye_geo_.Get(), target_.Get(), brush,
                                round_stroke.Get(),
                                (prev_r.left + prev_r.right) * 0.5f, row_cy,
                                prev_hot ? palette.accent : palette.secondary);
                }

                if (!is_hub) {
                    if (del_hot) {
                        D2D1_COLOR_F df = palette.danger;
                        df.a = dark_ ? 0.24f : 0.14f;
                        brush->SetColor(df);
                        target_->FillRoundedRectangle(
                            D2D1::RoundedRect(del_r, 4.5f, 4.5f), brush);
                    }
                    DrawIconTrash(target_.Get(), brush, round_stroke.Get(),
                                  (del_r.left + del_r.right) * 0.5f, row_cy,
                                  del_hot ? palette.danger : palette.secondary);
                }
            }

            if (box.item.clip.pinned || hovered) {
                if (pin_hot) {
                    D2D1_COLOR_F sf =
                        box.item.clip.pinned ? palette.gold : palette.accent;
                    sf.a = dark_ ? 0.22f : 0.12f;
                    brush->SetColor(sf);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(pin_r, 4.5f, 4.5f), brush);
                }
                DrawIconStar(
                    box.item.clip.pinned ? star_filled_geo_.Get()
                                         : star_hollow_geo_.Get(),
                    target_.Get(), brush, round_stroke.Get(),
                    (pin_r.left + pin_r.right) * 0.5f, row_cy,
                    box.item.clip.pinned,
                    box.item.clip.pinned
                        ? palette.gold
                        : (pin_hot ? palette.accent : palette.secondary));
            }
        }

        if (i + 1 < items_.size()) {
            const ItemBox& next = items_[i + 1];
            const bool next_sel =
                next.index == selected_ || next.item.clip_selected ||
                (split && next.index == inspected_index_);
            const bool next_hot =
                hot_ == next.index || hot_ == kHitPinBase + next.index ||
                hot_ == kHitDeleteBase + next.index ||
                hot_ == kHitPreviewBase + next.index;
            if (!selected && !multi && !hovered && !inspected && !next_sel &&
                !next_hot) {
                const float dy = std::floor(box.rect.bottom) + 0.5f;
                brush->SetColor(palette.border);
                target_->DrawLine(D2D1::Point2F(x, dy),
                                  D2D1::Point2F(box.rect.right - 8.0f, dy),
                                  brush, 0.75f);
            }
        }
    }

    // 4. Master List Interactive Scrollbar
    if (scrollbar_thumb_.bottom > scrollbar_thumb_.top) {
        const bool sb_hot = hot_ == kHitScrollbar || dragging_scrollbar_;
        if (sb_hot) {
            brush->SetColor(palette.surface);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(scrollbar_track_, 3.5f, 3.5f), brush);
        }
        D2D1_RECT_F thumb = scrollbar_thumb_;
        if (sb_hot) {
            thumb.left -= 1.0f;
            thumb.right += 1.0f;
        }
        brush->SetColor(sb_hot
                            ? palette.accent
                            : (dark_ ? D2D1::ColorF(0xFFFFFF, 0.26f)
                                     : D2D1::ColorF(0x000000, 0.22f)));
        target_->FillRoundedRectangle(D2D1::RoundedRect(thumb, 2.5f, 2.5f),
                                      brush);
    }

    // 5. Right-Hand Live Inspector Pane (in Split Mode)
    if (split) {
        const float div_x =
            std::floor(kShadowMargin + kClipboardMasterRightOffset + 5.0f) +
            0.5f;
        brush->SetColor(palette.border);
        target_->DrawLine(
            D2D1::Point2F(div_x, inspector_pane_rect_.top + 2.0f),
            D2D1::Point2F(div_x, inspector_pane_rect_.bottom - 2.0f), brush,
            0.85f);
        PaintClipboardInspectorPane(brush, inspector_pane_rect_);
    }

    // 6. Footer + Clickable Undo Pill
    int entry_count = 0;
    int multi_count = 0;
    for (const CandidateItem& item : raw_items_) {
        if (item.clip_entry) ++entry_count;
        if (item.clip_selected) ++multi_count;
    }
    const float footer_y = top + card_height_ - kClipboardFooter;
    brush->SetColor(palette.border);
    target_->DrawLine(D2D1::Point2F(left, footer_y),
                      D2D1::Point2F(right, footer_y), brush, 0.8f);

    float footer_right = right;
    if (undo_count_ > 0) {
        const D2D1_RECT_F undo_r = D2D1::RectF(
            right - 88.0f, footer_y + 3.0f, right,
            footer_y + kClipboardFooter - 3.0f);
        footer_right = undo_r.left - 8.0f;
        const bool u_hot = hot_ == kHitUndo;
        D2D1_COLOR_F uf = palette.accent;
        uf.a = u_hot ? (dark_ ? 0.30f : 0.18f) : (dark_ ? 0.18f : 0.10f);
        brush->SetColor(uf);
        target_->FillRoundedRectangle(D2D1::RoundedRect(undo_r, 5.0f, 5.0f),
                                      brush);
        brush->SetColor(palette.accent);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(undo_r, 5.0f, 5.0f),
                                      brush, 0.85f);
        draw(L"↶ 撤销 (" + std::to_wstring(undo_count_) + L")",
             clip_tab_format_.Get(), undo_r, palette.accent);
    }

    std::wstring footer_text;
    D2D1_COLOR_F footer_color = palette.secondary;
    if (!toast_text_.empty()) {
        footer_text = L"✓ " + toast_text_;
        footer_color = palette.accent;
    } else if (hot_ == kHitSearchBox) {
        footer_text =
            L"直接输入字母/拼音首字母即可过滤 · Ctrl+V 粘贴检索词 · 输入后 0-9 自然打字";
        footer_color = palette.text;
    } else if (hot_ == kHitToggleDigitMode) {
        footer_text = digit_search_mode_
                          ? L"当前 0-9 直接输入数字检索（点击切回 1-9 快捷粘贴，Ctrl+F）"
                          : L"当前空搜索时 1-9 快捷粘贴（点击切换为纯数字检索，Ctrl+F）";
        footer_color = palette.text;
    } else if (hot_ == kHitCreateNew) {
        footer_text =
            L"手动新建文本 / 动态模板（支持 {{date}} {{time}} {{uuid}}，Ctrl+N）";
        footer_color = palette.text;
    } else if (hot_ == kHitToggleLayout) {
        footer_text = split ? L"切换为紧凑单列视图"
                            : L"切换为双栏实时检视工作台";
        footer_color = palette.text;
    } else if (hot_ == kHitTogglePause) {
        footer_text = style_.paused ? L"恢复自动记录剪贴板"
                                    : L"临时暂停记录（复制敏感密码前可开启）";
        footer_color = palette.text;
    } else if (hot_ == kHitClearUnpinned) {
        footer_text = L"清空未固定历史记录（支持 Ctrl+Z 一键撤销）";
        footer_color = palette.text;
    } else if (hot_ == kHitOpenSettings) {
        footer_text = L"打开 PIME 剪贴板设置与备份管理";
        footer_color = palette.text;
    } else if (hot_ == kHitUndo) {
        footer_text = L"撤销上一次删除或清空操作（Ctrl+Z）";
        footer_color = palette.text;
    } else if (multi_count > 0) {
        footer_text = L"已选 " + std::to_wstring(multi_count) +
                      L" 项 · Del 删除 · Ctrl+P 收藏 · 右键依次连续粘贴";
        footer_color = palette.accent;
    } else if (!query_.empty()) {
        footer_text = L"匹配 " + std::to_wstring(entry_count) +
                      L" 条 · Space 多词 · Alt+1-9/↵ 粘贴 · Shift+↵ 纯文本";
    } else {
        footer_text =
            L"共 " + std::to_wstring(entry_count) +
            (split
                 ? L" 条 · 1-9/↵ 粘贴 · Shift+↵ 纯文本 · Space 翻阅预览 · Ctrl+N 新建"
                 : L" 条 · 1-9/↵ 粘贴 · Shift+↵ 纯文本 · Space 详情预览 · Ctrl+N 新建");
    }
    draw(footer_text, meta_format_.Get(),
         D2D1::RectF(left, footer_y + 2.0f, footer_right,
                     footer_y + kClipboardFooter - 2.0f),
         footer_color);
}

void CandidateWindow::Paint() {
    if (!hwnd_) return;
    if (!EnsureTargets(window_width_, window_height_)) return;

    const Palette palette = PaletteFor(dark_);
    const float top = kShadowMargin;
    const float bottom = kShadowMargin + card_height_;
    const D2D1_ROUNDED_RECT card = D2D1::RoundedRect(
        D2D1::RectF(kShadowMargin, top, kShadowMargin + card_width_, bottom),
        kCardRadius, kCardRadius);

    int cached_bg = -1;
    for (int bi = 0; bi < 4; ++bi) {
        if (backdrops_[bi].bitmap && backdrops_[bi].w == active_width_ &&
            backdrops_[bi].h == active_height_ &&
            backdrops_[bi].dpi == dpi_ && backdrops_[bi].dark == dark_) {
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
            brush->SetColor(D2D1::ColorF(0x000000, dark_ ? 0.070f : 0.043f));
            D2D1_ROUNDED_RECT shadow = card;
            shadow.rect.left -= spread;
            shadow.rect.right += spread;
            shadow.rect.top -= spread * 0.45f - dy * 0.5f;
            shadow.rect.bottom += spread * 0.85f + dy;
            shadow.radiusX += spread * 0.45f;
            shadow.radiusY += spread * 0.45f;
            target_->FillRoundedRectangle(shadow, brush);
        }

        brush->SetColor(palette.card);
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
            target_->DrawTextLayout(D2D1::Point2F(px - preedit_scroll_x_, py),
                                    preedit_layout_.Get(), brush);
            if (preedit_caret_x_ >= 0.0f) {
                const float cx =
                    std::clamp(px + preedit_caret_x_ - preedit_scroll_x_,
                               pre_clip.left + 1.2f, pre_clip.right - 1.2f);
                const float half_w = editing_preedit_ ? 1.15f : 0.7f;
                const D2D1_RECT_F caret_bar = D2D1::RectF(
                    cx - half_w, py + (editing_preedit_ ? 2.8f : 4.2f),
                    cx + half_w,
                    py + preedit_height_ - (editing_preedit_ ? 2.8f : 4.2f));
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
                        brush->SetColor(palette.accent);
                        target_->DrawText(
                            box.item.label.c_str(),
                            static_cast<UINT32>(box.item.label.size()),
                            label_format_.Get(), pill, brush,
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    }
                    x += pill_w + 7.0f;
                } else {
                    brush->SetColor(is_selected ? palette.accent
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
                        target_->CreateSolidColorBrush(palette.accent,
                                                       &hi_brush_);
                        clip_hl_cache_.clear();
                        cand_diff_cache_.clear();
                    } else {
                        hi_brush_->SetColor(palette.accent);
                    }
                    if (hi_brush_) {
                        IDWriteTextFormat* tf =
                            (is_selected && text_bold_format_)
                                ? text_bold_format_.Get()
                                : text_format_.Get();
                        const float box_h = vertical_ ? (row_height_ - 2.0f)
                                                      : (row_height_ - 4.0f);
                        const float max_w =
                            std::max(48.0f, box.text_width + 8.0f);
                        LayoutCacheKey dkey;
                        dkey.format = tf;
                        dkey.w_q =
                            static_cast<int32_t>(std::lround(max_w * 4.0f));
                        dkey.h_q =
                            static_cast<int32_t>(std::lround(box_h * 4.0f));
                        dkey.text.reserve(cur.size() + 1 + ref.size());
                        dkey.text.append(cur);
                        dkey.text.push_back(L'\x01');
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
            if (vertical_) {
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
                const float div_top =
                    top + (preedit_height_ > 0.0f ? (preedit_height_ + 7.0f)
                                                  : 8.0f);
                target_->DrawLine(D2D1::Point2F(divider_x, div_top),
                                  D2D1::Point2F(divider_x, bottom - 8.0f),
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
                brush->SetColor(hot ? palette.accent : palette.secondary);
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
        for (const HitBox& hit : inspector_hits_) {
            if (inside(hit.rect)) return hit.kind;
        }
        for (const HitBox& hit : hits_) {
            if (inside(hit.rect)) return hit.kind;
        }
        for (const ItemBox& item : items_) {
            if (inside(item.rect)) return item.index;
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
    bool inspector_changed = false;
    if (clipboard_ && style_.split_layout && !preview_open_) {
        // Hover-lock: only update inspected_index_ when hovering a master-list
        // row (left pane). Moving diagonally right into the Inspector pane
        // keeps inspected_index_ locked so buttons never shift away!
        if (dip_x < 0.0f || dip_x < inspector_pane_left_ - 6.0f) {
            int row_idx = -1;
            if (hit >= 0 && hit < kHitPinBase) {
                row_idx = hit;
            } else if (hit >= kHitPinBase && hit < kHitDeleteBase) {
                row_idx = hit - kHitPinBase;
            } else if (hit >= kHitDeleteBase && hit < kHitPreviewBase) {
                row_idx = hit - kHitDeleteBase;
            }
            if (row_idx >= 0 &&
                static_cast<size_t>(row_idx) < raw_items_.size() &&
                raw_items_[row_idx].clip_entry &&
                row_idx != inspected_index_) {
                inspected_index_ = row_idx;
                SyncInspectorData();
                BuildInspectorHits(inspector_pane_rect_.left,
                                   inspector_pane_rect_.top,
                                   inspector_pane_rect_.right,
                                   inspector_pane_rect_.bottom);
                inspector_changed = true;
            }
        }
    }
    if (hot_ == hit && !inspector_changed) return;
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
    if (dragging_window_ || dragging_scrollbar_) {
        dragging_window_ = false;
        dragging_scrollbar_ = false;
        ReleaseCapture();
    }
    toast_text_.clear();
    ignore_next_lbutton_up_ = false;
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
                const int max_first = std::max(
                    0, static_cast<int>(raw_items_.size()) -
                           static_cast<int>(items_.size()));
                delegate_->OnClipboardScrollTo(
                    static_cast<int>(std::lround(ratio * max_first)));
                return 0;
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
            if (!dragging_window_ && !dragging_scrollbar_) {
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
            if (visible_ && delegate_) {
                const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                RECT bounds{};
                GetWindowRect(hwnd_, &bounds);
                if (PtInRect(&bounds, point)) {
                    const int raw = GET_WHEEL_DELTA_WPARAM(wparam);
                    if (wheel_delta_ != 0 && (wheel_delta_ > 0) != (raw > 0)) {
                        wheel_delta_ = 0;
                    }
                    wheel_delta_ += raw;
                    const int notches = wheel_delta_ / WHEEL_DELTA;
                    if (notches != 0) {
                        wheel_delta_ -= notches * WHEEL_DELTA;
                        if (clipboard_) {
                            UINT lines = kClipboardWheelRows;
                            if (!SystemParametersInfoW(SPI_GETWHEELSCROLLLINES,
                                                       0, &lines, 0) ||
                                lines == 0) {
                                lines = kClipboardWheelRows;
                            } else if (lines == WHEEL_PAGESCROLL) {
                                lines = static_cast<UINT>(
                                    std::max<size_t>(1, items_.size()));
                            }
                            POINT client_pt = point;
                            ScreenToClient(hwnd_, &client_pt);
                            const float dip_x =
                                static_cast<float>(client_pt.x) / Scale();
                            if (preview_open_) {
                                ScrollClipboardPreview(
                                    -notches * static_cast<int>(lines));
                            } else if (style_.split_layout &&
                                       dip_x >= inspector_pane_left_ - 4.0f) {
                                ScrollClipboardInspector(
                                    -notches * static_cast<int>(lines), false);
                            } else {
                                delegate_->OnClipboardScrolled(
                                    -notches * static_cast<int>(lines));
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
                const int hit = HitTest(lx, ly);
                if (hit == kHitScrollbar && delegate_ && !items_.empty()) {
                    const float py = static_cast<float>(ly) / Scale();
                    if (py >= scrollbar_thumb_.top &&
                        py <= scrollbar_thumb_.bottom) {
                        scroll_drag_offset_ = py - scrollbar_thumb_.top;
                    } else {
                        scroll_drag_offset_ =
                            (scrollbar_thumb_.bottom - scrollbar_thumb_.top) /
                            2.0f;
                        const float track_h =
                            scrollbar_track_.bottom - scrollbar_track_.top;
                        const float thumb_h =
                            scrollbar_thumb_.bottom - scrollbar_thumb_.top;
                        const float ratio = std::clamp(
                            (py - scroll_drag_offset_ - scrollbar_track_.top) /
                                std::max(1.0f, track_h - thumb_h),
                            0.0f, 1.0f);
                        const int max_first = std::max(
                            0, static_cast<int>(raw_items_.size()) -
                                   static_cast<int>(items_.size()));
                        delegate_->OnClipboardScrollTo(
                            static_cast<int>(std::lround(ratio * max_first)));
                    }
                    dragging_scrollbar_ = true;
                    SetCapture(hwnd_);
                    Paint();
                    return 0;
                }
                if (hit == kHitNone) {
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
            } else if (style_.split_layout && inspector_valid_ &&
                       static_cast<float>(rx) / Scale() >=
                           inspector_pane_left_ - 4.0f) {
                delegate_->OnClipboardContext(inspected_index_, screen);
            } else {
                delegate_->OnClipboardContextEmpty(screen);
            }
            suppress_deactivate_close_ = false;
            return 0;
        }
        case WM_LBUTTONUP: {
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
                const int active_target =
                    preview_open_ ? preview_index_ : inspected_index_;
                const ClipInsight& active_insight =
                    preview_open_ ? preview_insight_ : inspector_insight_;

                if (hit >= 0 && hit < kHitPinBase) {
                    delegate_->OnClipboardClicked(hit,
                                                  (wparam & MK_CONTROL) != 0,
                                                  (wparam & MK_SHIFT) != 0,
                                                  false);
                } else if (hit >= kHitPinBase && hit < kHitDeleteBase) {
                    delegate_->OnClipboardPin(hit - kHitPinBase);
                } else if (hit >= kHitDeleteBase && hit < kHitPreviewBase) {
                    delegate_->OnClipboardDelete(hit - kHitDeleteBase);
                } else if (hit >= kHitPreviewBase && hit < kHitTabBase) {
                    delegate_->OnClipboardPreview(hit - kHitPreviewBase);
                } else if (hit >= kHitTabBase &&
                           hit < kHitTabBase + kClipTabCount) {
                    delegate_->OnClipboardFilter(hit - kHitTabBase);
                } else if (hit >= kHitHubCatBase &&
                           hit < kHitHubCatBase + kHubCatCount) {
                    delegate_->OnClipboardHubCategory(hit - kHitHubCatBase);
                } else if (hit == kHitClose) {
                    delegate_->OnClipboardClose();
                } else if (hit == kHitClearQuery) {
                    delegate_->OnClipboardClearQuery();
                } else if (hit == kHitSearchBox) {
                    FocusPopup();
                    delegate_->OnClipboardSearchBoxClicked();
                } else if (hit == kHitToggleDigitMode) {
                    delegate_->OnClipboardToggleDigitMode();
                } else if (hit == kHitCreateNew) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardCreateNew();
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitToggleLayout) {
                    delegate_->OnClipboardToggleLayout();
                } else if (hit == kHitUndo) {
                    delegate_->OnClipboardUndo();
                } else if (hit == kHitTogglePause) {
                    delegate_->OnClipboardTogglePause();
                } else if (hit == kHitClearUnpinned) {
                    delegate_->OnClipboardClearUnpinned();
                } else if (hit == kHitOpenSettings) {
                    delegate_->OnClipboardOpenSettings();
                } else if (hit == kHitPreviewBack) {
                    CloseClipboardPreview();
                } else if (hit == kHitInspectorPin) {
                    delegate_->OnClipboardPin(active_target);
                } else if (hit == kHitInspectorNote ||
                           hit == kHitInspectorEdit) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardInspectorEdit(
                        active_target, hit == kHitInspectorNote);
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitInsightPaste) {
                    if (!active_insight.paste_value.empty()) {
                        delegate_->OnClipboardPasteText(
                            active_insight.paste_value,
                            (wparam & MK_CONTROL) != 0);
                    }
                } else if (hit >= kHitColorChip0 && hit <= kHitColorChip2) {
                    const std::wstring& chip =
                        active_insight.color_chips[hit - kHitColorChip0];
                    if (!chip.empty()) {
                        delegate_->OnClipboardPasteText(chip, true);
                    }
                } else if (hit >= kHitPreviewAct0 && hit <= kHitPreviewAct2) {
                    suppress_deactivate_close_ = true;
                    delegate_->OnClipboardPreviewAction(active_target,
                                                        hit - kHitPreviewAct0);
                    suppress_deactivate_close_ = false;
                } else if (hit == kHitPreviewAct3) {
                    POINT anchor{lx, ly};
                    for (const HitBox& hb :
                         (preview_open_ ? hits_ : inspector_hits_)) {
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
                    delegate_->OnClipboardInspectorMore(active_target, anchor);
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
            }
            return 0;
        case WM_DPICHANGED: {
            dpi_ = HIWORD(wparam);
            caret_cache_valid_ = false;
            thumbnails_.clear();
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
