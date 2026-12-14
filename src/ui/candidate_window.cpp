#include "ui/candidate_window.h"

#include <d2d1helper.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "common/log.h"
#include "common/win_util.h"

using Microsoft::WRL::ComPtr;

namespace pimewin {
namespace {

constexpr wchar_t kClassName[] = L"PimeCandidateWindow";
constexpr UINT_PTR kBadgeTimer = 1;
constexpr UINT_PTR kToastTimer = 2;
constexpr float kCardRadius = 10.0f;
constexpr float kShadowMargin = 12.0f;
constexpr float kChipWidth = 32.0f;
constexpr float kChipHeight = 26.0f;
constexpr float kArrowWidth = 22.0f;
constexpr float kItemGap = 2.0f;
// A URL strip stops growing here; longer addresses show their tail.
constexpr float kMaxUrlWidth = 560.0f;

// Clipboard panel geometry (DIPs).
constexpr float kClipboardWidth = 440.0f;
constexpr float kClipboardHeader = 46.0f;
constexpr float kClipboardTabs = 34.0f;
constexpr float kClipboardFooter = 30.0f;
constexpr float kClipboardPauseBanner = 26.0f;
// Default wheel stride; overridden by the system "lines per notch" setting.
constexpr int kClipboardWheelRows = 3;
// Hit kinds above the item range. Items use their absolute list index.
constexpr int kHitNone = -1000;
constexpr int kHitPinBase = 1000;
constexpr int kHitDeleteBase = 2000;
constexpr int kHitTabBase = 3000;
constexpr int kHitClose = 4000;
constexpr int kHitClearQuery = 4001;
constexpr wchar_t kClipboardTabsText[6][8] = {L"全部", L"文本", L"图片",
                                              L"链接", L"文件", L"收藏"};
constexpr int kClipboardTabsCount = 6;

float ClipboardRowHeight(uint32_t density) {
    if (density == 0) return 46.0f;
    if (density == 2) return 94.0f;
    return 62.0f;
}

int ClipboardMaxRows(uint32_t density) {
    if (density == 0) return 10;
    if (density == 2) return 6;
    return 8;
}

uint32_t ClipboardPreviewLines(uint32_t density) {
    if (density == 0) return 1;
    if (density == 2) return 4;
    return 2;
}

struct Palette {
    D2D1_COLOR_F card;
    D2D1_COLOR_F border;
    D2D1_COLOR_F text;
    D2D1_COLOR_F secondary;
    D2D1_COLOR_F accent;
    D2D1_COLOR_F accent_text;
    D2D1_COLOR_F hover;
};

Palette PaletteFor(bool dark) {
    Palette p{};
    if (dark) {
        p.card = D2D1::ColorF(0x2A2A2E, 0.98f);
        p.border = D2D1::ColorF(0xFFFFFF, 0.10f);
        p.text = D2D1::ColorF(0xF2F2F5);
        p.secondary = D2D1::ColorF(0xA0A0A8);
        p.accent = D2D1::ColorF(0x4C8DFF);
        // The mode badge is always white on the accent fill, in both themes.
        p.accent_text = D2D1::ColorF(0xFFFFFF);
        p.hover = D2D1::ColorF(0xFFFFFF, 0.08f);
    } else {
        p.card = D2D1::ColorF(0xFEFEFF);
        p.border = D2D1::ColorF(0x000000, 0.09f);
        p.text = D2D1::ColorF(0x1B1B1F);
        p.secondary = D2D1::ColorF(0x7A7A82);
        p.accent = D2D1::ColorF(0x2F6BFF);
        p.accent_text = D2D1::ColorF(0xFFFFFF);
        p.hover = D2D1::ColorF(0x000000, 0.05f);
    }
    return p;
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
                                     DWRITE_TEXT_ALIGNMENT alignment) {
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(factory->CreateTextFormat(family, nullptr,
                                         DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, size,
                                         L"zh-CN", &format))) {
        factory->CreateTextFormat(L"Segoe UI", nullptr,
                                  DWRITE_FONT_WEIGHT_NORMAL,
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

UINT DpiForRect(const RECT& rect) {
    const HMONITOR monitor = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
    UINT x = 96, y = 96;
    if (monitor &&
        SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y))) {
        return x;
    }
    return 96;
}

float MeasureText(IDWriteFactory* factory, IDWriteTextFormat* format,
                  const std::wstring& text) {
    if (text.empty() || !format) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.c_str(),
                                         static_cast<UINT32>(text.size()),
                                         format, 1024.0f, 64.0f, &layout))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.widthIncludingTrailingWhitespace;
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
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(
                                 dwrite_.GetAddressOf()));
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
    DragAcceptFiles(hwnd_, TRUE);
    dpi_ = SystemDpiForWindow(hwnd_);
    return true;
}

void CandidateWindow::Destroy() {
    if (badge_timer_ && hwnd_) KillTimer(hwnd_, kBadgeTimer);
    badge_timer_ = 0;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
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
    target_.Reset();
    bitmap_.Reset();
    target_width_ = target_height_ = 0;
    text_format_.Reset();
    label_format_.Reset();
    comment_format_.Reset();
    chip_format_.Reset();
    clip_format_.Reset();
    meta_format_.Reset();
    thumbnails_.clear();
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

void CandidateWindow::SetDark(bool dark) {
    if (dark_ == dark) return;
    dark_ = dark;
    if (visible_) Paint();
}

void CandidateWindow::SetStyle(bool vertical, uint32_t font_dip) {
    font_dip = std::clamp(font_dip, 12u, 24u);
    if (vertical == vertical_ && font_dip == font_dip_) return;
    vertical_ = vertical;
    font_dip_ = font_dip;
    CreateFormats();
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

void CandidateWindow::CreateFormats() {
    if (!dwrite_) return;
    const float size = static_cast<float>(font_dip_);
    text_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI", size,
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    label_format_ = MakeFormat(dwrite_.Get(), L"Segoe UI",
                               std::max(9.0f, size * 0.67f),
                               DWRITE_TEXT_ALIGNMENT_CENTER);
    comment_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                                 std::max(10.0f, size * 0.73f),
                                 DWRITE_TEXT_ALIGNMENT_LEADING);
    chip_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                              std::max(11.0f, size * 0.87f),
                              DWRITE_TEXT_ALIGNMENT_CENTER);
    clip_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                              std::max(11.0f, size * 0.87f),
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    if (clip_format_) {
        clip_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        clip_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        clip_format_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_DEFAULT, 0.0f,
                                     0.0f);
    }
    meta_format_ = MakeFormat(dwrite_.Get(), L"Microsoft YaHei UI",
                              std::max(10.0f, size * 0.72f),
                              DWRITE_TEXT_ALIGNMENT_LEADING);
    if (meta_format_) {
        meta_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    row_height_ = std::max(34.0f, std::ceil(size * 1.9f));
}

void CandidateWindow::ShowCandidates(const std::vector<CandidateItem>& items,
                                     int page, bool has_prev, bool has_next,
                                     const RECT& caret, int selected) {
    if (!hwnd_) return;
    badge_ = false;
    url_ = false;
    clipboard_ = false;
    page_ = page;
    selected_ = selected;
    has_prev_ = has_prev;
    has_next_ = has_next;
    caret_ = caret;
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
    badge_ = false;
    url_ = true;
    clipboard_ = false;
    url_text_ = text;
    caret_ = caret;
    if (badge_timer_) {
        KillTimer(hwnd_, kBadgeTimer);
        badge_timer_ = 0;
    }
    // Keep the strip on screen for a long address: show its tail, which is
    // what is being typed.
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
    hot_ = -1000;
    LayoutCandidates();
    ShowAt(caret);
}

void CandidateWindow::SetClipboardStyle(const ClipboardStyle& style) {
    style_ = style;
    if (visible_ && clipboard_) {
        LayoutClipboard();
        Paint();
    }
}

void CandidateWindow::ShowClipboard(const std::vector<CandidateItem>& items,
                                    const std::wstring& query, uint32_t filter,
                                    int selected, int first, const RECT& caret) {
    if (!hwnd_) return;
    // The panel keeps the spot it opened at: filtering and scrolling update its
    // contents, not its anchor. Without a reported caret the anchor would
    // otherwise be re-derived from the moving pointer on every redraw.
    const bool anchored = visible_ && clipboard_;
    badge_ = false;
    url_ = false;
    clipboard_ = true;
    query_ = query;
    filter_ = filter >= kClipboardTabsCount ? kClipboardTabsCount - 1 : filter;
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
    LayoutClipboard();
    if (anchored) {
        Paint();
    } else {
        ShowAt(caret);
    }
}

void CandidateWindow::ShowClipboardToast(const std::wstring& text) {
    if (!hwnd_ || !visible_ || !clipboard_) return;
    toast_text_ = text;
    if (toast_timer_) KillTimer(hwnd_, kToastTimer);
    toast_timer_ = SetTimer(hwnd_, kToastTimer, 1500, nullptr);
    Paint();
}

void CandidateWindow::LayoutClipboard() {
    items_.clear();
    hits_.clear();
    const float top = kShadowMargin;
    const int total = static_cast<int>(raw_items_.size());
    const float row = ClipboardRowHeight(style_.density);
    const int max_rows = ClipboardMaxRows(style_.density);
    const int rows = std::max(1, std::min(total, max_rows));
    if (selected_ < 0) selected_ = 0;
    if (selected_ >= total) selected_ = total > 0 ? total - 1 : 0;
    if (selected_ < clipboard_first_) clipboard_first_ = selected_;
    if (selected_ >= clipboard_first_ + rows) {
        clipboard_first_ = selected_ - rows + 1;
    }
    const int max_first = std::max(0, total - rows);
    clipboard_first_ = std::clamp(clipboard_first_, 0, max_first);

    const float banner = style_.paused ? kClipboardPauseBanner : 0.0f;
    const float list_top = top + kClipboardHeader + banner + kClipboardTabs;
    const float left = kShadowMargin + 8.0f;
    const float right = kShadowMargin + kClipboardWidth - 8.0f;
    const float row_right = total > rows ? right - 6.0f : right;
    for (int i = 0; i < rows && clipboard_first_ + i < total; ++i) {
        const int index = clipboard_first_ + i;
        ItemBox box;
        box.rect = D2D1::RectF(left, list_top + i * row, row_right,
                               list_top + (i + 1) * row);
        box.item = raw_items_[index];
        box.index = index;
        items_.push_back(std::move(box));

        HitBox pin;
        pin.kind = kHitPinBase + index;
        pin.rect = D2D1::RectF(box.rect.right - 30.0f, box.rect.top + 4.0f,
                               box.rect.right - 6.0f, box.rect.bottom - 4.0f);
        hits_.push_back(pin);
        HitBox del;
        del.kind = kHitDeleteBase + index;
        del.rect = D2D1::RectF(box.rect.right - 58.0f, box.rect.top + 4.0f,
                               box.rect.right - 34.0f, box.rect.bottom - 4.0f);
        hits_.push_back(del);
    }

    const float tab_y = top + kClipboardHeader + banner;
    int enabled = 0;
    for (int f = 0; f < kClipboardTabsCount; ++f) {
        if (style_.tabs[f]) ++enabled;
    }
    if (enabled == 0) {
        style_.tabs[0] = true;
        enabled = 1;
    }
    const float tab_w =
        (kClipboardWidth - 16.0f) / static_cast<float>(enabled);
    int slot = 0;
    for (int f = 0; f < kClipboardTabsCount; ++f) {
        if (!style_.tabs[f]) continue;
        HitBox tab;
        tab.kind = kHitTabBase + f;
        tab.rect = D2D1::RectF(left + slot * tab_w, tab_y,
                               left + (slot + 1) * tab_w, tab_y + kClipboardTabs);
        hits_.push_back(tab);
        ++slot;
    }
    if (!query_.empty()) {
        HitBox clear;
        clear.kind = kHitClearQuery;
        clear.rect = D2D1::RectF(right - 56.0f, top + 10.0f, right - 36.0f,
                                 top + kClipboardHeader - 8.0f);
        hits_.push_back(clear);
    }
    HitBox close;
    close.kind = kHitClose;
    close.rect = D2D1::RectF(right - 26.0f, top + 10.0f, right - 2.0f,
                             top + kClipboardHeader - 8.0f);
    hits_.push_back(close);

    card_width_ = kClipboardWidth;
    card_height_ = kClipboardHeader + banner + kClipboardTabs +
                   rows * row + kClipboardFooter;
    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;
}

void CandidateWindow::LayoutCandidates() {
    items_.clear();
    hits_.clear();
    const float top = kShadowMargin;
    const float row = row_height_;
    auto item_width = [&](const CandidateItem& item) {
        const float label_width =
            item.label.empty()
                ? 0.0f
                : std::max(8.0f, MeasureText(dwrite_.Get(), label_format_.Get(),
                                            item.label));
        const float text_width =
            MeasureText(dwrite_.Get(), text_format_.Get(), item.text);
        const float comment_width =
            MeasureText(dwrite_.Get(), comment_format_.Get(), item.comment);
        float width = 5.0f + label_width + (item.label.empty() ? 0.0f : 3.0f) +
                      text_width + 5.0f;
        if (!item.comment.empty()) width += 6.0f + comment_width;
        return width;
    };

    if (vertical_) {
        float widest = 0.0f;
        for (const auto& item : raw_items_) {
            widest = std::max(widest, item_width(item));
        }
        const bool footer = has_prev_ || has_next_;
        const float footer_height = footer ? std::max(24.0f, row * 0.7f) : 0.0f;
        float y = top + 4.0f;
        for (const auto& item : raw_items_) {
            ItemBox box;
            box.rect = D2D1::RectF(kShadowMargin + 8.0f, y + 1.0f,
                                   kShadowMargin + 8.0f + widest, y + row - 1.0f);
            box.item = item;
            box.index = static_cast<int>(items_.size());
            items_.push_back(std::move(box));
            y += row;
        }
        card_width_ = widest + 16.0f;
        card_height_ = (y - top) + footer_height + 4.0f;
        if (footer) {
            // Page arrows sit in a footer row at the bottom right.
            const float hit_top = y + 2.0f;
            const float hit_bottom = y + footer_height - 2.0f;
            float right = kShadowMargin + card_width_ - 8.0f;
            if (has_next_) {
                HitBox hit;
                hit.rect = D2D1::RectF(right - kArrowWidth, hit_top, right,
                                       hit_bottom);
                hit.kind = -1;
                hits_.push_back(hit);
                right -= kArrowWidth;
            }
            if (has_prev_) {
                HitBox hit;
                hit.rect = D2D1::RectF(right - kArrowWidth, hit_top, right,
                                       hit_bottom);
                hit.kind = -2;
                hits_.push_back(hit);
            }
        }
    } else {
        // One row: the page the engine hands over is already cut to the
        // length budget, so the strip just lays it out left to right.
        const float bottom = top + row;
        float x = kShadowMargin + 8.0f;
        for (const auto& item : raw_items_) {
            const float width = item_width(item);
            ItemBox box;
            box.rect = D2D1::RectF(x, top + 3.0f, x + width, bottom - 3.0f);
            box.item = item;
            box.index = static_cast<int>(items_.size());
            items_.push_back(std::move(box));
            x += width + kItemGap;
        }
        if (!raw_items_.empty()) {
            x += 4.0f;
            if (has_prev_) {
                HitBox hit;
                hit.rect = D2D1::RectF(x, top + 2.0f, x + kArrowWidth,
                                       bottom - 2.0f);
                hit.kind = -2;
                hits_.push_back(hit);
                x += kArrowWidth;
            }
            if (has_next_) {
                HitBox hit;
                hit.rect = D2D1::RectF(x, top + 2.0f, x + kArrowWidth,
                                       bottom - 2.0f);
                hit.kind = -1;
                hits_.push_back(hit);
                x += kArrowWidth;
            }
        }
        card_width_ = x + 8.0f - kShadowMargin;
        card_height_ = row;
    }

    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;
}

void CandidateWindow::ShowModeBadge(bool chinese, const RECT& caret) {
    if (!hwnd_) return;
    badge_ = true;
    url_ = false;
    clipboard_ = false;
    chinese_ = chinese;
    items_.clear();
    hits_.clear();
    caret_ = caret;

    const float top = kShadowMargin;
    const float x = kShadowMargin + 8.0f;
    chip_rect_ = D2D1::RectF(x, top + (row_height_ - kChipHeight) / 2.0f,
                             x + kChipWidth,
                             top + (row_height_ + kChipHeight) / 2.0f);
    card_width_ = kChipWidth + 16.0f;
    card_height_ = row_height_;
    window_width_ = card_width_ + kShadowMargin * 2.0f;
    window_height_ = card_height_ + kShadowMargin * 2.0f;
    ShowAt(caret);
    badge_timer_ = SetTimer(hwnd_, kBadgeTimer, 900, nullptr);
}

void CandidateWindow::ShowAt(const RECT& caret) {
    dpi_ = DpiForRect(caret);
    const float scale = Scale();
    const UINT width = static_cast<UINT>(std::ceil(window_width_ * scale));
    const UINT height = static_cast<UINT>(std::ceil(window_height_ * scale));

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    GetMonitorInfoW(MonitorFromRect(&caret, MONITOR_DEFAULTTONEAREST), &monitor);

    const float gap = 6.0f * scale;
    float x = static_cast<float>(caret.left);
    float y = static_cast<float>(caret.bottom) + gap;
    if (y + height > monitor.rcWork.bottom) {
        y = static_cast<float>(caret.top) - static_cast<float>(height) - gap;
    }
    if (x + width > monitor.rcWork.right) {
        x = static_cast<float>(monitor.rcWork.right - width);
    }
    if (x < monitor.rcWork.left) x = static_cast<float>(monitor.rcWork.left);
    if (y < monitor.rcWork.top) y = static_cast<float>(monitor.rcWork.top);

    origin_x_ = static_cast<int>(std::lround(x));
    origin_y_ = static_cast<int>(std::lround(y));
    Paint();
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    visible_ = true;
}

bool CandidateWindow::EnsureTargets(float width_dip, float height_dip) {
    const float scale = Scale();
    const UINT width = static_cast<UINT>(std::max(1.0f, std::ceil(width_dip * scale)));
    const UINT height = static_cast<UINT>(std::max(1.0f, std::ceil(height_dip * scale)));
    if (target_ && width == target_width_ && height == target_height_) {
        target_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        return true;
    }

    target_.Reset();
    bitmap_.Reset();
    if (memory_dc_) {
        if (old_bitmap_) SelectObject(memory_dc_, old_bitmap_);
        old_bitmap_ = nullptr;
        DeleteDC(memory_dc_);
        memory_dc_ = nullptr;
    }
    if (dib_) {
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    dib_bits_ = nullptr;

    if (FAILED(wic_->CreateBitmap(
            width, height, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad, bitmap_.GetAddressOf()))) {
        return false;
    }
    D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED),
        static_cast<float>(dpi_), static_cast<float>(dpi_));
    if (FAILED(d2d_->CreateWicBitmapRenderTarget(bitmap_.Get(), properties,
                                                 target_.GetAddressOf()))) {
        return false;
    }
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(width);
    info.bmiHeader.biHeight = -static_cast<LONG>(height);  // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    memory_dc_ = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    dib_ = CreateDIBSection(memory_dc_, &info, DIB_RGB_COLORS, &dib_bits_,
                            nullptr, 0);
    if (!dib_ || !dib_bits_) return false;
    old_bitmap_ = SelectObject(memory_dc_, dib_);
    target_width_ = width;
    target_height_ = height;
    return true;
}

ID2D1Bitmap* CandidateWindow::Thumbnail(const std::wstring& relative) {
    if (relative.empty() || !wic_ || !target_) return nullptr;
    const auto cached = thumbnails_.find(relative);
    if (cached != thumbnails_.end()) return cached->second.Get();
    const std::wstring path = ClipboardAssetPath(relative);
    if (!FileExists(path)) return nullptr;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic_->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
            &decoder))) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic_->CreateFormatConverter(&converter))) return nullptr;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    ComPtr<ID2D1Bitmap> bitmap;
    if (FAILED(target_->CreateBitmapFromWicBitmap(converter.Get(), nullptr,
                                                  &bitmap))) {
        return nullptr;
    }
    thumbnails_[relative] = bitmap;
    return bitmap.Get();
}

void CandidateWindow::PaintClipboard(ID2D1SolidColorBrush* brush) {
    const Palette palette = PaletteFor(dark_);
    const float top = kShadowMargin;
    const float left = kShadowMargin + 8.0f;
    const float right = kShadowMargin + kClipboardWidth - 8.0f;
    const float row_h = ClipboardRowHeight(style_.density);
    const uint32_t lines = ClipboardPreviewLines(style_.density);
    auto relative_time = [](uint64_t ms) -> std::wstring {
        if (!ms) return {};
        SYSTEMTIME then{}, now{};
        FILETIME ft{};
        ULARGE_INTEGER value{};
        value.QuadPart = ms * 10000ull + 116444736000000000ull;
        ft.dwLowDateTime = value.LowPart;
        ft.dwHighDateTime = value.HighPart;
        FileTimeToSystemTime(&ft, &then);
        GetLocalTime(&now);
        SYSTEMTIME t = then;
        t.wMilliseconds = 0;
        SYSTEMTIME n = now;
        n.wMilliseconds = 0;
        FILETIME a{}, b{};
        SystemTimeToFileTime(&t, &a);
        SystemTimeToFileTime(&n, &b);
        ULARGE_INTEGER ua{}, ub{};
        ua.LowPart = a.dwLowDateTime; ua.HighPart = a.dwHighDateTime;
        ub.LowPart = b.dwLowDateTime; ub.HighPart = b.dwHighDateTime;
        const int64_t seconds =
            static_cast<int64_t>((ub.QuadPart - ua.QuadPart) / 10000000ull);
        if (seconds < 60) return L"刚刚";
        if (seconds < 3600)
            return std::to_wstring(seconds / 60) + L" 分钟前";
        if (seconds < 86400)
            return std::to_wstring(seconds / 3600) + L" 小时前";
        if (seconds < 172800) return L"昨天";
        return std::to_wstring(then.wMonth) + L"月" +
               std::to_wstring(then.wDay) + L"日";
    };
    auto format_bytes = [](uint64_t bytes) -> std::wstring {
        if (!bytes) return {};
        if (bytes < 1024) return std::to_wstring(bytes) + L" B";
        if (bytes < 1024 * 1024) {
            wchar_t buffer[32] = {};
            swprintf_s(buffer, L"%.1f KB", bytes / 1024.0);
            return buffer;
        }
        wchar_t buffer[32] = {};
        swprintf_s(buffer, L"%.1f MB", bytes / (1024.0 * 1024.0));
        return buffer;
    };
    auto draw = [&](const std::wstring& text, IDWriteTextFormat* format,
                    D2D1_RECT_F box, const D2D1_COLOR_F& color) {
        if (text.empty() || !format) return;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), format,
                box.right - box.left, box.bottom - box.top, &layout))) {
            return;
        }
        brush->SetColor(color);
        target_->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(),
                                brush);
    };
    auto draw_ellipsis = [&](const std::wstring& text,
                             IDWriteTextFormat* format, D2D1_RECT_F box,
                             const D2D1_COLOR_F& color) {
        if (text.empty() || !format) return;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), format,
                box.right - box.left, box.bottom - box.top, &layout))) {
            return;
        }
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        dwrite_->CreateEllipsisTrimmingSign(layout.Get(), ellipsis.GetAddressOf());
        layout->SetTrimming(&trimming, ellipsis.Get());
        brush->SetColor(color);
        target_->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(),
                                brush);
    };

    // Search header: search pill, magnifier, query + caret, clear button, close.
    {
        const float cy = top + kClipboardHeader / 2.0f;
        const bool empty = query_.empty();
        const D2D1_RECT_F search_box =
            D2D1::RectF(left, top + 8.0f, right - 32.0f,
                        top + kClipboardHeader - 6.0f);
        brush->SetColor(dark_ ? D2D1::ColorF(0xFFFFFF, 0.06f)
                              : D2D1::ColorF(0x000000, 0.04f));
        target_->FillRoundedRectangle(D2D1::RoundedRect(search_box, 7.0f, 7.0f),
                                       brush);
        D2D1_COLOR_F sb_border = empty ? palette.border : palette.accent;
        if (!empty) sb_border.a = 0.55f;
        brush->SetColor(sb_border);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(search_box, 7.0f, 7.0f),
                                       brush, 1.0f);

        brush->SetColor(empty ? palette.secondary : palette.accent);
        target_->DrawEllipse(
            D2D1::Ellipse(D2D1::Point2F(left + 13.0f, cy - 1.0f), 4.8f, 4.8f),
            brush, 1.4f);
        target_->DrawLine(D2D1::Point2F(left + 16.5f, cy + 2.5f),
                          D2D1::Point2F(left + 20.5f, cy + 6.5f), brush, 1.4f);

        const float query_left = left + 27.0f;
        const float query_right = right - (empty ? 38.0f : 58.0f);
        draw_ellipsis(empty ? L"输入关键词搜索剪贴板…" : query_,
                      text_format_.Get(),
                      D2D1::RectF(query_left, top + 7.0f, query_right,
                                  top + kClipboardHeader - 5.0f),
                      empty ? palette.secondary : palette.text);
        if (!empty) {
            const float qw =
                MeasureText(dwrite_.Get(), text_format_.Get(), query_);
            const float cx = std::min(query_left + qw + 2.0f, query_right - 1.0f);
            brush->SetColor(palette.accent);
            target_->DrawLine(D2D1::Point2F(cx, top + 14.0f),
                              D2D1::Point2F(cx, top + kClipboardHeader - 12.0f),
                              brush, 1.5f);
            const D2D1_RECT_F clr_rect =
                D2D1::RectF(right - 56.0f, top + 11.0f, right - 36.0f,
                            top + kClipboardHeader - 9.0f);
            if (hot_ == kHitClearQuery) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(clr_rect, 5.0f, 5.0f), brush);
            }
            draw(L"×", comment_format_.Get(), clr_rect,
                 hot_ == kHitClearQuery ? palette.text : palette.secondary);
        }
        const D2D1_RECT_F close_rect =
            D2D1::RectF(right - 26.0f, top + 10.0f, right - 2.0f,
                        top + kClipboardHeader - 8.0f);
        if (hot_ == kHitClose) {
            brush->SetColor(palette.hover);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(close_rect, 6.0f, 6.0f), brush);
        }
        draw(L"×", comment_format_.Get(), close_rect,
             hot_ == kHitClose ? palette.text : palette.secondary);
    }

    const float banner = style_.paused ? kClipboardPauseBanner : 0.0f;
    if (style_.paused) {
        const D2D1_RECT_F box =
            D2D1::RectF(left, top + kClipboardHeader, right,
                        top + kClipboardHeader + banner);
        D2D1_COLOR_F fill = palette.accent;
        fill.a = dark_ ? 0.10f : 0.06f;
        brush->SetColor(fill);
        target_->FillRoundedRectangle(D2D1::RoundedRect(box, 6.0f, 6.0f),
                                       brush);
        draw(L"剪贴板记录已暂停 · 仍可粘贴已有内容", meta_format_.Get(),
             D2D1::RectF(left + 10.0f, box.top, right - 8.0f, box.bottom),
             palette.secondary);
    }

    // Tabs, in the order the plugin/style leaves enabled.
    {
        const float tab_y = top + kClipboardHeader + banner;
        int enabled = 0;
        for (int f = 0; f < kClipboardTabsCount; ++f)
            if (style_.tabs[f]) ++enabled;
        if (enabled == 0) enabled = 1;
        const float tab_w = (kClipboardWidth - 16.0f) / static_cast<float>(enabled);
        int slot = 0;
        for (int f = 0; f < kClipboardTabsCount; ++f) {
            if (!style_.tabs[f] && !(enabled == 1 && f == 0)) continue;
            const bool active = static_cast<uint32_t>(f) == filter_;
            const bool tab_hot = hot_ == kHitTabBase + f;
            const float x0 = left + slot * tab_w;
            const float x1 = left + (slot + 1) * tab_w;
            if (!active && tab_hot) {
                brush->SetColor(palette.hover);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(x0 + 3.0f, tab_y + 3.0f, x1 - 3.0f,
                                    tab_y + kClipboardTabs - 5.0f),
                        5.0f, 5.0f),
                    brush);
            }
            draw(kClipboardTabsText[f], label_format_.Get(),
                 D2D1::RectF(x0, tab_y, x1, tab_y + kClipboardTabs - 4.0f),
                 active ? palette.accent
                        : (tab_hot ? palette.text : palette.secondary));
            if (active) {
                brush->SetColor(palette.accent);
                target_->DrawLine(D2D1::Point2F(x0 + 10.0f,
                                                tab_y + kClipboardTabs - 3.0f),
                                  D2D1::Point2F(x1 - 10.0f,
                                                tab_y + kClipboardTabs - 3.0f),
                                  brush, 2.0f);
            }
            ++slot;
        }
        brush->SetColor(palette.border);
        target_->DrawLine(D2D1::Point2F(left, tab_y + kClipboardTabs),
                          D2D1::Point2F(right, tab_y + kClipboardTabs), brush,
                          1.0f);
    }

    auto color_of = [](const std::wstring& hex) -> D2D1_COLOR_F {
        std::wstring body = hex;
        if (!body.empty() && body[0] == L'#') body.erase(0, 1);
        auto value = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return 0;
        };
        if (body.size() == 8) {  // #AARRGGBB
            const int a = value(body[0]) * 16 + value(body[1]);
            const int r = value(body[2]) * 16 + value(body[3]);
            const int g = value(body[4]) * 16 + value(body[5]);
            const int b = value(body[6]) * 16 + value(body[7]);
            return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, a / 255.f);
        }
        if (body.size() == 6) {
            const int r = value(body[0]) * 16 + value(body[1]);
            const int g = value(body[2]) * 16 + value(body[3]);
            const int b = value(body[4]) * 16 + value(body[5]);
            return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f);
        }
        return D2D1::ColorF(0xFFFFFF);
    };

    const D2D1_COLOR_F danger = D2D1::ColorF(0xE04F5F);

    // Rows.
    for (size_t i = 0; i < items_.size(); ++i) {
        const ItemBox& box = items_[i];
        const bool selected = box.index == selected_;
        const bool multi = box.item.clip_selected;
        const bool pin_hot = hot_ == kHitPinBase + box.index;
        const bool del_hot = hot_ == kHitDeleteBase + box.index;
        const bool hovered = hot_ == box.index || pin_hot || del_hot;
        if (selected || multi || hovered) {
            D2D1_COLOR_F fill = palette.accent;
            fill.a = (selected || multi) ? (dark_ ? 0.26f : 0.14f)
                                         : (dark_ ? 0.14f : 0.07f);
            brush->SetColor(fill);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(box.rect.left + 2.0f, box.rect.top + 1.0f,
                                box.rect.right - 2.0f, box.rect.bottom - 1.0f),
                    6.0f, 6.0f),
                brush);
        }
        const float row_top = box.rect.top;
        const float row_bottom = box.rect.bottom;
        const bool entry = box.item.clip_entry;
        float x = left + 6.0f;
        if (entry && i < 9) {
            draw(std::to_wstring(i + 1), label_format_.Get(),
                 D2D1::RectF(left + 2.0f, row_top, left + 18.0f, row_bottom),
                 selected ? palette.accent : palette.secondary);
            x = left + 22.0f;
        }

        // Leading visual: thumbnail, colour swatch or file tile.
        float visual = 0.0f;
        if (entry && box.item.clip.kind == L"image") {
            visual = std::min(row_h - 10.0f, 56.0f);
            const D2D1_RECT_F area = D2D1::RectF(
                x, row_top + (row_h - visual) / 2.0f, x + visual,
                row_top + (row_h + visual) / 2.0f);
            ID2D1Bitmap* bitmap = Thumbnail(box.item.clip.thumb_file);
            if (bitmap) {
                const D2D1_SIZE_F size = bitmap->GetSize();
                float w = visual, h = visual;
                if (size.width > 0 && size.height > 0) {
                    const float scale =
                        std::min(visual / size.width, visual / size.height);
                    w = size.width * scale;
                    h = size.height * scale;
                }
                const D2D1_RECT_F dst = D2D1::RectF(
                    area.left + (visual - w) / 2.0f,
                    area.top + (visual - h) / 2.0f,
                    area.left + (visual + w) / 2.0f,
                    area.top + (visual + h) / 2.0f);
                target_->DrawBitmap(bitmap, dst, 1.0f,
                                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                brush->SetColor(palette.border);
                target_->DrawRoundedRectangle(D2D1::RoundedRect(area, 4.f, 4.f),
                                              brush, 1.0f);
                draw(L"图", comment_format_.Get(), area, palette.secondary);
            }
            x += visual + 8.0f;
        } else if (entry && !box.item.clip.color.empty()) {
            visual = std::min(row_h - 16.0f, 34.0f);
            const D2D1_RECT_F area = D2D1::RectF(
                x, row_top + (row_h - visual) / 2.0f, x + visual,
                row_top + (row_h + visual) / 2.0f);
            brush->SetColor(color_of(box.item.clip.color));
            target_->FillRoundedRectangle(D2D1::RoundedRect(area, 5.f, 5.f),
                                           brush);
            brush->SetColor(palette.border);
            target_->DrawRoundedRectangle(D2D1::RoundedRect(area, 5.f, 5.f),
                                           brush, 1.0f);
            x += visual + 8.0f;
        } else if (entry && box.item.clip.kind == L"files") {
            visual = std::min(row_h - 16.0f, 34.0f);
            const D2D1_RECT_F area = D2D1::RectF(
                x, row_top + (row_h - visual) / 2.0f, x + visual,
                row_top + (row_h + visual) / 2.0f);
            D2D1_COLOR_F fill = palette.accent;
            fill.a = dark_ ? 0.22f : 0.12f;
            brush->SetColor(fill);
            target_->FillRoundedRectangle(D2D1::RoundedRect(area, 5.f, 5.f),
                                           brush);
            draw(L"件", comment_format_.Get(), area, palette.accent);
            x += visual + 8.0f;
        }

        // Type pill.
        if (!box.item.comment.empty()) {
            const float tag_w = std::max(
                30.0f, MeasureText(dwrite_.Get(), comment_format_.Get(),
                                   box.item.comment) + 10.0f);
            const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                D2D1::RectF(x, row_top + 6.0f, x + tag_w, row_top + 26.0f),
                5.0f, 5.0f);
            D2D1_COLOR_F fill = palette.accent;
            fill.a = dark_ ? 0.22f : 0.12f;
            brush->SetColor(fill);
            target_->FillRoundedRectangle(pill, brush);
            draw(box.item.comment, comment_format_.Get(),
                 D2D1::RectF(x + 5.0f, row_top + 4.0f, x + tag_w,
                             row_top + 26.0f),
                 palette.accent);
            x += tag_w + 8.0f;
        }

        const float text_right = box.rect.right - (entry ? 66.0f : 10.0f);
        const float meta_h = 16.0f;
        const float text_top = row_top + 4.0f;
        const float text_max_h =
            std::max(15.0f, row_h - (entry ? (meta_h + 7.0f) : 8.0f));
        const float text_h =
            std::min(text_max_h, lines * font_dip_ * 1.32f + 2.0f);
        ComPtr<IDWriteTextLayout> layout;
        if (!box.item.text.empty() && clip_format_ &&
            SUCCEEDED(dwrite_->CreateTextLayout(
                box.item.text.c_str(),
                static_cast<UINT32>(box.item.text.size()), clip_format_.Get(),
                std::max(20.0f, text_right - x), text_h, &layout))) {
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER,
                                     0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            dwrite_->CreateEllipsisTrimmingSign(layout.Get(),
                                                ellipsis.GetAddressOf());
            layout->SetTrimming(&trimming, ellipsis.Get());
            target_->PushAxisAlignedClip(
                D2D1::RectF(x, text_top, text_right, text_top + text_max_h),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            brush->SetColor(entry ? palette.text : palette.secondary);
            target_->DrawTextLayout(D2D1::Point2F(x, text_top),
                                    layout.Get(), brush);
            target_->PopAxisAlignedClip();
        }

        // Metadata: source app · age · size · note.
        if (entry) {
            std::vector<std::wstring> bits;
            if (style_.show_source && !box.item.clip.app.empty())
                bits.push_back(box.item.clip.app);
            const std::wstring age = relative_time(box.item.clip.time_ms);
            if (!age.empty()) bits.push_back(age);
            if (box.item.clip.kind == L"files" && box.item.clip.file_count) {
                bits.push_back(std::to_wstring(box.item.clip.file_count) +
                               L" 个项目");
            } else {
                const std::wstring size = format_bytes(box.item.clip.bytes);
                if (!size.empty()) bits.push_back(size);
            }
            if (!box.item.clip.color.empty())
                bits.push_back(box.item.clip.color);
            if (!box.item.clip.note.empty())
                bits.push_back(L"备注：" + box.item.clip.note);
            else if (!box.item.clip.url_title.empty())
                bits.push_back(box.item.clip.url_title);
            std::wstring meta;
            for (size_t b = 0; b < bits.size(); ++b) {
                if (b) meta += L" · ";
                meta += bits[b];
            }
            if (!meta.empty()) {
                draw_ellipsis(meta, meta_format_.Get(),
                              D2D1::RectF(x, row_bottom - meta_h - 2.0f,
                                          text_right, row_bottom - 2.0f),
                              palette.secondary);
            }
            // Pin star / delete cross with hover pills.
            const float btn_cy = (row_top + row_bottom) / 2.0f;
            const D2D1_RECT_F pin_rect = D2D1::RectF(
                box.rect.right - 30.0f, btn_cy - 12.0f,
                box.rect.right - 6.0f, btn_cy + 12.0f);
            const D2D1_RECT_F del_rect = D2D1::RectF(
                box.rect.right - 58.0f, btn_cy - 12.0f,
                box.rect.right - 34.0f, btn_cy + 12.0f);
            if (box.item.clip.pinned || hovered || selected) {
                if (pin_hot) {
                    D2D1_COLOR_F pfill = palette.accent;
                    pfill.a = dark_ ? 0.22f : 0.12f;
                    brush->SetColor(pfill);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(pin_rect, 5.0f, 5.0f), brush);
                }
                draw(box.item.clip.pinned ? L"★" : L"☆", comment_format_.Get(),
                     pin_rect,
                     (box.item.clip.pinned || pin_hot) ? palette.accent
                                                       : palette.secondary);
            }
            if (hovered || selected) {
                if (del_hot) {
                    D2D1_COLOR_F dfill = danger;
                    dfill.a = dark_ ? 0.24f : 0.14f;
                    brush->SetColor(dfill);
                    target_->FillRoundedRectangle(
                        D2D1::RoundedRect(del_rect, 5.0f, 5.0f), brush);
                }
                draw(L"×", comment_format_.Get(), del_rect,
                     del_hot ? danger : palette.secondary);
            }
            if (multi) {
                brush->SetColor(palette.accent);
                target_->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(box.rect.right - 66.0f,
                                                row_top + 12.0f), 4.5f, 4.5f),
                    brush);
            }
        }
        if (i + 1 < items_.size()) {
            brush->SetColor(palette.border);
            target_->DrawLine(
                D2D1::Point2F(left + 20.0f, box.rect.bottom),
                D2D1::Point2F(box.rect.right - 8.0f, box.rect.bottom), brush,
                1.0f);
        }
    }

    // Subtle vertical scrollbar when the list overflows the viewport.
    if (raw_items_.size() > items_.size() && !items_.empty()) {
        const float list_top = top + kClipboardHeader + banner + kClipboardTabs;
        const float track_top = list_top + 4.0f;
        const float track_bottom =
            list_top + static_cast<float>(items_.size()) * row_h - 4.0f;
        const float track_h = std::max(16.0f, track_bottom - track_top);
        const float total_f = static_cast<float>(raw_items_.size());
        const float vis_f = static_cast<float>(items_.size());
        const float thumb_h = std::max(24.0f, track_h * (vis_f / total_f));
        const float max_first = std::max(1.0f, total_f - vis_f);
        const float ratio =
            std::clamp(static_cast<float>(clipboard_first_) / max_first, 0.0f,
                       1.0f);
        const float thumb_top = track_top + (track_h - thumb_h) * ratio;
        const float bar_x = kShadowMargin + kClipboardWidth - 7.0f;
        brush->SetColor(dark_ ? D2D1::ColorF(0xFFFFFF, 0.24f)
                              : D2D1::ColorF(0x000000, 0.22f));
        target_->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(bar_x, thumb_top, bar_x + 3.5f, thumb_top + thumb_h),
                2.0f, 2.0f),
            brush);
    }

    // Empty state (the plugin normally sends a placeholder item instead).
    if (items_.empty()) {
        draw(L"剪贴板是空的", text_format_.Get(),
             D2D1::RectF(left, top + kClipboardHeader + banner + kClipboardTabs,
                         right,
                         top + kClipboardHeader + banner + kClipboardTabs +
                             46.0f),
             palette.secondary);
    }

    // Dynamic footer: toast > multi-select > search/count hint.
    int entry_count = 0;
    int multi_count = 0;
    for (const CandidateItem& item : raw_items_) {
        if (item.clip_entry) ++entry_count;
        if (item.clip_selected) ++multi_count;
    }
    const float footer_y = top + card_height_ - kClipboardFooter;
    std::wstring footer_text;
    D2D1_COLOR_F footer_color = palette.secondary;
    if (!toast_text_.empty()) {
        footer_text = toast_text_;
        footer_color = palette.accent;
    } else if (multi_count > 0) {
        footer_text = L"已选 " + std::to_wstring(multi_count) +
                      L" 项 · Delete 删除 · Ctrl+P 固定 · 右键批量 · Esc 取消";
        footer_color = palette.accent;
    } else if (!query_.empty()) {
        footer_text = L"找到 " + std::to_wstring(entry_count) +
                      L" 条 · ↑↓/1-9 选择 · Enter 粘贴 · Esc 清空搜索";
    } else {
        footer_text = L"共 " + std::to_wstring(entry_count) +
                      L" 条 · ↑↓/滚轮 · Enter 粘贴 · Ctrl+单击多选 · 右键更多";
    }
    draw_ellipsis(footer_text, meta_format_.Get(),
                  D2D1::RectF(left, footer_y + 3.0f, right, footer_y + 26.0f),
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

    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    target_->Clear(D2D1::ColorF(0, 0.0f));

    ComPtr<ID2D1SolidColorBrush> brush;
    target_->CreateSolidColorBrush(D2D1::ColorF(0x000000), &brush);

    for (int i = 7; i >= 1; --i) {
        const float grow = static_cast<float>(i) * 1.7f;
        brush->SetColor(D2D1::ColorF(0x000000, 0.016f));
        D2D1_ROUNDED_RECT shadow = card;
        shadow.rect.left -= grow;
        shadow.rect.right += grow;
        shadow.rect.top -= grow * 0.7f;
        shadow.rect.bottom += grow;
        shadow.radiusX += grow * 0.4f;
        shadow.radiusY += grow * 0.4f;
        target_->FillRoundedRectangle(shadow, brush.Get());
    }

    brush->SetColor(palette.card);
    target_->FillRoundedRectangle(card, brush.Get());
    brush->SetColor(palette.border);
    target_->DrawRoundedRectangle(card, brush.Get(), 1.0f);

    if (clipboard_) {
        PaintClipboard(brush.Get());
    } else {
    // Mode chip (badge only). Both modes use the accent fill so the 中/英
    // badge always reads as the same chip.
    if (badge_) {
        D2D1_ROUNDED_RECT chip =
            D2D1::RoundedRect(chip_rect_, 7.0f, 7.0f);
        brush->SetColor(palette.accent);
        target_->FillRoundedRectangle(chip, brush.Get());
    }

    auto draw_text = [&](const std::wstring& text, IDWriteTextFormat* format,
                         D2D1_RECT_F box, const D2D1_COLOR_F& color) {
        if (text.empty() || !format) return;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), format,
                box.right - box.left, box.bottom - box.top, &layout))) {
            return;
        }
        brush->SetColor(color);
        target_->DrawTextLayout(D2D1::Point2F(box.left, box.top), layout.Get(),
                                brush.Get());
    };

    if (badge_) {
        draw_text(chinese_ ? L"中" : L"英", chip_format_.Get(), chip_rect_,
                  palette.accent_text);
    }

    for (size_t i = 0; i < items_.size(); ++i) {
        const ItemBox& box = items_[i];
        if (selected_ == static_cast<int>(i)) {
            D2D1_COLOR_F fill = palette.accent;
            fill.a = dark_ ? 0.30f : 0.16f;
            brush->SetColor(fill);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(box.rect, 6.0f, 6.0f), brush.Get());
            brush->SetColor(palette.accent);
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(box.rect, 6.0f, 6.0f), brush.Get(), 1.0f);
        }
        if (hot_ == static_cast<int>(i)) {
            brush->SetColor(palette.hover);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(box.rect, 6.0f, 6.0f), brush.Get());
        }
        float x = box.rect.left + 5.0f;
        const float text_width =
            MeasureText(dwrite_.Get(), text_format_.Get(), box.item.text);
        const float label_width =
            box.item.label.empty()
                ? 0.0f
                : std::max(8.0f, MeasureText(dwrite_.Get(), label_format_.Get(),
                                            box.item.label));
        if (!box.item.label.empty()) {
            draw_text(box.item.label, label_format_.Get(),
                      D2D1::RectF(x, box.rect.top, x + label_width,
                                  box.rect.bottom),
                      palette.secondary);
            x += label_width + 3.0f;
        }
        const float row_top = box.rect.top;
        const float row_bottom = box.rect.bottom;
        ComPtr<IDWriteTextLayout> text_layout;
        if (SUCCEEDED(dwrite_->CreateTextLayout(
                box.item.text.c_str(),
                static_cast<UINT32>(box.item.text.size()), text_format_.Get(),
                text_width + 2.0f, row_bottom - row_top, &text_layout))) {
            brush->SetColor(palette.text);
            target_->DrawTextLayout(D2D1::Point2F(x, row_top),
                                    text_layout.Get(), brush.Get());
        }
        if (!box.item.comment.empty()) {
            draw_text(box.item.comment, comment_format_.Get(),
                      D2D1::RectF(x + text_width + 6.0f, box.rect.top,
                                  box.rect.right, box.rect.bottom),
                      palette.secondary);
        }
    }

    // Divider + page chevrons.
    if (!hits_.empty()) {
        brush->SetColor(palette.border);
        if (vertical_) {
            // Vertical lists put the arrows in a footer row.
            const float divider_y = hits_.front().rect.top - 4.0f;
            target_->DrawLine(
                D2D1::Point2F(kShadowMargin + 8.0f, divider_y),
                D2D1::Point2F(kShadowMargin + card_width_ - 8.0f, divider_y),
                brush.Get(), 1.0f);
        } else {
            const float divider_x = hits_.front().rect.left - 4.0f;
            target_->DrawLine(D2D1::Point2F(divider_x, top + 8.0f),
                              D2D1::Point2F(divider_x, bottom - 8.0f),
                              brush.Get(), 1.0f);
        }
        for (const HitBox& hit : hits_) {
            const bool hot = hot_ == hit.kind;
            brush->SetColor(hot ? palette.accent : palette.secondary);
            const float cx = (hit.rect.left + hit.rect.right) / 2.0f;
            const float cy = (hit.rect.top + hit.rect.bottom) / 2.0f;
            const float sign = hit.kind == -2 ? -1.0f : 1.0f;
            const float w = 3.2f;
            target_->DrawLine(
                D2D1::Point2F(cx - w * sign, cy - 4.5f),
                D2D1::Point2F(cx + w * sign, cy), brush.Get(), 1.6f);
            target_->DrawLine(
                D2D1::Point2F(cx + w * sign, cy),
                D2D1::Point2F(cx - w * sign, cy + 4.5f), brush.Get(), 1.6f);
        }
    }
    }

    const HRESULT hr = target_->EndDraw();
    if (FAILED(hr)) {
        target_.Reset();
        return;
    }

    // Copy the WIC surface into the layered window's DIB.
    WICRect lock_rect{0, 0, static_cast<INT>(target_width_),
                      static_cast<INT>(target_height_)};
    ComPtr<IWICBitmapLock> lock;
    if (FAILED(bitmap_->Lock(&lock_rect, WICBitmapLockRead,
                             lock.GetAddressOf()))) {
        return;
    }
    UINT stride = 0;
    UINT size = 0;
    BYTE* data = nullptr;
    if (FAILED(lock->GetStride(&stride)) ||
        FAILED(lock->GetDataPointer(&size, &data))) {
        return;
    }
    const size_t row_bytes = static_cast<size_t>(target_width_) * 4;
    auto* dst = static_cast<uint8_t*>(dib_bits_);
    for (UINT y = 0; y < target_height_; ++y) {
        std::memcpy(dst + y * row_bytes, data + static_cast<size_t>(y) * stride,
                    std::min<size_t>(row_bytes, stride));
    }

    POINT destination{origin_x_, origin_y_};
    SIZE window_size{static_cast<LONG>(target_width_),
                     static_cast<LONG>(target_height_)};
    POINT source{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd_, nullptr, &destination, &window_size, memory_dc_,
                        &source, 0, &blend, ULW_ALPHA);
}

int CandidateWindow::HitTest(int x, int y) const {
    // The URL strip is a status display: nothing in it is clickable.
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
    return -1000;
}

void CandidateWindow::UpdateHover(int hit) {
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
    toast_text_.clear();
    ignore_next_lbutton_up_ = false;
    visible_ = false;
    badge_ = false;
    url_ = false;
    clipboard_ = false;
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
    auto* self =
        reinterpret_cast<CandidateWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) return self->HandleMessage(hwnd, message, wparam, lparam);
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT CandidateWindow::HandleMessage(HWND hwnd, UINT message, WPARAM wparam,
                                       LPARAM lparam) {
    switch (message) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_MOUSEMOVE: {
            const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            UpdateHover(hit);
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            UpdateHover(-1000);
            return 0;
        case WM_SETCURSOR: {
            POINT point{};
            GetCursorPos(&point);
            ScreenToClient(hwnd_, &point);
            const int hit = HitTest(point.x, point.y);
            const bool hand = clipboard_ ? hit != kHitNone
                                         : (hit >= -2 || hit == -100);
            SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        case WM_MOUSEWHEEL:
            // Windows' "scroll inactive windows" routing (on by default)
            // delivers the wheel to the hovered window, so it arrives even
            // though this panel never activates. Scroll the clipboard
            // highlight; the list follows it.
            if (clipboard_ && visible_ && delegate_) {
                const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                RECT bounds{};
                GetWindowRect(hwnd_, &bounds);
                if (PtInRect(&bounds, point)) {
                    const int raw = GET_WHEEL_DELTA_WPARAM(wparam);
                    // A precision touchpad emits small counter-deltas as its
                    // inertia settles; start a fresh gesture on reversal so a
                    // stale remainder can't swallow the new direction.
                    if (wheel_delta_ != 0 && (wheel_delta_ > 0) != (raw > 0)) {
                        wheel_delta_ = 0;
                    }
                    wheel_delta_ += raw;
                    const int notches = wheel_delta_ / WHEEL_DELTA;
                    if (notches != 0) {
                        wheel_delta_ -= notches * WHEEL_DELTA;
                        // Follow the system "lines per notch" setting (default
                        // 3) instead of a fixed stride; WHEEL_PAGESCROLL means
                        // advance one screenful of visible rows.
                        UINT lines = kClipboardWheelRows;
                        if (!SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0,
                                                   &lines, 0) ||
                            lines == 0) {
                            lines = kClipboardWheelRows;
                        } else if (lines == WHEEL_PAGESCROLL) {
                            lines = static_cast<UINT>(
                                std::max<size_t>(1, items_.size()));
                        }
                        delegate_->OnClipboardScrolled(
                            -notches * static_cast<int>(lines));
                        // The list moved under a still pointer: the hover must
                        // follow the row now under it, not the old index.
                        POINT cursor{};
                        GetCursorPos(&cursor);
                        ScreenToClient(hwnd_, &cursor);
                        UpdateHover(HitTest(cursor.x, cursor.y));
                    }
                    return 0;
                }
            }
            break;
        case WM_LBUTTONDOWN:
            return 0;
        case WM_LBUTTONDBLCLK: {
            if (!clipboard_ || !delegate_) return 0;
            const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            if (hit >= 0 && hit < kHitPinBase) {
                ignore_next_lbutton_up_ = true;
                delegate_->OnClipboardClicked(hit, (wparam & MK_CONTROL) != 0,
                                              (wparam & MK_SHIFT) != 0, true);
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (!clipboard_ || !delegate_) return 0;
            const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            POINT screen{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ClientToScreen(hwnd_, &screen);
            if (hit >= 0 && hit < kHitPinBase) {
                delegate_->OnClipboardContext(hit, screen);
            } else {
                delegate_->OnClipboardContextEmpty(screen);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (ignore_next_lbutton_up_) {
                ignore_next_lbutton_up_ = false;
                return 0;
            }
            const int hit = HitTest(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            if (clipboard_) {
                if (!delegate_) return 0;
                if (hit >= 0 && hit < kHitPinBase) {
                    delegate_->OnClipboardClicked(hit, (wparam & MK_CONTROL) != 0,
                                                  (wparam & MK_SHIFT) != 0,
                                                  false);
                } else if (hit >= kHitPinBase && hit < kHitDeleteBase) {
                    delegate_->OnClipboardPin(hit - kHitPinBase);
                } else if (hit >= kHitDeleteBase && hit < kHitTabBase) {
                    delegate_->OnClipboardDelete(hit - kHitDeleteBase);
                } else if (hit >= kHitTabBase && hit < kHitClose) {
                    delegate_->OnClipboardFilter(hit - kHitTabBase);
                } else if (hit == kHitClose) {
                    delegate_->OnClipboardClose();
                } else if (hit == kHitClearQuery) {
                    delegate_->OnClipboardClearQuery();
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
