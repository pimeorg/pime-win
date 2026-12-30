// Candidate strip / mode badge / DeskBox-style Fluent 2 Clipboard & Content Hub
// popup, drawn with Direct2D + DirectWrite into a layered window.
#pragma once

#include <windows.h>

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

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
    bool is_current_clip = false;
    int multi_order = 0;   // 1-based multi-select order badge (DeskBox style)
    int queue_order = 0;   // 1-based sequential paste queue badge (#1, #2...)
};

// Clipboard panel presentation, driven by the chain's clipboard settings.
struct ClipboardStyle {
    uint32_t density = 1;      // 0 compact, 1 standard, 2 relaxed
    bool show_source = true;
    bool paused = false;
    bool split_layout = true;  // true: Standard Polymorphic Card View, false: Compact 1-Line View
    bool tabs[kClipTabCount] = {true, true, true, true, true, true, true, true};
};

class CandidateWindow {
public:
    struct Delegate {
        virtual void OnCandidatePicked(int slot) = 0;
        virtual void OnPageRequested(int direction) = 0;  // -1 previous, +1 next
        virtual void OnModeToggled() = 0;
        virtual void OnCandidateContext(int slot, POINT screen) {
            (void)slot;
            (void)screen;
        }
        // Clipboard panel callbacks.
        virtual void OnClipboardPicked(int index) { (void)index; }
        virtual void OnClipboardQuickPaste(int index, bool plain) {
            (void)plain;
            OnClipboardPicked(index);
        }
        virtual void OnClipboardCopy(int index, bool plain) {
            (void)index;
            (void)plain;
        }
        virtual void OnClipboardQuickAction(int index) { (void)index; }
        virtual void OnClipboardClicked(int index, bool ctrl, bool shift,
                                        bool double_click) {
            (void)ctrl;
            (void)shift;
            (void)double_click;
            OnClipboardPicked(index);
        }
        virtual void OnClipboardContext(int index, POINT screen) {
            (void)index;
            (void)screen;
        }
        virtual void OnClipboardContextEmpty(POINT screen) { (void)screen; }
        virtual void OnClipboardFilesDropped(
            const std::vector<std::wstring>& paths) {
            (void)paths;
        }
        virtual void OnClipboardPin(int index) { (void)index; }
        virtual void OnClipboardDelete(int index) { (void)index; }
        virtual void OnClipboardPreview(int index) { (void)index; }
        virtual void OnClipboardPreviewAction(int index, int action) {
            (void)index;
            (void)action;
        }
        virtual void OnClipboardFilter(int filter) { (void)filter; }
        virtual void OnClipboardHubCategory(int cat) { (void)cat; }
        virtual void OnClipboardScrolled(int rows) { (void)rows; }
        virtual void OnClipboardScrollTo(int first) { (void)first; }
        virtual void OnClipboardTogglePause() {}
        virtual void OnClipboardClearUnpinned() {}
        virtual void OnClipboardOpenSettings() {}
        virtual void OnClipboardSearchBoxClicked() {}
        virtual void OnClipboardToggleSearch(bool open) { (void)open; }
        virtual void OnClipboardToggleDigitMode() {}
        virtual void OnClipboardToggleLayout() {}
        virtual void OnClipboardTogglePasteQueue() {}
        virtual void OnClipboardQueueNext(bool plain) { (void)plain; }
        virtual void OnClipboardQueueSkip() {}
        virtual void OnClipboardQueueStop() {}
        virtual void OnClipboardMultiMergeCopy(bool show_menu, POINT screen) {
            (void)show_menu;
            (void)screen;
        }
        virtual void OnClipboardMultiEnqueue() {}
        virtual void OnClipboardMultiPin() {}
        virtual void OnClipboardMultiDelete() {}
        virtual void OnClipboardMultiExit() {}
        virtual void OnClipboardCreateNew() {}
        virtual void OnClipboardUndo() {}
        virtual void OnClipboardPasteText(const std::wstring& text,
                                          bool copy_only) {
            (void)text;
            (void)copy_only;
        }
        virtual void OnClipboardInspectorEdit(int index, bool note_only) {
            (void)index;
            (void)note_only;
        }
        virtual void OnClipboardInspectorMore(int index, POINT screen) {
            (void)index;
            (void)screen;
        }
        virtual void OnClipboardStandaloneKey(UINT vkey, wchar_t ch, bool ctrl,
                                              bool shift, bool alt) {
            (void)vkey;
            (void)ch;
            (void)ctrl;
            (void)shift;
            (void)alt;
        }
        virtual void OnClipboardClearQuery() {}
        virtual void OnClipboardClose() {}
        virtual ~Delegate() = default;
    };

    CandidateWindow();
    ~CandidateWindow();

    bool Create(Delegate* delegate);
    void Destroy();

    void SetDark(bool dark);
    void SetStyle(bool vertical, uint32_t font_dip);

    void ShowCandidates(const std::vector<CandidateItem>& items, int page,
                        bool has_prev, bool has_next, const RECT& caret,
                        int selected = -1,
                        const std::wstring& preedit = std::wstring(),
                        uint32_t preedit_cursor = 0,
                        bool editing_preedit = false);
    void ShowUrl(const std::wstring& text, const RECT& caret);
    void ShowModeBadge(bool chinese, const RECT& caret);

    // DeskBox-style Fluent 2 single-stream polymorphic clipboard card popup:
    // SelectorBar tabs with 14x2.5 bottom accent indicator, collapsible/instant
    // search bar, sequential paste queue & paused banners, variable-height
    // polymorphic cards (Hero Image Banner, Code Monospace Well, Color Swatch,
    // Link URL subtitle, real Win32 source app icons), zero-reflow top-right
    // hover quick-action strip, Peek/Edit view, and bottom Multi-Select bar.
    void ShowClipboard(const std::vector<CandidateItem>& items,
                       const int tab_counts[kClipTabCount],
                       const std::wstring& query, uint32_t filter, int selected,
                       int first, const RECT& caret,
                       bool standalone_focus = false,
                       bool search_open = false, int hub_cat = 0,
                       int undo_count = 0, bool multi_select_mode = false,
                       int multi_count = 0,
                       bool scroll_to_selected = true);
    void SetClipboardQueueState(bool active, int count,
                                const std::wstring& head_preview);
    void FlashClipboardCopied(const std::wstring& clip_id);
    void OpenClipboardPreview(int index, const ClipMeta& meta,
                              const std::wstring& full_text);
    void CloseClipboardPreview();
    bool clipboard_preview_open() const { return clipboard_ && preview_open_; }
    bool clipboard_compact_view() const { return !style_.split_layout; }
    int clipboard_preview_index() const { return preview_index_; }
    int clipboard_rendered_first() const {
        return rendered_first_.load(std::memory_order_relaxed);
    }
    int clipboard_rendered_full_count() const {
        return rendered_full_count_.load(std::memory_order_relaxed);
    }
    void ScrollClipboardPreview(int lines);
    void FocusPopup();

    struct VisualSlot {
        int row = 0;
        float center_x = 0.0f;
    };

    void ShowClipboardToast(const std::wstring& text);
    void SetClipboardStyle(const ClipboardStyle& style);
    void InvalidateThumbnails();
    void Hide();
    HWND hwnd() const { return hwnd_; }
    bool visible() const { return visible_; }
    bool showing_clipboard() const { return visible_ && clipboard_; }
    bool showing_badge() const { return visible_ && badge_; }
    void CopyVisualGrid(std::vector<VisualSlot>* out_slots, int* out_rows,
                        std::wstring* out_first_text = nullptr) const;
    bool preedit_wrapped() const { return preedit_wrapped_; }
    float preedit_height() const { return preedit_height_; }
    float card_width() const { return card_width_; }
    float card_height() const { return card_height_; }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam,
                                    LPARAM lparam);

private:
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wparam,
                          LPARAM lparam);

    void CreateFormats();
    void ResetSyntaxBrushes();
    void EnsureSyntaxBrushes();
    void LayoutCandidates();
    void LayoutClipboard();
    float MeasureClipboardCardHeight(const CandidateItem& item, float card_w,
                                     bool compact_view,
                                     std::wstring* out_single_img_path = nullptr);
    void EnsureActiveTabVisible();
    void Paint();
    void PaintClipboard(ID2D1SolidColorBrush* brush);
    void PaintClipboardPreview(ID2D1SolidColorBrush* brush);
    ID2D1Bitmap* Thumbnail(const std::wstring& path_or_rel,
                           uint32_t max_edge = 384);
    ID2D1Bitmap* AppIcon(const std::wstring& app_path);
    bool EnsureTargets(float width_dip, float height_dip);
    void SetFocusableMode(bool focusable);
    float Scale() const;
    int HitTest(int x, int y) const;
    void UpdateHover(int hit, float dip_x = -1.0f);
    void ShowAt(const RECT& caret);
    void ClampOriginToMonitor();

    struct ItemBox {
        D2D1_RECT_F rect{};
        CandidateItem item;
        int index = 0;       // absolute index in raw_items_
        int row = 0;         // 0-based visual row index in candidate grid
        int quick_slot = 0;  // 1..9 quick slot shown in top-right micro-header
        std::wstring single_image_path;  // previewable image file path when kind==files
        float label_width = 0.0f;
        float text_width = 0.0f;
        float comment_width = 0.0f;
        float box_height = 0.0f;
        bool wrapped_text = false;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> label_layout;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> text_layout;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> comment_layout;
    };
    struct LayoutCacheKey {
        IDWriteTextFormat* format = nullptr;
        int32_t w_q = 0;
        int32_t h_q = 0;
        std::wstring text;
        bool operator==(const LayoutCacheKey& o) const {
            return format == o.format && w_q == o.w_q && h_q == o.h_q &&
                   text == o.text;
        }
    };
    struct LayoutCacheKeyHash {
        size_t operator()(const LayoutCacheKey& k) const noexcept {
            size_t h =
                reinterpret_cast<uintptr_t>(k.format) * 0x9e3779b97f4a7c15ull;
            h ^= (static_cast<size_t>(k.w_q) << 32) |
                 static_cast<uint32_t>(k.h_q);
            h *= 0xbf58476d1ce4e5b9ull;
            for (wchar_t c : k.text) {
                h ^= static_cast<size_t>(c);
                h *= 0x100000001b3ull;
            }
            return h ^ (h >> 32);
        }
    };
    struct LayoutCacheEntry {
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float width = 0.0f;
        float height = 0.0f;
    };
    void EnsureIconGeometries();
    Microsoft::WRL::ComPtr<IDWriteTextLayout> CachedLayout(
        IDWriteTextFormat* format, const std::wstring& text, float max_w,
        float max_h, float* out_width = nullptr, float* out_height = nullptr);
    struct HitBox {
        D2D1_RECT_F rect{};
        int kind = -100;
    };

    HWND hwnd_ = nullptr;
    Delegate* delegate_ = nullptr;
    bool visible_ = false;
    bool dark_ = false;
    bool badge_ = false;
    bool url_ = false;
    bool clipboard_ = false;
    bool standalone_focus_ = false;
    bool focusable_applied_ = false;
    bool focusable_mode_ = false;
    bool search_open_ = false;
    bool multi_select_mode_ = false;
    int multi_count_ = 0;
    bool scroll_to_selected_ = true;
    bool queue_active_ = false;
    int queue_count_ = 0;
    std::wstring queue_head_preview_;
    std::wstring just_copied_id_;

    bool user_dragged_ = false;
    bool dragging_window_ = false;
    bool dragging_scrollbar_ = false;
    bool dragging_tabs_ = false;
    bool suppress_next_tab_click_ = false;
    POINT drag_start_cursor_{};
    POINT drag_start_origin_{};
    float scroll_drag_offset_ = 0.0f;
    float tab_scroll_x_ = 0.0f;
    float tab_max_scroll_x_ = 0.0f;
    float tab_drag_start_x_ = 0.0f;
    float tab_drag_start_scroll_ = 0.0f;
    D2D1_RECT_F tab_strip_rect_{};
    D2D1_RECT_F list_viewport_rect_{};

    std::atomic<int> rendered_first_{0};
    std::atomic<int> rendered_full_count_{6};

    // Peek & Quick-Edit view state (Space or hover Pencil button)
    bool preview_open_ = false;
    int preview_index_ = -1;
    ClipMeta preview_meta_;
    std::wstring preview_text_;
    std::vector<std::wstring> preview_files_;
    ClipInsight preview_insight_;
    bool preview_secret_revealed_ = false;
    float preview_scroll_ = 0.0f;
    float preview_max_scroll_ = 0.0f;

    std::wstring url_text_;
    std::wstring preedit_;
    uint32_t preedit_cursor_ = 0;
    bool editing_preedit_ = false;
    bool preedit_wrapped_ = false;
    float preedit_height_ = 0.0f;
    float preedit_caret_x_ = -1.0f;
    float preedit_caret_y_ = 0.0f;
    float preedit_caret_h_ = 0.0f;
    float preedit_scroll_x_ = 0.0f;
    float preedit_scroll_y_ = 0.0f;
    mutable std::mutex grid_mutex_;
    std::vector<VisualSlot> visual_grid_;
    std::wstring visual_first_text_;
    int visual_row_count_ = 1;
    std::wstring query_;
    uint32_t filter_ = 0;
    uint32_t last_filter_ = 0;
    int hub_cat_ = 0;
    int undo_count_ = 0;
    int tab_counts_[kClipTabCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
    ClipboardStyle style_;
    int clipboard_first_ = 0;
    int wheel_delta_ = 0;
    bool chinese_ = true;
    bool vertical_ = false;
    uint32_t font_dip_ = 15;
    float clip_font_dip_ = 12.5f;
    float row_height_ = 38.0f;
    int page_ = 0;
    int selected_ = -1;
    bool has_prev_ = false;
    bool has_next_ = false;
    bool arrows_in_footer_ = false;
    UINT dpi_ = 96;
    RECT caret_{};
    std::vector<CandidateItem> raw_items_;
    std::vector<ItemBox> items_;
    std::vector<HitBox> hits_;
    D2D1_RECT_F chip_rect_{};
    D2D1_RECT_F scrollbar_track_{};
    D2D1_RECT_F scrollbar_thumb_{};
    float card_width_ = 0;
    float card_height_ = 0;
    float window_width_ = 0;
    float window_height_ = 0;
    int origin_x_ = 0;
    int origin_y_ = 0;
    int hot_ = -1000;
    UINT_PTR badge_timer_ = 0;
    UINT_PTR toast_timer_ = 0;
    UINT_PTR copied_timer_ = 0;
    std::wstring toast_text_;
    bool ignore_next_lbutton_up_ = false;
    bool suppress_deactivate_close_ = false;
    bool mouse_moved_since_open_ = true;
    POINT open_cursor_screen_{};
    uint64_t clipboard_opened_tick_ = 0;

    bool has_fluent_font_ = false;
    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_bold_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_wrap_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> text_bold_wrap_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> preedit_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> preedit_wrap_format_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> preedit_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> label_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> comment_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> center_small_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> chip_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_compact_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_code_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_color_bold_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_slot_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_hub_symbol_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_search_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_tab_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_tab_active_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clip_title_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> preview_body_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> preview_code_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> meta_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> meta_small_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> meta_center_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fluent_icon_10_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fluent_icon_11_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fluent_icon_12_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fluent_icon_24_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> digit_label_layouts_h_[9];
    Microsoft::WRL::ComPtr<IDWriteTextLayout> digit_label_layouts_v_[9];
    float digit_label_widths_[9] = {};
    std::unordered_map<LayoutCacheKey, LayoutCacheEntry, LayoutCacheKeyHash>
        layout_cache_;
    std::unordered_map<LayoutCacheKey, Microsoft::WRL::ComPtr<IDWriteTextLayout>,
                       LayoutCacheKeyHash>
        clip_hl_cache_;
    std::unordered_map<LayoutCacheKey, Microsoft::WRL::ComPtr<IDWriteTextLayout>,
                       LayoutCacheKeyHash>
        cand_diff_cache_;

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> star_filled_geo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> star_hollow_geo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> eye_geo_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> play_tri_geo_;

    bool caret_cache_valid_ = false;
    RECT last_caret_{};
    RECT last_work_area_{};

    struct CardBackdrop {
        UINT w = 0;
        UINT h = 0;
        UINT dpi = 0;
        bool dark = false;
        bool is_clip = false;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
    };
    CardBackdrop backdrops_[4];
    int backdrop_next_ = 0;

    // CPU-decoded WIC bitmaps (LRU capped) + target-bound D2D bitmaps.
    std::map<std::wstring, Microsoft::WRL::ComPtr<IWICBitmap>> wic_cache_;
    std::deque<std::wstring> wic_lru_;
    std::map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> thumbnails_;

    // Source application Win32 executable icons (SHGetFileInfoW -> WIC -> D2D).
    std::map<std::wstring, Microsoft::WRL::ComPtr<IWICBitmap>> app_wic_cache_;
    std::map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> app_icons_;
    std::unordered_set<std::wstring> app_icon_failed_;

    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hi_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> syn_kw_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> syn_str_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> syn_cmt_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> syn_num_brush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> syn_pre_brush_;
    bool syn_brushes_dark_ = false;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> round_stroke_;
    HDC memory_dc_ = nullptr;
    HDC bound_dc_ = nullptr;
    UINT bound_w_ = 0;
    UINT bound_h_ = 0;
    UINT bound_dpi_ = 0;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_bitmap_ = nullptr;
    void* dib_bits_ = nullptr;
    UINT cap_width_ = 0;
    UINT cap_height_ = 0;
    UINT active_width_ = 0;
    UINT active_height_ = 0;
    bool com_initialized_ = false;
};

}  // namespace pimewin
