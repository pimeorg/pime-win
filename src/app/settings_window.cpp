#include "app/settings_window.h"
#include "app/settings_internal.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "app/resource.h"
#include "common/win_util.h"
#include "tsf/register.h"

namespace pimewin {

// ---- actions ---------------------------------------------------------------

void Invalidate(AppState& s, HWND window) {
    BuildLayout(s);
    InvalidateRect(window, nullptr, FALSE);
}

void ActivateById(AppState& s, HWND window, int id) {
    switch (id) {
        case kImportScheme:
            ImportScheme(s, window);
            return;
        case kImportPlugin:
            ImportPlugin(s, window);
            return;
        case kNavGeneral:
        case kNavAppearance:
        case kNavClipboard:
        case kNavPlugins:
        case kNavDictionary:
        case kNavAbout:
            if (s.page != static_cast<Page>(id - kNavGeneral)) {
                s.general_scroll = 0.f;
            }
            s.page = static_cast<Page>(id - kNavGeneral);
            s.menu = Menu::None;
            s.focus = kNone;
            if (s.page == Page::Dictionary && !s.dict_loaded) {
                LoadDict(s, window);
                return;
            }
            if ((s.page == Page::Plugins || s.page == Page::General ||
                 s.page == Page::Clipboard) &&
                !s.plugins_loaded) {
                LoadPluginsEditor(s);
            }
            if (s.page == Page::Clipboard) {
                RefreshClipboardCacheSummary(s);
            }
            Invalidate(s, window);
            return;
        case kClipSummon:
            RunClipboardOp(s, window, ClipboardOp::Summon);
            return;
        case kClipOpenDir:
            OpenClipboardCacheDir(s, window);
            return;
        case kClipExport:
            RunClipboardOp(s, window, ClipboardOp::Export);
            return;
        case kClipImport:
            RunClipboardOp(s, window, ClipboardOp::Import);
            return;
        case kClipClear:
            if (MessageBoxW(window,
                            L"清空全部剪贴板历史与缓存文件？此操作不可撤销。",
                            L"清空剪贴板", MB_ICONWARNING | MB_YESNO) != IDYES) {
                return;
            }
            RunClipboardOp(s, window, ClipboardOp::Clear);
            return;
        case kDictAdd:
            AddDictEntry(s, window);
            return;
        case kDictEdit:
            EditDictEntry(s, window);
            return;
        case kDictDelete:
            DeleteDictEntry(s, window);
            return;
        case kDictImport:
            ImportDict(s, window);
            return;
        case kDictExport:
            ExportDict(s, window);
            return;
        case kDictClear:
            ClearDict(s, window);
            return;
        case kDictRefresh:
            LoadDict(s, window);
            return;
        case kChain:
            s.menu = s.menu == Menu::Chain ? Menu::None : Menu::Chain;
            s.menu_focus = s.menu == Menu::Chain ? ChainIndex(s) : -1;
            Invalidate(s, window);
            return;
        case kThemeSystem:
        case kThemeLight:
        case kThemeDark:
            s.settings.theme = static_cast<uint32_t>(id - kThemeSystem);
            Invalidate(s, window);
            return;
        case kOrientH:
        case kOrientV:
            s.settings.candidate_vertical = id == kOrientV ? 1 : 0;
            Invalidate(s, window);
            return;
        case kSizeSmall:
        case kSizeMid:
        case kSizeLarge:
            s.settings.candidate_font =
                id == kSizeSmall ? 13 : (id == kSizeMid ? 16 : 19);
            Invalidate(s, window);
            return;
        case kArrowCand:
        case kArrowEdit:
            s.settings.arrow_mode = id == kArrowEdit ? 1 : 0;
            Invalidate(s, window);
            return;
        case kApply:
            ApplySettings(s, window);
            return;
        case kClose:
            SendMessageW(window, WM_CLOSE, 0, 0);
            return;
        case kInstall:
            s.status = L"已请求安装，请在弹出的窗口中确认。";
            s.status_ok = true;
            RunElevated(L"--install");
            Invalidate(s, window);
            return;
        case kUninstall:
            s.status = L"已请求卸载，请在弹出的窗口中确认。";
            s.status_ok = true;
            RunElevated(L"--uninstall");
            Invalidate(s, window);
            return;
        case kActivate:
            if (ActivateTextService()) {
                s.status = L"已切换到 PIME，可以开始输入。";
                s.status_ok = true;
            } else {
                s.status = L"切换失败：请先安装输入法。";
                s.status_ok = false;
            }
            Invalidate(s, window);
            return;
        default:
            return;
    }
}

// Keeps the card being opened in view. A card taller than the viewport keeps
// its header at the top rather than scrolling past it.
void EnsurePluginVisible(AppState& s, int plugin) {
    BuildLayout(s);
    const Box& view = s.layout.plug_view;
    for (const PlugRow& row : s.layout.plug_rows) {
        if (row.plugin != plugin) continue;
        if (row.card.H() >= view.H()) {
            s.plugin_scroll += row.card.t - view.t;
        } else if (row.card.b > view.b) {
            s.plugin_scroll += row.card.b - view.b;
        } else if (row.card.t < view.t) {
            s.plugin_scroll -= view.t - row.card.t;
        }
        BuildLayout(s);
        return;
    }
}

void SelectPluginRow(AppState& s, HWND window, int plugin) {
    s.plugin_selected = s.plugin_selected == plugin ? -1 : plugin;
    s.plugin_scroll = std::max(0.f, s.plugin_scroll);
    EnsurePluginVisible(s, plugin);
    InvalidateRect(window, nullptr, FALSE);
}

void Click(AppState& s, HWND window, float x, float y) {
    if (s.menu != Menu::None) {
        const int hit = HitTest(s, x, y);
        if (hit >= kMenuItem) {
            const int index = hit - kMenuItem;
            // Reloads the chain editor too, so the plugin page (and the
            // general rows, which share the same working copy) follow along.
            SelectPreset(s, window, index);
        }
        s.menu = Menu::None;
        Invalidate(s, window);
        return;
    }
    const int hit = HitTest(s, x, y);
    if (hit == kNone) return;
    if (s.page == Page::Dictionary && hit >= kDictRow) {
        s.dict_selected = hit - kDictRow;
        s.focus = kNone;
        Invalidate(s, window);
        return;
    }
    if ((s.page == Page::General || s.page == Page::Clipboard) &&
        hit >= kPlugSetting) {
        const int plugin = (hit - kPlugSetting) / 32;
        const int spec_index = (hit - kPlugSetting) % 32;
        if (plugin < static_cast<int>(s.edit_plugins.size()) &&
            s.edit_plugins[plugin].meta >= 0) {
            const PluginMeta& meta = s.catalog[s.edit_plugins[plugin].meta];
            if (spec_index < static_cast<int>(meta.settings.size())) {
                const PluginSettingSpec& spec = meta.settings[spec_index];
                if (spec.type == "int") {
                    DragPluginSetting(s, hit, x);
                    s.plugin_drag = hit;
                    SetCapture(window);
                } else if (spec.type == "string" || spec.type == "secret") {
                    EditPluginString(s, plugin, spec_index, window);
                } else if (spec.type == "enum" && !spec.values.empty()) {
                    // Clicking a segment selects it directly.
                    for (const GeneralRow& row : s.layout.general_rows) {
                        if (row.id != hit || row.segments <= 0) continue;
                        const float inner = std::max(1.f, row.control.W() - 6.f);
                        const int seg = std::clamp(
                            static_cast<int>((x - row.control.l - 3.f) /
                                             inner * row.segments),
                            0, row.segments - 1);
                        ChainValue value;
                        value.kind = ChainValue::Kind::Text;
                        value.text = spec.values[seg];
                        SetPluginSetting(s, plugin, spec_index, value);
                        break;
                    }
                } else {
                    StepPluginSetting(s, hit, 1);
                }
            }
        }
        s.focus = hit;
        Invalidate(s, window);
        return;
    }
    if (s.page == Page::Plugins) {
        if (hit >= kPreset && hit < kPreset + s.layout.preset_count) {
            s.focus = hit;
            SelectPreset(s, window, hit - kPreset);
            return;
        }
        if (hit == kRestore) {
            s.focus = hit;
            RestorePreset(s, window);
            return;
        }
        if (hit >= kPlugCard && hit < kPlugToggle) {
            s.focus = hit;
            SelectPluginRow(s, window, hit - kPlugCard);
            return;
        }
        if (hit >= kPlugToggle && hit < kPlugSetting) {
            TogglePlugin(s, hit - kPlugToggle);
            s.focus = hit;
            Invalidate(s, window);
            return;
        }
        if (hit >= kPlugSetting) {
            const int plugin = (hit - kPlugSetting) / 32;
            const int spec = (hit - kPlugSetting) % 32;
            if (plugin < static_cast<int>(s.edit_plugins.size()) &&
                s.edit_plugins[plugin].meta >= 0) {
                const PluginMeta& meta = s.catalog[s.edit_plugins[plugin].meta];
                if (spec < static_cast<int>(meta.settings.size())) {
                    const PluginSettingSpec& pspec = meta.settings[spec];
                    if (pspec.type == "int") {
                        DragPluginSetting(s, hit, x);
                        s.plugin_drag = hit;
                        SetCapture(window);
                    } else if (pspec.type == "string" ||
                               pspec.type == "secret") {
                        EditPluginString(s, plugin, spec, window);
                    } else if (pspec.type == "enum" && !pspec.values.empty()) {
                        for (const PlugRow& row : s.layout.plug_rows) {
                            if (row.plugin != plugin) continue;
                            for (const PlugControl& ctrl : row.controls) {
                                if (ctrl.spec != spec || ctrl.segments <= 0)
                                    continue;
                                const float inner =
                                    std::max(1.f, ctrl.box.W() - 6.f);
                                const int seg = std::clamp(
                                    static_cast<int>((x - ctrl.box.l - 3.f) /
                                                     inner * ctrl.segments),
                                    0, ctrl.segments - 1);
                                ChainValue val;
                                val.kind = ChainValue::Kind::Text;
                                val.text = pspec.values[seg];
                                SetPluginSetting(s, plugin, spec, val);
                                break;
                            }
                        }
                    } else {
                        StepPluginSetting(s, hit, 1);
                    }
                }
            }
            s.focus = hit;
            Invalidate(s, window);
            return;
        }
    }
    s.focus = hit;
    s.focus_visible = false;
    ActivateById(s, window, hit);
}

std::vector<int> FocusOrder(const AppState& s) {
    std::vector<int> order = {kNavGeneral, kNavAppearance, kNavClipboard,
                              kNavPlugins, kNavDictionary, kNavAbout};
    if (s.page == Page::General) {
        order.push_back(kChain);
        for (const GeneralRow& row : s.layout.general_rows) {
            order.push_back(row.id);
        }
    } else if (s.page == Page::Appearance) {
        order.push_back(kThemeSystem);
        order.push_back(kThemeLight);
        order.push_back(kThemeDark);
        order.push_back(kOrientH);
        order.push_back(kOrientV);
        order.push_back(kSizeSmall);
        order.push_back(kSizeMid);
        order.push_back(kSizeLarge);
        order.push_back(kArrowCand);
        order.push_back(kArrowEdit);
    } else if (s.page == Page::Clipboard) {
        for (const GeneralRow& row : s.layout.general_rows) {
            order.push_back(row.id);
        }
        order.push_back(kClipSummon);
        order.push_back(kClipOpenDir);
        order.push_back(kClipExport);
        order.push_back(kClipImport);
        order.push_back(kClipClear);
    } else if (s.page == Page::Plugins) {
        for (int i = 0; i < s.layout.preset_count; ++i) {
            order.push_back(kPreset + i);
        }
        if (s.plugin_dirty || s.plugin_custom) {
            order.push_back(kRestore);
        }
        order.push_back(kImportScheme);
        order.push_back(kImportPlugin);
        for (const PlugRow& row : s.layout.plug_rows) {
            order.push_back(kPlugCard + row.plugin);
            if (!s.edit_plugins[row.plugin].structural) {
                order.push_back(kPlugToggle + row.plugin);
            }
            for (const PlugControl& control : row.controls) {
                order.push_back(kPlugSetting + row.plugin * 32 +
                                control.spec);
            }
        }
    } else if (s.page == Page::Dictionary) {
        for (int id = kDictAdd; id <= kDictRefresh; ++id) order.push_back(id);
    } else {
        order.push_back(kInstall);
        order.push_back(kUninstall);
        order.push_back(kActivate);
    }
    order.push_back(kApply);
    order.push_back(kClose);
    return order;
}

// ---- window plumbing -------------------------------------------------------
void UpdateScrollbarDrag(AppState& s, float dip_y) {
    if (s.scroll_drag == kScrollGeneral) {
        const Box& tr = s.layout.general_sb_track;
        const Box& th = s.layout.general_sb_thumb;
        const float usable = std::max(1.f, tr.H() - th.H());
        const float ratio = std::clamp(
            (dip_y - s.scroll_drag_offset - tr.t) / usable, 0.f, 1.f);
        s.general_scroll = ratio * s.layout.general_max_scroll;
    } else if (s.scroll_drag == kScrollPlugins) {
        const Box& tr = s.layout.plug_sb_track;
        const Box& th = s.layout.plug_sb_thumb;
        const float usable = std::max(1.f, tr.H() - th.H());
        const float ratio = std::clamp(
            (dip_y - s.scroll_drag_offset - tr.t) / usable, 0.f, 1.f);
        const float max_scroll =
            std::max(0.f, s.layout.plug_content - s.layout.plug_view.H());
        s.plugin_scroll = ratio * max_scroll;
    } else if (s.scroll_drag == kScrollDict) {
        const Box& tr = s.layout.dict_sb_track;
        const Box& th = s.layout.dict_sb_thumb;
        const float usable = std::max(1.f, tr.H() - th.H());
        const float ratio = std::clamp(
            (dip_y - s.scroll_drag_offset - tr.t) / usable, 0.f, 1.f);
        const int visible = DictVisibleRows(s);
        const int max_scroll =
            std::max(0, static_cast<int>(s.dict_rows.size()) - visible);
        s.dict_scroll = static_cast<int>(std::lround(ratio * max_scroll));
    }
}

void StartScrollbarDrag(AppState& s, HWND window, int sb_id, float dip_y) {
    const Box* tr = nullptr;
    const Box* th = nullptr;
    if (sb_id == kScrollGeneral) {
        tr = &s.layout.general_sb_track;
        th = &s.layout.general_sb_thumb;
    } else if (sb_id == kScrollPlugins) {
        tr = &s.layout.plug_sb_track;
        th = &s.layout.plug_sb_thumb;
    } else if (sb_id == kScrollDict) {
        tr = &s.layout.dict_sb_track;
        th = &s.layout.dict_sb_thumb;
    }
    if (!tr || !th || tr->H() <= 0.f) return;
    if (dip_y >= th->t && dip_y <= th->b) {
        s.scroll_drag_offset = dip_y - th->t;
    } else {
        s.scroll_drag_offset = th->H() * 0.5f;
    }
    s.scroll_drag = sb_id;
    UpdateScrollbarDrag(s, dip_y);
    SetCapture(window);
    Invalidate(s, window);
}

void ApplyWindowChromeTheme(HWND window, bool dark) {
    const BOOL use_dark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(window, 20, &use_dark, sizeof(use_dark));
    // Win11 seamless titlebar matching sidebar tone (COLORREF is 0x00BBGGRR).
    const COLORREF caption = dark ? RGB(28, 30, 35) : RGB(238, 241, 247);
    DwmSetWindowAttribute(window, 35, &caption, sizeof(caption));
}

bool EnsureTarget(AppState& s) {
    if (!s.d2d) return false;
    if (s.rt) return true;
    RECT rc{};
    GetClientRect(s.window, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return false;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
    props.dpiX = static_cast<float>(s.dpi);
    props.dpiY = static_cast<float>(s.dpi);
    if (FAILED(s.d2d->CreateHwndRenderTarget(
            props,
            D2D1::HwndRenderTargetProperties(
                s.window,
                D2D1::SizeU(static_cast<UINT32>(rc.right),
                            static_cast<UINT32>(rc.bottom))),
            s.rt.GetAddressOf()))) {
        return false;
    }
    s.brush.Reset();
    s.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    s.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    return true;
}

void UpdateTheme(AppState& s, HWND window) {
    s.system_dark = !SystemUsesLightTheme();
    ApplyWindowChromeTheme(window, s.system_dark);
    InvalidateRect(window, nullptr, FALSE);
}

LRESULT CALLBACK WndProc(HWND window, UINT message, WPARAM wparam,
                         LPARAM lparam) {
    auto* s = reinterpret_cast<AppState*>(
        GetWindowLongPtrW(window, GWLP_USERDATA));

    switch (message) {
        case WM_NCCREATE: {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(window, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            return TRUE;
        }
        case WM_CREATE: {
            auto* self = reinterpret_cast<AppState*>(
                GetWindowLongPtrW(window, GWLP_USERDATA));
            self->window = window;
            self->dpi = GetDpiForWindow(window);
            self->system_dark = !SystemUsesLightTheme();
            self->installed = IsInstalled();
            self->settings = LoadSettings();
            self->schemes = ListSchemes();
            // A saved optional scheme may no longer be installed; fall back to
            // the first installed package (pinyin) instead of showing nothing.
            if (!FindScheme(*self, ChainName(self->settings.chain)) &&
                !self->schemes.empty()) {
                self->settings.chain =
                    ToWide(self->schemes.front().id) + L".cbor";
            }
            self->saved = self->settings;
            // The General page is the first one shown and renders plugin-
            // declared settings, so the chain editor must be ready up front.
            LoadPluginsEditor(*self);

            D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                              self->d2d.GetAddressOf());
            if (self->d2d) {
                D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
                self->d2d->CreateStrokeStyle(sp, nullptr, 0,
                                             self->round_stroke.GetAddressOf());
            }
            DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(self->dwrite.GetAddressOf()));
            CreateFormats(*self);

            RECT rc{};
            GetClientRect(window, &rc);
            self->width = rc.right * 96.f / static_cast<float>(self->dpi);
            self->height = rc.bottom * 96.f / static_cast<float>(self->dpi);
            BuildLayout(*self);
            ApplyWindowChromeTheme(window, self->system_dark);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(window, &paint);
            if (s && s->d2d && s->dwrite) {
                if (EnsureTarget(*s)) {
                    s->rt->BeginDraw();
                    Draw(*s);
                    const HRESULT hr = s->rt->EndDraw();
                    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
                        s->brush.Reset();
                        s->rt.Reset();
                    }
                }
            }
            EndPaint(window, &paint);
            return 0;
        }
        case WM_SIZE: {
            if (!s) break;
            s->width = LOWORD(lparam) * 96.f / static_cast<float>(s->dpi);
            s->height = HIWORD(lparam) * 96.f / static_cast<float>(s->dpi);
            if (s->rt) {
                s->rt->Resize(D2D1::SizeU(LOWORD(lparam), HIWORD(lparam)));
            }
            BuildLayout(*s);
            return 0;
        }
        case WM_DPICHANGED: {
            if (!s) break;
            s->dpi = HIWORD(wparam);
            s->brush.Reset();
            s->rt.Reset();
            const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
            s->width = kWidth;
            s->height = kHeight;
            RECT rect{0, 0, static_cast<LONG>(kWidth * s->dpi / 96.f),
                      static_cast<LONG>(kHeight * s->dpi / 96.f)};
            AdjustWindowRectExForDpi(
                &rect,
                static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)),
                FALSE, 0, s->dpi);
            SetWindowPos(window, nullptr, suggested->left, suggested->top,
                         rect.right - rect.left, rect.bottom - rect.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            BuildLayout(*s);
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!s) break;
            const float x = static_cast<float>(GET_X_LPARAM(lparam));
            const float y = static_cast<float>(GET_Y_LPARAM(lparam));
            s->mx = x * 96.f / static_cast<float>(s->dpi);
            s->my = y * 96.f / static_cast<float>(s->dpi);
            if (s->scroll_drag != kNone) {
                UpdateScrollbarDrag(*s, s->my);
                Invalidate(*s, window);
                return 0;
            }
            if (s->plugin_drag != kNone) {
                DragPluginSetting(*s, s->plugin_drag, s->mx);
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            }
            if (!s->mouse_in) {
                s->mouse_in = true;
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
                TrackMouseEvent(&track);
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (s) {
                s->mouse_in = false;
                if (s->pressed_id != kNone) s->pressed_id = kNone;
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (s) {
                s->plugin_drag = kNone;
                s->scroll_drag = kNone;
                s->pressed_id = kNone;
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            if (!s) break;
            const float x = static_cast<float>(GET_X_LPARAM(lparam));
            const float y = static_cast<float>(GET_Y_LPARAM(lparam));
            const float dip_x = x * 96.f / static_cast<float>(s->dpi);
            const float dip_y = y * 96.f / static_cast<float>(s->dpi);
            const int hit = HitTest(*s, dip_x, dip_y);
            if (hit == kScrollGeneral || hit == kScrollPlugins ||
                hit == kScrollDict) {
                StartScrollbarDrag(*s, window, hit, dip_y);
                return 0;
            }
            s->pressed_id = hit;
            Click(*s, window, dip_x, dip_y);
            return 0;
        }
        case WM_LBUTTONUP:
            if (s) {
                bool repaint = false;
                if (s->pressed_id != kNone) {
                    s->pressed_id = kNone;
                    repaint = true;
                }
                if (s->scroll_drag != kNone) {
                    s->scroll_drag = kNone;
                    ReleaseCapture();
                    repaint = true;
                }
                if (s->plugin_drag != kNone) {
                    s->plugin_drag = kNone;
                    ReleaseCapture();
                    repaint = true;
                }
                if (repaint) {
                    InvalidateRect(window, nullptr, FALSE);
                    return 0;
                }
            }
            break;
        case WM_LBUTTONDBLCLK: {
            if (!s) break;
            const float x = static_cast<float>(GET_X_LPARAM(lparam));
            const float y = static_cast<float>(GET_Y_LPARAM(lparam));
            const float dip_x = x * 96.f / static_cast<float>(s->dpi);
            const float dip_y = y * 96.f / static_cast<float>(s->dpi);
            const int hit = HitTest(*s, dip_x, dip_y);
            if (hit >= kDictRow) {
                s->dict_selected = hit - kDictRow;
                EditDictEntry(*s, window);
                return 0;
            }
            Click(*s, window, dip_x, dip_y);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (!s) break;
            if (s->page == Page::General || s->page == Page::Clipboard) {
                POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                ScreenToClient(window, &point);
                const float px = point.x * 96.f / static_cast<float>(s->dpi);
                const float py = point.y * 96.f / static_cast<float>(s->dpi);
                if (!s->layout.general_view.Contains(px, py)) break;
                const float step = GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? -56.f
                                                                      : 56.f;
                s->general_scroll =
                    std::clamp(s->general_scroll + step, 0.f,
                               s->layout.general_max_scroll);
                Invalidate(*s, window);
                return 0;
            }
            if (s->page == Page::Plugins) {
                POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                ScreenToClient(window, &point);
                const float px = point.x * 96.f / static_cast<float>(s->dpi);
                const float py = point.y * 96.f / static_cast<float>(s->dpi);
                if (!s->layout.plug_view.Contains(px, py)) break;
                const float step = GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? -56.f
                                                                      : 56.f;
                const float max_scroll =
                    std::max(0.f, s->layout.plug_content -
                                      s->layout.plug_view.H());
                s->plugin_scroll =
                    std::clamp(s->plugin_scroll + step, 0.f, max_scroll);
                Invalidate(*s, window);
                return 0;
            }
            if (s->page != Page::Dictionary) break;
            POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ScreenToClient(window, &point);
            if (!s->layout.dict_list.Contains(
                    point.x * 96.f / static_cast<float>(s->dpi),
                    point.y * 96.f / static_cast<float>(s->dpi))) {
                break;
            }
            const int step = GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? -3 : 3;
            const int visible = DictVisibleRows(*s);
            const int max_scroll = std::max(
                0, static_cast<int>(s->dict_rows.size()) - visible);
            s->dict_scroll =
                std::clamp(s->dict_scroll + step, 0, max_scroll);
            Invalidate(*s, window);
            return 0;
        }
        case WM_SETCURSOR:
            if (s && LOWORD(lparam) == HTCLIENT) {
                POINT point{};
                GetCursorPos(&point);
                ScreenToClient(window, &point);
                const float x = point.x * 96.f / static_cast<float>(s->dpi);
                const float y = point.y * 96.f / static_cast<float>(s->dpi);
                SetCursor(LoadCursorW(nullptr, HitTest(*s, x, y) != kNone
                                                   ? IDC_HAND
                                                   : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_KEYDOWN: {
            if (!s) break;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl && wparam == 'S') {
                ApplySettings(*s, window);
                return 0;
            }
            if (ctrl && wparam >= '1' && wparam <= '6') {
                ActivateById(*s, window,
                             kNavGeneral + static_cast<int>(wparam - '1'));
                return 0;
            }
            if (s->menu == Menu::Chain && s->layout.menu_items > 0) {
                if (wparam == VK_ESCAPE) {
                    s->menu = Menu::None;
                    s->menu_focus = -1;
                    InvalidateRect(window, nullptr, FALSE);
                    return 0;
                }
                if (wparam == VK_DOWN || wparam == VK_UP) {
                    const int n = s->layout.menu_items;
                    if (s->menu_focus < 0) s->menu_focus = ChainIndex(*s);
                    s->menu_focus =
                        (s->menu_focus + (wparam == VK_DOWN ? 1 : n - 1)) % n;
                    InvalidateRect(window, nullptr, FALSE);
                    return 0;
                }
                if (wparam == VK_RETURN || wparam == VK_SPACE) {
                    if (s->menu_focus >= 0 &&
                        s->menu_focus < s->layout.menu_items) {
                        SelectPreset(*s, window, s->menu_focus);
                    }
                    s->menu = Menu::None;
                    s->menu_focus = -1;
                    Invalidate(*s, window);
                    return 0;
                }
            }
            if (wparam == VK_ESCAPE) {
                if (s->menu != Menu::None) {
                    s->menu = Menu::None;
                    s->menu_focus = -1;
                } else {
                    s->focus = kNone;
                }
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            }
            if (s->page == Page::Dictionary && !ctrl) {
                const int total = static_cast<int>(s->dict_rows.size());
                const int visible = std::max(1, DictVisibleRows(*s));
                if (total > 0 &&
                    (wparam == VK_UP || wparam == VK_DOWN ||
                     wparam == VK_PRIOR || wparam == VK_NEXT ||
                     wparam == VK_HOME || wparam == VK_END)) {
                    int next = s->dict_selected < 0 ? 0 : s->dict_selected;
                    if (wparam == VK_UP) next -= 1;
                    else if (wparam == VK_DOWN) next += 1;
                    else if (wparam == VK_PRIOR) next -= visible;
                    else if (wparam == VK_NEXT) next += visible;
                    else if (wparam == VK_HOME) next = 0;
                    else if (wparam == VK_END) next = total - 1;
                    s->dict_selected = std::clamp(next, 0, total - 1);
                    if (s->dict_selected < s->dict_scroll) {
                        s->dict_scroll = s->dict_selected;
                    } else if (s->dict_selected >= s->dict_scroll + visible) {
                        s->dict_scroll = s->dict_selected - visible + 1;
                    }
                    Invalidate(*s, window);
                    return 0;
                }
                if (wparam == VK_DELETE && ButtonEnabled(*s, kDictDelete)) {
                    DeleteDictEntry(*s, window);
                    return 0;
                }
                if (wparam == VK_RETURN && s->focus == kNone &&
                    ButtonEnabled(*s, kDictEdit)) {
                    EditDictEntry(*s, window);
                    return 0;
                }
            }
            if (s->page == Page::Dictionary && ctrl && wparam == 'N') {
                AddDictEntry(*s, window);
                return 0;
            }
            if ((wparam == VK_PRIOR || wparam == VK_NEXT) &&
                (s->page == Page::General || s->page == Page::Clipboard ||
                 s->page == Page::Plugins)) {
                const float dir = wparam == VK_PRIOR ? -1.f : 1.f;
                if (s->page == Page::Plugins) {
                    const float max_scroll = std::max(
                        0.f, s->layout.plug_content - s->layout.plug_view.H());
                    s->plugin_scroll = std::clamp(
                        s->plugin_scroll + dir * s->layout.plug_view.H() * 0.8f,
                        0.f, max_scroll);
                } else {
                    s->general_scroll = std::clamp(
                        s->general_scroll +
                            dir * s->layout.general_view.H() * 0.8f,
                        0.f, s->layout.general_max_scroll);
                }
                Invalidate(*s, window);
                return 0;
            }
            if (wparam == VK_TAB) {
                std::vector<int> order = FocusOrder(*s);
                int index = -1;
                for (size_t i = 0; i < order.size(); ++i) {
                    if (order[i] == s->focus) index = static_cast<int>(i);
                }
                const bool back = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const int count = static_cast<int>(order.size());
                index = back ? (index <= 0 ? count - 1 : index - 1)
                             : (index + 1) % count;
                s->focus = order[index];
                s->focus_visible = true;
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            }
            if ((s->page == Page::Plugins || s->page == Page::General ||
                 s->page == Page::Clipboard) &&
                (wparam == VK_LEFT || wparam == VK_RIGHT) &&
                s->focus >= kPlugSetting) {
                StepPluginSetting(*s, s->focus,
                                  wparam == VK_RIGHT ? 1 : -1);
                InvalidateRect(window, nullptr, FALSE);
                return 0;
            }
            if ((wparam == VK_RETURN || wparam == VK_SPACE) &&
                s->focus != kNone) {
                if (s->focus >= kPreset && s->focus < kRestore) {
                    SelectPreset(*s, window, s->focus - kPreset);
                    return 0;
                }
                if (s->focus == kRestore) {
                    RestorePreset(*s, window);
                    return 0;
                }
                if (s->focus >= kPlugCard && s->focus < kPlugToggle) {
                    SelectPluginRow(*s, window, s->focus - kPlugCard);
                    return 0;
                }
                if (s->focus >= kPlugToggle && s->focus < kPlugSetting) {
                    TogglePlugin(*s, s->focus - kPlugToggle);
                    InvalidateRect(window, nullptr, FALSE);
                    return 0;
                }
                if (s->focus >= kPlugSetting) {
                    StepPluginSetting(*s, s->focus, 1);
                    InvalidateRect(window, nullptr, FALSE);
                    return 0;
                }
                ActivateById(*s, window, s->focus);
                return 0;
            }
            break;
        }
        case WM_ACTIVATE:
            if (s && LOWORD(wparam) != WA_INACTIVE) {
                s->installed = IsInstalled();
                InvalidateRect(window, nullptr, FALSE);
            }
            return 0;
        case WM_SETTINGCHANGE:
            if (s && lparam &&
                lstrcmpiW(reinterpret_cast<const wchar_t*>(lparam),
                          L"ImmersiveColorSet") == 0) {
                UpdateTheme(*s, window);
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            if (s && Dirty(*s)) {
                const int ans = MessageBoxW(
                    window, L"当前设置尚未保存，是否在关闭前保存并应用？",
                    L"未保存的更改", MB_ICONQUESTION | MB_YESNOCANCEL);
                if (ans == IDCANCEL) return 0;
                if (ans == IDYES) {
                    ApplySettings(*s, window);
                    if (Dirty(*s)) return 0;
                }
            }
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int RunSettingsApp(HINSTANCE instance, bool open_clipboard_page) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_SHARED));
    wc.lpszClassName = kClassName;
    wc.hbrBackground = nullptr;
    RegisterClassExW(&wc);

    AppState state;
    state.instance = instance;
    if (open_clipboard_page) {
        state.page = Page::Clipboard;
        RefreshClipboardCacheSummary(state);
    }
    const DWORD style =
        WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME;
    const UINT dpi = GetDpiForSystem();
    RECT rect{0, 0, MulDiv(static_cast<int>(kWidth), dpi, 96),
              MulDiv(static_cast<int>(kHeight), dpi, 96)};
    AdjustWindowRectExForDpi(&rect, style, FALSE, 0, dpi);
    const int win_w = rect.right - rect.left;
    const int win_h = rect.bottom - rect.top;
    int pos_x = CW_USEDEFAULT;
    int pos_y = CW_USEDEFAULT;
    RECT work{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        pos_x = work.left + ((work.right - work.left) - win_w) / 2;
        pos_y = work.top + ((work.bottom - work.top) - win_h) / 2;
    }
    HWND window = CreateWindowExW(0, kClassName, kWindowTitle, style, pos_x,
                                  pos_y, win_w, win_h, nullptr, nullptr,
                                  instance, &state);
    if (!window) return 1;

    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}

}  // namespace pimewin
