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
        p.bg = Rgb(22, 23, 27);
        p.sidebar = Rgb(28, 30, 35);
        p.card = Rgb(34, 36, 42);
        p.border = Rgb(55, 59, 68);
        p.text = Rgb(242, 244, 248);
        p.secondary = Rgb(152, 159, 174);
        p.accent = Rgb(91, 146, 255);
        p.accent_soft = Rgb(36, 48, 76);
        p.track = Rgb(56, 60, 70);
        p.hover = Rgb(44, 48, 56);
        p.danger = Rgb(255, 107, 114);
        p.success = Rgb(76, 199, 122);
        p.success_soft = Rgb(30, 52, 41);
    } else {
        p.bg = Rgb(245, 247, 250);
        p.sidebar = Rgb(238, 241, 247);
        p.card = Rgb(255, 255, 255);
        p.border = Rgb(224, 229, 238);
        p.text = Rgb(24, 26, 32);
        p.secondary = Rgb(106, 114, 128);
        p.accent = Rgb(45, 106, 255);
        p.accent_soft = Rgb(232, 240, 255);
        p.track = Rgb(218, 223, 232);
        p.hover = Rgb(241, 244, 250);
        p.danger = Rgb(220, 56, 68);
        p.success = Rgb(40, 160, 82);
        p.success_soft = Rgb(230, 246, 236);
    }
    return p;
}

// ---- drawing helpers -------------------------------------------------------

ID2D1SolidColorBrush* Brush(AppState& s, const D2D1_COLOR_F& color) {
    if (!s.brush) {
        if (FAILED(s.rt->CreateSolidColorBrush(color, s.brush.GetAddressOf()))) {
            return nullptr;
        }
    } else {
        s.brush->SetColor(color);
    }
    return s.brush.Get();
}

void FillBox(AppState& s, Box b, float radius, const D2D1_COLOR_F& color) {
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    s.rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(b.l, b.t, b.r, b.b), radius, radius),
        brush);
}

void StrokeBox(AppState& s, Box b, float radius, const D2D1_COLOR_F& color,
               float width) {
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    const float inset = width <= 1.1f ? 0.5f : 0.f;
    s.rt->DrawRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(b.l + inset, b.t + inset, b.r - inset, b.b - inset),
            radius, radius),
        brush, width);
}

void FillPlain(AppState& s, Box b, const D2D1_COLOR_F& color) {
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    s.rt->FillRectangle(D2D1::RectF(b.l, b.t, b.r, b.b), brush);
}

void FillEllipse(AppState& s, float cx, float cy, float radius,
                 const D2D1_COLOR_F& color) {
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    s.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius),
                      brush);
}

void StrokeEllipse(AppState& s, float cx, float cy, float radius,
                   const D2D1_COLOR_F& color, float width) {
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    s.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius),
                      brush, width);
}

void DrawLine(AppState& s, float x0, float y0, float x1, float y1,
              const D2D1_COLOR_F& color, float width) {
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    if (width <= 1.1f && std::fabs(y0 - y1) < 0.01f) {
        y0 = std::floor(y0) + 0.5f;
        y1 = y0;
    } else if (width <= 1.1f && std::fabs(x0 - x1) < 0.01f) {
        x0 = std::floor(x0) + 0.5f;
        x1 = x0;
    }
    s.rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), brush, width,
                   s.round_stroke.Get());
}

void DrawText(AppState& s, IDWriteTextFormat* format, const std::wstring& text,
              Box box, const D2D1_COLOR_F& color,
              DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (text.empty() || box.W() <= 0 || !format) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(s.dwrite->CreateTextLayout(text.c_str(),
                                          static_cast<UINT32>(text.size()),
                                          format, box.W(), box.H(),
                                          layout.GetAddressOf()))) {
        return;
    }
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    s.rt->DrawTextLayout(D2D1::Point2F(box.l, box.t), layout.Get(), brush);
}

// Same as DrawText, but a line that does not fit ends in an ellipsis. Used
// for the dictionary rows, where the text comes from the user.
void DrawTextEllipsis(AppState& s, IDWriteTextFormat* format,
                      const std::wstring& text, Box box,
                      const D2D1_COLOR_F& color,
                      DWRITE_TEXT_ALIGNMENT align =
                          DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (text.empty() || box.W() <= 0 || !format) return;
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
    ID2D1SolidColorBrush* brush = Brush(s, color);
    if (!brush) return;
    s.rt->DrawTextLayout(D2D1::Point2F(box.l, box.t), layout.Get(), brush);
}

float MeasureText(AppState& s, IDWriteTextFormat* format,
                  const std::wstring& text) {
    if (text.empty() || !format) return 0;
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

void DrawChevron(AppState& s, float cx, float cy, const D2D1_COLOR_F& color,
                 bool up = false) {
    const float dy = up ? -2.f : 2.f;
    DrawLine(s, cx - 4.f, cy - dy, cx, cy + dy, color, 1.5f);
    DrawLine(s, cx, cy + dy, cx + 4.f, cy - dy, color, 1.5f);
}

void DrawExpandChevron(AppState& s, float cx, float cy, bool expanded,
                       const D2D1_COLOR_F& color) {
    if (expanded) {
        DrawLine(s, cx - 3.5f, cy - 1.5f, cx, cy + 2.f, color, 1.5f);
        DrawLine(s, cx, cy + 2.f, cx + 3.5f, cy - 1.5f, color, 1.5f);
    } else {
        DrawLine(s, cx - 1.5f, cy - 3.5f, cx + 2.f, cy, color, 1.5f);
        DrawLine(s, cx + 2.f, cy, cx - 1.5f, cy + 3.5f, color, 1.5f);
    }
}

void DrawPencilIcon(AppState& s, float cx, float cy,
                    const D2D1_COLOR_F& color) {
    DrawLine(s, cx - 4.f, cy + 4.f, cx + 3.f, cy - 3.f, color, 1.35f);
    DrawLine(s, cx + 1.5f, cy - 4.5f, cx + 4.5f, cy - 1.5f, color, 1.35f);
    DrawLine(s, cx - 4.5f, cy + 4.5f, cx - 2.f, cy + 4.5f, color, 1.2f);
}

void DrawNavIcon(AppState& s, Page page, float cx, float cy,
                 const D2D1_COLOR_F& color) {
    const float w = 1.45f;
    switch (page) {
        case Page::General:
            DrawLine(s, cx - 6.5f, cy - 4.f, cx + 6.5f, cy - 4.f, color, w);
            DrawLine(s, cx - 6.5f, cy + 0.f, cx + 6.5f, cy + 0.f, color, w);
            DrawLine(s, cx - 6.5f, cy + 4.f, cx + 6.5f, cy + 4.f, color, w);
            FillEllipse(s, cx - 2.5f, cy - 4.f, 2.2f, color);
            FillEllipse(s, cx + 2.5f, cy + 0.f, 2.2f, color);
            FillEllipse(s, cx - 1.0f, cy + 4.f, 2.2f, color);
            break;
        case Page::Appearance:
            StrokeBox(s, Box{cx - 6.5f, cy - 6.f, cx + 6.5f, cy + 6.f}, 3.f,
                      color, w);
            FillEllipse(s, cx - 2.5f, cy - 2.f, 1.5f, color);
            FillEllipse(s, cx + 2.5f, cy - 2.f, 1.5f, color);
            DrawLine(s, cx - 3.f, cy + 2.5f, cx + 3.f, cy + 2.5f, color, w);
            break;
        case Page::Clipboard:
            StrokeBox(s, Box{cx - 5.5f, cy - 5.f, cx + 5.5f, cy + 6.5f}, 2.f,
                      color, w);
            FillBox(s, Box{cx - 2.5f, cy - 7.f, cx + 2.5f, cy - 3.8f}, 1.2f,
                    color);
            DrawLine(s, cx - 2.8f, cy - 0.5f, cx + 2.8f, cy - 0.5f, color, 1.2f);
            DrawLine(s, cx - 2.8f, cy + 2.8f, cx + 1.5f, cy + 2.8f, color, 1.2f);
            break;
        case Page::Plugins:
            DrawLine(s, cx, cy - 6.f, cx + 6.5f, cy - 2.2f, color, w);
            DrawLine(s, cx + 6.5f, cy - 2.2f, cx, cy + 1.4f, color, w);
            DrawLine(s, cx, cy + 1.4f, cx - 6.5f, cy - 2.2f, color, w);
            DrawLine(s, cx - 6.5f, cy - 2.2f, cx, cy - 6.f, color, w);
            DrawLine(s, cx - 6.f, cy + 1.5f, cx, cy + 5.f, color, w);
            DrawLine(s, cx, cy + 5.f, cx + 6.f, cy + 1.5f, color, w);
            break;
        case Page::Dictionary:
            StrokeBox(s, Box{cx - 5.5f, cy - 6.5f, cx + 5.5f, cy + 6.5f}, 2.f,
                      color, w);
            DrawLine(s, cx - 2.5f, cy - 6.f, cx - 2.5f, cy + 6.f, color, 1.2f);
            DrawLine(s, cx + 0.f, cy - 2.f, cx + 3.2f, cy - 2.f, color, 1.2f);
            DrawLine(s, cx + 0.f, cy + 1.5f, cx + 3.2f, cy + 1.5f, color, 1.2f);
            break;
        case Page::About:
            StrokeEllipse(s, cx, cy, 6.2f, color, w);
            FillEllipse(s, cx, cy - 2.6f, 1.05f, color);
            DrawLine(s, cx, cy - 0.2f, cx, cy + 3.4f, color, 1.5f);
            break;
    }
}

void DrawScrollbar(AppState& s, const Box& track, const Box& thumb, int id) {
    if (thumb.H() <= 0.f || track.H() <= 0.f) return;
    const Palette p = Pal(s.system_dark);
    const bool active = s.scroll_drag == id;
    const bool hot =
        active || (s.mouse_in && s.menu == Menu::None && track.Contains(s.mx, s.my));
    if (hot) {
        FillBox(s, Box{track.l + 1.f, track.t, track.r - 1.f, track.b}, 3.5f,
                p.hover);
    }
    const float w = hot ? 5.5f : 4.f;
    const float cx = (track.l + track.r) * 0.5f;
    FillBox(s, Box{cx - w * 0.5f, thumb.t, cx + w * 0.5f, thumb.b}, w * 0.5f,
            active ? p.accent
                   : (hot ? Mix(p.secondary, p.accent, 0.45f)
                          : Mix(p.secondary, p.track, 0.35f)));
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
        {"pime-neural-context", L"V4 神经引擎"},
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
        {"model_id", L"V4 模型档位"},
        {"typo_correction", L"神经拼音纠错"},
        {"en_typo", L"英文拼写纠错"},
        {"fuzzy_zh_z", L"模糊音 zh/ch/sh ↔ z/c/s"},
        {"fuzzy_n_l", L"模糊音 n ↔ l"},
        {"fuzzy_f_h", L"模糊音 f ↔ h"},
        {"fuzzy_ng_n", L"模糊音 an/en/in ↔ ang/eng/ing"},
        {"enable_fim", L"光标中间补全（FIM）"},
        {"enable_personalization", L"动态用户词库与个人习惯"},
        {"predict_enabled", L"光标处无拼音联想"},
        {"beam_width", L"束搜索宽度"},
        {"temperature_pct", L"概率校准温度（%）"},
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
        {"panel_layout", L"面板布局"},
        {"tabs_code", L"代码页签"},
        {"tabs_images", L"图片页签"},
        {"tabs_links", L"链接页签"},
        {"tabs_files", L"文件页签"},
        {"tabs_pinned", L"收藏页签"},
        {"tabs_hub", L"百宝箱页签"},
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
           a.candidate_font == b.candidate_font &&
           a.arrow_mode == b.arrow_mode;
}

bool Dirty(const AppState& s) {
    return !SameSettings(s.settings, s.saved) || s.plugin_dirty;
}

bool ButtonEnabled(const AppState& s, int id) {
    if (id == kDictEdit || id == kDictDelete) {
        return s.dict_selected >= 0 &&
               s.dict_selected < static_cast<int>(s.dict_rows.size());
    }
    if (id == kDictExport || id == kDictClear) {
        return !s.dict_rows.empty();
    }
    return true;
}

bool Hover(const AppState& s, Box b) {
    return s.mouse_in && s.menu == Menu::None && s.scroll_drag == kNone &&
           b.Contains(s.mx, s.my);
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
            L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN",
            out->GetAddressOf()))) {
        if (FAILED(s.dwrite->CreateTextFormat(
                L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN",
                out->GetAddressOf()))) {
            return;
        }
    }
    (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

bool CreateFormats(AppState& s) {
    if (!s.dwrite) return false;
    MakeFormat(s, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_logo);
    MakeFormat(s, 15.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_app);
    MakeFormat(s, 19.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_page);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_section);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_label);
    MakeFormat(s, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_desc);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_value);
    MakeFormat(s, 11.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_small);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_button);
    MakeFormat(s, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_badge);
    MakeFormat(s, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &s.f_keycap);
    MakeFormat(s, 13.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_preview[0]);
    MakeFormat(s, 15.5f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_preview[1]);
    MakeFormat(s, 18.f, DWRITE_FONT_WEIGHT_NORMAL, &s.f_preview[2]);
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
        l.nav[i] = Box{14.f, 104.f + i * 44.f, kSidebar - 14.f,
                       142.f + i * 44.f};
    }

    l.close = Box{x1 - 130.f - 10.f - 88.f, h - 50.f, x1 - 130.f - 10.f,
                  h - 16.f};
    l.apply = Box{x1 - 130.f, h - 50.f, x1, h - 16.f};

    if (s.page == Page::General || s.page == Page::Clipboard) {
        const bool is_clip_page = s.page == Page::Clipboard;
        const float row_right = x1 - 22.f;
        if (!is_clip_page) {
            l.chain = Box{row_right - 240.f, 114.f, row_right, 150.f};
            l.general_view = Box{x0 + 8.f, 184.f, x1 - 8.f, 422.f};
        } else {
            l.general_view = Box{x0 + 8.f, 102.f, x1 - 8.f, 422.f};
            const float left = x0 + 20.f;
            const float gap = 8.f;
            const float btn_w = (x1 - 20.f - left - gap * 4.f) / 5.f;
            l.clip_summon = Box{left, 480.f, left + btn_w, 514.f};
            l.clip_open_dir =
                Box{left + (btn_w + gap), 480.f, left + btn_w * 2.f + gap, 514.f};
            l.clip_export = Box{left + (btn_w + gap) * 2.f, 480.f,
                                left + btn_w * 3.f + gap * 2.f, 514.f};
            l.clip_import = Box{left + (btn_w + gap) * 3.f, 480.f,
                                left + btn_w * 4.f + gap * 3.f, 514.f};
            l.clip_clear = Box{left + (btn_w + gap) * 4.f, 480.f,
                               left + btn_w * 5.f + gap * 4.f, 514.f};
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
            row.box = Box{x0 + 12.f, y, x1 - 20.f, y + 60.f};
            if (spec.type == "bool") {
                row.kind = PlugControl::Kind::Bool;
                row.control = Box{row_right - 56.f, y + 19.f, row_right - 16.f,
                                  y + 41.f};
            } else if (spec.type == "int") {
                row.kind = PlugControl::Kind::Int;
                row.control = Box{row_right - 240.f, y + 15.f, row_right - 68.f,
                                  y + 45.f};
            } else if (spec.type == "string" || spec.type == "secret") {
                row.kind = PlugControl::Kind::String;
                row.control = Box{row_right - 240.f, y + 14.f, row_right - 16.f,
                                  y + 46.f};
            } else {
                row.kind = PlugControl::Kind::Enum;
                row.segments = static_cast<int>(spec.values.size());
                row.control = Box{row_right - 240.f, y + 14.f, row_right - 16.f,
                                  y + 46.f};
            }
            l.general_rows.push_back(row);
            y += 64.f;
        }
        l.general_content =
            y - 4.f - (l.general_view.t + 4.f - s.general_scroll);
        l.general_max_scroll =
            std::max(0.f, l.general_content - l.general_view.H() + 8.f);
        if (s.general_scroll > l.general_max_scroll) {
            s.general_scroll = l.general_max_scroll;
            BuildLayout(s);  // re-run once with the clamped offset
            return;
        }
        if (l.general_max_scroll > 0.f) {
            const float track_top = l.general_view.t + 4.f;
            const float track_h = l.general_view.H() - 8.f;
            const float frac = l.general_view.H() / l.general_content;
            const float thumb_h = std::max(26.f, track_h * frac);
            const float t = s.general_scroll / l.general_max_scroll;
            const float thumb_top = track_top + t * (track_h - thumb_h);
            l.general_sb_track =
                Box{l.general_view.r - 10.f, track_top, l.general_view.r - 1.f,
                    track_top + track_h};
            l.general_sb_thumb =
                Box{l.general_view.r - 9.f, thumb_top, l.general_view.r - 2.f,
                    thumb_top + thumb_h};
        }
    } else if (s.page == Page::Appearance) {
        const float card_top = 92.f;
        const float left = x0 + 20.f;
        const float right = x1 - 20.f;
        const float gap = 12.f;
        const float tile_w = (right - left - gap * 2.f) / 3.f;
        for (int i = 0; i < 3; ++i) {
            l.theme[i] = Box{left + i * (tile_w + gap), card_top + 38.f,
                             left + i * (tile_w + gap) + tile_w,
                             card_top + 128.f};
        }
        const float card2_top = 242.f;
        l.orient = Box{right - 220.f, card2_top + 164.f, right,
                       card2_top + 198.f};
        l.size = Box{right - 220.f, card2_top + 218.f, right,
                     card2_top + 252.f};
        l.arrow_mode = Box{right - 220.f, card2_top + 272.f, right,
                           card2_top + 306.f};
    } else if (s.page == Page::Plugins) {
        const float left = x0;
        const float right = x1;
        const std::vector<std::wstring> presets = PresetList(s);
        l.preset_count = std::min(static_cast<int>(presets.size()), 8);
        const float gap = 8.f;
        const float chip_w = (right - left - 40.f - gap * 3.f) / 4.f;
        for (int i = 0; i < l.preset_count; ++i) {
            const float chip_left = left + 20.f + (i % 4) * (chip_w + gap);
            const float chip_top = 136.f + (i / 4) * 34.f;
            l.preset[i] = Box{chip_left, chip_top, chip_left + chip_w,
                              chip_top + 28.f};
        }
        l.import_scheme = Box{right - 96.f, 100.f, right - 20.f, 126.f};
        l.restore = Box{right - 180.f, 100.f, right - 104.f, 126.f};
        l.import_plugin = Box{right - 116.f, 224.f, right - 20.f, 250.f};

        l.plug_view = Box{left, 258.f, right, h - 82.f};
        l.plug_rows.clear();
        float y = l.plug_view.t - s.plugin_scroll;
        std::string last_role;
        const float card_r = right - 20.f;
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
            float height = 44.f;
            if (expanded) {
                height += 8.f;
                if (has_desc) height += 22.f;
                height += specs * 32.f;
                height += 8.f;
            }

            PlugRow row;
            row.plugin = i;
            row.expanded = expanded;
            row.card = Box{left + 28.f, y, card_r, y + height};
            row.toggle = Box{card_r - 56.f, y + 11.f, card_r - 16.f, y + 33.f};
            if (expanded && meta) {
                float control_top = y + 52.f + (has_desc ? 22.f : 0.f);
                for (int j = 0; j < specs; ++j) {
                    const PluginSettingSpec& spec = meta->settings[j];
                    PlugControl control;
                    control.spec = j;
                    if (spec.type == "bool") {
                        control.kind = PlugControl::Kind::Bool;
                        control.box = Box{card_r - 56.f, control_top + 5.f,
                                          card_r - 16.f, control_top + 27.f};
                    } else if (spec.type == "int") {
                        control.kind = PlugControl::Kind::Int;
                        control.box = Box{card_r - 270.f, control_top,
                                          card_r - 68.f, control_top + 30.f};
                    } else if (spec.type == "enum") {
                        control.kind = PlugControl::Kind::Enum;
                        control.segments =
                            static_cast<int>(spec.values.size());
                        control.box = Box{card_r - 296.f, control_top + 2.f,
                                          card_r - 16.f, control_top + 28.f};
                    } else if (spec.type == "string" || spec.type == "secret") {
                        control.kind = PlugControl::Kind::String;
                        control.box = Box{card_r - 296.f, control_top + 2.f,
                                          card_r - 16.f, control_top + 28.f};
                    } else {
                        control_top += 32.f;
                        continue;
                    }
                    row.controls.push_back(control);
                    control_top += 32.f;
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
        if (max_scroll > 0.f) {
            const float track_top = l.plug_view.t + 4.f;
            const float track_h = l.plug_view.H() - 8.f;
            const float frac = l.plug_view.H() / l.plug_content;
            const float thumb_h = std::max(26.f, track_h * frac);
            const float t = s.plugin_scroll / max_scroll;
            const float thumb_top = track_top + t * (track_h - thumb_h);
            l.plug_sb_track =
                Box{l.plug_view.r - 13.f, track_top, l.plug_view.r - 4.f,
                    track_top + track_h};
            l.plug_sb_thumb =
                Box{l.plug_view.r - 12.f, thumb_top, l.plug_view.r - 5.f,
                    thumb_top + thumb_h};
        }
    } else if (s.page == Page::Dictionary) {
        constexpr int kTools = 7;
        constexpr float kGap = 8.f;
        const float width = (x1 - x0 - kGap * (kTools - 1)) / kTools;
        for (int i = 0; i < kTools; ++i) {
            const float left = x0 + i * (width + kGap);
            l.dict_tool[i] = Box{left, 94.f, left + width, 128.f};
        }
        l.dict_list = Box{x0, 140.f, x1, h - 102.f};
        const float top = l.dict_list.t + kDictHeader;
        const float height = l.dict_list.b - top;
        const int visible =
            height <= 0 ? 0 : static_cast<int>(height / kDictRowHeight);
        const int total = static_cast<int>(s.dict_rows.size());
        if (visible > 0 && total > visible) {
            const float track_top = top + 4.f;
            const float track_bottom = l.dict_list.b - 6.f;
            const float track_h = track_bottom - track_top;
            const float thumb_h =
                std::max(26.f, track_h * visible / static_cast<float>(total));
            const float progress = static_cast<float>(s.dict_scroll) /
                                   static_cast<float>(total - visible);
            const float thumb_top = track_top + (track_h - thumb_h) * progress;
            l.dict_sb_track = Box{l.dict_list.r - 12.f, track_top,
                                  l.dict_list.r - 3.f, track_bottom};
            l.dict_sb_thumb = Box{l.dict_list.r - 11.f, thumb_top,
                                  l.dict_list.r - 4.f, thumb_top + thumb_h};
        }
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
        if (s.layout.general_sb_track.H() > 0.f &&
            s.layout.general_sb_track.Contains(x, y)) {
            return kScrollGeneral;
        }
        if (s.layout.general_view.Contains(x, y)) {
            for (const GeneralRow& row : s.layout.general_rows) {
                if (!row.box.Contains(x, y)) continue;
                if (row.kind == PlugControl::Kind::Bool) return row.id;
                return row.control.Contains(x, y) ? row.id : kNone;
            }
        }
    } else if (s.page == Page::Clipboard) {
        if (s.layout.general_sb_track.H() > 0.f &&
            s.layout.general_sb_track.Contains(x, y)) {
            return kScrollGeneral;
        }
        if (s.layout.general_view.Contains(x, y)) {
            for (const GeneralRow& row : s.layout.general_rows) {
                if (!row.box.Contains(x, y)) continue;
                if (row.kind == PlugControl::Kind::Bool) return row.id;
                return row.control.Contains(x, y) ? row.id : kNone;
            }
        }
        if (s.layout.clip_summon.Contains(x, y)) return kClipSummon;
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
        if (s.layout.arrow_mode.Contains(x, y)) {
            const float seg =
                (x - s.layout.arrow_mode.l) / (s.layout.arrow_mode.W() / 2.f);
            return kArrowCand + (seg >= 1.f ? 1 : 0);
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
        if (s.layout.plug_sb_track.H() > 0.f &&
            s.layout.plug_sb_track.Contains(x, y)) {
            return kScrollPlugins;
        }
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
            const int id = kDictAdd + i;
            if (s.layout.dict_tool[i].Contains(x, y)) {
                return ButtonEnabled(s, id) ? id : kNone;
            }
        }
        if (s.layout.dict_sb_track.H() > 0.f &&
            s.layout.dict_sb_track.Contains(x, y)) {
            return kScrollDict;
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
    FillBox(s, b, 8.f, hot ? p.hover : p.card);
    StrokeBox(s, b, 8.f, (hot || open) ? p.accent : p.border, 1.f);
    DrawTextEllipsis(s, s.f_value.Get(), value,
                     Box{b.l + 12.f, b.t, b.r - 30.f, b.b}, p.text);
    DrawChevron(s, b.r - 16.f, b.t + b.H() / 2.f,
                (hot || open) ? p.accent : p.secondary, open);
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
        DrawTextEllipsis(s, i == selected ? s.f_button.Get() : s.f_value.Get(),
                         labels[i], Box{seg.l + 4.f, seg.t, seg.r - 4.f, seg.b},
                         i == selected ? p.text : p.secondary,
                         DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (s.focus >= first_id && s.focus < first_id + count) {
        FocusRing(s, b, s.focus, 9.f);
    }
}

enum class ButtonKind { Primary, Secondary, Danger };

void DrawButton(AppState& s, const Box& b, const wchar_t* label, int id,
                ButtonKind kind, bool enabled = true) {
    const Palette p = Pal(s.system_dark);
    const bool hot = enabled && Hover(s, b);
    const bool pressed = enabled && s.pressed_id == id && hot;
    if (!enabled) {
        FillBox(s, b, 8.f, Mix(p.card, p.bg, 0.5f));
        StrokeBox(s, b, 8.f, Mix(p.border, p.bg, 0.35f), 1.f);
        DrawText(s, s.f_button.Get(), label, b,
                 Mix(p.secondary, p.bg, 0.45f), DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }
    if (kind == ButtonKind::Primary) {
        D2D1_COLOR_F fill = p.accent;
        if (pressed) {
            fill = Mix(p.accent, Rgb(0, 0, 0), 0.14f);
        } else if (hot) {
            fill = Brighter(p.accent, 0.10f);
        }
        FillBox(s, b, 8.f, fill);
        DrawText(s, s.f_button.Get(), label, b, Rgb(255, 255, 255),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    } else if (kind == ButtonKind::Danger) {
        FillBox(s, b, 8.f,
                pressed ? Mix(p.danger, p.card, 0.80f)
                        : (hot ? Mix(p.danger, p.card, 0.90f) : p.card));
        StrokeBox(s, b, 8.f, hot ? p.danger : p.border, 1.f);
        DrawText(s, s.f_button.Get(), label, b, p.danger,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        FillBox(s, b, 8.f, pressed ? p.track : (hot ? p.hover : p.card));
        StrokeBox(s, b, 8.f, hot ? p.accent : p.border, 1.f);
        DrawText(s, s.f_button.Get(), label, b, p.text,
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
             Box{card.l + 20.f, row_top + 4.f, card.r - 250.f, row_top + 26.f},
             p.text);
    DrawTextEllipsis(
        s, s.f_desc.Get(), description,
        Box{card.l + 20.f, row_top + 26.f, card.r - 250.f, row_top + 44.f},
        p.secondary);
}

void DrawSidebar(AppState& s) {
    const Palette p = Pal(s.system_dark);
    FillPlain(s, Box{0, 0, kSidebar, s.height}, p.sidebar);
    DrawLine(s, kSidebar - 1.f, 0, kSidebar - 1.f, s.height, p.border, 1.f);

    FillBox(s, Box{18.f, 22.f, 58.f, 62.f}, 11.f, p.accent);
    DrawText(s, s.f_logo.Get(), L"拼", Box{18.f, 22.f, 58.f, 62.f},
             Rgb(255, 255, 255), DWRITE_TEXT_ALIGNMENT_CENTER);
    DrawText(s, s.f_app.Get(), L"PIME 拼音",
             Box{70.f, 24.f, kSidebar - 12.f, 44.f}, p.text);
    DrawText(s, s.f_small.Get(), L"Windows 输入法",
             Box{70.f, 44.f, kSidebar - 12.f, 62.f}, p.secondary);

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
        const bool hot = Hover(s, b);
        if (selected) {
            FillBox(s, b, 9.f, p.accent_soft);
            FillBox(s, Box{b.l + 2.f, b.t + 10.f, b.l + 5.f, b.b - 10.f},
                    1.5f, p.accent);
        } else if (hot) {
            FillBox(s, b, 9.f, p.hover);
        }
        const D2D1_COLOR_F fg = selected ? p.accent : (hot ? p.text : p.secondary);
        DrawNavIcon(s, pages[i], b.l + 22.f, b.t + b.H() * 0.5f, fg);
        DrawText(s, selected ? s.f_button.Get() : s.f_label.Get(), names[i],
                 Box{b.l + 38.f, b.t, b.r - 8.f, b.b},
                 selected ? p.accent : p.text);
        FocusRing(s, b, ids[i], 9.f);
    }

    const float bottom = s.height;
    const Box status_card{14.f, bottom - 76.f, kSidebar - 14.f, bottom - 16.f};
    FillBox(s, status_card, 10.f, Mix(p.card, p.sidebar, 0.35f));
    StrokeBox(s, status_card, 10.f, p.border, 1.f);
    FillEllipse(s, status_card.l + 15.f, status_card.t + 20.f, 3.8f,
                s.installed ? p.success : p.secondary);
    DrawText(s, s.f_small.Get(),
             s.installed ? L"输入法已安装" : L"输入法未安装",
             Box{status_card.l + 25.f, status_card.t + 10.f,
                 status_card.r - 10.f, status_card.t + 30.f},
             s.installed ? p.text : p.secondary);
    DrawText(s, s.f_small.Get(), L"版本 " + std::wstring(kVersion),
             Box{status_card.l + 12.f, status_card.t + 31.f,
                 status_card.r - 10.f, status_card.t + 50.f},
             p.secondary);
}

void DrawPageHeader(AppState& s, const wchar_t* title,
                    const wchar_t* description) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    DrawText(s, s.f_page.Get(), title, Box{x0, 24.f, x1, 54.f}, p.text);
    DrawText(s, s.f_desc.Get(), description, Box{x0, 54.f, x1, 74.f},
             p.secondary);
}

ChainValue CurrentValue(const EditPlugin& entry,
                        const PluginSettingSpec& spec) {
    for (const ChainSetting& setting : entry.plugin.settings) {
        if (setting.key == spec.key) return setting.value;
    }
    return spec.def;
}

void DrawMiniToggle(AppState& s, const Box& b, bool on, bool hot = false) {
    const Palette p = Pal(s.system_dark);
    D2D1_COLOR_F bg = on ? (hot ? Brighter(p.accent, 0.12f) : p.accent)
                         : (hot ? Mix(p.track, p.secondary, 0.25f) : p.track);
    FillBox(s, b, b.H() / 2.f, bg);
    if (!on) {
        StrokeBox(s, b, b.H() / 2.f, p.border, 1.f);
    }
    const float knob = b.H() - 6.f;
    const float cx = on ? b.r - 3.f - knob / 2.f : b.l + 3.f + knob / 2.f;
    const float cy = b.t + b.H() / 2.f;
    FillEllipse(s, cx, cy + 0.8f, knob / 2.f, Rgb(0, 0, 0, 0.16f));
    FillEllipse(s, cx, cy, knob / 2.f, Rgb(255, 255, 255));
}

void DrawSlider(AppState& s, const Box& b, const PluginSettingSpec& spec,
                const ChainValue& value, int id) {
    const Palette p = Pal(s.system_dark);
    const float min_value = static_cast<float>(spec.min);
    const float max_value =
        spec.max > spec.min ? static_cast<float>(spec.max)
                            : min_value + 1.f;
    const float raw = static_cast<float>(value.integer);
    const float t = std::clamp((raw - min_value) / (max_value - min_value),
                               0.f, 1.f);
    const bool dragging = s.plugin_drag == id;
    const bool hot = dragging || Hover(s, b);
    const float cy = b.t + b.H() / 2.f;
    const float tx = b.l + b.W() * t;
    FillBox(s, Box{b.l, cy - 2.5f, b.r, cy + 2.5f}, 2.5f, p.track);
    FillBox(s, Box{b.l, cy - 2.5f, tx, cy + 2.5f}, 2.5f, p.accent);
    if (hot) {
        D2D1_COLOR_F halo = p.accent;
        halo.a = dragging ? 0.28f : 0.16f;
        FillEllipse(s, tx, cy, dragging ? 11.f : 9.5f, halo);
    }
    FillEllipse(s, tx, cy, dragging ? 7.5f : 7.f, p.card);
    StrokeEllipse(s, tx, cy, dragging ? 7.5f : 7.f, p.border, 1.f);
    FillEllipse(s, tx, cy, dragging ? 5.f : 4.5f, p.accent);
}

void DrawValuePill(AppState& s, Box b, const std::wstring& text) {
    const Palette p = Pal(s.system_dark);
    FillBox(s, b, 6.f, p.bg);
    StrokeBox(s, b, 6.f, p.border, 1.f);
    DrawText(s, s.f_small.Get(), text, b, p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void DrawStringField(AppState& s, const Box& b, const std::wstring& value,
                     bool secret, int id) {
    const Palette p = Pal(s.system_dark);
    const bool hot = Hover(s, b);
    FillBox(s, b, 8.f, hot ? p.hover : p.bg);
    StrokeBox(s, b, 8.f, hot ? p.accent : p.border, 1.f);
    const std::wstring shown =
        value.empty()
            ? L"未设置（点击编辑）"
            : (secret ? std::wstring(6, L'•') : value);
    DrawTextEllipsis(s, s.f_desc.Get(), shown,
                     Box{b.l + 10.f, b.t, b.r - 26.f, b.b},
                     value.empty() ? p.secondary : p.text);
    DrawPencilIcon(s, b.r - 14.f, b.t + b.H() * 0.5f,
                   hot ? p.accent : p.secondary);
    FocusRing(s, b, id, 8.f);
}

// The manifest may give enums user-facing labels; without them the token is
// shown as-is.
std::wstring EnumLabel(const PluginSettingSpec& spec, size_t index) {
    return index < spec.value_labels.size() ? ToWide(spec.value_labels[index])
                                            : ToWide(spec.values[index]);
}

void DrawGeneralRows(AppState& s, float row_right, const wchar_t* empty_msg) {
    const Palette p = Pal(s.system_dark);
    const Box& view = s.layout.general_view;
    s.rt->PushAxisAlignedClip(
        D2D1::RectF(view.l, view.t, view.r, view.b),
        D2D1_ANTIALIAS_MODE_ALIASED);
    const size_t n = s.layout.general_rows.size();
    for (size_t idx = 0; idx < n; ++idx) {
        const GeneralRow& row = s.layout.general_rows[idx];
        const EditPlugin& entry = s.edit_plugins[row.plugin];
        if (entry.meta < 0) continue;
        const PluginMeta& meta = s.catalog[entry.meta];
        if (row.spec >= static_cast<int>(meta.settings.size())) continue;
        const PluginSettingSpec& spec = meta.settings[row.spec];
        const ChainValue value = CurrentValue(entry, spec);
        const Box& b = row.box;
        const bool row_hot = Hover(s, b);
        if (row_hot) FillBox(s, b, 9.f, p.hover);

        const std::wstring label =
            spec.label.empty() ? SettingLabel(spec.key) : ToWide(spec.label);
        const bool has_desc = !spec.description.empty();
        DrawText(s, s.f_label.Get(), label,
                 Box{b.l + 14.f, has_desc ? b.t + 8.f : b.t,
                     row.control.l - 12.f, has_desc ? b.t + 30.f : b.b},
                 p.text);
        if (has_desc) {
            DrawTextEllipsis(
                s, s.f_desc.Get(), ToWide(spec.description),
                Box{b.l + 14.f, b.t + 30.f, row.control.l - 12.f, b.t + 50.f},
                p.secondary);
        }

        if (row.kind == PlugControl::Kind::Bool) {
            DrawMiniToggle(s, row.control, value.boolean, row_hot);
            FocusRing(s, row.control, row.id, row.control.H() / 2.f);
        } else if (row.kind == PlugControl::Kind::Int) {
            DrawSlider(s, row.control, spec, value, row.id);
            DrawValuePill(
                s,
                Box{row.control.r + 10.f, row.control.t + 3.f,
                    row_right - 16.f, row.control.b - 3.f},
                std::to_wstring(value.integer));
            FocusRing(s, row.control, row.id, 6.f);
        } else if (row.kind == PlugControl::Kind::String) {
            DrawStringField(s, row.control, ToWide(value.text),
                            spec.type == "secret", row.id);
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

        const bool next_hot =
            (idx + 1 < n) && Hover(s, s.layout.general_rows[idx + 1].box);
        if (idx + 1 < n && !row_hot && !next_hot) {
            DrawLine(s, b.l + 14.f, b.b + 2.f, b.r - 12.f, b.b + 2.f,
                     Mix(p.border, p.card, 0.45f), 1.f);
        }
    }
    s.rt->PopAxisAlignedClip();

    if (s.layout.general_rows.empty()) {
        DrawText(s, s.f_desc.Get(), empty_msg,
                 Box{view.l + 16.f, view.t + 12.f, view.r - 16.f,
                     view.t + 40.f},
                 p.secondary);
    }
    DrawScrollbar(s, s.layout.general_sb_track, s.layout.general_sb_thumb,
                  kScrollGeneral);
}

// Renders whatever the active chain's plugins declare with scope "general".
// The host owns only the scheme picker and the shortcut card.
void DrawGeneralPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    const float row_right = x1 - 22.f;

    const Box card1{x0, 92.f, x1, 168.f};
    DrawCard(s, card1);
    DrawRowLabel(s, card1, 106.f, L"输入方案", L"选择已安装的方案包");
    DrawSelect(s, s.layout.chain,
               SchemeName(s, ChainName(s.settings.chain)), kChain,
               s.menu == Menu::Chain);

    const Box card2{x0, 178.f, x1, 428.f};
    DrawCard(s, card2);
    DrawGeneralRows(s, row_right, L"当前方案包没有声明常规设置。");

    const Box card3{x0, 440.f, x1, 574.f};
    DrawCard(s, card3);
    DrawText(s, s.f_section.Get(), L"常用快捷键",
             Box{card3.l + 20.f, card3.t + 12.f, card3.r - 20.f,
                 card3.t + 32.f},
             p.text);
    struct Shortcut {
        const wchar_t* key;
        const wchar_t* description;
    };
    const Shortcut shortcuts[] = {
        {L"Shift / Ctrl+Space", L"切换中英文模式"},
        {L"Space / 1–9", L"空格或主键盘数字选词上屏"},
        {L"← → / ↑ ↓", L"左右选词·首项再左或上移改拼音"},
        {L"Ctrl+← → / Tab", L"按拼音音节快速跳光标"},
        {L"小键盘 / Alt+0–9", L"不打断组词直接混输数字"},
        {L"- = / PgUp PgDn", L"候选前后翻页（Enter/Esc 确认或取消）"},
    };
    const float column = (card3.W() - 40.f) / 2.f;
    for (int i = 0; i < 6; ++i) {
        const float cx = card3.l + 20.f + (i % 2) * column;
        const float cy = card3.t + 42.f + (i / 2) * 28.f;
        const float key_w =
            std::min(126.f, MeasureText(s, s.f_keycap.Get(), shortcuts[i].key) +
                                14.f);
        const Box cap{cx, cy + 1.f, cx + key_w, cy + 21.f};
        FillBox(s, cap, 5.f, p.bg);
        StrokeBox(s, cap, 5.f, p.border, 1.f);
        DrawText(s, s.f_keycap.Get(), shortcuts[i].key, cap, p.text,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        DrawTextEllipsis(
            s, s.f_desc.Get(), shortcuts[i].description,
            Box{cx + 132.f, cy, cx + column - 8.f, cy + 22.f}, p.secondary);
    }
}

void DrawThemeTile(AppState& s, int index, const wchar_t* label, int id) {
    const Palette p = Pal(s.system_dark);
    const Box& b = s.layout.theme[index];
    const bool selected = static_cast<int>(s.settings.theme) == index;
    const bool hot = Hover(s, b);
    FillBox(s, b, 10.f, selected ? p.accent_soft : (hot ? p.hover : p.card));
    StrokeBox(s, b, 10.f, selected ? p.accent : (hot ? p.secondary : p.border),
              selected ? 1.6f : 1.f);

    const Box preview{b.l + 12.f, b.t + 10.f, b.r - 12.f, b.t + 56.f};
    if (index == 0) {
        // Split light / dark preview for "Follow System".
        const float mid = (preview.l + preview.r) * 0.5f;
        FillBox(s, preview, 7.f, Rgb(246, 248, 252));
        s.rt->PushAxisAlignedClip(
            D2D1::RectF(mid, preview.t, preview.r, preview.b),
            D2D1_ANTIALIAS_MODE_ALIASED);
        FillBox(s, preview, 7.f, Rgb(28, 30, 36));
        s.rt->PopAxisAlignedClip();
        FillBox(s, Box{preview.l + 9.f, preview.t + 13.f, mid - 8.f,
                       preview.t + 18.f},
                2.5f, Rgb(196, 204, 218));
        FillBox(s, Box{preview.l + 9.f, preview.t + 24.f, mid - 4.f,
                       preview.t + 29.f},
                2.5f, Rgb(196, 204, 218));
        FillBox(s, Box{mid + 8.f, preview.t + 13.f, preview.r - 10.f,
                       preview.t + 18.f},
                2.5f, Rgb(76, 82, 96));
        FillBox(s, Box{mid + 8.f, preview.t + 24.f, preview.r - 16.f,
                       preview.t + 29.f},
                2.5f, Rgb(76, 82, 96));
        StrokeBox(s, preview, 7.f, p.border, 1.f);
    } else {
        const bool tile_dark = index == 2;
        const D2D1_COLOR_F preview_bg =
            tile_dark ? Rgb(28, 30, 36) : Rgb(246, 248, 252);
        const D2D1_COLOR_F line =
            tile_dark ? Rgb(76, 82, 96) : Rgb(198, 206, 220);
        FillBox(s, preview, 7.f, preview_bg);
        FillBox(s, Box{preview.l + 10.f, preview.t + 12.f,
                       preview.l + 44.f, preview.t + 17.f},
                2.5f, tile_dark ? Rgb(91, 146, 255) : Rgb(45, 106, 255));
        FillBox(s, Box{preview.l + 10.f, preview.t + 23.f,
                       preview.l + 70.f, preview.t + 28.f},
                2.5f, line);
        FillBox(s, Box{preview.l + 10.f, preview.t + 34.f,
                       preview.l + 48.f, preview.t + 39.f},
                2.5f, line);
        StrokeBox(s, preview, 7.f, p.border, 1.f);
    }

    DrawText(s, selected ? s.f_button.Get() : s.f_value.Get(), label,
             Box{b.l + 8.f, b.t + 62.f, b.r - 8.f, b.t + 86.f},
             selected ? p.accent : p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (selected) {
        FillEllipse(s, b.r - 16.f, b.t + 16.f, 7.5f, p.accent);
        DrawText(s, s.f_badge.Get(), L"✓",
                 Box{b.r - 24.f, b.t + 7.f, b.r - 8.f, b.t + 25.f},
                 Rgb(255, 255, 255), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    FocusRing(s, b, id, 10.f);
}

void DrawCandidatePreview(AppState& s, const Box& card) {
    const Palette p = Pal(s.system_dark);
    const bool dark = CandidateDark(s);
    const D2D1_COLOR_F stage_bg =
        dark ? Rgb(20, 22, 26) : Rgb(238, 242, 248);
    const D2D1_COLOR_F strip = dark ? Rgb(36, 38, 44) : Rgb(255, 255, 255);
    const D2D1_COLOR_F border = dark ? Rgb(62, 66, 76) : Rgb(218, 224, 234);
    const D2D1_COLOR_F text = dark ? Rgb(242, 244, 248) : Rgb(24, 26, 32);
    const D2D1_COLOR_F sub = dark ? Rgb(154, 160, 174) : Rgb(106, 114, 128);
    const D2D1_COLOR_F accent = dark ? Rgb(91, 146, 255) : Rgb(45, 106, 255);
    D2D1_COLOR_F sel_fill = accent;
    sel_fill.a = dark ? 0.22f : 0.12f;

    const Box stage{card.l + 20.f, card.t + 36.f, card.r - 20.f, card.t + 150.f};
    FillBox(s, stage, 10.f, stage_bg);
    StrokeBox(s, stage, 10.f, p.border, 1.f);

    const int sz_idx = s.settings.candidate_font <= 14
                           ? 0
                           : (s.settings.candidate_font <= 17 ? 1 : 2);
    IDWriteTextFormat* fmt = s.f_preview[sz_idx].Get();
    const wchar_t* cands[5] = {L"拼音", L"品", L"频", L"拼", L"聘"};

    // Theme + mode tag in top-right of stage.
    const std::wstring tag =
        std::wstring(dark ? L"深色" : L"浅色") + L" · " +
        (s.settings.candidate_vertical ? L"竖排" : L"横排") + L" · " +
        (sz_idx == 0 ? L"小号" : (sz_idx == 1 ? L"中号" : L"大号"));
    DrawText(s, s.f_small.Get(), tag,
             Box{stage.r - 170.f, stage.t + 8.f, stage.r - 12.f,
                 stage.t + 24.f},
             sub, DWRITE_TEXT_ALIGNMENT_TRAILING);

    if (s.settings.candidate_vertical) {
        const float row_h = sz_idx == 0 ? 24.f : (sz_idx == 1 ? 27.f : 30.f);
        const int shown = 3;
        const float card_h = shown * row_h + 12.f;
        const float card_w = sz_idx == 2 ? 186.f : 168.f;
        const float cx = stage.l + (stage.W() - card_w) * 0.5f;
        const float cy = stage.t + (stage.H() - card_h) * 0.5f + 4.f;
        const Box pop{cx, cy, cx + card_w, cy + card_h};
        FillBox(s, Box{pop.l, pop.t + 4.f, pop.r, pop.b + 6.f}, 10.f,
                Rgb(0, 0, 0, dark ? 0.30f : 0.10f));
        FillBox(s, pop, 10.f, strip);
        StrokeBox(s, pop, 10.f, border, 1.f);
        for (int i = 0; i < shown; ++i) {
            const Box rb{pop.l + 6.f, pop.t + 6.f + i * row_h, pop.r - 6.f,
                         pop.t + 6.f + (i + 1) * row_h - 2.f};
            if (i == 0) {
                FillBox(s, rb, 6.f, sel_fill);
                FillBox(s, Box{rb.l + 1.5f, rb.t + 4.f, rb.l + 4.5f, rb.b - 4.f},
                        1.5f, accent);
            }
            DrawText(s, s.f_small.Get(), std::to_wstring(i + 1),
                     Box{rb.l + 10.f, rb.t, rb.l + 24.f, rb.b},
                     i == 0 ? accent : sub);
            DrawText(s, fmt, cands[i],
                     Box{rb.l + 26.f, rb.t, rb.r - 8.f, rb.b}, text);
        }
    } else {
        const float card_h = sz_idx == 0 ? 38.f : (sz_idx == 1 ? 42.f : 46.f);
        const float cy = stage.t + (stage.H() - card_h) * 0.5f + 4.f;
        float total_w = 24.f;
        float item_w[5] = {};
        for (int i = 0; i < 5; ++i) {
            item_w[i] = MeasureText(s, fmt, cands[i]) + 28.f;
            total_w += item_w[i] + 4.f;
        }
        total_w = std::min(total_w, stage.W() - 28.f);
        const float cx = stage.l + (stage.W() - total_w) * 0.5f;
        const Box pop{cx, cy, cx + total_w, cy + card_h};
        FillBox(s, Box{pop.l, pop.t + 4.f, pop.r, pop.b + 6.f}, 10.f,
                Rgb(0, 0, 0, dark ? 0.30f : 0.10f));
        FillBox(s, pop, 10.f, strip);
        StrokeBox(s, pop, 10.f, border, 1.f);

        float x = pop.l + 8.f;
        for (int i = 0; i < 5; ++i) {
            if (x + item_w[i] > pop.r - 6.f) break;
            const Box rb{x, pop.t + 4.f, x + item_w[i], pop.b - 4.f};
            if (i == 0) {
                FillBox(s, rb, 6.f, sel_fill);
            }
            DrawText(s, s.f_small.Get(), std::to_wstring(i + 1),
                     Box{rb.l + 6.f, rb.t, rb.l + 18.f, rb.b},
                     i == 0 ? accent : sub);
            DrawText(s, fmt, cands[i],
                     Box{rb.l + 19.f, rb.t, rb.r - 4.f, rb.b}, text);
            x += item_w[i] + 4.f;
        }
    }
}

void DrawAppearancePage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;

    const Box card1{x0, 92.f, x1, 232.f};
    DrawCard(s, card1);
    DrawText(s, s.f_section.Get(), L"主题",
             Box{card1.l + 20.f, card1.t + 10.f, card1.r - 20.f,
                 card1.t + 30.f},
             p.text);
    DrawThemeTile(s, 0, L"跟随系统", kThemeSystem);
    DrawThemeTile(s, 1, L"浅色", kThemeLight);
    DrawThemeTile(s, 2, L"深色", kThemeDark);

    const Box card2{x0, 242.f, x1, 566.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"候选窗口",
             Box{card2.l + 20.f, card2.t + 10.f, card2.r - 20.f,
                 card2.t + 30.f},
             p.text);
    DrawCandidatePreview(s, card2);

    static const wchar_t* const kOrientLabels[] = {L"横排", L"竖排"};
    static const wchar_t* const kSizeLabels[] = {L"小", L"中", L"大"};
    static const wchar_t* const kArrowLabels[] = {L"候选优先", L"编辑优先"};
    DrawRowLabel(s, card2, card2.t + 158.f, L"排列方式",
                 L"单行横排，或多行竖排");
    DrawSegmented(s, s.layout.orient, kOrientLabels, 2,
                  s.settings.candidate_vertical ? 1 : 0, kOrientH);
    DrawLine(s, card2.l + 20.f, card2.t + 208.f, card2.r - 20.f,
             card2.t + 208.f, Mix(p.border, p.card, 0.45f), 1.f);
    DrawRowLabel(s, card2, card2.t + 212.f, L"候选字号",
                 L"候选文字的显示大小");
    const int size_index = s.settings.candidate_font <= 14
                               ? 0
                               : (s.settings.candidate_font <= 17 ? 1 : 2);
    DrawSegmented(s, s.layout.size, kSizeLabels, 3, size_index, kSizeSmall);
    DrawLine(s, card2.l + 20.f, card2.t + 262.f, card2.r - 20.f,
             card2.t + 262.f, Mix(p.border, p.card, 0.45f), 1.f);
    DrawRowLabel(s, card2, card2.t + 266.f, L"方向键模式",
                 s.settings.arrow_mode == 0
                     ? L"左右选词·首项再左或按上进入改拼音，按下翻页/回候选"
                     : L"左右始终直接移动拼音光标，上下移动候选高亮");
    DrawSegmented(s, s.layout.arrow_mode, kArrowLabels, 2,
                  s.settings.arrow_mode ? 1 : 0, kArrowCand);
}

void DrawClipboardPage(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    const float row_right = x1 - 22.f;

    const Box card1{x0, 92.f, x1, 428.f};
    DrawCard(s, card1);
    DrawGeneralRows(s, row_right, L"当前方案包未启用 pime-clipboard 剪贴板插件。");

    const Box card2{x0, 440.f, x1, 574.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"本地缓存与备份",
             Box{card2.l + 20.f, card2.t + 12.f, card2.r - 240.f,
                 card2.t + 34.f},
             p.text);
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
    const std::wstring badge_text =
        std::to_wstring(s.clip_cache_files) + L" 个文件 · " + size_str;
    const float badge_w =
        MeasureText(s, s.f_small.Get(), badge_text) + 18.f;
    const Box badge_box{card2.r - 20.f - badge_w, card2.t + 12.f,
                        card2.r - 20.f, card2.t + 34.f};
    FillBox(s, badge_box, 11.f, p.bg);
    StrokeBox(s, badge_box, 11.f, p.border, 1.f);
    DrawText(s, s.f_small.Get(), badge_text, badge_box, p.secondary,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    DrawButton(s, s.layout.clip_summon, L"立即呼出面板", kClipSummon,
               ButtonKind::Primary);
    DrawButton(s, s.layout.clip_open_dir, L"打开缓存目录", kClipOpenDir,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.clip_export, L"导出备份…", kClipExport,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.clip_import, L"导入备份…", kClipImport,
               ButtonKind::Secondary);
    DrawButton(s, s.layout.clip_clear, L"清空全部…", kClipClear,
               ButtonKind::Danger);

    if (!s.clip_status.empty()) {
        DrawTextEllipsis(s, s.f_desc.Get(), s.clip_status,
                         Box{card2.l + 20.f, 524.f, card2.r - 20.f, 558.f},
                         s.clip_status_ok ? p.success : p.danger);
    } else {
        DrawTextEllipsis(
            s, s.f_desc.Get(),
            L"备份包含 history.json 与 payloads/、images/、thumbs/ 资产。",
            Box{card2.l + 20.f, 524.f, card2.r - 20.f, 558.f}, p.secondary);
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
    const Box card1{x0, 92.f, x1, 206.f};
    DrawCard(s, card1);
    DrawText(s, s.f_section.Get(), L"选择方案包",
             Box{x0 + 20.f, 99.f, x1 - 310.f, 117.f}, p.text);
    DrawText(s, s.f_small.Get(), L"切换后点「保存并应用」生效",
             Box{x0 + 20.f, 117.f, x1 - 200.f, 131.f}, p.secondary);
    if (customized) {
        DrawText(s, s.f_badge.Get(), L"已自定义",
                 Box{x1 - 280.f, 102.f, x1 - 188.f, 124.f}, p.accent,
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
        FillBox(s, chip, 8.f, selected ? p.accent_soft : (hot ? p.hover : p.bg));
        StrokeBox(s, chip, 8.f, selected ? p.accent : (hot ? p.secondary
                                                           : p.border),
                  selected ? 1.4f : 1.f);
        DrawTextEllipsis(s, selected ? s.f_button.Get() : s.f_value.Get(),
                         SchemeName(s, presets[i]),
                         Box{chip.l + 8.f, chip.t, chip.r - 8.f, chip.b},
                         selected ? p.accent : p.text,
                         DWRITE_TEXT_ALIGNMENT_CENTER);
        if (selected && s.plugin_dirty) {
            FillEllipse(s, chip.r - 9.f, chip.t + 9.f, 3.f, p.accent);
        }
    }

    // Pipeline card.
    const Box card2{x0, 218.f, x1, s.height - 78.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"插件流水线",
             Box{x0 + 20.f, 226.f, x1 - 200.f, 248.f}, p.text);
    DrawText(s, s.f_small.Get(),
             std::to_wstring(s.edit_plugins.size()) + L" 个插件",
             Box{x0 + 20.f, 226.f, x1 - 128.f, 248.f}, p.secondary,
             DWRITE_TEXT_ALIGNMENT_TRAILING);
    DrawButton(s, s.layout.import_plugin, L"导入插件…", kImportPlugin,
               ButtonKind::Secondary);
    DrawLine(s, x0 + 20.f, 254.f, x1 - 20.f, 254.f, p.border, 1.f);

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
            FillEllipse(s, x0 + 14.f, top + 12.f, 3.8f, RoleColor(role));
            DrawText(s, s.f_small.Get(), RoleLabel(role),
                     Box{x0 + 24.f, top, x0 + 90.f, top + 24.f},
                     p.secondary);
            const float label_w = MeasureText(s, s.f_small.Get(), RoleLabel(role));
            DrawLine(s, x0 + 32.f + label_w, top + 12.f, x1 - 22.f,
                     top + 12.f, Mix(p.border, p.card, 0.4f), 1.f);
        }

        const Box& card = row.card;
        const bool enabled = entry.enabled;
        const bool card_hot = Hover(s, card);
        FillBox(s, card, 10.f, card_hot && !row.expanded ? p.hover : p.bg);
        StrokeBox(s, card, 10.f,
                  row.expanded ? p.accent : (card_hot ? p.secondary : p.border),
                  row.expanded ? 1.4f : 1.f);
        FillBox(s, Box{card.l + 1.f, card.t + 10.f, card.l + 4.f, card.t + 34.f},
                1.5f, enabled ? RoleColor(role) : p.track);

        DrawExpandChevron(s, card.l + 14.f, card.t + 22.f, row.expanded,
                          row.expanded ? p.accent : p.secondary);

        const int specs = meta ? static_cast<int>(meta->settings.size()) : 0;
        const float right_reserve = specs > 0 ? 156.f : 96.f;
        const std::wstring name = PluginName(entry.plugin.id);
        DrawTextEllipsis(s, s.f_button.Get(), name,
                         Box{card.l + 26.f, card.t + 4.f, card.r - right_reserve,
                             card.t + 25.f},
                         enabled ? p.text : p.secondary);
        std::wstring detail = ToWide(entry.plugin.id);
        if (!entry.plugin.version.empty()) {
            detail += L"  ·  v" + ToWide(entry.plugin.version);
        }
        if (!enabled) detail = L"已停用  ·  " + detail;
        DrawTextEllipsis(s, s.f_small.Get(), detail,
                         Box{card.l + 26.f, card.t + 22.f, card.r - right_reserve,
                             card.t + 39.f},
                         p.secondary);

        if (specs > 0) {
            const Box pill{card.r - 122.f, card.t + 12.f, card.r - 66.f,
                           card.t + 32.f};
            FillBox(s, pill, 10.f, p.card);
            StrokeBox(s, pill, 10.f, p.border, 1.f);
            DrawText(s, s.f_small.Get(), std::to_wstring(specs) + L" 项设置",
                     pill, p.secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        if (entry.structural) {
            const Box req{card.r - 56.f, card.t + 12.f, card.r - 16.f,
                          card.t + 32.f};
            FillBox(s, req, 10.f, p.track);
            DrawText(s, s.f_small.Get(), L"必需", req, p.secondary,
                     DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            DrawMiniToggle(s, row.toggle, enabled, Hover(s, row.toggle));
            FocusRing(s, row.toggle, kPlugToggle + row.plugin,
                      row.toggle.H() / 2.f);
        }
        FocusRing(s, card, kPlugCard + row.plugin, 10.f);

        if (row.expanded) {
            DrawLine(s, card.l + 16.f, card.t + 44.f, card.r - 16.f,
                     card.t + 44.f, p.border, 1.f);
            float control_top = card.t + 52.f;
            if (meta && !meta->description.empty()) {
                DrawTextEllipsis(s, s.f_desc.Get(), ToWide(meta->description),
                                 Box{card.l + 20.f, card.t + 48.f,
                                     card.r - 20.f, card.t + 70.f},
                                 p.secondary);
                control_top += 22.f;
            }
            if (meta) {
                for (int j = 0; j < static_cast<int>(meta->settings.size());
                     ++j) {
                    const PluginSettingSpec& spec = meta->settings[j];
                    const float top = control_top + j * 32.f;
                    const std::wstring lbl = spec.label.empty()
                                                 ? SettingLabel(spec.key)
                                                 : ToWide(spec.label);
                    DrawTextEllipsis(
                        s, s.f_desc.Get(), lbl,
                        Box{card.l + 20.f, top, card.r - 310.f, top + 30.f},
                        p.secondary);
                    const ChainValue value = CurrentValue(entry, spec);
                    const int ctrl_id = kPlugSetting + row.plugin * 32 + j;
                    if (spec.type == "bool") {
                        const Box tb{card.r - 56.f, top + 5.f, card.r - 16.f,
                                     top + 27.f};
                        DrawMiniToggle(s, tb, value.boolean, Hover(s, tb));
                    } else if (spec.type == "int") {
                        const Box sb{card.r - 270.f, top, card.r - 68.f,
                                     top + 30.f};
                        DrawSlider(s, sb, spec, value, ctrl_id);
                        DrawValuePill(
                            s,
                            Box{card.r - 60.f, top + 4.f, card.r - 16.f,
                                top + 26.f},
                            std::to_wstring(value.integer));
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
                                Box{card.r - 296.f, top + 2.f, card.r - 16.f,
                                    top + 28.f},
                                labels.data(),
                                static_cast<int>(labels.size()), selected,
                                -1000);
                        }
                    } else {
                        DrawStringField(
                            s,
                            Box{card.r - 296.f, top + 2.f, card.r - 16.f,
                                top + 28.f},
                            ToWide(value.text), spec.type == "secret", ctrl_id);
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
    DrawScrollbar(s, s.layout.plug_sb_track, s.layout.plug_sb_thumb,
                  kScrollPlugins);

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

    const Box card1{x0, 92.f, x1, 322.f};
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
    float y = card1.t + 44.f;
    for (int i = 0; i < 5; ++i) {
        const Row& row = rows[i];
        DrawText(s, s.f_desc.Get(), row.name,
                 Box{card1.l + 20.f, y, card1.l + 140.f, y + 32.f},
                 p.secondary);
        DrawTextEllipsis(s, s.f_value.Get(), row.value,
                         Box{card1.l + 140.f, y, card1.r - 20.f, y + 32.f},
                         p.text);
        if (i < 4) {
            DrawLine(s, card1.l + 20.f, y + 34.f, card1.r - 20.f, y + 34.f,
                     Mix(p.border, p.card, 0.5f), 1.f);
        }
        y += 35.f;
    }

    const Box card2{x0, 338.f, x1, 468.f};
    DrawCard(s, card2);
    DrawText(s, s.f_section.Get(), L"输入法状态",
             Box{card2.l + 20.f, card2.t + 14.f, card2.r - 160.f,
                 card2.t + 38.f},
             p.text);
    const Box pill{card2.r - 92.f, card2.t + 15.f, card2.r - 20.f,
                   card2.t + 39.f};
    FillBox(s, pill, 12.f, s.installed ? p.success_soft : p.track);
    DrawText(s, s.f_small.Get(), s.installed ? L"已安装" : L"未安装", pill,
             s.installed ? p.success : p.secondary,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    DrawTextEllipsis(
        s, s.f_desc.Get(),
        s.installed
            ? L"已注册为 zh-CN 文本服务，可在系统输入法列表中选择「PIME 拼音」。"
            : L"尚未安装。安装需要管理员权限，安装后即可在输入法列表里选择。",
        Box{card2.l + 20.f, card2.t + 44.f, card2.r - 20.f, card2.t + 64.f},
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
               ButtonKind::Primary, ButtonEnabled(s, kDictAdd));
    DrawButton(s, s.layout.dict_tool[1], L"编辑", kDictEdit,
               ButtonKind::Secondary, ButtonEnabled(s, kDictEdit));
    DrawButton(s, s.layout.dict_tool[2], L"删除", kDictDelete,
               ButtonKind::Secondary, ButtonEnabled(s, kDictDelete));
    DrawButton(s, s.layout.dict_tool[3], L"导入…", kDictImport,
               ButtonKind::Secondary, ButtonEnabled(s, kDictImport));
    DrawButton(s, s.layout.dict_tool[4], L"导出…", kDictExport,
               ButtonKind::Secondary, ButtonEnabled(s, kDictExport));
    DrawButton(s, s.layout.dict_tool[5], L"清空", kDictClear,
               ButtonKind::Danger, ButtonEnabled(s, kDictClear));
    DrawButton(s, s.layout.dict_tool[6], L"刷新", kDictRefresh,
               ButtonKind::Secondary, ButtonEnabled(s, kDictRefresh));

    const Box& card = s.layout.dict_list;
    DrawCard(s, card);
    const float top = DictRowsTop(s);
    const float inner = card.W() - 48.f;
    const float word_right = card.l + 20.f + inner * 0.42f;
    const float code_right = card.l + 20.f + inner * 0.78f;
    DrawText(s, s.f_small.Get(),
             L"词条（" + std::to_wstring(s.dict_rows.size()) + L"）",
             Box{card.l + 20.f, card.t, word_right - 4.f, top}, p.secondary);
    DrawText(s, s.f_small.Get(), L"拼音码",
             Box{word_right, card.t, code_right - 4.f, top}, p.secondary);
    DrawText(s, s.f_small.Get(), L"权重",
             Box{code_right, card.t, card.r - 24.f, top}, p.secondary,
             DWRITE_TEXT_ALIGNMENT_TRAILING);
    DrawLine(s, card.l + 16.f, top, card.r - 16.f, top, p.border, 1.f);

    const int visible = DictVisibleRows(s);
    s.rt->PushAxisAlignedClip(D2D1::RectF(card.l, top, card.r, card.b),
                              D2D1_ANTIALIAS_MODE_ALIASED);
    const int last = std::min(static_cast<int>(s.dict_rows.size()),
                              s.dict_scroll + visible);
    const float row_right =
        s.layout.dict_sb_track.H() > 0.f ? card.r - 16.f : card.r - 8.f;
    for (int i = s.dict_scroll; i < last; ++i) {
        const DictRow& row = s.dict_rows[i];
        const float y = top + (i - s.dict_scroll) * kDictRowHeight;
        const Box box{card.l + 8.f, y + 2.f, row_right, y + kDictRowHeight - 2.f};
        const bool selected = i == s.dict_selected;
        const bool hot = Hover(s, box);
        if (selected) {
            FillBox(s, box, 7.f, p.accent_soft);
            FillBox(s, Box{box.l + 1.5f, box.t + 6.f, box.l + 4.5f, box.b - 6.f},
                    1.5f, p.accent);
        } else if (hot) {
            FillBox(s, box, 7.f, p.hover);
        }
        DrawTextEllipsis(s, s.f_value.Get(), row.word,
                         Box{card.l + 20.f, y, word_right - 4.f,
                             y + kDictRowHeight},
                         selected ? p.accent : p.text);
        DrawTextEllipsis(s, s.f_value.Get(), row.code,
                         Box{word_right, y, code_right - 4.f,
                             y + kDictRowHeight},
                         p.secondary);
        DrawText(s, s.f_value.Get(), std::to_wstring(row.weight),
                 Box{code_right, y, card.r - 24.f, y + kDictRowHeight},
                 p.secondary, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (i + 1 < last && !selected && (i + 1) != s.dict_selected) {
            DrawLine(s, card.l + 20.f, y + kDictRowHeight, row_right - 8.f,
                     y + kDictRowHeight, Mix(p.border, p.card, 0.55f), 1.f);
        }
    }
    s.rt->PopAxisAlignedClip();

    DrawScrollbar(s, s.layout.dict_sb_track, s.layout.dict_sb_thumb,
                  kScrollDict);

    if (s.dict_loaded && s.dict_rows.empty()) {
        DrawText(s, s.f_desc.Get(),
                 L"还没有词条。可以用「添加」自建，或从 Rime 词库导入。",
                 Box{card.l + 20.f, top + 16.f, card.r - 20.f, top + 44.f},
                 p.secondary);
    }

    DrawTextEllipsis(s, s.f_desc.Get(), s.dict_status,
                     Box{card.l + 2.f, card.b + 6.f, card.r, card.b + 28.f},
                     s.dict_status_ok ? p.secondary : p.danger);
}

void DrawFooter(AppState& s) {
    const Palette p = Pal(s.system_dark);
    const float x0 = kSidebar + kMargin;
    const float x1 = s.width - kMargin;
    DrawLine(s, x0, s.height - 62.f, x1, s.height - 62.f, p.border, 1.f);

    const bool dirty = Dirty(s);
    std::wstring message;
    D2D1_COLOR_F color = p.secondary;
    if (dirty) {
        message = L"有未保存的更改（Ctrl+S 保存）";
        color = p.accent;
    } else if (s.page == Page::Plugins && !s.plugin_status.empty()) {
        message = s.plugin_status;
        color = s.plugin_status_ok ? p.accent : p.danger;
    } else if (!s.status.empty()) {
        message = s.status;
        color = s.status_ok ? p.accent : p.danger;
    }
    DrawTextEllipsis(
        s, s.f_desc.Get(), message,
        Box{x0 + 14.f, s.height - 50.f, x1 - 244.f, s.height - 16.f}, color);
    if (!message.empty()) {
        FillEllipse(s, x0 + 4.f, s.height - 33.f, 3.2f, color);
    }

    DrawButton(s, s.layout.close, L"关闭", kClose, ButtonKind::Secondary);
    DrawButton(s, s.layout.apply, L"保存并应用", kApply,
               dirty ? ButtonKind::Primary : ButtonKind::Secondary);
}

void DrawMenu(AppState& s) {
    if (s.menu == Menu::None || s.layout.menu_items <= 0) return;
    const Palette p = Pal(s.system_dark);
    const Box& pop = s.layout.menu;
    FillBox(s, Box{pop.l + 1.f, pop.t + 4.f, pop.r + 1.f, pop.b + 7.f}, 9.f,
            Rgb(0, 0, 0, s.system_dark ? 0.34f : 0.12f));
    FillBox(s, pop, 9.f, p.card);
    StrokeBox(s, pop, 9.f, p.border, 1.f);

    const int selected = ChainIndex(s);
    for (size_t i = 0; i < s.schemes.size(); ++i) {
        const Box item = ItemBox(s, static_cast<int>(i));
        const bool hot = (s.mouse_in && item.Contains(s.mx, s.my)) ||
                         s.menu_focus == static_cast<int>(i);
        if (hot) FillBox(s, item, 6.f, p.accent_soft);
        const bool current = static_cast<int>(i) == selected;
        DrawTextEllipsis(s, current ? s.f_button.Get() : s.f_value.Get(),
                         SchemeName(s, s.schemes[i].id),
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
            DrawPageHeader(s, L"外观", L"主题与候选窗口样式实时预览");
            DrawAppearancePage(s);
            break;
        case Page::Clipboard:
            DrawPageHeader(s, L"剪贴板", L"管理剪贴板记录规则、外观与本地缓存备份");
            DrawClipboardPage(s);
            break;
        case Page::Plugins:
            DrawPageHeader(s, L"方案包",
                           L"方案包 = 链 + 插件；点击任一插件卡片即可展开调参");
            DrawPluginsPage(s);
            break;
        case Page::Dictionary:
            DrawPageHeader(s, L"词库",
                           L"自造词与学习到的词；双击词条即可编辑，支持导入导出 Rime 词库");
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
