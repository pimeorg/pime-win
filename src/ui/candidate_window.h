// Candidate strip / mode badge, drawn with Direct2D + DirectWrite into a
// layered window. No UI toolkit: one Win32 window, one DIB, one UpdateLayeredWindow.
#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <map>

#include "engine/clipboard_io.h"

namespace pimewin {

struct CandidateItem {
    std::wstring text;
    std::wstring comment;
    std::wstring label;
    // Clipboard rows carry the host-side record parsed from `label`.
    ClipMeta clip;
    bool clip_entry = false;
    bool clip_selected = false;
};

// Clipboard panel presentation, driven by the chain's clipboard settings.
struct ClipboardStyle {
    uint32_t density = 1;  // 0 compact, 1 standard, 2 relaxed
    bool show_source = true;
    bool paused = false;
    bool tabs[6] = {true, true, true, true, true, true};
};

class CandidateWindow {
public:
    struct Delegate {
        virtual void OnCandidatePicked(int slot) = 0;
        virtual void OnPageRequested(int direction) = 0;  // -1 previous, +1 next
        virtual void OnModeToggled() = 0;
        // Clipboard panel (the default no-ops keep the strip delegate small).
        virtual void OnClipboardPicked(int index) { (void)index; }
        // Single/double click with modifiers: the engine maps this to the
        // configured copy/paste behaviour and multi-select.
        virtual void OnClipboardClicked(int index, bool ctrl, bool shift,
                                        bool double_click) {
            (void)ctrl; (void)shift; (void)double_click;
            OnClipboardPicked(index);
        }
        virtual void OnClipboardContext(int index, POINT screen) {
            (void)index; (void)screen;
        }
        virtual void OnClipboardContextEmpty(POINT screen) { (void)screen; }
        virtual void OnClipboardFilesDropped(
            const std::vector<std::wstring>& paths) {
            (void)paths;
        }
        virtual void OnClipboardPin(int index) { (void)index; }
        virtual void OnClipboardDelete(int index) { (void)index; }
        virtual void OnClipboardFilter(int filter) { (void)filter; }
        // Mouse wheel: moves the highlight by `rows` (negative scrolls up).
        virtual void OnClipboardScrolled(int rows) { (void)rows; }
        virtual void OnClipboardClearQuery() {}
        virtual void OnClipboardClose() {}
        virtual ~Delegate() = default;
    };

    CandidateWindow();
    ~CandidateWindow();

    bool Create(Delegate* delegate);
    void Destroy();

    void SetDark(bool dark);
    // 0 = horizontal strip, 1 = vertical list; font is the candidate text
    // size in DIP. Applied to the next paint, and immediately when visible.
    void SetStyle(bool vertical, uint32_t font_dip);

    // `caret` is the composition caret in physical screen pixels. `page` is
    // the zero-based page shown; `has_prev`/`has_next` drive the chevrons.
    // `selected` is the slot space will commit (highlighted, -1 for none).
    void ShowCandidates(const std::vector<CandidateItem>& items, int page,
                        bool has_prev, bool has_next, const RECT& caret,
                        int selected = -1);
    // The address being typed in URL mode: a non-interactive strip labelled
    // 网址, showing the tail of a long address.
    void ShowUrl(const std::wstring& text, const RECT& caret);
    void ShowModeBadge(bool chinese, const RECT& caret);
    // Clipboard panel: a searchable list with tabs, type tags and pin marks.
    // `filter` is 0 all, 1 text, 2 images, 3 links, 4 files, 5 pinned;
    // `selected` is the absolute index in `items`.
    void ShowClipboard(const std::vector<CandidateItem>& items,
                       const std::wstring& query, uint32_t filter, int selected,
                       int first, const RECT& caret);
    void ShowClipboardToast(const std::wstring& text);
    void SetClipboardStyle(const ClipboardStyle& style);
    void Hide();
    HWND hwnd() const { return hwnd_; }
    bool visible() const { return visible_; }
    bool showing_badge() const { return visible_ && badge_; }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam,
                                    LPARAM lparam);

private:
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wparam,
                          LPARAM lparam);

    void CreateFormats();
    void LayoutCandidates();
    void LayoutClipboard();
    void Paint();
    void PaintClipboard(ID2D1SolidColorBrush* brush);
    ID2D1Bitmap* Thumbnail(const std::wstring& relative);
    bool EnsureTargets(float width_dip, float height_dip);
    float Scale() const;
    int HitTest(int x, int y) const;  // -2 prev, -1 next, >=0 slot, -100 chip
    void UpdateHover(int hit);
    void ShowAt(const RECT& caret);

    struct ItemBox {
        D2D1_RECT_F rect{};
        CandidateItem item;
        int index = 0;  // absolute index in the clipboard panel
    };
    struct HitBox {
        D2D1_RECT_F rect{};
        int kind = -100;  // -100 none, -2 prev page, -1 next page
    };

    HWND hwnd_ = nullptr;
    Delegate* delegate_ = nullptr;
    bool visible_ = false;
    bool dark_ = false;
    bool badge_ = false;
    bool url_ = false;
    bool clipboard_ = false;
    std::wstring url_text_;
    std::wstring query_;
    uint32_t filter_ = 0;
    ClipboardStyle style_;
    int clipboard_first_ = 0;
    int wheel_delta_ = 0;  // sub-notch wheel remainder, so trackpads scroll
    bool chinese_ = true;
    bool vertical_ = false;
    uint32_t font_dip_ = 15;
    float row_height_ = 38.0f;
    int page_ = 0;
    int selected_ = -1;
    bool has_prev_ = false;
    bool has_next_ = false;
    UINT dpi_ = 96;
    RECT caret_{};
    std::vector<CandidateItem> raw_items_;
    std::vector<ItemBox> items_;
    std::vector<HitBox> hits_;
    D2D1_RECT_F chip_rect_{};
    float card_width_ = 0;
    float card_height_ = 0;
    float window_width_ = 0;
    float window_height_ = 0;
    int origin_x_ = 0;
    int origin_y_ = 0;
    int hot_ = -100;
    UINT_PTR badge_timer_ = 0;
    UINT_PTR toast_timer_ = 0;
    std::wstring toast_text_;
    bool ignore_next_lbutton_up_ = false;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> label_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> comment_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> chip_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> meta_format_;
    std::map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> thumbnails_;

    Microsoft::WRL::ComPtr<IWICBitmap> bitmap_;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> target_;
    HDC memory_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_bitmap_ = nullptr;
    void* dib_bits_ = nullptr;
    UINT target_width_ = 0;
    UINT target_height_ = 0;
    bool com_initialized_ = false;
};

}  // namespace pimewin
