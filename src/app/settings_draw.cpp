// Direct2D rendering, layout and hit testing for the PIME settings window.
#include "app/settings_internal.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>
#include <vector>

#include "common/win_util.h"
#include "tsf/guids.h"
#include "tsf/register.h"

using Microsoft::WRL::ComPtr;

namespace pimewin {

D2D1_COLOR_F Rgb(int r, int g, int b, float a = 1.f) {
    return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, a);
}

D2D1_COLOR_F Mix(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                        a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
}

D2D1_COLOR_F Brighter(const D2D1_COLOR_F& c, float amount) {
    return D2D1::ColorF(c.r + (1.f - c.r) * amount,
                        c.g + (1.f - c.g) * amount,
                        c.b + (1.f - c.b) * amount, c.a);
}

Palette Pal(bool dark) {
    Palette p{};
    if (dark) {
        p.bg = Rgb(23, 24, 27);
        p.sidebar = Rgb(30, 32, 36);
        p.card = Rgb(36, 38, 43);
        p.border = Rgb(53, 56, 62);
        p.text = Rgb(241, 242, 244);
        p.secondary = Rgb(150, 156, 170);
        p.accent = Rgb(91, 140, 255);
        p.accent_soft = Rgb(38, 49, 76);
        p.track = Rgb(59, 63, 70);
        p.hover = Rgb(43, 46, 52);
        p.danger = Rgb(255, 107, 107);
        p.success = Rgb(76, 199, 118);
        p.success_soft = Rgb(32, 51, 41);
    } else {
        p.bg = Rgb(244, 246, 249);
        p.sidebar = Rgb(238, 241, 246);
        p.card = Rgb(255, 255, 255);
        p.border = Rgb(224, 228, 234);
        p.text = Rgb(27, 28, 32);
        p.secondary = Rgb(109, 115, 124);
        p.accent = Rgb(47, 107, 255);
        p.accent_soft = Rgb(232, 239, 255);
        p.track = Rgb(216, 220, 227);
        p.hover = Rgb(241, 243, 247);
        p.danger = Rgb(217, 58, 58);
        p.success = Rgb(47, 160, 79);
        p.success_soft = Rgb(232, 246, 237);
    }
    return p;
}

// ---- drawing helpers -------------------------------------------------------

void FillBox(AppState& s, Box b, float radius, const D2D1_COLOR_F& color) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(b.l, b.t, b.r, b.b), radius, radius),
        brush.Get());
}

void StrokeBox(AppState& s, Box b, float radius, const D2D1_COLOR_F& color,
               float width) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(b.l, b.t, b.r, b.b), radius, radius),
        brush.Get(), width);
}

void FillPlain(AppState& s, Box b, const D2D1_COLOR_F& color) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->FillRectangle(D2D1::RectF(b.l, b.t, b.r, b.b), brush.Get());
}

void FillEllipse(AppState& s, float cx, float cy, float radius,
                 const D2D1_COLOR_F& color) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius),
                      brush.Get());
}

void DrawLine(AppState& s, float x0, float y0, float x1, float y1,
              const D2D1_COLOR_F& color, float width) {
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush.Get(),
                   width);
}

void DrawText(AppState& s, IDWriteTextFormat* format, const std::wstring& text,
              Box box, const D2D1_COLOR_F& color,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (text.empty() || box.W() <= 0) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(s.dwrite->CreateTextLayout(text.c_str(),
                                          static_cast<UINT32>(text.size()),
                                          format, box.W(), box.H(),
                                          layout.GetAddressOf()))) {
        return;
    }
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->DrawTextLayout(D2D1::Point2F(box.l, box.t), layout.Get(), brush.Get());
}

// Same as DrawText, but a line that does not fit ends in an ellipsis. Used
// for the dictionary rows, where the text comes from the user.
void DrawTextEllipsis(AppState& s, IDWriteTextFormat* format,
                      const std::wstring& text, Box box,
                      const D2D1_COLOR_F& color,
                      DWRITE_TEXT_ALIGNMENT align =
                          DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (text.empty() || box.W() <= 0) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(s.dwrite->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, box.W(),
            box.H(), layout.GetAddressOf()))) {
        return;
    }
    DWRITE_TRIMMING trimming{};
    trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
    ComPtr<IDWriteInlineObject> sign;
    if (SUCCEEDED(s.dwrite->CreateEllipsisTrimmingSign(
            layout.Get(), sign.GetAddressOf()))) {
        layout->SetTrimming(&trimming, sign.Get());
    }
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(s.rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return;
    s.rt->DrawTextLayout(D2D1::Point2F(box.l, box.t), layout.Get(), brush.Get());
}

float MeasureText(AppState& s, IDWriteTextFormat* format,
                  const std::wstring& text) {
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(s.dwrite->CreateTextLayout(text.c_str(),
                                          static_cast<UINT32>(text.size()),
                                          format, 4096.f, 128.f,
                                          layout.GetAddressOf()))) {
        return 0;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0;
    return metrics.width;
}

void DrawChevron(AppState& s, float cx, float cy, const D2D1_COLOR_F& color) {
    DrawLine(s, cx - 4, cy - 2, cx, cy + 2, color, 1.6f);
    DrawLine(s, cx, cy + 2, cx + 4, cy - 2, color, 1.6f);
}

void FocusRing(AppState& s, Box b, int id, float radius) {
    if (s.focus != id || !s.focus_visible) return;
    StrokeBox(s, Box{b.l - 2, b.t - 2, b.r + 2, b.b + 2}, radius + 2,
              Pal(s.system_dark).accent, 1.5f);
}

// ---- state helpers ---------------------------------------------------------

bool IsInstalled() {
    wchar_t clsid[64] = {};
    if (StringFromGUID2(kClsidTextService, clsid, 64) <= 0) return false;
    const std::wstring key = L"CLSID\\" + std::wstring(clsid) + L"\\InprocServer32";
    wchar_t path[MAX_PATH * 2] = {};
    DWORD size = sizeof(path);
    return RegGetValueW(HKEY_CLASSES_ROOT, key.c_str(), nullptr, RRF_RT_REG_SZ,
                        nullptr, path, &size) == ERROR_SUCCESS;
}

std::wstring ChainName(const std::wstring& file) {
    std::wstring name = file;
    if (name.size() > 5 && name.substr(name.size() - 5) == L".cbor") {
        name.resize(name.size() - 5);
    }
    return name;
}

// Bundled scheme packages plus the user's installs in
// %LOCALAPPDATA%\PIME\schemes. The scheme id is the stable identity.
std::vector<SchemeInfo> ListSchemes() {
    return ListSchemePackages(ModuleDirectory(nullptr), DataDirectory());
}

const SchemeInfo* FindScheme(const AppState& s, const std::wstring& id) {
    for (const SchemeInfo& scheme : s.schemes) {
        if (ToWide(scheme.id) == id) return &scheme;
    }
    return nullptr;
}

// What the dropdown shows; the id is the identity, this is only the label.
std::wstring SchemeName(const AppState& s, const std::wstring& id) {
    const SchemeInfo* scheme = FindScheme(s, id);
    if (!scheme) return id;
    if (!scheme->name.empty()) return ToWide(scheme->name);
    if (!scheme->description.empty()) return ToWide(scheme->description);
    return id;
}

std::wstring SchemeName(const AppState& s, const std::string& id) {
    return SchemeName(s, ToWide(id));
}

// A user edit of a scheme's pipeline lives next to the package in the data
// directory and shadows the bundled chain.
std::wstring SchemeOverlayPath(const std::wstring& id) {
    return PathJoin(PathJoin(PathJoin(DataDirectory(), L"schemes"), id),
                    L"custom.cbor");
}

bool HasSchemeOverlay(const std::wstring& id) {
    return FileExists(SchemeOverlayPath(id));
}

// Human labels for the pipeline roles, in the order a chain runs them.
const wchar_t* RoleLabel(const std::string& role) {
    if (role == "preprocess") return L"预处理";
    if (role == "parse") return L"解析";
    if (role == "translate") return L"翻译";
    if (role == "rank") return L"排序";
    if (role == "format") return L"格式化";
    if (role == "predict") return L"联想";
    if (role == "learn") return L"学习";
    if (role == "recognize") return L"识别";
    if (role == "service") return L"服务";
    return L"其他";
}

int RoleOrder(const std::string& role) {
    static const char* const kRoles[] = {
        "preprocess", "parse", "translate", "rank",
        "format",     "predict", "learn",  "recognize",
        "service",
    };
    for (int i = 0; i < static_cast<int>(std::size(kRoles)); ++i) {
        if (role == kRoles[i]) return i;
    }
    return static_cast<int>(std::size(kRoles));
}

D2D1_COLOR_F RoleColor(const std::string& role) {
    if (role == "preprocess") return Rgb(96, 125, 139);
    if (role == "parse") return Rgb(0, 150, 136);
    if (role == "translate") return Rgb(92, 107, 230);
    if (role == "rank") return Rgb(230, 145, 20);
    if (role == "format") return Rgb(60, 165, 95);
    if (role == "predict") return Rgb(150, 90, 200);
    if (role == "learn") return Rgb(220, 100, 150);
    if (role == "recognize") return Rgb(220, 80, 80);
    return Rgb(130, 136, 148);
}

// Display names for the bundled plugins. Unknown ids fall back to the id
// with the "pime-" prefix removed, which still reads fine.
std::wstring PluginName(const std::string& id) {
    static const struct {
        const char* id;
        const wchar_t* name;
    } kNames[] = {
        {"pime-keymap-default", L"默认键位"},
        {"pime-pinyin-parse", L"拼音解析"},
        {"pime-shape-parse", L"形码解析"},
        {"pime-pinyin-translate", L"拼音候选"},
        {"pime-special-candidates", L"特殊候选"},
        {"pime-shortcuts", L"快捷短语"},
        {"pime-hans-hant", L"简繁转换"},
        {"pime-shape-translate", L"字形候选"},
        {"pime-english-translate", L"英文候选"},
        {"pime-emoji-suggest", L"Emoji 联想"},
        {"pime-clip-code", L"剪贴板编码"},
        {"pime-clipboard", L"剪贴板历史"},
        {"pime-candidates-format", L"候选排版"},
        {"pime-learn-user-dict", L"学习用户词"},
        {"pime-predict-context", L"上下文联想"},
        {"pime-app-mode", L"应用模式"},
        {"pime-dict-packs", L"词库包"},
        {"pime-personal-merge", L"个人词合并"},
        {"pime-model-manager", L"模型管理"},
        {"pime-shuangpin-standard", L"双拼方案"},
        {"pime-wubi-parse", L"五笔解析"},
        {"pime-wubi-translate", L"五笔候选"},
        {"pime-cangjie-parse", L"仓颉解析"},
        {"pime-cangjie-translate", L"仓颉候选"},
        {"pime-rank-default", L"默认排序"},
        {"pime-pinyin-rank", L"拼音排序"},
        {"pime-english-parse", L"英文解析"},
        {"pime-speech-sherpa", L"语音识别"},
    };
    for (const auto& entry : kNames) {
        if (id == entry.id) return entry.name;
    }
    std::string fallback = id;
    if (fallback.rfind("pime-", 0) == 0) fallback = fallback.substr(5);
    return ToWide(fallback);
}

// The catalog is sorted newest first per id, so the first match wins when the
// chain does not pin a version.
// Friendly labels for the setting keys that appear in the bundled chains.
// Unknown keys fall back to the raw key, which is still readable.
std::wstring SettingLabel(const std::string& key) {
    static const struct {
        const char* key;
        const wchar_t* label;
    } kLabels[] = {
        {"enabled", L"启用"},
        {"page_size", L"每页候选数"},
        {"max_candidates", L"候选上限"},
        {"completion", L"英文补全"},
        {"completion_limit", L"补全数量"},
        {"corrections", L"拼写纠正"},
        {"fuzzy", L"模糊音"},
        {"max_syllables", L"最大音节"},
        {"auto_correct", L"自动纠错"},
        {"tap_correct", L"轻点纠错"},
        {"english_passthrough", L"英文直通"},
        {"mixed_uppercase", L"混合大小写"},
        {"collocation_weight", L"搭配权重"},
        {"short_boost", L"短词加权"},
        {"cohesion_boost", L"词组凝聚"},
        {"learn_boost", L"学习加权"},
        {"recent_boost", L"最近使用"},
        {"profile_boost", L"场景加权"},
        {"user_boost", L"用户词加权"},
        {"hotword_boost", L"热词加权"},
        {"decay_days", L"记忆衰减（天）"},
        {"profile", L"使用场景"},
        {"space_selects_candidate", L"空格选词"},
        {"candidate_keys", L"候选快捷键"},
        {"number_selects_candidate", L"数字选词"},
        {"remember", L"记住应用状态"},
        {"observe", L"观察应用"},
        {"default_mode", L"默认模式"},
        {"min_len", L"最短长度"},
        {"max_len", L"最长长度"},
        {"max_items", L"历史条数"},
        {"preview_chars", L"预览长度"},
        {"max_chars", L"单条上限"},
        {"v_mode", L"v 模式"},
        {"date", L"日期候选"},
        {"show_labels", L"显示序号"},
        {"show_comments", L"显示注释"},
        {"commit_on_enter", L"回车上屏"},
        {"commit_raw", L"上屏原码"},
        {"undo_window_ms", L"撤销窗口（毫秒）"},
        {"max_recent", L"最近词数量"},
        {"user_bigram", L"用户二元组"},
        {"continuation", L"续写联想"},
        {"collocation", L"搭配联想"},
        {"fallback", L"兜底联想"},
        {"show_command", L"命令提示"},
        {"max_code", L"最长编码"},
        {"scheme", L"双拼方案"},
        {"min_score", L"最低分数"},
        {"comment", L"注释"},
        {"max_entries", L"词条上限"},
        {"threads", L"线程数"},
        {"sample_rate", L"采样率"},
        {"model", L"模型"},
        {"endpoint", L"接口地址"},
        {"api_key", L"API Key"},
        {"secret_id", L"Secret ID"},
        {"secret_key", L"Secret Key"},
        {"app_id", L"App ID"},
        {"app_key", L"App Key"},
        {"access_key", L"Access Key"},
        {"resource_id", L"资源 ID"},
        {"hotword_list", L"热词表"},
        {"engine_model_type", L"引擎模型"},
        {"runtime_dir", L"运行目录"},
        {"model_dir", L"模型目录"},
        {"wav_file", L"WAV 文件"},
        {"custom_model", L"自定义模型"},
        {"disabled", L"停用列表"},
        {"paused", L"暂停记录"},
        {"capture_text", L"记录文本与富文本"},
        {"capture_images", L"记录图片与截图"},
        {"ocr_images", L"识别图片文字（OCR）"},
        {"capture_files", L"记录文件与文件夹"},
        {"max_image_mb", L"单张图片上限（MB）"},
        {"retention_days", L"保留天数"},
        {"inline_chars", L"内联文本上限"},
        {"secret_mode", L"敏感凭据"},
        {"excluded_apps", L"排除应用"},
        {"source_app", L"显示来源应用"},
        {"move_to_top", L"复用后置顶"},
        {"click_behavior", L"条目点击"},
        {"density", L"列表密度"},
        {"tabs_images", L"图片页签"},
        {"tabs_links", L"链接页签"},
        {"tabs_files", L"文件页签"},
        {"tabs_pinned", L"收藏页签"},
        {"hotkey", L"呼出快捷键"},
        {"fetch_url_titles", L"获取链接标题"},
        {"double_copy", L"连续复制手势"},
    };
    for (const auto& entry : kLabels) {
        if (key == entry.key) return entry.label;
    }
    return ToWide(key);
}

const PluginMeta* FindMeta(const AppState& s, const std::string& id,
                           const std::string& version) {
    for (const PluginMeta& meta : s.catalog) {
        if (meta.id != id) continue;
        if (version.empty() || meta.version == version) return &meta;
    }
    return nullptr;
}

std::vector<std::wstring> PresetList(const AppState& s) {
    std::vector<std::wstring> presets;
    for (const SchemeInfo& scheme : s.schemes) {
        presets.push_back(ToWide(scheme.id));
    }
    return presets;
}

int ChainIndex(const AppState& s) {
    const std::wstring current = ChainName(s.settings.chain);
    for (size_t i = 0; i < s.schemes.size(); ++i) {
        if (ToWide(s.schemes[i].id) == current) return static_cast<int>(i);
    }
    return 0;
}

bool SameSettings(const Settings& a, const Settings& b) {
    return a.chain == b.chain && a.theme == b.theme &&
           a.candidate_vertical == b.candidate_vertical &&
           a.candidate_font == b.candidate_font;
}

bool Dirty(const AppState& s) {
    return !SameSettings(s.settings, s.saved) || s.plugin_dirty;
}

bool Hover(const AppState& s, Box b) {
    return s.mouse_in && s.menu == Menu::None && b.Contains(s.mx, s.my);
}

bool CandidateDark(const AppState& s) {
    if (s.settings.theme == 2) return true;
    if (s.settings.theme == 1) return false;
    return s.system_dark;
}

// ---- text formats ----------------------------------------------------------

void MakeFormat(AppState& s, float size, DWRITE_FONT_WEIGHT weight,
                ComPtr<IDWriteTextFormat>* out) {
    if (FAILED(s.dwrite->CreateTextFormat(
            L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN",
            out->GetAddressOf()))) {
        return;
    }
    (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

bool CreateFormats(AppState& s) {
    if (!s.dwrite) return false;
    MakeFormat(s, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_logo);
    MakeFormat(s, 16.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_app);
    MakeFormat(s, 19.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_page);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_section);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_label);
    MakeFormat(s, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_desc);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_value);
    MakeFormat(s, 11.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_small);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_button);
    MakeFormat(s, 12.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_badge);
    return s.f_page && s.f_button;
}

// ---- layout ----------------------------------------------------------------

Box ItemBox(const AppState& s, int index) {
    const Layout& l = s.layout;
    return Box{l.menu.l + 4, l.menu.t + 6 + index * 34.f,
               l.menu.r - 4, l.menu.t + 6 + (index + 1) * 34.f};
}

void BuildLayout(AppState& s) {
    Layout l{};
    const float w = s.width;
    const float h = s.height;
    const float x0 = kSidebar + kMargin;
    const float x1 = w - kMargin;

    for (int i = 0; i < kPageCount; ++i) {
        l.nav[i] = Box{16.f, 116.f + i * 52.f, kSidebar - 16.f,
                       156.f + i * 52.f};
    }

    l.close = Box{x1 - 130.f - 12.f - 92.f, h - 52.f, x1 - 130.f - 12.f,
                  h - 18.f};
    l.apply = Box{x1 - 130.f, h - 52.f, x1, h - 18.f};

    if (s.page == Page::General || s.page == Page::Clipboard) {
        const bool is_clip_page = s.page == Page::Clipboard;
        const float row_right = x1 - 20.f;
        if (!is_clip_page) {
            l.chain = Box{row_right - 240.f, 120.f, row_right, 156.f};
            l.general_view = Box{x0 + 8.f, 192.f, x1 - 8.f, 424.f};
        } else {
            l.general_view = Box{x0 + 8.f, 104.f, x1 - 8.f, 422.f};
            const float left = x0 + 20.f;
            const float gap = 10.f;
            const float btn_w = (x1 - 20.f - left - gap * 3.f) / 4.f;
            l.clip_open_dir = Box{left, 458.f, left + btn_w, 494.f};
            l.clip_export =
                Box{left + (btn_w + gap), 458.f, left + btn_w * 2.f + gap, 494.f};
            l.clip_import = Box{left + (btn_w + gap) * 2.f, 458.f,
                                left + btn_w * 3.f + gap * 2.f, 494.f};
            l.clip_clear = Box{left + (btn_w + gap) * 3.f, 458.f,
                               left + btn_w * 4.f + gap * 3.f, 494.f};
        }

        // Collect the settings the plugins declare for this page, then order
        // them by their declared `order` (chain order breaks ties).
        struct Pick {
            int plugin;
            int spec;
            int64_t order;
        };
        std::vector<Pick> picks;
        for (int i = 0; i < static_cast<int>(s.edit_plugins.size()); ++i) {
            const EditPlugin& entry = s.edit_plugins[i];
            if (!entry.enabled || entry.meta < 0) continue;
            const bool is_clip_plugin = entry.plugin.id == "pime-clipboard";
            if (is_clip_page != is_clip_plugin) continue;
            const PluginMeta& meta = s.catalog[entry.meta];
            for (int j = 0; j < static_cast<int>(meta.settings.size()); ++j) {
                const PluginSettingSpec& spec = meta.settings[j];
                if (spec.scope != "general") continue;
                if (spec.type != "bool" && spec.type != "int" &&
                    spec.type != "enum" && spec.type != "string" &&
                    spec.type != "secret") {
                    continue;
                }
                picks.push_back(Pick{i, j, spec.order});
            }
        }
        std::stable_sort(picks.begin(), picks.end(),
                         [](const Pick& a, const Pick& b) {
                             return a.order < b.order;
                         });

        l.general_rows.clear();
        float y = l.general_view.t + 4.f - s.general_scroll;
        for (const Pick& pick : picks) {
            const PluginSettingSpec& spec =
                s.catalog[s.edit_plugins[pick.plugin].meta].settings[pick.spec];
            GeneralRow row;
            row.plugin = pick.plugin;
            row.spec = pick.spec;
            row.id = kPlugSetting + pick.plugin * 32 + pick.spec;
            row.box = Box{x0 + 12.f, y, x1 - 12.f, y + 60.f};
            if (spec.type == "bool") {
                row.kind = PlugControl::Kind::Bool;
                row.control = Box{row_right - 56.f, y + 20.f, row_right - 20.f,
                                  y + 40.f};
            } else if (spec.type == "int") {
                row.kind = PlugControl::Kind::Int;
                row.control = Box{row_right - 240.f, y + 15.f, row_right - 64.f,
                                  y + 45.f};
            } else if (spec.type == "string" || spec.type == "secret") {
                row.kind = PlugControl::Kind::String;
                row.control = Box{row_right - 240.f, y + 14.f, row_right - 20.f,
                                  y + 46.f};
            } else {
                row.kind = PlugControl::Kind::Enum;
                row.segments = static_cast<int>(spec.values.size());
                row.control = Box{row_right - 240.f, y + 14.f, row_right - 20.f,
                                  y + 46.f};
            }
            l.general_rows.push_back(row);
            y += 66.f;
        }
        l.general_content =
            y - 6.f - (l.general_view.t + 4.f - s.general_scroll);
        l.general_max_scroll =
            std::max(0.f, l.general_content - l.general_view.H() + 8.f);
        if (s.general_scroll > l.general_max_scroll) {
            s.general_scroll = l.general_max_scroll;
            BuildLayout(s);  // re-run once with the clamped offset
            return;
        }
    } else if (s.page == Page::Appearance) {
        const float card_top = 96.f;
        const float left = x0 + 20.f;
        const float right = x1 - 20.f;
        const float gap = 12.f;
        const float tile_w = (right - left - gap * 2.f) / 3.f;
        for (int i = 0; i < 3; ++i) {
            l.theme[i] = Box{left + i * (tile_w + gap), card_top + 44.f,
                             left + i * (tile_w + gap) + tile_w,
                             card_top + 148.f};
        }
        const float card2_top = 280.f;
        l.orient = Box{right - 220.f, card2_top + 122.f, right,
                       card2_top + 158.f};
        l.size = Box{right - 220.f, card2_top + 178.f, right,
                     card2_top + 214.f};
    } else if (s.page == Page::Plugins) {
        const float left = x0;
        const float right = x1;
        const std::vector<std::wstring> presets = PresetList(s);
        l.preset_count = std::min(static_cast<int>(presets.size()), 8);
        const float gap = 8.f;
        const float chip_w = (right - left - gap * 3.f) / 4.f;
        for (int i = 0; i < l.preset_count; ++i) {
            const float chip_left = left + (i % 4) * (chip_w + gap);
            const float chip_top = 134.f + (i / 4) * 36.f;
            l.preset[i] = Box{chip_left, chip_top, chip_left + chip_w,
                              chip_top + 30.f};
        }
        l.import_scheme = Box{right - 96.f, 102.f, right - 16.f, 128.f};
        l.restore = Box{right - 188.f, 102.f, right - 108.f, 128.f};
        l.import_plugin = Box{right - 116.f, 224.f, right - 20.f, 250.f};

        l.plug_view = Box{left, 256.f, right, h - 84.f};
        l.plug_rows.clear();
        float y = l.plug_view.t - s.plugin_scroll;
        std::string last_role;
        for (int i = 0; i < static_cast<int>(s.edit_plugins.size()); ++i) {
            const EditPlugin& entry = s.edit_plugins[i];
            const PluginMeta* meta =
                entry.meta >= 0 ? &s.catalog[entry.meta] : nullptr;
            const std::string role =
                meta && !meta->role.empty() ? meta->role : entry.plugin.role;
            if (i == 0 || role != last_role) {
                y += 24.f;
                last_role = role;
            }
            const bool expanded = i == s.plugin_selected;
            const bool has_desc = meta && !meta->description.empty();
            const int specs =
                meta ? static_cast<int>(meta->settings.size()) : 0;
            float height = 40.f;
            if (expanded) {
                height += 8.f;
                if (has_desc) height += 22.f;
                height += specs * 30.f;
                height += 6.f;
            }

            PlugRow row;
            row.plugin = i;
            row.expanded = expanded;
            row.card = Box{left + 28.f, y, right, y + height};
            row.toggle = Box{right - 56.f, y + 10.f, right - 20.f, y + 30.f};
            if (expanded && meta) {
                float control_top = y + 48.f + (has_desc ? 22.f : 0.f);
                for (int j = 0; j < specs; ++j) {
                    const PluginSettingSpec& spec = meta->settings[j];
                    PlugControl control;
                    control.spec = j;
                    if (spec.type == "bool") {
                        control.kind = PlugControl::Kind::Bool;
                        control.box = Box{right - 56.f, control_top + 5.f,
                                          right - 20.f, control_top + 25.f};
                    } else if (spec.type == "int") {
                        control.kind = PlugControl::Kind::Int;
                        control.box = Box{right - 270.f, control_top,
                                          right - 64.f, control_top + 30.f};
                    } else if (spec.type == "enum") {
                        control.kind = PlugControl::Kind::Enum;
                        control.segments =
                            static_cast<int>(spec.values.size());
                        control.box = Box{right - 300.f, control_top + 2.f,
                                          right - 16.f, control_top + 28.f};
                    } else if (spec.type == "string" || spec.type == "secret") {
                        control.kind = PlugControl::Kind::String;
                        control.box = Box{right - 300.f, control_top + 2.f,
                                          right - 16.f, control_top + 28.f};
                    } else {
                        control_top += 30.f;
                        continue;
                    }
                    row.controls.push_back(control);
                    control_top += 30.f;
                }
            }
            l.plug_rows.push_back(std::move(row));
            y += height + 6.f;
        }
        l.plug_content = y - (l.plug_view.t - s.plugin_scroll);
        const float max_scroll = std::max(0.f, l.plug_content - l.plug_view.H());
        if (s.plugin_scroll > max_scroll) {
            s.plugin_scroll = max_scroll;
            BuildLayout(s);  // re-run once with the clamped offset
            return;
        }
    } else if (s.page == Page::Dictionary) {
        constexpr int kTools = 7;
        constexpr float kGap = 8.f;
        const float width = (x1 - x0 - kGap * (kTools - 1)) / kTools;
        for (int i = 0; i < kTools; ++i) {
            const float left = x0 + i * (width + kGap);
            l.dict_tool[i] = Box{left, 96.f, left + width, 132.f};
        }
        l.dict_list = Box{x0, 144.f, x1, h - 104.f};
    } else {
        const float card_top = 338.f;
        l.install = Box{x0 + 20.f, card_top + 76.f, x0 + 168.f,
                        card_top + 112.f};
        l.uninstall = Box{x0 + 178.f, card_top + 76.f, x0 + 266.f,
                          card_top + 112.f};
        l.activate = Box{x0 + 276.f, card_top + 76.f, x0 + 412.f,
                         card_top + 112.f};
    }

    if (s.menu == Menu::Chain) {
        const Box& anchor = l.chain;
        const int count = static_cast<int>(s.schemes.size());
        const float height = 12.f + count * 34.f;
        Box menu{anchor.l, anchor.b + 4.f, anchor.l + anchor.W(),
                 anchor.b + 4.f + height};
        if (menu.b > h - 80.f) {
            menu = Box{anchor.l, anchor.t - 4.f - height,
                       anchor.l + anchor.W(), anchor.t - 4.f};
        }
        l.menu = menu;
        l.menu_items = count;
    }

    s.layout = l;
}

// ---- hit testing -----------------------------------------------------------

float DictRowsTop(const AppState& s) {
    return s.layout.dict_list.t + kDictHeader;
}

int DictVisibleRows(const AppState& s) {
    const float height = s.layout.dict_list.b - DictRowsTop(s);
    return height <= 0 ? 0 : static_cast<int>(height / kDictRowHeight);
}

int HitTest(const AppState& s, float x, float y) {
    if (s.menu != Menu::None) {
        for (int i = 0; i < s.layout.menu_items; ++i) {
            if (ItemBox(s, i).Contains(x, y)) return kMenuItem + i;
        }
        return kNone;
    }
    for (int i = 0; i < kPageCount; ++i) {
        if (s.layout.nav[i].Contains(x, y)) return kNavGeneral + i;
    }
    if (s.page == Page::General) {
        if (s.layout.chain.Contains(x, y)) return kChain;
        if (s.layout.general_view.Contains(x, y)) {
            for (const GeneralRow& row : s.layout.general_rows) {
                if (!row.box.Contains(x, y)) continue;
                return row.control.Contains(x, y) ? row.id : kNone;
            }
        }
    } else if (s.page == Page::Clipboard) {
        if (s.layout.general_view.Contains(x, y)) {
            for (const GeneralRow& row : s.layout.general_rows) {
                if (!row.box.Contains(x, y)) continue;
                return row.control.Contains(x, y) ? row.id : kNone;
            }
        }
        if (s.layout.clip_open_dir.Contains(x, y)) return kClipOpenDir;
        if (s.layout.clip_export.Contains(x, y)) return kClipExport;
        if (s.layout.clip_import.Contains(x, y)) return kClipImport;
        if (s.layout.clip_clear.Contains(x, y)) return kClipClear;
    } else if (s.page == Page::Appearance) {
        for (int i = 0; i < 3; ++i) {
            if (s.layout.theme[i].Contains(x, y)) return kThemeSystem + i;
        }
        if (s.layout.orient.Contains(x, y)) {
            const float seg = (x - s.layout.orient.l) / (s.layout.orient.W() / 2.f);
            return kOrientH + (seg >= 1.f ? 1 : 0);
        }
        if (s.layout.size.Contains(x, y)) {
            const float seg = (x - s.layout.size.l) / (s.layout.size.W() / 3.f);
            return kSizeSmall + std::clamp(static_cast<int>(seg), 0, 2);
        }
    } else if (s.page == Page::Plugins) {
        for (int i = 0; i < s.layout.preset_count; ++i) {
            if (s.layout.preset[i].Contains(x, y)) return kPreset + i;
        }
        if ((s.plugin_dirty || s.plugin_custom) &&
            s.layout.restore.Contains(x, y)) {
            return kRestore;
        }
        if (s.layout.import_scheme.Contains(x, y)) return kImportScheme;
        if (s.layout.import_plugin.Contains(x, y)) return kImportPlugin;
        if (s.layout.plug_view.Contains(x, y)) {
            for (const PlugRow& row : s.layout.plug_rows) {
                if (!row.card.Contains(x, y)) continue;
                if (!s.edit_plugins[row.plugin].structural &&
                    row.toggle.Contains(x, y)) {
                    return kPlugToggle + row.plugin;
                }
                for (const PlugControl& control : row.controls) {
                    if (control.box.Contains(x, y)) {
                        return kPlugSetting + row.plugin * 32 + control.spec;
                    }
                }
                return kPlugCard + row.plugin;
            }
        }
    } else if (s.page == Page::Dictionary) {
        for (int i = 0; i < 7; ++i) {
            if (s.layout.dict_tool[i].Contains(x, y)) return kDictAdd + i;
        }
        const float top = DictRowsTop(s);
        if (y >= top && y < s.layout.dict_list.b) {
            const int row =
                s.dict_scroll + static_cast<int>((y - top) / kDictRowHeight);
            if (row >= 0 && row < static_cast<int>(s.dict_rows.size())) {
                return kDictRow + row;
            }
        }
    } else {
        if (s.layout.install.Contains(x, y)) return kInstall;
        if (s.layout.uninstall.Contains(x, y)) return kUninstall;
        if (s.layout.activate.Contains(x, y)) return kActivate;
    }
    if (s.layout.apply.Contains(x, y)) return kApply;
    if (s.layout.close.Contains(x, y)) return kClose;
    return kNone;
}

// ---- drawing ---------------------------------------------------------------

void DrawSelect(AppState& s, const Box& b, const std::wstring& value, int id,
                bool open) {
    const Palette p = Pal(s.system_dark);
    const bool hot = Hover(s, b);
    FillBox(s, b, 8.f, p.card);
    StrokeBox(s, b, 8.f, (hot || open) ? p.accent : p.border, 1.f);
    DrawText(s, s.f_value.Get(), value,
             Box{b.l + 14.f, b.t, b.r - 32.f, b.b}, p.text);
    DrawChevron(s, b.r - 18.f, b.t + b.H() / 2.f, p.secondary);
    FocusRing(s, b, id, 8.f);
}

void DrawSegmented(AppState& s, const Box& b, const wchar_t* const* labels,
                   int count, int selected, int first_id) {
    const Palette p = Pal(s.system_dark);
    const float pad = 3.f;
    FillBox(s, b, 9.f, p.track);
    const float inner_w = b.W() - pad * 2.f;
    const float seg_w = inner_w / count;
    for (int i = 0; i < count; ++i) {
        Box seg{b.l + pad + i * seg_w, b.t + pad,
                b.l + pad + (i + 1) * seg_w, b.b - pad};
        if (i == selected) {
            FillBox(s, seg, 7.f, p.card);
            StrokeBox(s, seg, 7.f, p.border, 1.f);
        } else if (Hover(s, seg)) {
            FillBox(s, seg, 7.f, p.hover);
        }
        DrawText(s, s.f_value.Get(), labels[i], seg,
                 i == selected ? p.text : p.secondary,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (s.focus >= first_id && s.focus < first_id + count) {
        FocusRing(s, b, s.focus, 9.f);
    }
}

enum class ButtonKind { Primary, Secondary, Danger };

void DrawButton(AppState& s, const Box& b, const wchar_t* label, int id,
                ButtonKind kind) {
    const Palette p = Pal(s.system_dark);
    const bool hot = Hover(s, b);
    if (kind == ButtonKind::Primary) {
        FillBox(s, b, 8.f, hot ? Brighter(p.accent, 0.12f) : p.accent);
        DrawText(s, s.f_button.Get(), label, b, Rgb(255, 255, 255),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        FillBox(s, b, 8.f, p.card);
        StrokeBox(s, b, 8.f, hot ? p.accent : p.border, 1.f);
        DrawText(s, s.f_button.Get(), label, b,
                 kind == ButtonKind::Danger ? p.danger : p.text,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    FocusRing(s, b, id, 8.f);
}

void DrawCard(AppState& s, const Box& b) {
    const Palette p = Pal(s.system_dark);
    FillBox(s, b, 12.f, p.card);
    StrokeBox(s, b, 12.f, p.border, 1.f);
}

void DrawRowLabel(AppState& s, const Box& card, float row_top,
                  const wchar_t* label, const wchar_t* description) {
    const Palette p = Pal(s.system_dark);
    DrawText(s, s.f_label.Get(), label,
             Box{card.l + 20.f, row_top + 6.f, card.r - 260.f, row_top + 30.f},
             p.text);
    DrawText(s, s.f_desc.Get(), description,
             Box{card.l + 20.f, row_top + 31.f, card.r - 260.f, row_top + 49.f},
             p.secondary);
}

void DrawSidebar(AppState& s) {
    const Palette p = Pal(s.system_dark);
    FillPlain(s, Box{0, 0, kSidebar, s.height}, p.sidebar);
    FillPlain(s, Box{kSidebar - 1.f, 0, kSidebar, s.height}, p.border);

    FillBox(s, Box{20.f, 24.f, 60.f, 64.f}, 11.f, p.accent);
    DrawText(s, s.f_logo.Get(), L"拼", Box{20.f, 24.f, 60.f, 64.f},
             Rgb(255, 255, 255), DWRITE_TEXT_ALIGNMENT_CENTER);
    DrawText(s, s.f_app.Get(), L"PIME 拼音",
             Box{72.f, 26.f, kSidebar - 12.f, 46.f}, p.text);
    DrawText(s, s.f_small.Get(), L"Windows 输入法",
             Box{72.f, 46.f, kSidebar - 12.f, 64.f}, p.secondary);

    const Page pages[kPageCount] = {
        Page::General, Page::Appearance, Page::Clipboard, Page::Plugins,
        Page::Dictionary, Page::About};
    const wchar_t* names[kPageCount] = {L"常规", L"外观", L"剪贴板",
                                        L"方案包", L"词库", L"关于"};
    const int ids[kPageCount] = {kNavGeneral, kNavAppearance, kNavClipboard,
                                 kNavPlugins, kNavDictionary, kNavAbout};
    for (int i = 0; i < kPageCount; ++i) {
        const Box& b = s.layout.nav[i];
        const bool selected = s.page == pages[i];
        if (selected) {
            FillBox(s, b, 9.f, p.accent_soft);
            FillBox(s, Box{b.l + 1.f, b.t + 13.f, b.l + 4.f, b.b - 13.f},
                    2.f, p.accent);
        } else if (Hover(s, b)) {
            FillBox(s, b, 9.f, p.hover);
        }
        DrawText(s, selected ? s.f_button.Get() : s.f_label.Get(), names[i],
                 Box{b.l + 16.f, b.t, b.r - 8.f, b.b},
                 selected ? p.accent : p.text);
        FocusRing(s, b, ids[i], 9.f);
    }

    const float bottom = s.height;
    DrawLine(s, 20.f, bottom - 86.f, kSidebar - 20.f, bottom - 86.f,
             p.border, 1.f);
    FillEllipse(s, 24.f, bottom - 65.f, 3.5f,
                s.installed ? p.success : p.secondary);
    DrawText(s, s.f_small.Get(),
             s.installed ? L"输入法已安装" : L"输入法未安装",
             Box{34.f, bottom - 74.f, kSidebar - 16.f, bottom - 56.f},
             p.secondary);
    DrawText(s, s.f_small.Get(), L"版本 " + std::wstring(kVersion),
             Box{20.f, bottom - 44.f, kSidebar - 16.f, bottom - 26.f},
             p.secondary);
}

void DrawPageHeader(AppState& s, const wchar_t* title,
                    const wchar_t* description) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    DrawText(s, s.f_page.Get(), title, Box{x0, 28.f, x1, 56.f}, p.text);
    DrawText(s, s.f_desc.Get(), description, Box{x0, 58.f, x1, 76.f},
             p.secondary);
}

ChainValue CurrentValue(const EditPlugin& entry,
                        const PluginSettingSpec& spec) {
    for (const ChainSetting& setting : entry.plugin.settings) {
        if (setting.key == spec.key) return setting.value;
    }
    return spec.def;
}

void DrawMiniToggle(AppState& s, const Box& b, bool on) {
    const Palette p = Pal(s.system_dark);
    FillBox(s, b, b.H() / 2.f, on ? p.accent : p.track);
    const float knob = b.H() - 6.f;
    const float cx = on ? b.r - 3.f - knob / 2.f : b.l + 3.f + knob / 2.f;
    FillEllipse(s, cx, b.t + b.H() / 2.f, knob / 2.f, Rgb(255, 255, 255));
}

void DrawSlider(AppState& s, const Box& b, const PluginSettingSpec& spec,
                const ChainValue& value) {
    const Palette p = Pal(s.system_dark);
    const float min_value = static_cast<float>(spec.min);
    const float max_value =
        spec.max > spec.min ? static_cast<float>(spec.max)
                            : min_value + 1.f;
    const float raw = static_cast<float>(value.integer);
    const float t = std::clamp((raw - min_value) / (max_value - min_value),
                               0.f, 1.f);
    const float cy = b.t + b.H() / 2.f;
    FillBox(s, Box{b.l, cy - 3.f, b.r, cy + 3.f}, 3.f, p.track);
    FillBox(s, Box{b.l, cy - 3.f, b.l + b.W() * t, cy + 3.f}, 3.f, p.accent);
    FillEllipse(s, b.l + b.W() * t, cy, 7.f, p.card);
    FillEllipse(s, b.l + b.W() * t, cy, 5.5f, p.accent);
}

// The manifest may give enums user-facing labels; without them the token is
// shown as-is.
std::wstring EnumLabel(const PluginSettingSpec& spec, size_t index) {
    return index < spec.value_labels.size() ? ToWide(spec.value_labels[index])
                                            : ToWide(spec.values[index]);
}

// Renders whatever the active chain's plugins declare with scope "general".
// The host owns only the scheme picker and the shortcut card.
void DrawGeneralPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    const float row_right = x1 - 20.f;

    const Box card1{x0, 96.f, x1, 172.f};
    DrawCard(s, card1);
    DrawRowLabel(s, card1, 96.f, L"输入方案", L"选择已安装的方案包");
    DrawSelect(s, s.layout.chain,
               SchemeName(s, ChainName(s.settings.chain)), kChain,
               s.menu == Menu::Chain);

    const Box card2{x0, 184.f, x1, 430.f};
    DrawCard(s, card2);
    const Box& view = s.layout.general_view;
    s.rt->PushAxisAlignedClip(
        D2D1::RectF(view.l, view.t, view.r, view.b),
        D2D1_ANTIALIAS_MODE_ALIASED);
    for (const GeneralRow& row : s.layout.general_rows) {
        const EditPlugin& entry = s.edit_plugins[row.plugin];
        if (entry.meta < 0) continue;
        const PluginMeta& meta = s.catalog[entry.meta];
        if (row.spec >= static_cast<int>(meta.settings.size())) continue;
        const PluginSettingSpec& spec = meta.settings[row.spec];
        const ChainValue value = CurrentValue(entry, spec);
        const Box& b = row.box;
        if (Hover(s, b)) FillBox(s, b, 10.f, p.hover);

        const std::wstring label =
            spec.label.empty() ? SettingLabel(spec.key) : ToWide(spec.label);
        DrawText(s, s.f_label.Get(), label,
                 Box{b.l + 16.f, b.t + 6.f, row.control.l - 12.f, b.t + 28.f},
                 p.text);
        if (!spec.description.empty()) {
            DrawTextEllipsis(
                s, s.f_desc.Get(), ToWide(spec.description),
                Box{b.l + 16.f, b.t + 28.f, row.control.l - 12.f, b.t + 48.f},
                p.secondary);
        }

        if (row.kind == PlugControl::Kind::Bool) {
            DrawMiniToggle(s, row.control, value.boolean);
            FocusRing(s, row.control, row.id, row.control.H() / 2.f);
        } else if (row.kind == PlugControl::Kind::Int) {
            DrawSlider(s, row.control, spec, value);
            DrawText(s, s.f_value.Get(), std::to_wstring(value.integer),
                     Box{row.control.r + 8.f, row.control.t, row_right,
                         row.control.b},
                     p.text, DWRITE_TEXT_ALIGNMENT_TRAILING);
            FocusRing(s, row.control, row.id, 6.f);
        } else if (row.kind == PlugControl::Kind::String) {
            FillBox(s, row.control, 8.f, p.track);
            StrokeBox(s, row.control, 8.f, p.border, 1.f);
            const std::wstring shown =
                value.text.empty() ? L"未设置（点击编辑）" : ToWide(value.text);
            const D2D1_COLOR_F color = value.text.empty() ? p.secondary : p.text;
            DrawTextEllipsis(
                s, s.f_desc.Get(), shown,
                Box{row.control.l + 10.f, row.control.t,
                    row.control.r - 10.f, row.control.b},
                color);
            FocusRing(s, row.control, row.id, 8.f);
        } else if (!spec.values.empty()) {
            std::vector<std::wstring> wide;
            std::vector<const wchar_t*> labels;
            int selected = 0;
            for (int i = 0; i < static_cast<int>(spec.values.size()); ++i) {
                wide.push_back(EnumLabel(spec, static_cast<size_t>(i)));
                if (spec.values[i] == value.text) selected = i;
            }
            for (const std::wstring& text : wide) labels.push_back(text.c_str());
            DrawSegmented(s, row.control, labels.data(),
                          static_cast<int>(labels.size()), selected, -1000);
            FocusRing(s, row.control, row.id, 9.f);
        }
    }
    s.rt->PopAxisAlignedClip();

    if (s.layout.general_rows.empty()) {
        DrawText(s, s.f_desc.Get(), L"当前方案包没有声明常规设置。",
                 Box{view.l + 16.f, view.t + 12.f, view.r - 16.f,
                     view.t + 40.f},
                 p.secondary);
    }
    if (s.layout.general_max_scroll > 0.f) {
        const float track_top = view.t + 4.f;
        const float track_h = view.H() - 8.f;
        FillBox(s, Box{view.r - 6.f, track_top, view.r - 2.f,
                       track_top + track_h},
                2.f, p.track);
        const float frac = view.H() / s.layout.general_content;
        const float thumb_h = std::max(24.f, track_h * frac);
        const float t = s.general_scroll / s.layout.general_max_scroll;
        const float thumb_top = track_top + t * (track_h - thumb_h);
        FillBox(s, Box{view.r - 6.f, thumb_top, view.r - 2.f,
                       thumb_top + thumb_h},
                2.f, p.secondary);
    }

    const Box card3{x0, 442.f, x1, 570.f};
    DrawCard(s, card3);
    DrawText(s, s.f_section.Get(), L"快捷键",
             Box{card3.l + 20.f, card3.t + 14.f, card3.r - 20.f,
                 card3.t + 34.f},
             p.text);
    struct Shortcut {
        const wchar_t* key;
        const wchar_t* description;
    };
    const Shortcut shortcuts[] = {
        {L"Shift / Ctrl+Space", L"切换中英文模式"},
        {L"Space / 数字键", L"空格或 1–9 选词上屏"},
        {L"← → / Home End", L"拼音串内移动光标"},
        {L"↑ ↓", L"上下移动候选高亮"},
        {L"- = / PgUp PgDn", L"候选前后翻页"},
        {L"Enter / Esc", L"按设置回车处理 / 取消输入"},
    };
    const float column = (card3.W() - 40.f) / 2.f;
    for (int i = 0; i < 6; ++i) {
        const float cx = card3.l + 20.f + (i % 2) * column;
        const float cy = card3.t + 44.f + (i / 2) * 24.f;
        DrawText(s, s.f_desc.Get(), shortcuts[i].key,
                 Box{cx, cy, cx + 116.f, cy + 22.f}, p.text);
        DrawText(s, s.f_desc.Get(), shortcuts[i].description,
                 Box{cx + 122.f, cy, cx + column - 8.f, cy + 22.f},
                 p.secondary);
    }
}

void DrawThemeTile(AppState& s, int index, const wchar_t* label, int id) {
    const Palette p = Pal(s.system_dark);
    const Box& b = s.layout.theme[index];
    const bool selected = static_cast<int>(s.settings.theme) == index;
    const bool hot = Hover(s, b);
    FillBox(s, b, 10.f, selected ? p.accent_soft : p.card);
    StrokeBox(s, b, 10.f, selected ? p.accent : (hot ? p.secondary : p.border),
              selected ? 1.6f : 1.f);

    const Box preview{b.l + 12.f, b.t + 12.f, b.r - 12.f, b.t + 58.f};
    D2D1_COLOR_F preview_bg = Rgb(246, 248, 251);
    D2D1_COLOR_F line = Rgb(205, 212, 222);
    if (index == 2) {
        preview_bg = Rgb(28, 30, 34);
        line = Rgb(70, 75, 84);
    } else if (index == 0) {
        preview_bg = s.system_dark ? Rgb(28, 30, 34) : Rgb(246, 248, 251);
        line = s.system_dark ? Rgb(70, 75, 84) : Rgb(205, 212, 222);
    }
    FillBox(s, preview, 7.f, preview_bg);
    FillBox(s, Box{preview.l + 10.f, preview.t + 12.f, preview.l + 10.f + 34.f,
                   preview.t + 17.f},
            2.5f, line);
    FillBox(s, Box{preview.l + 10.f, preview.t + 23.f, preview.l + 10.f + 58.f,
                   preview.t + 28.f},
            2.5f, line);
    FillBox(s, Box{preview.l + 10.f, preview.t + 34.f, preview.l + 10.f + 24.f,
                   preview.t + 39.f},
            2.5f, line);

    DrawText(s, s.f_value.Get(), label,
             Box{b.l + 8.f, b.t + 64.f, b.r - 8.f, b.t + 88.f},
             selected ? p.accent : p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (selected) {
        FillEllipse(s, b.r - 16.f, b.t + 16.f, 7.f, p.accent);
        DrawText(s, s.f_badge.Get(), L"✓",
                 Box{b.r - 24.f, b.t + 7.f, b.r - 8.f, b.t + 25.f},
                 Rgb(255, 255, 255), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    FocusRing(s, b, id, 10.f);
}

void DrawCandidatePreview(AppState& s, const Box& card) {
    const Palette p = Pal(s.system_dark);
    const bool dark = CandidateDark(s);
    const D2D1_COLOR_F strip = dark ? Rgb(42, 43, 47) : Rgb(255, 255, 255);
    const D2D1_COLOR_F border = dark ? Rgb(58, 61, 68) : Rgb(224, 228, 234);
    const D2D1_COLOR_F text = dark ? Rgb(238, 239, 242) : Rgb(27, 28, 32);
    const D2D1_COLOR_F sub = dark ? Rgb(154, 160, 170) : Rgb(109, 115, 124);
    const D2D1_COLOR_F accent = dark ? Rgb(91, 140, 255) : Rgb(47, 107, 255);

    const Box strip_box{card.l + 20.f, card.t + 44.f, card.r - 20.f,
                        card.t + 108.f};
    FillBox(s, strip_box, 10.f, strip);
    StrokeBox(s, strip_box, 10.f, border, 1.f);

    const float cy = strip_box.t + strip_box.H() / 2.f;
    const Box badge{strip_box.l + 12.f, cy - 12.f, strip_box.l + 36.f,
                    cy + 12.f};
    FillBox(s, badge, 6.f, accent);
    DrawText(s, s.f_badge.Get(), L"中", badge, Rgb(255, 255, 255),
             DWRITE_TEXT_ALIGNMENT_CENTER);

    const std::wstring pinyin = L"pinyin";
    const float pin_x = strip_box.l + 48.f;
    DrawText(s, s.f_value.Get(), pinyin,
             Box{pin_x, strip_box.t, pin_x + 90.f, strip_box.b}, text);
    const float pin_w = MeasureText(s, s.f_value.Get(), pinyin);
    DrawLine(s, pin_x + 1.f, cy + 10.f, pin_x + pin_w, cy + 10.f, accent, 1.f);

    DrawText(s, s.f_value.Get(),
             L"1 拼音    2 品    3 频    4 拼    5 聘",
             Box{pin_x + 100.f, strip_box.t, strip_box.r - 90.f, strip_box.b},
             text);
    DrawText(s, s.f_small.Get(), dark ? L"深色" : L"浅色",
             Box{strip_box.r - 80.f, strip_box.t, strip_box.r - 12.f,
                 strip_box.b},
             sub, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void DrawAppearancePage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;

    const Box card1{x0, 96.f, x1, 264.f};
    DrawCard(s, card1);
    DrawText(s, s.f_section.Get(), L"主题",
             Box{card1.l + 20.f, card1.t + 14.f, card1.r - 20.f,
                 card1.t + 34.f},
             p.text);
    DrawThemeTile(s, 0, L"跟随系统", kThemeSystem);
    DrawThemeTile(s, 1, L"浅色", kThemeLight);
    DrawThemeTile(s, 2, L"深色", kThemeDark);

    const Box card2{x0, 280.f, x1, 510.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"候选窗口",
             Box{card2.l + 20.f, card2.t + 14.f, card2.r - 20.f,
                 card2.t + 34.f},
             p.text);
    DrawCandidatePreview(s, card2);

    static const wchar_t* const kOrientLabels[] = {L"横排", L"竖排"};
    static const wchar_t* const kSizeLabels[] = {L"小", L"中", L"大"};
    DrawRowLabel(s, card2, card2.t + 122.f, L"排列方式",
                 L"单行横排，或多行竖排");
    DrawSegmented(s, s.layout.orient, kOrientLabels, 2,
                  s.settings.candidate_vertical ? 1 : 0, kOrientH);
    DrawRowLabel(s, card2, card2.t + 178.f, L"候选字号",
                 L"候选文字的显示大小");
    const int size_index = s.settings.candidate_font <= 14
                               ? 0
                               : (s.settings.candidate_font <= 17 ? 1 : 2);
    DrawSegmented(s, s.layout.size, kSizeLabels, 3, size_index, kSizeSmall);
}


void DrawClipboardPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    const float row_right = x1 - 20.f;

    const Box card1{x0, 96.f, x1, 430.f};
    DrawCard(s, card1);
    const Box& view = s.layout.general_view;
    s.rt->PushAxisAlignedClip(
        D2D1::RectF(view.l, view.t, view.r, view.b),
        D2D1_ANTIALIAS_MODE_ALIASED);
    for (const GeneralRow& row : s.layout.general_rows) {
        const EditPlugin& entry = s.edit_plugins[row.plugin];
        if (entry.meta < 0) continue;
        const PluginMeta& meta = s.catalog[entry.meta];
        if (row.spec >= static_cast<int>(meta.settings.size())) continue;
        const PluginSettingSpec& spec = meta.settings[row.spec];
        const ChainValue value = CurrentValue(entry, spec);
        const Box& b = row.box;
        if (Hover(s, b)) FillBox(s, b, 10.f, p.hover);
        const std::wstring label =
            spec.label.empty() ? SettingLabel(spec.key) : ToWide(spec.label);
        DrawText(s, s.f_label.Get(), label,
                 Box{b.l + 16.f, b.t + 6.f, row.control.l - 12.f, b.t + 28.f},
                 p.text);
        if (!spec.description.empty()) {
            DrawTextEllipsis(
                s, s.f_desc.Get(), ToWide(spec.description),
                Box{b.l + 16.f, b.t + 28.f, row.control.l - 12.f, b.t + 48.f},
                p.secondary);
        }
        if (row.kind == PlugControl::Kind::Bool) {
            DrawMiniToggle(s, row.control, value.boolean);
            FocusRing(s, row.control, row.id, row.control.H() / 2.f);
        } else if (row.kind == PlugControl::Kind::Int) {
            DrawSlider(s, row.control, spec, value);
            DrawText(s, s.f_value.Get(), std::to_wstring(value.integer),
                     Box{row.control.r + 8.f, row.control.t, row_right,
                         row.control.b},
                     p.text, DWRITE_TEXT_ALIGNMENT_TRAILING);
            FocusRing(s, row.control, row.id, 6.f);
        } else if (row.kind == PlugControl::Kind::String) {
            FillBox(s, row.control, 8.f, p.track);
            StrokeBox(s, row.control, 8.f, p.border, 1.f);
            const std::wstring shown =
                value.text.empty() ? L"未设置（点击编辑）" : ToWide(value.text);
            DrawTextEllipsis(
                s, s.f_desc.Get(), shown,
                Box{row.control.l + 10.f, row.control.t,
                    row.control.r - 10.f, row.control.b},
                value.text.empty() ? p.secondary : p.text);
            FocusRing(s, row.control, row.id, 8.f);
        } else if (!spec.values.empty()) {
            std::vector<std::wstring> wide;
            std::vector<const wchar_t*> labels;
            int selected = 0;
            for (int i = 0; i < static_cast<int>(spec.values.size()); ++i) {
                wide.push_back(EnumLabel(spec, static_cast<size_t>(i)));
                if (spec.values[i] == value.text) selected = i;
            }
            for (const std::wstring& text : wide) labels.push_back(text.c_str());
            DrawSegmented(s, row.control, labels.data(),
                          static_cast<int>(labels.size()), selected, -1000);
            FocusRing(s, row.control, row.id, 9.f);
        }
    }
    s.rt->PopAxisAlignedClip();
    if (s.layout.general_rows.empty()) {
        DrawText(s, s.f_desc.Get(), L"当前方案包未启用 pime-clipboard 剪贴板插件。",
                 Box{view.l + 16.f, view.t + 12.f, view.r - 16.f,
                     view.t + 40.f},
                 p.secondary);
    }
    if (s.layout.general_max_scroll > 0.f) {
        const float track_top = view.t + 4.f;
        const float track_h = view.H() - 8.f;
        FillBox(s, Box{view.r - 6.f, track_top, view.r - 2.f,
                       track_top + track_h},
                2.f, p.track);
        const float frac = view.H() / s.layout.general_content;
        const float thumb_h = std::max(24.f, track_h * frac);
        const float t = s.general_scroll / s.layout.general_max_scroll;
        const float thumb_top = track_top + t * (track_h - thumb_h);
        FillBox(s, Box{view.r - 6.f, thumb_top, view.r - 2.f,
                       thumb_top + thumb_h},
                2.f, p.secondary);
    }

    const Box card2{x0, 442.f, x1, 570.f};
    DrawCard(s, card2);
    DrawButton(s, s.layout.clip_open_dir, L"打开缓存目录", kClipOpenDir,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.clip_export, L"导出备份…", kClipExport,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.clip_import, L"导入备份…", kClipImport,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.clip_clear, L"清空全部…", kClipClear,
               ButtonKind::Danger);
    std::wstring size_str;
    if (s.clip_cache_bytes < 1024) {
        size_str = std::to_wstring(s.clip_cache_bytes) + L" B";
    } else if (s.clip_cache_bytes < 1024 * 1024) {
        size_str = std::to_wstring(s.clip_cache_bytes / 1024) + L" KB";
    } else {
        const uint64_t tenths = (s.clip_cache_bytes * 10) / (1024 * 1024);
        size_str = std::to_wstring(tenths / 10) + L"." +
                   std::to_wstring(tenths % 10) + L" MB";
    }
    const std::wstring summary =
        L"本地缓存：" + std::to_wstring(s.clip_cache_files) + L" 个文件（" +
        size_str +
        L"） · 备份包含 history.json 与 payloads/、images/、thumbs/ 资产。";
    DrawText(s, s.f_desc.Get(), summary,
             Box{card2.l + 20.f, 504.f, card2.r - 20.f, 534.f}, p.secondary);
    if (!s.clip_status.empty()) {
        DrawText(s, s.f_desc.Get(), s.clip_status,
                 Box{card2.l + 20.f, 534.f, card2.r - 20.f, 564.f},
                 s.clip_status_ok ? p.success : p.danger);
    }
}

// ---- plugin chain page -----------------------------------------------------

void DrawPluginsPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    const std::vector<std::wstring> presets = PresetList(s);
    const bool customized = s.plugin_dirty || s.plugin_custom;

    // Preset card.
    const Box card1{x0, 92.f, x1, 204.f};
    DrawCard(s, card1);
    DrawText(s, s.f_section.Get(), L"选择方案包",
             Box{x0 + 20.f, 100.f, x1 - 310.f, 118.f}, p.text);
    DrawText(s, s.f_small.Get(), L"切换后点「保存并应用」生效",
             Box{x0 + 20.f, 117.f, x1 - 200.f, 131.f}, p.secondary);
    if (customized) {
        DrawText(s, s.f_badge.Get(), L"已自定义",
                 Box{x1 - 300.f, 104.f, x1 - 200.f, 126.f}, p.accent,
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawButton(s, s.layout.restore, L"还原", kRestore,
                   ButtonKind::Secondary);
    }
    DrawButton(s, s.layout.import_scheme, L"导入…", kImportScheme,
               ButtonKind::Secondary);
    for (int i = 0; i < s.layout.preset_count; ++i) {
        const Box& chip = s.layout.preset[i];
        const bool selected =
            !s.plugin_choice.empty() &&
            s.plugin_choice == ToUtf8(presets[i]);
        const bool hot = Hover(s, chip);
        FillBox(s, chip, 8.f, selected ? p.accent_soft : p.bg);
        StrokeBox(s, chip, 8.f, selected ? p.accent : (hot ? p.secondary
                                                           : p.border),
                  selected ? 1.4f : 1.f);
        DrawText(s, selected ? s.f_button.Get() : s.f_value.Get(),
                 SchemeName(s, presets[i]),
                 Box{chip.l + 8.f, chip.t, chip.r - 8.f, chip.b},
                 selected ? p.accent : p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
        if (selected && s.plugin_dirty) {
            FillEllipse(s, chip.r - 10.f, chip.t + 10.f, 3.f, p.accent);
        }
    }

    // Pipeline card.
    const Box card2{x0, 216.f, x1, s.height - 80.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"插件流水线",
             Box{x0 + 20.f, 226.f, x1 - 200.f, 248.f}, p.text);
    DrawText(s, s.f_small.Get(),
             std::to_wstring(s.edit_plugins.size()) + L" 个插件",
             Box{x0 + 20.f, 226.f, x1 - 128.f, 248.f}, p.secondary,
             DWRITE_TEXT_ALIGNMENT_TRAILING);
    DrawButton(s, s.layout.import_plugin, L"导入插件…", kImportPlugin,
               ButtonKind::Secondary);
    DrawLine(s, x0 + 20.f, 252.f, x1 - 20.f, 252.f, p.border, 1.f);

    const Box& view = s.layout.plug_view;
    s.rt->PushAxisAlignedClip(
        D2D1::RectF(view.l, view.t, view.r, view.b),
        D2D1_ANTIALIAS_MODE_ALIASED);

    std::string last_role;
    for (const PlugRow& row : s.layout.plug_rows) {
        const EditPlugin& entry = s.edit_plugins[row.plugin];
        const PluginMeta* meta =
            entry.meta >= 0 ? &s.catalog[entry.meta] : nullptr;
        const std::string role =
            meta && !meta->role.empty() ? meta->role : entry.plugin.role;

        if (role != last_role) {
            last_role = role;
            const float top = row.card.t - 24.f;
            FillEllipse(s, x0 + 10.f, top + 12.f, 4.f, RoleColor(role));
            DrawText(s, s.f_small.Get(), RoleLabel(role),
                     Box{x0 + 22.f, top, x0 + 90.f, top + 24.f},
                     p.secondary);
            const float label_w = MeasureText(s, s.f_small.Get(), RoleLabel(role));
            DrawLine(s, x0 + 30.f + label_w, top + 12.f, x1 - 20.f,
                     top + 12.f, p.border, 1.f);
        }

        const Box& card = row.card;
        const bool enabled = entry.enabled;
        FillBox(s, card, 10.f, p.bg);
        StrokeBox(s, card, 10.f, row.expanded ? p.accent : p.border,
                  row.expanded ? 1.4f : 1.f);
        FillBox(s, Box{card.l, card.t + 8.f, card.l + 3.f, card.t + 32.f},
                1.5f, enabled ? RoleColor(role) : p.track);

        const std::wstring name = PluginName(entry.plugin.id);
        DrawTextEllipsis(s, s.f_button.Get(), name,
                         Box{card.l + 14.f, card.t + 3.f, card.r - 110.f,
                             card.t + 24.f},
                         enabled ? p.text : p.secondary);
        std::wstring detail = ToWide(entry.plugin.id);
        if (!entry.plugin.version.empty()) {
            detail += L"  ·  v" + ToWide(entry.plugin.version);
        }
        if (!enabled) detail = L"已停用  ·  " + detail;
        DrawTextEllipsis(s, s.f_small.Get(), detail,
                         Box{card.l + 14.f, card.t + 21.f, card.r - 110.f,
                             card.t + 37.f},
                         p.secondary);

        if (entry.structural) {
            DrawText(s, s.f_small.Get(), L"必需",
                     Box{card.r - 56.f, card.t + 10.f, card.r - 20.f,
                         card.t + 30.f},
                     p.secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            DrawMiniToggle(s, row.toggle, enabled);
            FocusRing(s, row.toggle, kPlugToggle + row.plugin,
                      row.toggle.H() / 2.f);
        }
        FocusRing(s, card, kPlugCard + row.plugin, 10.f);

        if (row.expanded) {
            DrawLine(s, card.l + 16.f, card.t + 40.f, card.r - 16.f,
                     card.t + 40.f, p.border, 1.f);
            float control_top = card.t + 48.f;
            if (meta && !meta->description.empty()) {
                DrawTextEllipsis(s, s.f_desc.Get(), ToWide(meta->description),
                                 Box{card.l + 20.f, card.t + 44.f,
                                     card.r - 20.f, card.t + 66.f},
                                 p.secondary);
                control_top += 22.f;
            }
            if (meta) {
                for (int j = 0; j < static_cast<int>(meta->settings.size());
                     ++j) {
                    const PluginSettingSpec& spec = meta->settings[j];
                    const float top = control_top + j * 30.f;
                    DrawText(s, s.f_desc.Get(), SettingLabel(spec.key),
                             Box{card.l + 20.f, top, card.r - 320.f,
                                 top + 30.f},
                             p.secondary);
                    const ChainValue value = CurrentValue(entry, spec);
                    if (spec.type == "bool") {
                        DrawMiniToggle(
                            s, Box{card.r - 56.f, top + 5.f, card.r - 20.f,
                                   top + 25.f},
                            value.boolean);
                    } else if (spec.type == "int") {
                        DrawSlider(
                            s, Box{card.r - 270.f, top, card.r - 64.f,
                                   top + 30.f},
                            spec, value);
                        DrawText(s, s.f_value.Get(),
                                 std::to_wstring(value.integer),
                                 Box{card.r - 58.f, top, card.r - 16.f,
                                     top + 30.f},
                                 p.text, DWRITE_TEXT_ALIGNMENT_TRAILING);
                    } else if (spec.type == "enum") {
                        std::vector<std::wstring> wide;
                        std::vector<const wchar_t*> labels;
                        int selected = 0;
                        for (int v = 0;
                             v < static_cast<int>(spec.values.size()); ++v) {
                            wide.push_back(EnumLabel(spec, static_cast<size_t>(v)));
                            if (spec.values[v] == value.text) selected = v;
                        }
                        for (const std::wstring& label : wide) {
                            labels.push_back(label.c_str());
                        }
                        if (!labels.empty()) {
                            DrawSegmented(
                                s,
                                Box{card.r - 300.f, top + 2.f, card.r - 16.f,
                                    top + 28.f},
                                labels.data(),
                                static_cast<int>(labels.size()), selected,
                                -1000);
                        }
                    } else {
                        const bool secret = spec.type == "secret";
                        const std::wstring text =
                            secret && !value.text.empty()
                                ? std::wstring(6, L'•')
                                : (value.text.empty() ? L"未设置"
                                                      : ToWide(value.text));
                        DrawTextEllipsis(
                            s, s.f_small.Get(), text,
                            Box{card.r - 300.f, top, card.r - 16.f,
                                top + 30.f},
                            p.secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
                    }
                }
                for (const PlugControl& control : row.controls) {
                    FocusRing(s, control.box,
                              kPlugSetting + row.plugin * 32 + control.spec,
                              6.f);
                }
            }
        }
    }

    s.rt->PopAxisAlignedClip();

    if (s.edit_plugins.empty()) {
        DrawText(s, s.f_desc.Get(), L"这个方案没有可显示的插件。",
                 Box{x0 + 20.f, view.t + 12.f, x1 - 20.f, view.t + 40.f},
                 p.secondary);
    }
}

void DrawAboutPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;

    const Box card1{x0, 96.f, x1, 324.f};
    DrawCard(s, card1);
    DrawText(s, s.f_section.Get(), L"应用信息",
             Box{card1.l + 20.f, card1.t + 14.f, card1.r - 20.f,
                 card1.t + 34.f},
             p.text);
    struct Row {
        const wchar_t* name;
        std::wstring value;
    };
    const Row rows[] = {
        {L"版本", kVersion},
        {L"输入法内核", L"pime-core（WAMR 插件运行时）"},
        {L"输入方案", SchemeName(s, ChainName(s.settings.chain))},
        {L"日志目录", DataDirectory()},
        {L"许可证", L"Apache License 2.0"},
    };
    float y = card1.t + 46.f;
    for (const Row& row : rows) {
        DrawText(s, s.f_desc.Get(), row.name,
                 Box{card1.l + 20.f, y, card1.l + 140.f, y + 32.f},
                 p.secondary);
        DrawText(s, s.f_value.Get(), row.value,
                 Box{card1.l + 140.f, y, card1.r - 20.f, y + 32.f}, p.text);
        y += 34.f;
    }

    const Box card2{x0, 338.f, x1, 466.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"输入法状态",
             Box{card2.l + 20.f, card2.t + 14.f, card2.r - 160.f,
                 card2.t + 38.f},
             p.text);
    const Box pill{card2.r - 92.f, card2.t + 16.f, card2.r - 20.f,
                   card2.t + 40.f};
    FillBox(s, pill, 12.f, s.installed ? p.success_soft : p.track);
    DrawText(s, s.f_small.Get(), s.installed ? L"已安装" : L"未安装", pill,
             s.installed ? p.success : p.secondary,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    DrawText(s, s.f_desc.Get(),
             s.installed
                 ? L"已注册为 zh-CN 文本服务，可在系统输入法列表中选择「PIME 拼音」。"
                 : L"尚未安装。安装需要管理员权限，安装后即可在输入法列表里选择。",
             Box{card2.l + 20.f, card2.t + 44.f, card2.r - 20.f,
                 card2.t + 64.f},
             p.secondary);

    DrawButton(s, s.layout.install, L"安装或重新安装", kInstall,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.uninstall, L"卸载", kUninstall, ButtonKind::Danger);
    DrawButton(s, s.layout.activate, L"切换到 PIME", kActivate,
               ButtonKind::Primary);
}

void DrawDictionaryPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    DrawButton(s, s.layout.dict_tool[0], L"添加", kDictAdd,
               ButtonKind::Primary);
    DrawButton(s, s.layout.dict_tool[1], L"编辑", kDictEdit,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.dict_tool[2], L"删除", kDictDelete,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.dict_tool[3], L"导入…", kDictImport,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.dict_tool[4], L"导出…", kDictExport,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.dict_tool[5], L"清空", kDictClear,
               ButtonKind::Danger);
    DrawButton(s, s.layout.dict_tool[6], L"刷新", kDictRefresh,
               ButtonKind::Secondary);

    const Box& card = s.layout.dict_list;
    DrawCard(s, card);
    const float top = DictRowsTop(s);
    // Columns scale with the card: the window is not always 900 DIP wide.
    const float inner = card.W() - 44.f;
    const float word_right = card.l + 20.f + inner * 0.42f;
    const float code_right = card.l + 20.f + inner * 0.78f;
    DrawText(s, s.f_small.Get(), L"词",
             Box{card.l + 20.f, card.t, word_right - 4.f, top}, p.secondary);
    DrawText(s, s.f_small.Get(), L"拼音码",
             Box{word_right, card.t, code_right - 4.f, top}, p.secondary);
    DrawText(s, s.f_small.Get(), L"权重",
             Box{code_right, card.t, card.r - 24.f, top}, p.secondary,
             DWRITE_TEXT_ALIGNMENT_TRAILING);
    DrawLine(s, card.l + 20.f, top, card.r - 20.f, top, p.border, 1.f);

    const int visible = DictVisibleRows(s);
    s.rt->PushAxisAlignedClip(D2D1::RectF(card.l, top, card.r, card.b),
                              D2D1_ANTIALIAS_MODE_ALIASED);
    const int last = std::min(static_cast<int>(s.dict_rows.size()),
                              s.dict_scroll + visible);
    for (int i = s.dict_scroll; i < last; ++i) {
        const DictRow& row = s.dict_rows[i];
        const float y = top + (i - s.dict_scroll) * kDictRowHeight;
        const Box box{card.l, y, card.r, y + kDictRowHeight};
        if (i == s.dict_selected) {
            FillBox(s, Box{card.l + 8.f, y + 1.f, card.r - 8.f,
                           y + kDictRowHeight - 1.f},
                    7.f, p.accent_soft);
        } else if (Hover(s, box)) {
            FillBox(s, Box{card.l + 8.f, y + 1.f, card.r - 8.f,
                           y + kDictRowHeight - 1.f},
                    7.f, p.hover);
        }
        DrawTextEllipsis(s, s.f_value.Get(), row.word,
                         Box{card.l + 20.f, y, word_right - 4.f,
                             y + kDictRowHeight},
                         p.text);
        DrawTextEllipsis(s, s.f_value.Get(), row.code,
                         Box{word_right, y, code_right - 4.f,
                             y + kDictRowHeight},
                         p.secondary);
        DrawText(s, s.f_value.Get(), std::to_wstring(row.weight),
                 Box{code_right, y, card.r - 24.f, y + kDictRowHeight},
                 p.secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    s.rt->PopAxisAlignedClip();

    const int total = static_cast<int>(s.dict_rows.size());
    if (visible > 0 && total > visible) {
        const float track_top = top + 4.f;
        const float track_bottom = card.b - 8.f;
        const float track_height = track_bottom - track_top;
        const float thumb_height =
            std::max(24.f, track_height * visible / static_cast<float>(total));
        const float progress = static_cast<float>(s.dict_scroll) /
                               static_cast<float>(total - visible);
        const float thumb_top =
            track_top + (track_height - thumb_height) * progress;
        FillBox(s, Box{card.r - 10.f, track_top, card.r - 4.f, track_bottom},
                3.f, p.track);
        FillBox(s, Box{card.r - 10.f, thumb_top, card.r - 4.f,
                       thumb_top + thumb_height},
                3.f, p.secondary);
    }

    if (s.dict_loaded && s.dict_rows.empty()) {
        DrawText(s, s.f_desc.Get(),
                 L"还没有词条。可以用「添加」自建，或从 Rime 词库导入。",
                 Box{card.l + 20.f, top + 12.f, card.r - 20.f, top + 40.f},
                 p.secondary);
    }

    DrawText(s, s.f_desc.Get(), s.dict_status,
             Box{card.l + 2.f, card.b + 6.f, card.r, card.b + 28.f},
             s.dict_status_ok ? p.secondary : p.danger);
}

void DrawFooter(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    DrawLine(s, x0, s.height - 64.f, x1, s.height - 64.f, p.border, 1.f);

    std::wstring message;
    D2D1_COLOR_F color = p.secondary;
    if (Dirty(s)) {
        message = L"有未保存的更改";
    } else if (s.page == Page::Plugins && !s.plugin_status.empty()) {
        message = s.plugin_status;
        color = s.plugin_status_ok ? p.accent : p.danger;
    } else if (!s.status.empty()) {
        message = s.status;
        color = s.status_ok ? p.accent : p.danger;
    }
    DrawText(s, s.f_desc.Get(), message,
             Box{x0 + 14.f, s.height - 52.f, x1 - 260.f, s.height - 18.f},
             color);
    if (!message.empty()) {
        FillEllipse(s, x0 + 4.f, s.height - 35.f, 3.f,
                    Dirty(s) ? p.secondary : color);
    }

    DrawButton(s, s.layout.close, L"关闭", kClose, ButtonKind::Secondary);
    DrawButton(s, s.layout.apply, L"保存并应用", kApply, ButtonKind::Primary);
}

void DrawMenu(AppState& s) {
    if (s.menu == Menu::None || s.layout.menu_items <= 0) return;
    const Palette p = Pal(s.system_dark);
    const Box& pop = s.layout.menu;
    FillBox(s, Box{pop.l + 2.f, pop.t + 6.f, pop.r + 2.f, pop.b + 8.f}, 8.f,
            Rgb(0, 0, 0, 0.16f));
    FillBox(s, pop, 8.f, p.card);
    StrokeBox(s, pop, 8.f, p.border, 1.f);

    const int selected = ChainIndex(s);
    for (size_t i = 0; i < s.schemes.size(); ++i) {
        const Box item = ItemBox(s, static_cast<int>(i));
        const bool hot = s.mouse_in && item.Contains(s.mx, s.my);
        if (hot) FillBox(s, item, 6.f, p.accent_soft);
        const bool current = static_cast<int>(i) == selected;
        DrawText(s, s.f_value.Get(), SchemeName(s, s.schemes[i].id),
                 Box{item.l + 12.f, item.t, item.r - 32.f, item.b},
                 current ? p.accent : p.text);
        if (current) {
            DrawText(s, s.f_badge.Get(), L"✓",
                     Box{item.r - 28.f, item.t, item.r - 8.f, item.b},
                     p.accent, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
}

void Draw(AppState& s) {
    const Palette p = Pal(s.system_dark);
    s.rt->Clear(p.bg);
    DrawSidebar(s);
    switch (s.page) {
        case Page::General:
            DrawPageHeader(s, L"常规", L"常规设置由方案包里的插件声明");
            DrawGeneralPage(s);
            break;
        case Page::Appearance:
            DrawPageHeader(s, L"外观", L"主题与候选窗口样式");
            DrawAppearancePage(s);
            break;
        case Page::Clipboard:
            DrawPageHeader(s, L"剪贴板", L"备份、恢复与清理本地剪贴板缓存");
            DrawClipboardPage(s);
            break;
        case Page::Plugins:
            DrawPageHeader(s, L"方案包",
                           L"方案包 = 链 + 插件；点开任一插件即可开关、调参");
            DrawPluginsPage(s);
            break;
        case Page::Dictionary:
            DrawPageHeader(s, L"词库",
                           L"自造词与学习到的词；支持导入导出 Rime 词库");
            DrawDictionaryPage(s);
            break;
        case Page::About:
            DrawPageHeader(s, L"关于", L"安装状态与应用信息");
            DrawAboutPage(s);
            break;
    }
    DrawFooter(s);
    DrawMenu(s);
}

}  // namespace pimewin
