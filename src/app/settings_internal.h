// Shared internal state and module boundaries for the settings app:
//   settings_draw.cpp    - Direct2D drawing, layout and hit testing
//   settings_actions.cpp - plugin chain editor, user dictionary, scheme/plugin import
//   settings_window.cpp  - Win32 window plumbing, input dispatch, WndProc
#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "common/chain_file.h"
#include "common/settings.h"
#include "common/user_dict_format.h"
#include "tsf/ipc_client.h"

namespace pimewin {

constexpr wchar_t kClassName[] = L"PimeSettingsWindow";
constexpr wchar_t kWindowTitle[] = L"PIME 拼音输入法";
constexpr wchar_t kVersion[] = L"1.0.0";

constexpr float kWidth = 900.f;
constexpr float kHeight = 640.f;
constexpr float kSidebar = 224.f;
constexpr float kMargin = 32.f;
constexpr float kDictHeader = 36.f;
constexpr float kDictRowHeight = 40.f;

enum class Page { General, Appearance, Clipboard, Plugins, Dictionary, About };
constexpr int kPageCount = 6;
enum class Menu { None, Chain };

enum : int {
    kNone = -1,
    kNavGeneral = 1,
    kNavAppearance = 2,
    kNavClipboard = 3,
    kNavPlugins = 4,
    kNavDictionary = 5,
    kNavAbout = 6,
    kChain = 10,
    kThemeSystem = 30,
    kThemeLight = 31,
    kThemeDark = 32,
    kOrientH = 33,
    kOrientV = 34,
    kSizeSmall = 35,
    kSizeMid = 36,
    kSizeLarge = 37,
    kArrowCand = 38,
    kArrowEdit = 39,
    kApply = 50,
    kClose = 51,
    kInstall = 52,
    kUninstall = 53,
    kActivate = 54,
    kDictAdd = 60,
    kDictEdit = 61,
    kDictDelete = 62,
    kDictImport = 63,
    kDictExport = 64,
    kDictClear = 65,
    kDictRefresh = 66,
    kClipExport = 67,
    kClipImport = 68,
    kClipClear = 69,
    kPreset = 70,
    kRestore = 79,
    kImportScheme = 80,
    kImportPlugin = 81,
    kClipOpenDir = 82,
    kClipSummon = 83,
    kScrollGeneral = 90,
    kScrollPlugins = 91,
    kScrollDict = 92,
    kMenuItem = 100,
    kDictRow = 200,
    kPlugCard = 3000,
    kPlugToggle = 3500,
    kPlugSetting = 4000,
};

struct Box {
    float l = 0, t = 0, r = 0, b = 0;
    bool Contains(float x, float y) const {
        return x >= l && x < r && y >= t && y < b;
    }
    float W() const { return r - l; }
    float H() const { return b - t; }
};

struct PlugControl {
    enum class Kind { Bool, Int, Enum, String };
    Box box;
    int spec = 0;
    Kind kind = Kind::Bool;
    int segments = 0;
};

struct PlugRow {
    int plugin = 0;
    Box card;
    Box toggle;
    bool expanded = false;
    std::vector<PlugControl> controls;
};

struct GeneralRow {
    int plugin = 0;
    int spec = 0;
    int id = kNone;
    Box box;
    Box control;
    PlugControl::Kind kind = PlugControl::Kind::Bool;
    int segments = 0;
};

struct Layout {
    Box nav[kPageCount];
    Box chain;
    Box general_view;
    std::vector<GeneralRow> general_rows;
    float general_content = 0;
    float general_max_scroll = 0;
    Box theme[3];
    Box orient;
    Box size;
    Box arrow_mode;
    Box apply;
    Box close;
    Box install;
    Box uninstall;
    Box activate;
    Box dict_tool[7];
    Box dict_list;
    Box preset[8];
    int preset_count = 0;
    Box restore;
    Box clip_summon;
    Box clip_open_dir;
    Box clip_export;
    Box clip_import;
    Box clip_clear;
    Box import_scheme;
    Box import_plugin;
    Box plug_view;
    std::vector<PlugRow> plug_rows;
    float plug_content = 0;
    Box general_sb_track;
    Box general_sb_thumb;
    Box plug_sb_track;
    Box plug_sb_thumb;
    Box dict_sb_track;
    Box dict_sb_thumb;
    Box menu;
    int menu_items = 0;
};

struct DictRow {
    std::wstring word;
    std::wstring code;
    uint32_t weight = 0;
    std::string code_raw;
    std::string word_raw;
};

struct EditPlugin {
    ChainPlugin plugin;
    int meta = -1;
    bool enabled = true;
    bool structural = false;
};

struct Palette {
    D2D1_COLOR_F bg;
    D2D1_COLOR_F sidebar;
    D2D1_COLOR_F card;
    D2D1_COLOR_F border;
    D2D1_COLOR_F text;
    D2D1_COLOR_F secondary;
    D2D1_COLOR_F accent;
    D2D1_COLOR_F accent_soft;
    D2D1_COLOR_F track;
    D2D1_COLOR_F hover;
    D2D1_COLOR_F danger;
    D2D1_COLOR_F success;
    D2D1_COLOR_F success_soft;
};

struct AppState {
    HINSTANCE instance = nullptr;
    HWND window = nullptr;
    UINT dpi = 96;
    float width = kWidth;
    float height = kHeight;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> rt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> round_stroke;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_logo;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_app;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_page;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_section;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_label;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_desc;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_value;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_small;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_button;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_badge;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_keycap;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> f_preview[3];

    Page page = Page::General;
    Menu menu = Menu::None;
    int menu_focus = -1;
    int focus = kNone;
    int pressed_id = kNone;
    int scroll_drag = kNone;
    float scroll_drag_offset = 0.f;
    bool focus_visible = false;
    float mx = -1000, my = -1000;
    bool mouse_in = false;
    bool system_dark = false;
    bool installed = false;

    Settings settings;
    Settings saved;
    std::vector<SchemeInfo> schemes;

    std::vector<EditPlugin> edit_plugins;
    std::vector<PluginMeta> catalog;
    bool catalog_loaded = false;
    bool plugins_loaded = false;
    std::string plugin_chain;
    std::string plugin_choice;
    bool plugin_custom = false;
    bool plugin_dirty = false;
    int plugin_selected = -1;
    float plugin_scroll = 0;
    int plugin_drag = kNone;
    std::wstring plugin_status;
    bool plugin_status_ok = true;

    std::wstring status;
    bool status_ok = true;

    std::vector<DictRow> dict_rows;
    int dict_selected = -1;
    int dict_scroll = 0;
    bool dict_loaded = false;
    std::wstring dict_status;
    bool dict_status_ok = true;

    float general_scroll = 0;

    std::wstring clip_status;
    bool clip_status_ok = true;
    uint32_t clip_cache_files = 0;
    uint64_t clip_cache_bytes = 0;

    Layout layout;
};

// settings_window.cpp
void Invalidate(AppState& s, HWND window);

// settings_draw.cpp
bool IsInstalled();
std::wstring ChainName(const std::wstring& file);
std::vector<SchemeInfo> ListSchemes();
const SchemeInfo* FindScheme(const AppState& s, const std::wstring& id);
std::wstring SchemeName(const AppState& s, const std::wstring& id);
std::wstring SchemeName(const AppState& s, const std::string& id);
ChainValue CurrentValue(const EditPlugin& entry, const PluginSettingSpec& spec);
std::wstring SchemeOverlayPath(const std::wstring& id);
bool HasSchemeOverlay(const std::wstring& id);
int RoleOrder(const std::string& role);
std::wstring PluginName(const std::string& id);
std::wstring SettingLabel(const std::string& key);
std::vector<std::wstring> PresetList(const AppState& s);
int ChainIndex(const AppState& s);
bool SameSettings(const Settings& a, const Settings& b);
bool Dirty(const AppState& s);
bool ButtonEnabled(const AppState& s, int id);
bool CreateFormats(AppState& s);
void BuildLayout(AppState& s);
int DictVisibleRows(const AppState& s);
int HitTest(const AppState& s, float x, float y);
void Draw(AppState& s);

// settings_actions.cpp
void RefreshClipboardCacheSummary(AppState& s);
void OpenClipboardCacheDir(AppState& s, HWND window);
void RunClipboardOp(AppState& s, HWND window, ClipboardOp op);
void LoadEditorFromScheme(AppState& s, const std::wstring& id);
void LoadPluginsEditor(AppState& s);
void SelectPreset(AppState& s, HWND window, int index);
void RestorePreset(AppState& s, HWND window);
void SetPluginSetting(AppState& s, int plugin, int spec_index,
                      const ChainValue& value);
void DragPluginSetting(AppState& s, int id, float x);
void StepPluginSetting(AppState& s, int id, int direction);
void EditPluginString(AppState& s, int plugin, int spec_index, HWND window);
void TogglePlugin(AppState& s, int plugin);
void ApplySettings(AppState& s, HWND window);
bool EnsureEngine(AppState& s);
void LoadDict(AppState& s, HWND window, const std::wstring& note = {});
void AddDictEntry(AppState& s, HWND window);
void EditDictEntry(AppState& s, HWND window);
void DeleteDictEntry(AppState& s, HWND window);
void ClearDict(AppState& s, HWND window);
void ImportDict(AppState& s, HWND window);
void ExportDict(AppState& s, HWND window);
void ImportScheme(AppState& s, HWND window);
void ImportPlugin(AppState& s, HWND window);

}  // namespace pimewin
