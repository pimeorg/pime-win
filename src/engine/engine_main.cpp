// pime_engine.exe --serve: owns pime-core for every TSF host on this desktop.
//
// The shell (pime_tsf.dll) speaks the framing in common/ipc.h over a named
// pipe. Every pime-core call is marshalled onto CoreEngine's owner thread by
// CoreEngine::Run, so a pipe reader thread may call straight through.
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pime/core.h>
#include <pime/hal.h>

#include "common/ipc.h"
#include "common/log.h"
#include "common/settings.h"
#include "common/win_util.h"
#include "engine/clipboard_io.h"
#include "engine/core_engine.h"
#include "ui/candidate_window.h"

namespace pimewin {
namespace {

constexpr UINT kEngineUiMessage = WM_APP + 0x52;
constexpr UINT kEngineQuitMessage = WM_APP + 0x53;
// The clipboard hotkey. The shell's own Win+V handler must be disabled first
// (Explorer Advanced\DisabledHotkeys = V, then restart Explorer); otherwise
// RegisterHotKey fails with ERROR_HOTKEY_ALREADY_REGISTERED. The chain's
// clipboard setting can switch to Alt+V / Ctrl+Alt+V instead.
constexpr int kClipboardHotkeyId = 0x5043;
constexpr UINT kPasteQueueTimer = 0x5044;
constexpr UINT kPasteQueueStepMs = 320;
constexpr DWORD kDropEffectCopy = 1;
constexpr DWORD kDropEffectMove = 2;
constexpr char kClipboardAlias[] = "pime-clipboard";

struct Client {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::mutex write_mutex;
    std::thread reader;
};

// Per-session state the engine needs to draw the strip: the host only applies
// text, so paging, the candidate list and the caret all live here now.
struct SessionUi {
    std::string app;
    bool chinese = true;
    uint32_t page = 0;
    uint32_t page_size = 9;
    bool vertical = false;  // vertical lists keep the count cap: one per row
    bool candidates_up = false;
    // The clipboard list has no composition, so the engine treats digits,
    // arrows, space and Enter as picks/paging even though composition is empty.
    bool clipboard_mode = false;
    // Type-to-filter query for the clipboard list (UTF-8).
    std::string clipboard_query;
    // Active clipboard tab: 0 all, 1 text, 2 links, 3 files, 4 pinned.
    uint32_t clipboard_filter = 0;
    uint32_t selected = 0;     // slot space commits; moved with up/down
    std::string composition;   // UTF-8 preedit, also tells v-mode apart
    // The chain hands over the whole batch; a page is cut from it by the
    // row's approximate length, not by a fixed count.
    std::vector<CandidateItem> all_items;
    std::vector<CandidateItem> items;  // the visible page
    uint32_t page_start = 0;           // global index of items[0]
    bool has_next = false;
    bool show_labels = true;
    // A URL typed in Chinese mode lives in the strip instead of the document
    // until a key that cannot be part of it ends the address.
    bool url_mode = false;
    std::wstring url_text;
    RECT caret{};
    // Set when a pick commits: the shell reports the new surrounding right
    // after, which re-runs the predict chain and pops a fresh prediction-only
    // strip. Swallow the next strip that arrives before the next composition
    // starts, so the bar does not re-appear after every pick.
    bool suppress_prediction = false;
    // Ctrl+click multi-select in the clipboard panel, keyed by entry id so a
// re-filter does not lose the selection.
    std::set<std::wstring> clipboard_multi;
};

// Capture policy read from the chain's clipboard plugin settings.
struct ClipboardPolicy {
    bool enabled = true;
    bool paused = false;
    bool capture_text = true;
    bool capture_images = true;
    bool capture_files = true;
    bool source_app = true;
    bool move_to_top = true;
    bool fetch_url_titles = false;
    bool tabs[6] = {true, true, true, true, true, true};
    std::string secret_mode = "mask";
    std::string click_behavior = "copy_single_paste_double";
    std::string double_copy = "none";
    std::string hotkey = "win_v";
    std::string excluded_apps;
    uint32_t max_items = 200;
    uint32_t retention_days = 30;
    uint32_t inline_chars = 2048;
    uint32_t max_image_mb = 32;
    uint32_t density = 1;
};

ClipboardPolicy g_policy;
bool g_policy_ready = false;
std::wstring g_last_clip_id;      // newest captured entry, for the double-copy chord
uint64_t g_last_copy_tick = 0;
uint64_t g_last_ctrl_c_tick = 0;
HHOOK g_copy_hook = nullptr;

KeyResult SendClipboardCommand(SessionId session, const ClipFields& fields);
void RunClipboardCommand(SessionId session, const ClipFields& fields);
void CloseClipboardList(SessionId session);
bool IsClipboardSentinel(const std::string& text);
void ExecuteClipboardEntry(SessionId session, const ClipMeta& meta);

// v-prefixed composition keeps ASCII operators (+ - = ...) as input, so it
// must not page or move the candidate selection.
bool IsVMode(const std::string& composition) {
    return !composition.empty() &&
           (composition[0] == 'v' || composition[0] == 'V');
}

// Removes the last UTF-8 scalar from a search query (Backspace).
void PopUtf8(std::string* text) {
    size_t i = text->size();
    while (i > 0 && (static_cast<unsigned char>((*text)[i - 1]) & 0xC0) == 0x80)
        --i;
    if (i > 0) --i;
    text->erase(i);
}

// Removes one Unicode scalar (a surrogate pair counts once) from a wide URL
// buffer edited in the strip.
void PopWide(std::wstring* text) {
    if (text->empty()) return;
    const wchar_t low = text->back();
    text->pop_back();
    if (low >= 0xDC00 && low <= 0xDFFF && !text->empty()) {
        const wchar_t high = text->back();
        if (high >= 0xD800 && high <= 0xDBFF) text->pop_back();
    }
}

bool IsAsciiLetter(const std::string& text) {
    if (text.size() != 1) return false;
    const unsigned char c = static_cast<unsigned char>(text[0]);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// A mark is a single printable ASCII symbol: punctuation to convert, a quote
// to alternate, or (idle only) an apostrophe. Inside a preedit an apostrophe
// is a syllable separator and v-mode keeps its operators, so neither is a mark.
bool IsMarkText(const SessionUi& ui, const KeyEvent& event) {
    if (event.text.size() != 1) return false;
    const unsigned char c = static_cast<unsigned char>(event.text[0]);
    if (c <= 0x20 || c >= 0x7F) return false;
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (alnum) return false;
    if ((event.modifiers & ~1u) != 0) return false;
    if (c == '\'' && !ui.composition.empty()) return false;
    if (IsVMode(ui.composition)) {
        switch (c) {
            case '+': case '-': case '*': case '/': case '%': case '^':
            case '(': case ')': case '.': case '=':
                return false;
            default:
                break;
        }
    }
    // While a strip is up the paging aliases page it instead of becoming a
    // mark (the keymap maps them by keycode, whatever Shift produced).
    const uint32_t keycode = event.keycode;
    if ((!ui.composition.empty() || ui.candidates_up) &&
        (keycode == VK_OEM_MINUS || keycode == VK_OEM_PLUS ||
         keycode == VK_ADD || keycode == VK_SUBTRACT)) {
        return false;
    }
    return true;
}

// Keys that end the address in URL mode instead of being appended to it.
bool IsEditingKeyCode(uint32_t keycode) {
    switch (keycode) {
        case VK_BACK:
        case VK_RETURN:
        case VK_ESCAPE:
        case VK_SPACE:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_HOME:
        case VK_END:
        case VK_UP:
        case VK_DOWN:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_DELETE:
            return true;
        default:
            return false;
    }
}

std::mutex g_state_mutex;
std::set<Client*> g_clients;
std::map<SessionId, Client*> g_session_owner;
std::map<SessionId, SessionUi> g_ui;
std::deque<std::function<void()>> g_ui_tasks;
Settings g_settings;
HWND g_wake = nullptr;
CandidateWindow g_window;
SessionId g_shown = 0;  // session whose strip is up; UI thread only
// The session the user is typing into. The clipboard hotkey is global, so it
// needs a target; Focus(true) sets it and Focus(false) clears it.
SessionId g_active_session = 0;
// A session with no TSF owner used only to record clipboard updates through
// the chain (the plugin keeps the history in its store, which is core-wide).
SessionId g_clipboard_session = 0;
// UI thread only. Win+V can still belong to Explorer when the engine starts
// (the user runs --clipboard-hotkey, then restarts Explorer), so focus changes
// retry the registration until it succeeds.
bool g_clipboard_hotkey = false;
// Hotkey currently registered, and the policy that produced it.
UINT g_hotkey_mods = MOD_WIN;
UINT g_hotkey_vk = 'V';
bool g_hotkey_off = false;

Settings CurrentSettings() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_settings;
}

ClipboardPolicy CurrentPolicy() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_policy;
}

std::string PolicyText(const char* key, const char* fallback) {
    std::string value;
    bool found = false;
    if (CoreEngine::Instance().SettingText(kClipboardAlias, key, &value,
                                           &found) &&
        found && !value.empty()) {
        return value;
    }
    return fallback;
}

uint32_t PolicyUint(const char* key, uint32_t fallback) {
    uint64_t value = 0;
    bool found = false;
    if (CoreEngine::Instance().SettingUint(kClipboardAlias, key, &value,
                                           &found) &&
        found) {
        return static_cast<uint32_t>(value);
    }
    return fallback;
}

bool PolicyBool(const char* key, bool fallback) {
    uint64_t value = 0;
    bool found = false;
    if (CoreEngine::Instance().SettingUint(kClipboardAlias, key, &value,
                                           &found) &&
        found) {
        return value != 0;
    }
    return fallback;
}

// Reads the chain's clipboard settings into the host policy. Called after the
// generation loads and after a settings reload; the plugin and the host then
// agree on capture, retention and panel presentation.
void RefreshClipboardPolicy() {
    ClipboardPolicy policy;
    policy.enabled = PolicyBool("enabled", true);
    policy.paused = PolicyBool("paused", false);
    policy.capture_text = PolicyBool("capture_text", true);
    policy.capture_images = PolicyBool("capture_images", true);
    policy.capture_files = PolicyBool("capture_files", true);
    policy.source_app = PolicyBool("source_app", true);
    policy.move_to_top = PolicyBool("move_to_top", true);
    policy.fetch_url_titles = PolicyBool("fetch_url_titles", false);
    policy.tabs[0] = true;
    policy.tabs[1] = true;
    policy.tabs[2] = PolicyBool("tabs_images", true);
    policy.tabs[3] = PolicyBool("tabs_links", true);
    policy.tabs[4] = PolicyBool("tabs_files", true);
    policy.tabs[5] = PolicyBool("tabs_pinned", true);
    policy.secret_mode = PolicyText("secret_mode", "mask");
    policy.click_behavior = PolicyText("click_behavior",
                                       "copy_single_paste_double");
    policy.double_copy = PolicyText("double_copy", "none");
    // The chord is only armed when the clipboard setting enables it.
    policy.hotkey = PolicyText("hotkey", "win_v");
    policy.excluded_apps = PolicyText("excluded_apps", "");
    policy.max_items = std::max(5u, PolicyUint("max_items", 200));
    policy.retention_days = PolicyUint("retention_days", 30);
    policy.inline_chars = std::max(64u, PolicyUint("inline_chars", 2048));
    policy.max_image_mb = std::max(1u, PolicyUint("max_image_mb", 32));
    const std::string density = PolicyText("density", "standard");
    policy.density = density == "compact" ? 0u : density == "relaxed" ? 2u : 1u;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_policy = policy;
        g_policy_ready = true;
    }
    WriteLog(LogLevel::Info, "clipboard",
             "policy enabled=" + std::to_string(policy.enabled ? 1 : 0) +
                 " paused=" + std::to_string(policy.paused ? 1 : 0) +
                 " items=" + std::to_string(policy.max_items) +
                 " retention=" + std::to_string(policy.retention_days) +
                 " hotkey=[" + policy.hotkey + "] secret=[" +
                 policy.secret_mode + "] click=[" + policy.click_behavior +
                 "] density=" + std::to_string(policy.density) +
                 " tabs=" + std::to_string(policy.tabs[2] ? 1 : 0) +
                 std::to_string(policy.tabs[3] ? 1 : 0) +
                 std::to_string(policy.tabs[4] ? 1 : 0) +
                 std::to_string(policy.tabs[5] ? 1 : 0));
}

int ClipboardRows() {
    const uint32_t density = CurrentPolicy().density;
    if (density == 0) return 10;
    if (density == 2) return 6;
    return 8;
}

ClipboardStyle PanelStyle() {
    const ClipboardPolicy policy = CurrentPolicy();
    ClipboardStyle style;
    style.density = policy.density;
    style.show_source = policy.source_app;
    style.paused = policy.paused;
    for (int i = 0; i < 6; ++i) style.tabs[i] = policy.tabs[i];
    return style;
}

bool ExcludedApp(const std::string& path, const std::string& name) {
    const ClipboardPolicy policy = CurrentPolicy();
    if (policy.excluded_apps.empty()) return false;
    auto lower = [](std::string text) {
        for (char& c : text) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return text;
    };
    const std::string path_lower = lower(path);
    std::string name_lower = lower(name);
    if (name_lower.size() > 4 &&
        name_lower.compare(name_lower.size() - 4, 4, ".exe") == 0) {
        name_lower.resize(name_lower.size() - 4);
    }
    size_t start = 0;
    const std::string& list = policy.excluded_apps;
    while (start <= list.size()) {
        const size_t end = list.find('\n', start);
        std::string line = list.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        start = end == std::string::npos ? list.size() + 1 : end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                                 line.back() == '\t')) {
            line.pop_back();
        }
        size_t head = 0;
        while (head < line.size() && (line[head] == ' ' || line[head] == '\t'))
            ++head;
        line.erase(0, head);
        if (line.empty() || line[0] == '#') continue;
        line = lower(line);
        if (line.find('\\') != std::string::npos ||
            line.find('/') != std::string::npos) {
            if (path_lower == line) return true;
            if (path_lower.size() > line.size() &&
                path_lower.compare(path_lower.size() - line.size(), line.size(),
                                   line) == 0) {
                return true;
            }
        } else {
            std::string exe = line;
            if (exe.size() > 4 && exe.compare(exe.size() - 4, 4, ".exe") == 0) {
                exe.resize(exe.size() - 4);
            }
            if (exe == name_lower) return true;
        }
    }
    return false;
}

bool DarkFor(uint32_t theme) {
    if (theme == 1) return false;
    if (theme == 2) return true;
    return !SystemUsesLightTheme();
}

// The host used to compute the page itself; the engine does now, from the same
// keys, because only it renders the page arrows.
uint32_t PageAfter(uint32_t page, uint32_t vkey) {
    switch (vkey) {
        case VK_PRIOR:
        case VK_UP:
        case VK_OEM_MINUS:
        case VK_SUBTRACT:
            return page > 0 ? page - 1 : 0;
        case VK_NEXT:
        case VK_DOWN:
        case VK_OEM_PLUS:
        case VK_ADD:
            return page + 1;
        default:
            return 0;
    }
}

bool IsWideChar(wchar_t c) {
    const uint32_t v = static_cast<uint32_t>(c);
    return (v >= 0x1100 && v <= 0x115F) || (v >= 0x2E80 && v <= 0x303E) ||
           (v >= 0x3041 && v <= 0x33FF) || (v >= 0x3400 && v <= 0x4DBF) ||
           (v >= 0x4E00 && v <= 0x9FFF) || (v >= 0xA000 && v <= 0xA4CF) ||
           (v >= 0xAC00 && v <= 0xD7A3) || (v >= 0xF900 && v <= 0xFAFF) ||
           (v >= 0xFE30 && v <= 0xFE4F) || (v >= 0xFF00 && v <= 0xFF60) ||
           (v >= 0xFFE0 && v <= 0xFFE6);
}

// Rough display width in half-width cells: a CJK/full-width glyph counts as
// two, everything else as one. The strip budget is 36 cells, i.e. the width
// of nine two-character words.
uint32_t DisplayCells(const std::wstring& text) {
    uint32_t cells = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size()) {
            ++i;  // a surrogate pair is one wide glyph
            cells += 2;
        } else {
            cells += IsWideChar(c) ? 2 : 1;
        }
    }
    return cells ? cells : 1;
}

void ClearCandidates(SessionUi& ui) {
    ui.items.clear();
    ui.all_items.clear();
    ui.candidates_up = false;
    ui.page = 0;
    ui.page_start = 0;
    ui.has_next = false;
    ui.selected = 0;
}

// Cuts the visible page out of the chain's full batch. A row holds as many
// candidates as fit in its length budget; the chain's page-size setting is
// the reference count of two-character words (nine by default), so the count
// itself is never fixed. Every shown candidate must carry a selection key, so
// the row never exceeds the page-size setting (the key ceiling), and however
// long the candidates are it still shows at least four. v-mode digits are
// expression characters, so its slots are lettered a-i instead of 1-9.
void SlicePage(SessionUi& ui) {
    ui.items.clear();
    ui.page_start = 0;
    ui.has_next = false;
    const uint32_t total = static_cast<uint32_t>(ui.all_items.size());
    if (total == 0) {
        ui.page = 0;
        return;
    }
    constexpr uint32_t kMinCandidates = 4;
    const uint32_t reference = ui.page_size ? ui.page_size : 9;
    const uint32_t row_cells = reference * 4u;
    const uint32_t cap =
        reference < kMinCandidates ? kMinCandidates : reference;
    uint32_t start = 0;
    uint32_t page = 0;
    for (;;) {
        uint32_t count = 0;
        uint32_t cells = 0;
        while (start + count < total && count < cap) {
            const uint32_t width =
                DisplayCells(ui.all_items[start + count].text);
            if (!ui.vertical && count >= kMinCandidates &&
                cells + width > row_cells) {
                break;
            }
            cells += width;
            ++count;
        }
        const bool last = start + count >= total;
        if (page == ui.page || last) {
            ui.page = page;
            ui.page_start = start;
            ui.items.assign(ui.all_items.begin() + start,
                            ui.all_items.begin() + start + count);
            if (ui.show_labels) {
                const wchar_t first = IsVMode(ui.composition) ? L'a' : L'1';
                for (size_t i = 0; i < ui.items.size(); ++i) {
                    ui.items[i].label =
                        i < 9u ? std::wstring(1, static_cast<wchar_t>(first + i))
                               : std::wstring();
                }
            }
            ui.has_next = !last;
            if (ui.selected >= ui.items.size()) {
                ui.selected = ui.items.empty()
                                  ? 0
                                  : static_cast<uint32_t>(ui.items.size() - 1);
            }
            return;
        }
        start += count;
        ++page;
    }
}

// Runs `task` on the UI thread, where the layered window and D2D live.
void PostUi(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_ui_tasks.push_back(std::move(task));
    }
    if (g_wake) PostMessageW(g_wake, kEngineUiMessage, 0, 0);
}

// Registers the hotkey named by the clipboard setting. Called at startup and
// from focus changes: if Explorer released Win+V after the engine started, the
// next focus picks it up without restarting the engine.
bool RegisterClipboardHotkey() {
    if (g_clipboard_hotkey) return true;
    if (g_hotkey_off) return true;
    if (RegisterHotKey(g_wake, kClipboardHotkeyId, g_hotkey_mods, g_hotkey_vk)) {
        g_clipboard_hotkey = true;
        WriteLog(LogLevel::Info, "engine",
                 "clipboard hotkey registered mods=" +
                     std::to_string(g_hotkey_mods) +
                     " vk=" + std::to_string(g_hotkey_vk));
        return true;
    }
    WriteLog(LogLevel::Warn, "engine",
             "clipboard hotkey unavailable mods=" +
                 std::to_string(g_hotkey_mods) +
                 " vk=" + std::to_string(g_hotkey_vk) +
                 " err=" + std::to_string(GetLastError()));
    return false;
}

void EnsureClipboardHotkey() {
    PostUi([] { RegisterClipboardHotkey(); });
}

// Re-applies the hotkey after a settings reload. UI thread only.
void ApplyClipboardHotkey() {
    const ClipboardPolicy policy = CurrentPolicy();
    UINT mods = MOD_WIN;
    UINT vk = 'V';
    bool off = false;
    if (policy.hotkey == "alt_v") {
        mods = MOD_ALT;
    } else if (policy.hotkey == "ctrl_alt_v") {
        mods = MOD_CONTROL | MOD_ALT;
    } else if (policy.hotkey == "off") {
        off = true;
    }
    if (off == g_hotkey_off && mods == g_hotkey_mods && vk == g_hotkey_vk) {
        if (!off) RegisterClipboardHotkey();
        return;
    }
    if (g_clipboard_hotkey) {
        UnregisterHotKey(g_wake, kClipboardHotkeyId);
        g_clipboard_hotkey = false;
    }
    g_hotkey_mods = mods;
    g_hotkey_vk = vk;
    g_hotkey_off = off;
    if (!off) RegisterClipboardHotkey();
}

void SendTo(Client* client, const Message& message) {
    std::lock_guard<std::mutex> lock(client->write_mutex);
    WriteMessage(client->pipe, message);
}

Client* OwnerOf(SessionId session) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    const auto it = g_session_owner.find(session);
    return it == g_session_owner.end() ? nullptr : it->second;
}

// Sends the host the commands it still has to apply: only the TSF context work
// (composition, commit). Candidates and beeps are handled here.
void PushHostCommands(SessionId session, const std::vector<UiCommand>& commands) {
    if (commands.empty()) return;
    Client* owner = OwnerOf(session);
    if (!owner) return;
    Message message;
    message.kind = MsgKind::UiCommands;
    message.session = session;
    ByteWriter writer;
    EncodeCommands(writer, commands);
    message.payload = std::move(writer.data());
    SendTo(owner, message);
}

void PushModeChanged(SessionId session, bool chinese) {
    Client* owner = OwnerOf(session);
    if (!owner) return;
    Message message;
    message.kind = MsgKind::ModeChanged;
    message.session = session;
    message.flags = chinese ? 1 : 0;
    SendTo(owner, message);
}

// The engine's claim policy for one session. This is the only answer the shell
// gets to "may I claim this key"; the shell evaluates the mask and the explicit
// list mechanically and decides nothing itself.
InputState CurrentInputState(const SessionUi& ui) {
    InputState state;
    if (ui.chinese) state.flags |= kInputChinese;
    if (!ui.composition.empty()) state.flags |= kInputComposing;
    if (ui.candidates_up) state.flags |= kInputCandidates;
    if (ui.clipboard_mode) state.flags |= kInputClipboard;
    if (ui.url_mode) state.flags |= kInputStrip;
    if (ui.clipboard_mode) {
        state.claim = kKeyClassLetter | kKeyClassDigit | kKeyClassSpace |
                      kKeyClassEnter | kKeyClassEscape | kKeyClassBackspace |
                      kKeyClassDelete | kKeyClassArrow | kKeyClassHomeEnd |
                      kKeyClassTab | kKeyClassPrintable;
        // Ctrl+P pins/unpins the highlighted entry.
        state.claim_keys.push_back(InputClaimKey{'P', 2});
    } else if (ui.url_mode) {
        state.claim = kKeyClassLetter | kKeyClassDigit | kKeyClassPrintable |
                      kKeyClassSpace | kKeyClassEnter | kKeyClassEscape |
                      kKeyClassBackspace | kKeyClassDelete | kKeyClassArrow |
                      kKeyClassPaging | kKeyClassHomeEnd | kKeyClassTab;
    } else if (!ui.chinese) {
        state.claim = 0;
    } else if (!ui.composition.empty()) {
        state.claim = kKeyClassLetter | kKeyClassDigit | kKeyClassSpace |
                      kKeyClassEnter | kKeyClassEscape | kKeyClassBackspace |
                      kKeyClassDelete | kKeyClassArrow | kKeyClassPaging |
                      kKeyClassHomeEnd | kKeyClassPrintable;
    } else {
        // Idle Chinese: start a preedit or convert a mark. Space, digits and
        // Enter would only be handed back unchanged, so they stay with the app.
        state.claim = kKeyClassLetter | kKeyClassPrintable;
    }
    return state;
}

InputState InputStateFor(SessionId session) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    const auto it = g_ui.find(session);
    return it == g_ui.end() ? InputState() : CurrentInputState(it->second);
}

void PushInputState(SessionId session) {
    Client* owner = OwnerOf(session);
    if (!owner) return;
    const InputState state = InputStateFor(session);
    Message message;
    message.kind = MsgKind::InputState;
    message.session = session;
    ByteWriter writer;
    EncodeInputState(writer, state);
    message.payload = std::move(writer.data());
    SendTo(owner, message);
}

void AppendInputState(ByteWriter& writer, SessionId session) {
    EncodeInputState(writer, InputStateFor(session));
}

// Consumes the strip-driving commands, records what the window should show,
// and returns the commands the host must still apply. Any thread.
std::vector<UiCommand> ApplyCommands(SessionId session, const std::vector<UiCommand>& commands) {
    std::vector<UiCommand> host;
    std::vector<CandidateItem> items;
    std::string composition;
    bool composition_changed = false;
    bool show = false;
    bool hide = false;
    bool clip_commit = false;
    for (const UiCommand& command : commands) {
        switch (command.kind) {
            case UiKind::Candidates:
                items.clear();
                items.reserve(command.candidates.size());
                for (const UiCandidate& candidate : command.candidates) {
                    CandidateItem item;
                    item.text = ToWide(candidate.text);
                    item.comment = ToWide(candidate.comment);
                    item.label = ToWide(candidate.label);
                    ClipFields fields;
                    if (DecodeClipFields(candidate.label, &fields) &&
                        !fields["id"].empty()) {
                        item.clip = ClipMetaFrom(fields);
                        item.clip_entry = true;
                        if (!item.clip.image_file.empty() &&
                            !ClipboardAssetExists(item.clip.image_file)) {
                            item.clip.missing = true;
                        } else if (item.clip.text.empty() &&
                                   !item.clip.text_file.empty() &&
                                   !ClipboardAssetExists(item.clip.text_file)) {
                            item.clip.missing = true;
                        }
                    }
                    items.push_back(std::move(item));
                }
                show = true;
                break;
            case UiKind::HideCandidates:
                hide = true;
                break;
            case UiKind::Beep:
                MessageBeep(MB_OK);
                break;
            case UiKind::Composition:
                composition = command.text;
                composition_changed = true;
                host.push_back(command);
                break;
            case UiKind::Commit:
                composition.clear();
                composition_changed = true;
                if (IsClipboardSentinel(command.text)) {
                    ClipFields fields;
                    if (DecodeClipFields(command.text, &fields)) {
                        ExecuteClipboardEntry(session, ClipMetaFrom(fields));
                        clip_commit = true;
                    }
                } else {
                    host.push_back(command);
                }
                break;
            case UiKind::Notify:
                break;
        }
    }

    bool committed = clip_commit;
    for (const UiCommand& command : host) {
        if (command.kind == UiKind::Commit) committed = true;
    }
    bool clipboard_closed = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end()) return host;
        SessionUi& ui = it->second;
        const bool clipboard_was = ui.clipboard_mode;
        if (composition_changed) ui.composition = std::move(composition);
        // Commit and hide end the strip even when the same batch also carries
        // fresh candidates: pime-core emits a commit followed by a candidates
        // + hide pair after space/enter/digit picks.
        //
        // A commit is a pick: the shell reports the new surrounding right
        // after, which re-runs the predict chain and pops a fresh
        // prediction-only strip. Swallow the strips that follow a pick; the
        // suppression lasts until the next composition starts, and never
        // blocks the composition's own list.
        if (committed || hide || !show || items.empty() ||
            (ui.suppress_prediction && ui.composition.empty() &&
             !clipboard_was)) {
            ClearCandidates(ui);
            if (clipboard_was) {
                ui.clipboard_mode = false;
                ui.clipboard_query.clear();
                ui.clipboard_filter = 0;
                ui.clipboard_multi.clear();
                clipboard_closed = true;
            }
        } else {
            ui.all_items = std::move(items);
            for (CandidateItem& item : ui.all_items) {
                item.clip_selected =
                    !item.clip.id.empty() &&
                    ui.clipboard_multi.count(item.clip.id) != 0;
            }
            ui.show_labels =
                !ui.all_items.empty() && !ui.all_items[0].label.empty();
            ui.candidates_up = true;
            ui.selected = 0;
            ui.suppress_prediction = false;
            // A composition starting while the clipboard list was up means
            // the user typed: the list is no longer the active mode, even
            // though this batch carries the new pinyin candidates.
            if (clipboard_was && composition_changed) {
                ui.clipboard_mode = false;
                ui.clipboard_query.clear();
                ui.clipboard_filter = 0;
                ui.clipboard_multi.clear();
                clipboard_closed = true;
            }
            SlicePage(ui);
        }
        if (committed) ui.suppress_prediction = true;
    }
    if (clipboard_closed) {
        WriteLog(LogLevel::Info, "clipboard", "list closed");
    }
    if (committed) {
        // A commit always ends the composition, but the chain's parser only
        // drops its buffer on space/enter/candidate commits; a digit pick
        // leaves the raw pinyin behind and the next letter would compose on
        // top of it. Reset so the chain matches the document.
        CoreEngine::Instance().Reset(session);
    }
    PushInputState(session);
    return host;
}

void HideStrip(SessionId session) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            ClearCandidates(it->second);
            it->second.clipboard_mode = false;
            it->second.clipboard_query.clear();
            it->second.clipboard_filter = 0;
            it->second.composition.clear();
            it->second.url_mode = false;
            it->second.url_text.clear();
        }
    }
    PostUi([session] {
        if (g_shown == session) {
            g_window.Hide();
            g_shown = 0;
        }
    });
}

// Draws the strip from the session's state. UI thread only.
void Render(SessionId session, bool badge = false) {
    SessionUi ui;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end()) return;
        ui = it->second;
    }
    g_window.SetDark(DarkFor(CurrentSettings().theme));
    if (badge) {
        RECT caret = ui.caret;
        if (!caret.right && !caret.bottom) {
            POINT point{};
            GetCursorPos(&point);
            caret = RECT{point.x, point.y, point.x, point.y};
        }
        g_window.ShowModeBadge(ui.chinese, caret);
        g_shown = 0;
        return;
    }
    RECT caret = ui.caret;
    if (!caret.right && !caret.bottom) {
        POINT point{};
        GetCursorPos(&point);
        caret = RECT{point.x, point.y, point.x, point.y};
    }
    // The address in URL mode owns the strip: candidates from a stale batch
    // must not cover it.
    if (ui.url_mode) {
        g_window.ShowUrl(ui.url_text, caret);
        g_shown = session;
        return;
    }
    if (ui.clipboard_mode) {
        if (!ui.candidates_up || ui.all_items.empty()) {
            if (g_shown == session) {
                g_window.Hide();
                g_shown = 0;
            }
            return;
        }
        g_window.SetClipboardStyle(PanelStyle());
        g_window.ShowClipboard(ui.all_items, ToWide(ui.clipboard_query),
                               ui.clipboard_filter,
                               static_cast<int>(ui.selected), caret);
        g_shown = session;
        return;
    }
    if (!ui.candidates_up || ui.items.empty()) {
        if (g_shown == session) {
            g_window.Hide();
            g_shown = 0;
        }
        return;
    }
    const int selected =
        (ui.composition.empty() && !ui.clipboard_mode) ||
                IsVMode(ui.composition)
            ? -1
            : static_cast<int>(ui.selected);
    g_window.ShowCandidates(ui.items, static_cast<int>(ui.page), ui.page > 0,
                            ui.has_next, caret, selected);
    g_shown = session;
}

// The engine owns 中/英: Shift taps, the strip chip, the compartment and the
// per-app memory all land here. Leaving Chinese flushes what is buffered the
// way a desktop IME does (raw pinyin, or the address in the strip) so the
// shell only has to apply the resulting commit.
std::vector<UiCommand> ChangeMode(SessionId session, bool chinese,
                                  const RECT* badge_caret) {
    std::vector<UiCommand> commands;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end() || it->second.chinese == chinese) {
            return commands;
        }
        SessionUi& ui = it->second;
        if (!chinese) {
            if (ui.url_mode) {
                if (!ui.url_text.empty()) {
                    UiCommand command;
                    command.kind = UiKind::Commit;
                    command.text = ToUtf8(ui.url_text);
                    commands.push_back(std::move(command));
                }
                ui.url_mode = false;
                ui.url_text.clear();
            } else if (!ui.composition.empty()) {
                UiCommand command;
                command.kind = UiKind::Commit;
                command.text = ui.composition;
                commands.push_back(std::move(command));
            }
            ui.composition.clear();
            ClearCandidates(ui);
            ui.clipboard_mode = false;
            ui.clipboard_query.clear();
            ui.clipboard_filter = 0;
            ui.clipboard_multi.clear();
        }
        ui.chinese = chinese;
        if (badge_caret) ui.caret = *badge_caret;
        SaveAppMode(ToWide(ui.app), chinese);
    }
    if (!chinese) CoreEngine::Instance().Reset(session);
    PushModeChanged(session, chinese);
    PushInputState(session);
    PostUi([session] { Render(session, true); });
    return commands;
}

// A key or click resolved on the UI thread (a strip click): hand the host its
// share and redraw what is left.
void ApplyLocal(SessionId session, const KeyResult& result) {
    PushHostCommands(session, ApplyCommands(session, result.commands));
    Render(session);
}

bool IsClipboardSentinel(const std::string& text) {
    return text.rfind("\x1ePIMECLIP1", 0) == 0;
}

// Writes one history entry back to the platform clipboard. Paste additionally
// sends Ctrl+V after the panel has been asked to close.
void ExecuteClipboardEntry(SessionId session, const ClipMeta& meta) {
    if (meta.id.empty() || meta.kind.empty() || meta.kind == L"placeholder") {
        return;
    }
    WriteClipboardEntry(meta, false);
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    SendClipboardCommand(session, used);
    PostUi([] { SendPasteKey(); });
}

uint64_t NowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

SessionId ClipboardSession() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_clipboard_session;
}

// Sends one flat record to the chain's clipboard plugin (COMMAND, action 7).
KeyResult SendClipboardCommand(SessionId session, const ClipFields& fields) {
    if (!session) return {};
    return CoreEngine::Instance().Clipboard(
        session, PIME_CLIPBOARD_COMMAND, EncodeClipFields(fields, true));
}

void PinClipboardById(const std::wstring& id, bool pinned) {
    if (id.empty()) return;
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "pin";
    fields["value"] = pinned ? "1" : "0";
    fields["ids"] = ClipEscape(id);
    SendClipboardCommand(ClipboardSession(), fields);
    SetAssetPinned(id, pinned);
    SaveAssetIndex();
}

// Background URL title fetch: the plugin stores the title, the panel shows it.
void FetchClipboardTitle(const ClipMeta& meta) {
    if (meta.id.empty() || meta.url.empty()) return;
    const std::wstring id = meta.id;
    const std::wstring url = meta.url;
    std::thread([id, url] {
        const std::wstring title = FetchUrlTitle(url);
        if (title.empty()) return;
        PostUi([id, title] {
            ClipFields fields;
            fields["op"] = "set_title";
            fields["id"] = ClipEscape(id);
            fields["title"] = ClipEscape(title);
            SendClipboardCommand(ClipboardSession(), fields);
        });
    }).detach();
}

// Double Ctrl+C pins the newest entry when the setting asks for it. The hook
// is passive: it never swallows the key.
LRESULT CALLBACK CopyChordProc(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION && (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        const bool injected = (info->flags & LLKHF_INJECTED) != 0;
        const bool repeat = (lparam & 0x40000000) != 0;
        if (!injected && !repeat && info->vkCode == 'C') {
            const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                             (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
            if (ctrl && !shift && !alt && !win) {
                const uint64_t now = GetTickCount64();
                if (CurrentPolicy().double_copy == "pin" &&
                    g_last_ctrl_c_tick && now - g_last_ctrl_c_tick <= 700 &&
                    !g_last_clip_id.empty()) {
                    const std::wstring id = g_last_clip_id;
                    PostUi([id] { PinClipboardById(id, true); });
                    g_last_ctrl_c_tick = 0;
                } else {
                    g_last_ctrl_c_tick = now;
                }
            }
        }
    }
    return CallNextHookEx(g_copy_hook, code, wparam, lparam);
}

// Forwards a clipboard change to the hidden session. The plugin keeps the
// history in its store, which every session of the chain shares.
void OnClipboardUpdate() {
    if (ClipboardWriteIsOurs()) return;
    const ClipboardPolicy policy = CurrentPolicy();
    if (!policy.enabled || policy.paused) return;

    // The foreground window at copy time is the source app. Respect the
    // per-app exclusion before touching the clipboard or writing assets.
    std::wstring app;
    std::wstring app_path;
    ForegroundApp(&app, &app_path);
    if (ExcludedApp(ToUtf8(app_path), ToUtf8(app))) return;

    CaptureOptions options;
    options.capture_text = policy.capture_text;
    options.capture_images = policy.capture_images;
    options.capture_files = policy.capture_files;
    options.max_image_mb = policy.max_image_mb;
    options.inline_chars = policy.inline_chars;
    ClipMeta meta;
    std::wstring reason;
    if (!CaptureClipboard(options, &meta, &reason)) {
        if (!reason.empty() && reason != L"unsupported" && reason != L"private" &&
            reason != L"cut") {
            WriteLog(LogLevel::Debug, "clipboard", "skip: " + ToUtf8(reason));
        }
        return;
    }
    if (policy.source_app) {
        meta.app = app;
        meta.app_path = app_path;
    }
    const SessionId session = ClipboardSession();
    if (!session) return;
    ClipFields fields = ClipFieldsFrom(meta);
    fields["op"] = "add";
    CoreEngine::Instance().Clipboard(session, PIME_CLIPBOARD_UPDATE,
                                     EncodeClipFields(fields, true));
    if (policy.fetch_url_titles && meta.sub == L"url") {
        FetchClipboardTitle(meta);
    }
    g_last_clip_id = meta.id;
    g_last_copy_tick = GetTickCount64();
    CollectClipAssets(policy.max_items, policy.retention_days);
}

// The user pressed the clipboard hotkey: run the OPEN event on the session
// they are typing into and show whatever the chain returns.
void OpenClipboardList() {
    const ClipboardPolicy policy = CurrentPolicy();
    if (!policy.enabled) {
        WriteLog(LogLevel::Info, "clipboard", "open ignored (disabled)");
        return;
    }
    SessionId session = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        session = g_active_session;
        const auto it = g_ui.find(session);
        // Never open the list on top of a live composition: the keys that
        // follow belong to the pinyin buffer.
        if (it == g_ui.end() || !it->second.composition.empty()) {
            WriteLog(LogLevel::Info, "clipboard",
                     "open ignored active=" + std::to_string(session) +
                         (it == g_ui.end() ? " (no session)"
                                           : " (composing)"));
            return;
        }
        it->second.clipboard_mode = true;
        it->second.clipboard_query.clear();
        it->second.clipboard_filter = 0;
        it->second.clipboard_multi.clear();
        it->second.selected = 0;
    }
    const KeyResult result = CoreEngine::Instance().Clipboard(
        session, PIME_CLIPBOARD_OPEN, std::string());
    PushHostCommands(session, ApplyCommands(session, result.commands));
    bool up = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        up = it != g_ui.end() && it->second.clipboard_mode &&
             it->second.candidates_up && !it->second.items.empty();
    }
    if (!up) {
        // No entries: the mode must not linger, or the shell would keep
        // claiming every key for a list that is not there.
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it != g_ui.end()) {
                it->second.clipboard_mode = false;
                it->second.clipboard_query.clear();
                it->second.clipboard_filter = 0;
                ClearCandidates(it->second);
            }
        }
        PushInputState(session);
        WriteLog(LogLevel::Info, "clipboard", "open empty");
        return;
    }
    WriteLog(LogLevel::Info, "clipboard",
             "open session=" + std::to_string(session));
    PushInputState(session);
    Render(session);
}

void CloseClipboardList(SessionId session) {
    bool was_up = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end() && it->second.clipboard_mode) {
            it->second.clipboard_mode = false;
            it->second.clipboard_query.clear();
            it->second.clipboard_filter = 0;
            ClearCandidates(it->second);
            was_up = true;
        }
    }
    if (!was_up) return;
    WriteLog(LogLevel::Info, "clipboard",
             "close session=" + std::to_string(session));
    CoreEngine::Instance().Clipboard(session, PIME_CLIPBOARD_CLOSE, std::string());
    PushInputState(session);
    PostUi([session] { Render(session); });
}

// ---- clipboard panel actions ----------------------------------------------

void RunClipboardCommand(SessionId session, const ClipFields& fields) {
    const KeyResult result = SendClipboardCommand(session, fields);
    PushHostCommands(session, ApplyCommands(session, result.commands));
    Render(session);
}

bool RowMeta(SessionId session, int index, ClipMeta* meta) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    const auto it = g_ui.find(session);
    if (it == g_ui.end()) return false;
    const SessionUi& ui = it->second;
    if (index < 0 || static_cast<size_t>(index) >= ui.all_items.size()) {
        return false;
    }
    const CandidateItem& item = ui.all_items[index];
    if (!item.clip_entry || item.clip.id.empty()) return false;
    if (meta) *meta = item.clip;
    return true;
}

std::vector<ClipMeta> SelectedEntries(SessionId session, int fallback) {
    std::vector<ClipMeta> entries;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    const auto it = g_ui.find(session);
    if (it == g_ui.end()) return entries;
    const SessionUi& ui = it->second;
    if (!ui.clipboard_multi.empty()) {
        for (const CandidateItem& item : ui.all_items) {
            if (item.clip_entry &&
                ui.clipboard_multi.count(item.clip.id)) {
                entries.push_back(item.clip);
            }
        }
    }
    if (entries.empty() && fallback >= 0 &&
        static_cast<size_t>(fallback) < ui.all_items.size() &&
        ui.all_items[fallback].clip_entry) {
        entries.push_back(ui.all_items[fallback].clip);
    }
    return entries;
}

void CopyClipboardEntry(SessionId session, const ClipMeta& meta, bool plain) {
    if (plain) {
        ClipMeta text = meta;
        text.kind = L"text";
        text.html_file.clear();
        text.rtf_file.clear();
        WriteClipboardEntry(text, true);
    } else {
        WriteClipboardEntry(meta, false);
    }
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    RunClipboardCommand(session, used);
}

void PasteClipboardEntry(SessionId session, const ClipMeta& meta) {
    WriteClipboardEntry(meta, false);
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    SendClipboardCommand(session, used);
    CloseClipboardList(session);
    PostUi([] { SendPasteKey(); });
}

void DeleteClipboardEntries(SessionId session,
                            const std::vector<ClipMeta>& entries) {
    if (entries.empty()) return;
    std::wstring ids;
    for (const ClipMeta& entry : entries) {
        if (!ids.empty()) ids.push_back(L',');
        ids += entry.id;
        RemoveClipAssets(entry.id);
    }
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "delete";
    fields["ids"] = ClipEscape(ids);
    SaveAssetIndex();
    RunClipboardCommand(session, fields);
}

void PinClipboardEntries(SessionId session,
                         const std::vector<ClipMeta>& entries, bool pinned) {
    if (entries.empty()) return;
    std::wstring ids;
    for (const ClipMeta& entry : entries) {
        if (!ids.empty()) ids.push_back(L',');
        ids += entry.id;
        SetAssetPinned(entry.id, pinned);
    }
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "pin";
    fields["value"] = pinned ? "1" : "0";
    fields["ids"] = ClipEscape(ids);
    SaveAssetIndex();
    RunClipboardCommand(session, fields);
}

void ClearClipboardUnpinned(SessionId session) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            for (const CandidateItem& item : it->second.all_items) {
                if (!item.clip_entry || item.clip.pinned) continue;
                RemoveClipAssets(item.clip.id);
            }
        }
    }
    SaveAssetIndex();
    ClipFields fields;
    fields["op"] = "clear_unpinned";
    RunClipboardCommand(session, fields);
    const ClipboardPolicy policy = CurrentPolicy();
    CollectClipAssets(policy.max_items, policy.retention_days);
}

// Simple modal text prompt used by note/edit and the settings string editor.
struct PromptState {
    HWND window = nullptr;
    HWND edit = nullptr;
    bool done = false;
    bool ok = false;
    std::wstring value;
};

LRESULT CALLBACK PromptProc(HWND hwnd, UINT message, WPARAM wparam,
                            LPARAM lparam) {
    auto* state = reinterpret_cast<PromptState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        state = static_cast<PromptState*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(state));
        state->window = hwnd;
    }
    if (!state) return DefWindowProcW(hwnd, message, wparam, lparam);
    switch (message) {
        case WM_COMMAND:
            if (LOWORD(wparam) == IDOK) {
                const int length = GetWindowTextLengthW(state->edit);
                std::wstring text(static_cast<size_t>(length) + 1, L'\0');
                GetWindowTextW(state->edit, text.data(), length + 1);
                text.resize(static_cast<size_t>(length));
                state->value = std::move(text);
                state->ok = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (LOWORD(wparam) == IDCANCEL) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            state->done = true;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

bool PromptText(HWND owner, const wchar_t* title, const wchar_t* hint,
                bool multiline, std::wstring* value) {
    static std::once_flag once;
    static const wchar_t kClass[] = L"PimeClipPrompt";
    std::call_once(once, [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PromptProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
    });

    PromptState state;
    if (value) state.value = *value;
    const int edit_h = multiline ? 220 : 30;
    RECT owner_rect{0, 0, 640, 400};
    if (owner) GetWindowRect(owner, &owner_rect);
    const int width = 560;
    const int height = 110 + edit_h + (multiline ? 30 : 0);
    const int x = owner_rect.left + (owner_rect.right - owner_rect.left - width) / 2;
    const int y = owner_rect.top + (owner_rect.bottom - owner_rect.top - height) / 2;

    HWND window = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, title,
        WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, width, height, owner, nullptr,
        GetModuleHandleW(nullptr), &state);
    if (!window) return false;
    SendMessageW(window, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(title ? title : L"PIME"));

    CreateWindowExW(0, L"STATIC", hint ? hint : L"",
                    WS_CHILD | WS_VISIBLE, 16, 12, width - 32, 24, window,
                    nullptr, GetModuleHandleW(nullptr), nullptr);
    DWORD style = WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL;
    if (multiline) {
        style |= ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL;
    }
    state.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", state.value.c_str(),
                                 style, 16, 42, width - 32, edit_h, window,
                                 reinterpret_cast<HMENU>(1001),
                                 GetModuleHandleW(nullptr), nullptr);
    SendMessageW(state.edit, WM_SETFONT,
                 reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
                 TRUE);
    const int button_y = 42 + edit_h + 10;
    CreateWindowExW(0, L"BUTTON", L"确定",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                    width - 190, button_y, 80, 28, window,
                    reinterpret_cast<HMENU>(IDOK), GetModuleHandleW(nullptr),
                    nullptr);
    CreateWindowExW(0, L"BUTTON", L"取消",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP, width - 100, button_y,
                    80, 28, window, reinterpret_cast<HMENU>(IDCANCEL),
                    GetModuleHandleW(nullptr), nullptr);

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(window, SW_SHOW);
    SetFocus(state.edit);
    if (multiline) {
        SendMessageW(state.edit, EM_SETSEL, 0, -1);
    }

    MSG msg;
    while (!state.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(window, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (state.ok && value) *value = state.value;
    return state.ok;
}

void RefreshClipboardPanel(SessionId session) {
    ClipFields fields;
    fields["op"] = "refresh";
    RunClipboardCommand(session, fields);
}

void EditClipboardEntry(SessionId session, int index, const ClipMeta& meta,
                        bool note) {
    std::wstring text;
    if (note) {
        text = meta.note;
    } else {
        ReadClipText(meta, &text);
    }
    const wchar_t* title = note ? L"备注 / 搜索别名" : L"编辑条目文本";
    const wchar_t* hint = note ? L"备注会参与搜索，也显示在条目下方。"
                               : L"修改后正文和预览都会更新。";
    if (!PromptText(g_window.hwnd(), title, hint, !note, &text)) return;
    ClipFields fields;
    if (note) {
        fields["op"] = "note";
        fields["index"] = std::to_string(index);
        fields["text"] = ClipEscape(text);
        RunClipboardCommand(session, fields);
        return;
    }
    const ClipboardPolicy policy = CurrentPolicy();
    std::wstring relative = meta.text_file;
    if (relative.empty()) relative = L"payloads\\" + meta.id + L".txt";
    const std::string utf8 = ToUtf8(text);
    const std::vector<uint8_t> bytes(utf8.begin(), utf8.end());
    WriteFileBytes(ClipboardAssetPath(relative), bytes);
    fields["op"] = "edit";
    fields["index"] = std::to_string(index);
    fields["text"] = ClipEscape(
        static_cast<uint32_t>(text.size()) <= policy.inline_chars ? text
                                                                  : L"");
    fields["text_file"] = ClipEscape(relative);
    fields["preview"] = ClipEscape(ClipPreview(text, 120));
    fields["bytes"] = std::to_string(bytes.size());
    RememberAsset(meta.id, meta.time_ms, bytes.size(), meta.pinned);
    SaveAssetIndex();
    RunClipboardCommand(session, fields);
}

void ImportClipboardFiles(SessionId session) {
    std::vector<wchar_t> buffer(64 * 1024, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_window.hwnd();
    ofn.lpstrFilter = L"所有文件\0*.*\0";
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    if (!GetOpenFileNameW(&ofn)) return;
    std::vector<std::wstring> paths;
    const wchar_t* cursor = buffer.data();
    const std::wstring first = cursor;
    cursor += first.size() + 1;
    if (*cursor == L'\0') {
        paths.push_back(first);
    } else {
        while (*cursor) {
            std::wstring name = cursor;
            cursor += name.size() + 1;
            paths.push_back(PathJoin(first, name));
        }
    }
    ClipMeta meta;
    const ClipboardPolicy policy = CurrentPolicy();
    if (!CaptureFileList(paths, policy.inline_chars, &meta)) return;
    ClipFields fields = ClipFieldsFrom(meta);
    fields["op"] = "add";
    const SessionId hidden = ClipboardSession();
    if (hidden) {
        CoreEngine::Instance().Clipboard(hidden, PIME_CLIPBOARD_UPDATE,
                                         EncodeClipFields(fields, true));
    }
    RefreshClipboardPanel(session);
}

// ---- paste queue -----------------------------------------------------------

std::deque<ClipMeta> g_paste_queue;

void PasteQueueStep() {
    if (g_paste_queue.empty()) {
        KillTimer(g_wake, kPasteQueueTimer);
        return;
    }
    const ClipMeta meta = g_paste_queue.front();
    g_paste_queue.pop_front();
    WriteClipboardEntry(meta, false);
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    SendClipboardCommand(ClipboardSession(), used);
    PostUi([] { SendPasteKey(); });
    if (g_paste_queue.empty()) KillTimer(g_wake, kPasteQueueTimer);
}

void StartPasteQueue(SessionId session, std::vector<ClipMeta> entries) {
    if (entries.empty()) return;
    g_paste_queue.clear();
    for (auto& entry : entries) g_paste_queue.push_back(std::move(entry));
    CloseClipboardList(session);
    PasteQueueStep();
    SetTimer(g_wake, kPasteQueueTimer, kPasteQueueStepMs, nullptr);
}

// ---- context menus ---------------------------------------------------------

enum : UINT {
    kClipMenuPaste = 1,
    kClipMenuCopy,
    kClipMenuCopyPlain,
    kClipMenuCopyFiles,
    kClipMenuOpenLink,
    kClipMenuSaveImage,
    kClipMenuReveal,
    kClipMenuNote,
    kClipMenuEdit,
    kClipMenuPin,
    kClipMenuDelete,
    kClipMenuQueue,
    kClipMenuBatchPin,
    kClipMenuBatchDelete,
    kClipMenuBatchQueue,
    kClipMenuClearUnpinned,
    kClipMenuImport,
    kClipMenuSettings,
    kClipMenuJsonPretty,
    kClipMenuJsonMinify,
    kClipMenuUntrack,
    kClipMenuPdfLines,
};

void TransformAndCopy(const ClipMeta& meta, ClipTransform kind) {
    std::wstring text;
    if (!ReadClipText(meta, &text) || text.empty()) return;
    const std::wstring converted = TransformClipText(text, kind);
    if (converted == text) {
        MessageBeep(MB_OK);
        return;
    }
    ClipMeta plain = meta;
    plain.kind = L"text";
    plain.text = converted;
    plain.text_file.clear();
    plain.html_file.clear();
    plain.rtf_file.clear();
    WriteClipboardEntry(plain, true);
}

void ShowClipboardEntryMenu(SessionId session, int index, POINT screen) {
    ClipMeta meta;
    if (!RowMeta(session, index, &meta)) return;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.selected = static_cast<uint32_t>(index);
        }
    }
    const std::vector<ClipMeta> selected = SelectedEntries(session, index);
    const bool batch = selected.size() > 1;

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kClipMenuPaste, L"粘贴");
    AppendMenuW(menu, MF_STRING, kClipMenuCopy, L"复制");
    if (meta.kind == L"text" || meta.kind == L"rich") {
        AppendMenuW(menu, MF_STRING, kClipMenuCopyPlain, L"复制为纯文本");
    }
    if (meta.kind == L"files") {
        AppendMenuW(menu, MF_STRING, kClipMenuCopyFiles, L"复制文件路径");
        AppendMenuW(menu, MF_STRING, kClipMenuReveal, L"在资源管理器中显示");
    }
    if (!meta.url.empty()) {
        AppendMenuW(menu, MF_STRING, kClipMenuOpenLink, L"打开链接");
    }
    if (meta.kind == L"image") {
        AppendMenuW(menu, MF_STRING, kClipMenuSaveImage, L"图片另存为…");
    }
    if (meta.kind == L"text" || meta.kind == L"rich") {
        HMENU transform = CreatePopupMenu();
        AppendMenuW(transform, MF_STRING, kClipMenuJsonPretty,
                    L"JSON 格式化");
        AppendMenuW(transform, MF_STRING, kClipMenuJsonMinify,
                    L"JSON 压缩");
        AppendMenuW(transform, MF_STRING, kClipMenuUntrack,
                    L"去除链接跟踪参数");
        AppendMenuW(transform, MF_STRING, kClipMenuPdfLines,
                    L"修复 PDF 换行");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(transform),
                    L"文本转换");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kClipMenuNote, L"备注…");
    if (meta.kind == L"text" || meta.kind == L"rich" || meta.kind == L"files") {
        AppendMenuW(menu, MF_STRING, kClipMenuEdit, L"编辑文本…");
    }
    AppendMenuW(menu, MF_STRING | (meta.pinned ? MF_CHECKED : 0), kClipMenuPin,
                L"固定");
    AppendMenuW(menu, MF_STRING, kClipMenuDelete, L"删除");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (batch) {
        AppendMenuW(menu, MF_STRING, kClipMenuBatchPin,
                    (L"固定所选（" + std::to_wstring(selected.size()) + L"）")
                        .c_str());
        AppendMenuW(menu, MF_STRING, kClipMenuBatchQueue, L"依次粘贴所选");
        AppendMenuW(menu, MF_STRING, kClipMenuBatchDelete, L"删除所选");
    } else {
        AppendMenuW(menu, MF_STRING, kClipMenuQueue, L"加入连续粘贴");
    }

    const UINT command = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
        screen.x, screen.y, 0, g_window.hwnd(), nullptr);
    DestroyMenu(menu);

    switch (command) {
        case kClipMenuPaste:
            PasteClipboardEntry(session, meta);
            break;
        case kClipMenuCopy:
            CopyClipboardEntry(session, meta, false);
            break;
        case kClipMenuCopyPlain:
            CopyClipboardEntry(session, meta, true);
            break;
        case kClipMenuCopyFiles: {
            std::wstring text;
            ReadClipText(meta, &text);
            ClipMeta plain = meta;
            plain.kind = L"text";
            plain.text = text;
            plain.text_file.clear();
            plain.html_file.clear();
            plain.rtf_file.clear();
            WriteClipboardEntry(plain, true);
            break;
        }
        case kClipMenuOpenLink:
            OpenClipUrl(meta);
            break;
        case kClipMenuSaveImage:
            SaveClipImage(g_window.hwnd(), meta);
            break;
        case kClipMenuReveal:
            RevealClipInExplorer(meta);
            break;
        case kClipMenuNote:
            EditClipboardEntry(session, index, meta, true);
            break;
        case kClipMenuEdit:
            EditClipboardEntry(session, index, meta, false);
            break;
        case kClipMenuPin:
            PinClipboardEntries(session, {meta}, !meta.pinned);
            break;
        case kClipMenuDelete:
            DeleteClipboardEntries(session, {meta});
            break;
        case kClipMenuQueue:
        case kClipMenuBatchQueue:
            StartPasteQueue(session, selected);
            break;
        case kClipMenuBatchPin:
            {
                bool all_pinned = true;
                for (const ClipMeta& entry : selected) {
                    if (!entry.pinned) all_pinned = false;
                }
                PinClipboardEntries(session, selected, !all_pinned);
            }
            break;
        case kClipMenuBatchDelete:
            DeleteClipboardEntries(session, selected);
            break;
        case kClipMenuJsonPretty:
            TransformAndCopy(meta, ClipTransform::JsonPretty);
            break;
        case kClipMenuJsonMinify:
            TransformAndCopy(meta, ClipTransform::JsonMinify);
            break;
        case kClipMenuUntrack:
            TransformAndCopy(meta, ClipTransform::UntrackUrl);
            break;
        case kClipMenuPdfLines:
            TransformAndCopy(meta, ClipTransform::MergePdfLines);
            break;
        default:
            break;
    }
}

void ShowClipboardEmptyMenu(SessionId session, POINT screen) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kClipMenuImport, L"导入文件…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kClipMenuClearUnpinned, L"清空未固定条目");
    AppendMenuW(menu, MF_STRING, kClipMenuSettings, L"打开设置…");
    const UINT command = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
        screen.x, screen.y, 0, g_window.hwnd(), nullptr);
    DestroyMenu(menu);
    switch (command) {
        case kClipMenuImport:
            ImportClipboardFiles(session);
            break;
        case kClipMenuClearUnpinned:
            ClearClipboardUnpinned(session);
            break;
        case kClipMenuSettings: {
            const std::wstring exe =
                PathJoin(ModuleDirectory(nullptr), L"pime.exe");
            ShellExecuteW(nullptr, L"open", exe.c_str(), L"--pime", nullptr,
                          SW_SHOWNORMAL);
            break;
        }
        default:
            break;
    }
}

struct EngineUi final : CandidateWindow::Delegate {
    void OnCandidatePicked(int slot) override {
        if (!g_shown || slot < 0) return;
        const SessionId session = g_shown;
        uint32_t index = 0;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end()) return;
            const SessionUi& ui = it->second;
            if (static_cast<size_t>(slot) >= ui.items.size()) return;
            index = ui.page_start + static_cast<uint32_t>(slot);
        }
        ApplyLocal(session, CoreEngine::Instance().Select(session, index));
    }
    void OnPageRequested(int direction) override {
        if (!g_shown || direction == 0) return;
        const SessionId session = g_shown;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            SessionUi& ui = g_ui[session];
            ui.page = PageAfter(ui.page, direction < 0 ? VK_PRIOR : VK_NEXT);
        }
        KeyEvent event;
        event.keycode = direction < 0 ? VK_PRIOR : VK_NEXT;
        event.action = PIME_KEY_DOWN;
        ApplyLocal(session, CoreEngine::Instance().Key(session, event));
    }
    void OnModeToggled() override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        bool chinese = false;
        RECT caret{};
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end()) return;
            chinese = !it->second.chinese;
            caret = it->second.caret;
        }
        g_window.Hide();
        g_shown = 0;
        const std::vector<UiCommand> commands =
            ChangeMode(session, chinese, &caret);
        if (!commands.empty()) PushHostCommands(session, commands);
    }

    // Clipboard panel clicks.
    void OnClipboardPicked(int index) override {
        if (!g_shown) return;
        ClipMeta meta;
        if (!RowMeta(g_shown, index, &meta)) {
            CloseClipboardList(g_shown);
            return;
        }
        PasteClipboardEntry(g_shown, meta);
    }
    void OnClipboardClicked(int index, bool ctrl, bool shift,
                            bool double_click) override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        ClipMeta meta;
        if (!RowMeta(session, index, &meta)) {
            CloseClipboardList(session);
            return;
        }
        if (ctrl) {
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(session);
                if (it != g_ui.end()) {
                    std::set<std::wstring>& multi =
                        it->second.clipboard_multi;
                    if (multi.count(meta.id)) {
                        multi.erase(meta.id);
                    } else {
                        multi.insert(meta.id);
                    }
                    it->second.selected = static_cast<uint32_t>(index);
                }
            }
            Render(session);
            return;
        }
        const ClipboardPolicy policy = CurrentPolicy();
        bool paste = false;
        if (policy.click_behavior == "paste_single") {
            paste = true;
        } else if (policy.click_behavior == "copy_single_paste_double") {
            paste = double_click;
        } else if (policy.click_behavior == "copy_double") {
            if (!double_click) {
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    const auto it = g_ui.find(session);
                    if (it != g_ui.end()) {
                        it->second.selected = static_cast<uint32_t>(index);
                    }
                }
                Render(session);
                return;
            }
        }
        if (paste) {
            if (shift) {
                ClipMeta plain = meta;
                plain.kind = L"text";
                plain.html_file.clear();
                plain.rtf_file.clear();
                WriteClipboardEntry(plain, true);
                CloseClipboardList(session);
                PostUi([] { SendPasteKey(); });
            } else {
                PasteClipboardEntry(session, meta);
            }
        } else {
            CopyClipboardEntry(session, meta, shift);
        }
    }
    void OnClipboardContext(int index, POINT screen) override {
        if (!g_shown) return;
        ShowClipboardEntryMenu(g_shown, index, screen);
    }
    void OnClipboardContextEmpty(POINT screen) override {
        if (!g_shown) return;
        ShowClipboardEmptyMenu(g_shown, screen);
    }
    void OnClipboardFilesDropped(
        const std::vector<std::wstring>& paths) override {
        if (!g_shown || paths.empty()) return;
        ClipMeta meta;
        const ClipboardPolicy policy = CurrentPolicy();
        if (!CaptureFileList(paths, policy.inline_chars, &meta)) return;
        ClipFields fields = ClipFieldsFrom(meta);
        fields["op"] = "add";
        const SessionId hidden = ClipboardSession();
        if (hidden) {
            CoreEngine::Instance().Clipboard(hidden, PIME_CLIPBOARD_UPDATE,
                                             EncodeClipFields(fields, true));
        }
        RefreshClipboardPanel(g_shown);
    }
    void OnClipboardPin(int index) override {
        if (!g_shown) return;
        ClipMeta meta;
        if (!RowMeta(g_shown, index, &meta)) return;
        PinClipboardEntries(g_shown, {meta}, !meta.pinned);
    }
    void OnClipboardDelete(int index) override {
        if (!g_shown) return;
        ClipMeta meta;
        if (!RowMeta(g_shown, index, &meta)) return;
        DeleteClipboardEntries(g_shown, {meta});
    }
    void OnClipboardFilter(int filter) override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        const ClipboardPolicy policy = CurrentPolicy();
        if (filter < 0 || filter > 5 || !policy.tabs[filter]) return;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it != g_ui.end()) {
                it->second.clipboard_filter = static_cast<uint32_t>(filter);
                it->second.selected = 0;
            }
        }
        ApplyLocal(session, CoreEngine::Instance().ClipboardAction(
                                session, PIME_CLIPBOARD_FILTER, 0, filter));
    }
    void OnClipboardScrolled(int rows) override {
        if (!g_shown || rows == 0) return;
        const SessionId session = g_shown;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end() || !it->second.clipboard_mode) return;
            SessionUi& ui = it->second;
            const int total = static_cast<int>(ui.all_items.size());
            if (total == 0) return;
            const int selected = std::clamp(static_cast<int>(ui.selected) + rows,
                                            0, total - 1);
            if (selected == static_cast<int>(ui.selected)) return;
            ui.selected = static_cast<uint32_t>(selected);
        }
        Render(session);
    }
    void OnClipboardClose() override {
        if (!g_shown) return;
        CloseClipboardList(g_shown);
    }
};

EngineUi g_ui_delegate;

void DrainUi() {
    std::deque<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        tasks.swap(g_ui_tasks);
    }
    for (auto& task : tasks) task();
}

Message Reply(MsgKind kind, const Message& request) {
    Message reply;
    reply.kind = kind;
    reply.seq = request.seq;
    reply.session = request.session;
    return reply;
}

// Every key reply carries the commands the shell must apply and the engine's
// current claim policy, so the next OnTestKeyDown is answered without the
// shell making any assumption of its own.
void SendKeyReply(Client* client, SessionId session, const Message& request,
                  bool handled, const std::vector<UiCommand>& commands) {
    Message reply = Reply(MsgKind::KeyReply, request);
    reply.flags = handled ? 1 : 0;
    ByteWriter writer;
    EncodeCommands(writer, commands);
    AppendInputState(writer, session);
    reply.payload = std::move(writer.data());
    SendTo(client, reply);
}

// Re-reads HKCU here, outside any packaged host's virtualization, and caches
// the result: the shell has no other way to see real settings.
Message HelloReply(const Message& request) {
    Message reply = Reply(MsgKind::HelloReply, request);
    const Settings settings = LoadSettings();
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_settings = settings;
        const uint32_t page_size = CoreEngine::Instance().page_size();
        for (auto& entry : g_ui) {
            entry.second.page_size = page_size;
            entry.second.vertical = settings.candidate_vertical != 0;
            if (entry.second.candidates_up) SlicePage(entry.second);
        }
    }
    ByteWriter writer;
    writer.Str(ToUtf8(CoreEngine::Instance().version()));
    EncodeSettings(writer, settings);
    reply.payload = std::move(writer.data());
    // The strip lives on the UI thread; restyle and redraw there.
    PostUi([vertical = settings.candidate_vertical != 0,
            font = settings.candidate_font] {
        g_window.SetStyle(vertical, font);
        if (g_shown) Render(g_shown);
    });
    return reply;
}

void DrainSessions() {
    std::vector<SessionId> ids;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        for (const auto& entry : g_ui) ids.push_back(entry.first);
    }
    for (SessionId id : ids) {
        std::vector<UiCommand> commands;
        if (!CoreEngine::Instance().TakeAsync(id, &commands) || commands.empty()) continue;
        PushHostCommands(id, ApplyCommands(id, commands));
        PostUi([id] { Render(id); });
    }
}

LRESULT CALLBACK WakeProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == kEngineWakeMessage) {
        DrainSessions();
        return 0;
    }
    if (msg == kEngineUiMessage) {
        DrainUi();
        return 0;
    }
    if (msg == WM_HOTKEY && static_cast<int>(wparam) == kClipboardHotkeyId) {
        OpenClipboardList();
        return 0;
    }
    if (msg == WM_TIMER && wparam == kPasteQueueTimer) {
        PasteQueueStep();
        return 0;
    }
    if (msg == WM_CLIPBOARDUPDATE) {
        OnClipboardUpdate();
        return 0;
    }
    if (msg == kEngineQuitMessage) {
        WriteLog(LogLevel::Info, "engine", "shutting down for update");
        KillTimer(hwnd, kPasteQueueTimer);
        if (g_copy_hook) {
            UnhookWindowsHookEx(g_copy_hook);
            g_copy_hook = nullptr;
        }
        if (g_clipboard_hotkey) {
            UnregisterHotKey(hwnd, kClipboardHotkeyId);
            g_clipboard_hotkey = false;
        }
        RemoveClipboardFormatListener(hwnd);
        g_window.Hide();
        g_shown = 0;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void HandleMessage(Client* client, const Message& request) {
    ByteReader reader(request.payload.data(), request.payload.size());
    switch (request.kind) {
        case MsgKind::Hello:
            SendTo(client, HelloReply(request));
            return;
        case MsgKind::OpenSession: {
            std::string app;
            uint32_t field_type = 0, host_caps = 0, page_size = 0;
            if (!reader.Str(&app) || !reader.U32(&field_type) ||
                !reader.U32(&host_caps) || !reader.U32(&page_size)) {
                return;
            }
            const SessionId id = CoreEngine::Instance().OpenSession(
                g_wake, ToWide(app), field_type, host_caps, page_size);
            const bool chinese =
                LoadAppMode(ToWide(app), CoreEngine::Instance().default_chinese());
            WriteLog(LogLevel::Info, "ipc",
                     "open session " + std::to_string(id) + " page=" +
                         std::to_string(page_size) + " chinese=" +
                         std::to_string(chinese ? 1 : 0));
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_session_owner[id] = client;
                SessionUi ui;
                ui.app = app;
                ui.chinese = chinese;
                ui.page_size =
                    page_size ? page_size : CoreEngine::Instance().page_size();
                ui.vertical = g_settings.candidate_vertical != 0;
                g_ui[id] = std::move(ui);
            }
            Message reply = Reply(MsgKind::OpenSessionReply, request);
            reply.session = id;
            reply.flags = id ? 1 : 0;
            ByteWriter state;
            EncodeInputState(state, InputStateFor(id));
            reply.payload = std::move(state.data());
            SendTo(client, reply);
            return;
        }
        case MsgKind::CloseSession: {
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_session_owner.erase(request.session);
                g_ui.erase(request.session);
                if (g_active_session == request.session) g_active_session = 0;
                if (g_clipboard_session == request.session) g_clipboard_session = 0;
            }
            CoreEngine::Instance().CloseSession(request.session);
            PostUi([session = request.session] {
                if (g_shown == session) {
                    g_window.Hide();
                    g_shown = 0;
                }
            });
            return;
        }
        case MsgKind::Key: {
            KeyEvent event;
            std::string before;
            std::string after;
            if (!reader.U32(&event.keycode) || !reader.U32(&event.modifiers) ||
                !reader.U32(&event.action) || !reader.Str(&event.text) ||
                !reader.Str(&before) || !reader.Str(&after)) {
                return;
            }
            // Left/right step the highlight through the visible page and roll
            // over to the neighbouring page at either edge. Up/down are just
            // the page keys. Space and a number pick the slot, which the
            // engine turns into an absolute index because the page is cut
            // here, not by the format plugin.
            bool handled_locally = false;
            bool pick = false;
            bool clipboard_search = false;
            bool clipboard_close = false;
            bool clipboard_pick = false;
            bool clipboard_command = false;
            uint32_t clipboard_pick_index = 0;
            uint32_t clipboard_command_action = 0;
            uint32_t clipboard_command_index = 0;
            uint32_t clipboard_filter_value = 0;
            std::string search_query;
            uint32_t pick_index = 0;
            int page_step = 0;       // left/right rolled over a page edge
            bool page_last = false;  // rolling back selects the previous tail
            uint32_t old_start = 0;
            bool toggle_mode = false;
            bool toggle_target = false;
            bool url_consumed = false;  // the URL branch decided this key
            bool url_commit = false;
            std::wstring url_commit_text;
            bool url_started = false;
            bool shift_commit = false;
            std::wstring shift_commit_text;
            bool mark_key = false;
            bool mark_had_composition = false;
            bool literal = false;
            std::vector<UiCommand> local_commands;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_active_session = request.session;
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    SessionUi& ui = it->second;
                    const bool composing = !ui.composition.empty();
                    const bool v_mode = composing && IsVMode(ui.composition);
                    // A clipboard list behaves like a composition for paging
                    // and picking, even though the preedit is empty.
                    const bool list_up = (composing || ui.clipboard_mode) &&
                                         ui.candidates_up && !ui.items.empty() &&
                                         !v_mode;
                    old_start = ui.page_start;
                    int digit = 0;
                    if (event.text.size() == 1 && event.text[0] >= '1' &&
                        event.text[0] <= '9') {
                        digit = event.text[0] - '0';
                    } else if (event.keycode >= VK_NUMPAD1 &&
                               event.keycode <= VK_NUMPAD9) {
                        digit = static_cast<int>(event.keycode - VK_NUMPAD1) + 1;
                    }

                    // Shift tap: the shell reports only the mechanical fact
                    // that another key was pressed while Shift was held; the
                    // gesture decision lives here.
                    if (event.keycode == VK_SHIFT &&
                        event.action == PIME_KEY_UP) {
                        const bool plain = (event.modifiers & ~1u) == 0;
                        if (plain && !(request.flags & kKeyFlagShiftUsed) &&
                            !ui.clipboard_mode && !ui.url_mode) {
                            toggle_mode = true;
                            toggle_target = !ui.chinese;
                        }
                        handled_locally = true;
                    }

                    // The address lives in the strip: keys edit it there until
                    // one that cannot be part of it commits it and passes on
                    // to the app.
                    if (!handled_locally && ui.url_mode) {
                        handled_locally = true;
                        url_consumed = true;
                        if (event.keycode == VK_ESCAPE) {
                            ui.url_mode = false;
                            ui.url_text.clear();
                        } else if (event.keycode == VK_BACK) {
                            PopWide(&ui.url_text);
                            if (ui.url_text.empty()) ui.url_mode = false;
                        } else if (!IsEditingKeyCode(event.keycode) &&
                                   !event.text.empty() &&
                                   static_cast<unsigned char>(event.text[0]) >=
                                       0x20) {
                            ui.url_text += ToWide(event.text);
                        } else {
                            url_commit = true;
                            url_commit_text = ui.url_text;
                            ui.url_mode = false;
                            ui.url_text.clear();
                            handled_locally = false;  // the key reaches the app
                        }
                    }

                    // Uncommitted pinyin followed by "." (or a scheme name
                    // followed by ":") is an address, not a sentence. Nothing
                    // was picked yet, so the text moves into the strip.
                    if (!url_consumed && !handled_locally &&
                        !ui.clipboard_mode && !ui.composition.empty() &&
                        !IsVMode(ui.composition) &&
                        event.text.size() == 1) {
                        const char first = event.text[0];
                        const bool dot = first == '.';
                        const bool scheme =
                            first == ':' &&
                            (ui.composition == "http" ||
                             ui.composition == "https" ||
                             ui.composition == "ftp" ||
                             ui.composition == "ftps" ||
                             ui.composition == "file");
                        if (dot || scheme) {
                            ui.url_text =
                                ToWide(ui.composition) + ToWide(event.text);
                            ui.url_mode = true;
                            ui.composition.clear();
                            ClearCandidates(ui);
                            url_started = true;
                            handled_locally = true;
                        }
                    }

                    // Shift+letter finishes the preedit as raw pinyin and
                    // types the letter itself, so "Zhang" is never parsed as
                    // the syllable "zhang".
                    if (!url_consumed && !handled_locally && ui.chinese &&
                        (event.modifiers & 1) && IsAsciiLetter(event.text)) {
                        std::wstring letter = ToWide(event.text);
                        if (letter[0] >= L'a' && letter[0] <= L'z')
                            letter[0] = static_cast<wchar_t>(letter[0] - L'a' +
                                                            L'A');
                        shift_commit_text = ToWide(ui.composition) + letter;
                        shift_commit = true;
                        ui.composition.clear();
                        ClearCandidates(ui);
                        handled_locally = true;
                    }

                    // The clipboard list is type-to-filter: letters and
                    // punctuation edit the query, Backspace removes a scalar,
                    // Esc clears the query first and closes on the next press.
                    // Digits, space and Enter stay selection keys.
                    if (ui.clipboard_mode && ui.candidates_up) {
                        const int total = static_cast<int>(ui.all_items.size());
                        const int rows =
                            std::max(1, std::min(total, ClipboardRows()));
                        const int max_first = std::max(0, total - rows);
                        int first = static_cast<int>(ui.selected) - rows + 1;
                        first = std::clamp(first, 0, max_first);
                        if (event.keycode == VK_ESCAPE) {
                            if (!ui.clipboard_query.empty()) {
                                ui.clipboard_query.clear();
                                ui.page = 0;
                                clipboard_search = true;
                            } else {
                                clipboard_close = true;
                            }
                            handled_locally = true;
                        } else if (event.keycode == VK_BACK) {
                            if (!ui.clipboard_query.empty()) {
                                PopUtf8(&ui.clipboard_query);
                                ui.page = 0;
                                clipboard_search = true;
                            }
                            handled_locally = true;
                        } else if ((event.modifiers & 2) && event.keycode == 'P') {
                            clipboard_command = true;
                            clipboard_command_action = PIME_CLIPBOARD_PIN;
                            clipboard_command_index =
                                static_cast<uint32_t>(ui.selected);
                            handled_locally = true;
                        } else if (event.keycode == VK_DELETE) {
                            clipboard_command = true;
                            clipboard_command_action = PIME_CLIPBOARD_DELETE;
                            clipboard_command_index =
                                static_cast<uint32_t>(ui.selected);
                            handled_locally = true;
                        } else if (event.keycode == VK_UP ||
                                   event.keycode == VK_DOWN) {
                            if (event.keycode == VK_UP && ui.selected > 0) {
                                --ui.selected;
                            } else if (event.keycode == VK_DOWN &&
                                       ui.selected + 1 <
                                           static_cast<uint32_t>(total)) {
                                ++ui.selected;
                            }
                            handled_locally = true;
                        } else if (event.keycode == VK_LEFT ||
                                   event.keycode == VK_RIGHT) {
                            const ClipboardPolicy policy = CurrentPolicy();
                            const int direction =
                                event.keycode == VK_LEFT ? -1 : 1;
                            int next = static_cast<int>(ui.clipboard_filter);
                            for (int step = 0; step < 6; ++step) {
                                next = (next + direction + 6) % 6;
                                if (policy.tabs[next]) break;
                            }
                            ui.clipboard_filter = static_cast<uint32_t>(next);
                            ui.selected = 0;
                            clipboard_command = true;
                            clipboard_command_action = PIME_CLIPBOARD_FILTER;
                            clipboard_filter_value = ui.clipboard_filter;
                            handled_locally = true;
                        } else if (event.keycode == VK_RETURN ||
                                   event.keycode == VK_SPACE) {
                            clipboard_pick = true;
                            clipboard_pick_index = ui.selected;
                            handled_locally = true;
                        } else if (digit > 0) {
                            const int slot = first + digit - 1;
                            if (slot >= 0 && slot < total) {
                                clipboard_pick = true;
                                clipboard_pick_index =
                                    static_cast<uint32_t>(slot);
                            }
                            handled_locally = true;
                        } else if (!event.text.empty()) {
                            ui.clipboard_query += event.text;
                            ui.page = 0;
                            clipboard_search = true;
                            handled_locally = true;
                        }
                        search_query = ui.clipboard_query;
                    }
                    if (!handled_locally) {
                        if (list_up && (event.keycode == VK_LEFT ||
                                        event.keycode == VK_RIGHT)) {
                            const bool forward = event.keycode == VK_RIGHT;
                            if (forward && ui.selected + 1 < ui.items.size()) {
                                ++ui.selected;
                                handled_locally = true;
                            } else if (!forward && ui.selected > 0) {
                                --ui.selected;
                                handled_locally = true;
                            } else if (forward || ui.page > 0) {
                                page_step = forward ? 1 : -1;
                                ui.page = static_cast<uint32_t>(
                                    static_cast<int>(ui.page) + page_step);
                                page_last = !forward;
                            } else {
                                handled_locally = true;  // first slot, first page
                            }
                        } else if (event.keycode == VK_RETURN &&
                                   ui.clipboard_mode && list_up) {
                            // Enter picks the highlighted clipboard entry; the
                            // shell forwards it here instead of committing an
                            // empty composition.
                            pick = true;
                            pick_index = ui.page_start + ui.selected;
                        } else if (event.keycode == VK_SPACE && list_up) {
                            pick = true;
                            pick_index = ui.page_start + ui.selected;
                        } else if (list_up && digit > 0) {
                            const uint32_t slot = static_cast<uint32_t>(digit) - 1;
                            if (slot < ui.items.size()) {
                                pick = true;
                                pick_index = ui.page_start + slot;
                            } else {
                                handled_locally = true;  // no such slot on this page
                            }
                        } else if (v_mode && ui.candidates_up &&
                                   !ui.items.empty() && event.text.size() == 1 &&
                                   event.text[0] >= 'a' && event.text[0] <= 'i') {
                            // v-mode uses digits for the expression, so its slots
                            // are picked with the letters they are labelled with.
                            const uint32_t slot =
                                static_cast<uint32_t>(event.text[0] - 'a');
                            if (slot < ui.items.size()) {
                                pick = true;
                                pick_index = ui.page_start + slot;
                            } else {
                                handled_locally = true;  // no such slot
                            }
                        } else {
                            ui.page = PageAfter(ui.page, event.keycode);
                        }
                    }
                    // A mark first commits whatever preedit is up, then asks the
                    // punctuation plugin to convert it; a declined mark falls
                    // back to its raw character at the call site below.
                    if (!handled_locally && IsMarkText(ui, event)) {
                        mark_key = true;
                        mark_had_composition =
                            !ui.composition.empty() || ui.candidates_up;
                    }
                    // A key typed while a preedit exists is raw input to the
                    // chain: the punctuation plugin must not rewrite it.
                    literal = !ui.composition.empty() && !ui.clipboard_mode &&
                              !ui.url_mode;
                }
            }
            // Engine-owned modes answer before the chain.
            if (toggle_mode) {
                const std::vector<UiCommand> commands =
                    ChangeMode(request.session, toggle_target, nullptr);
                SendKeyReply(client, request.session, request, true, commands);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (url_consumed) {
                if (url_commit) {
                    UiCommand commit;
                    commit.kind = UiKind::Commit;
                    commit.text = ToUtf8(url_commit_text);
                    local_commands.push_back(std::move(commit));
                    CoreEngine::Instance().Reset(request.session);
                    // The terminator key was not ours: apply the commit, then
                    // let the key itself reach the app (Enter, Space, ...).
                    SendKeyReply(client, request.session, request, false,
                                 local_commands);
                } else {
                    SendKeyReply(client, request.session, request, true, {});
                }
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (url_started) {
                UiCommand clear;
                clear.kind = UiKind::Composition;
                local_commands.push_back(std::move(clear));
                UiCommand hide;
                hide.kind = UiKind::HideCandidates;
                local_commands.push_back(std::move(hide));
                CoreEngine::Instance().Reset(request.session);
                SendKeyReply(client, request.session, request, true,
                             local_commands);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (shift_commit) {
                UiCommand commit;
                commit.kind = UiKind::Commit;
                commit.text = ToUtf8(shift_commit_text);
                local_commands.push_back(std::move(commit));
                CoreEngine::Instance().Reset(request.session);
                SendKeyReply(client, request.session, request, true,
                             local_commands);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (mark_key) {
                std::vector<UiCommand> commands;
                // Commits in one batch would overwrite each other in the
                // shell, so the word about to be finished and the mark are
                // merged into a single commit in the right order.
                std::string prefix;
                // Finish the preedit first, the way a desktop IME does: the
                // punctuation lands after the word being typed.
                if (mark_had_composition) {
                    KeyEvent space;
                    space.keycode = VK_SPACE;
                    space.action = PIME_KEY_DOWN;
                    const KeyResult commit =
                        CoreEngine::Instance().Key(request.session, space);
                    const std::vector<UiCommand> applied =
                        ApplyCommands(request.session, commit.commands);
                    for (const UiCommand& command : applied) {
                        if (command.kind == UiKind::Commit) {
                            prefix += command.text;
                        } else {
                            commands.push_back(command);
                        }
                    }
                }
                // The word about to be finished is not in the shell's surrounding
                // hint yet; add it so smart punctuation sees the real context.
                const std::string hint = prefix.empty() ? before : prefix + before;
                const KeyResult result = CoreEngine::Instance().Key(
                    request.session, event, hint, after, false);
                std::string converted;
                for (const UiCommand& command : result.commands) {
                    if (command.kind == UiKind::Commit) converted = command.text;
                }
                const std::vector<UiCommand> applied =
                    ApplyCommands(request.session, result.commands);
                for (const UiCommand& command : applied) {
                    if (command.kind != UiKind::Commit) {
                        commands.push_back(command);
                    }
                }
                UiCommand out;
                out.kind = UiKind::Commit;
                if (!converted.empty()) {
                    out.text = prefix + converted;
                } else {
                    // The chain echoed the mark into its buffer instead of
                    // converting it: drop that copy and type the raw character.
                    CoreEngine::Instance().Reset(request.session);
                    {
                        std::lock_guard<std::mutex> lock(g_state_mutex);
                        const auto it = g_ui.find(request.session);
                        if (it != g_ui.end()) {
                            ClearCandidates(it->second);
                            it->second.composition.clear();
                        }
                    }
                    PushInputState(request.session);
                    out.text = prefix + event.text;
                }
                commands.push_back(std::move(out));
                SendKeyReply(client, request.session, request, true, commands);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (clipboard_close) CloseClipboardList(request.session);
            if (clipboard_search) {
                const KeyResult result = CoreEngine::Instance().Clipboard(
                    request.session, PIME_CLIPBOARD_SEARCH, search_query);
                const std::vector<UiCommand> host =
                    ApplyCommands(request.session, result.commands);
                size_t shown = 0;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    const auto it = g_ui.find(request.session);
                    if (it != g_ui.end()) shown = it->second.items.size();
                }
                WriteLog(LogLevel::Info, "clipboard",
                         "search len=" + std::to_string(search_query.size()) +
                             " shown=" + std::to_string(shown));
                SendKeyReply(client, request.session, request, result.handled,
                             host);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (clipboard_pick) {
                const KeyResult result =
                    CoreEngine::Instance().Select(request.session,
                                                  clipboard_pick_index);
                const std::vector<UiCommand> host =
                    ApplyCommands(request.session, result.commands);
                SendKeyReply(client, request.session, request, result.handled,
                             host);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (clipboard_command) {
                if (clipboard_command_action == PIME_CLIPBOARD_PIN ||
                    clipboard_command_action == PIME_CLIPBOARD_DELETE) {
                    ClipMeta meta;
                    if (RowMeta(request.session, static_cast<int>(
                                                     clipboard_command_index),
                                &meta)) {
                        if (clipboard_command_action == PIME_CLIPBOARD_PIN) {
                            PinClipboardEntries(request.session, {meta},
                                                !meta.pinned);
                        } else {
                            DeleteClipboardEntries(request.session, {meta});
                        }
                    }
                    SendKeyReply(client, request.session, request, true, {});
                    return;
                }
                const KeyResult result = CoreEngine::Instance().ClipboardAction(
                    request.session, clipboard_command_action,
                    clipboard_command_index, clipboard_filter_value);
                const std::vector<UiCommand> host =
                    ApplyCommands(request.session, result.commands);
                SendKeyReply(client, request.session, request, result.handled,
                             host);
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (handled_locally) {
                SendKeyReply(client, request.session, request, true, {});
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (pick) {
                WriteLog(LogLevel::Info, "clipboard",
                         "pick index=" + std::to_string(pick_index));
            }
            KeyEvent page_event;
            page_event.keycode = page_step > 0 ? VK_NEXT : VK_PRIOR;
            page_event.action = PIME_KEY_DOWN;
            const KeyResult result =
                page_step != 0
                    ? CoreEngine::Instance().Key(request.session, page_event)
                : pick ? CoreEngine::Instance().Select(request.session, pick_index)
                       : CoreEngine::Instance().Key(
                             request.session, event, before, after, literal);
            const std::vector<UiCommand> host = ApplyCommands(request.session, result.commands);
            if (page_step != 0) {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end() && it->second.candidates_up &&
                    !it->second.items.empty()) {
                    SessionUi& ui = it->second;
                    // Rolling back lands on the previous page's tail. If a
                    // forward roll found no next page, stay on the last slot.
                    if (page_last || ui.page_start == old_start) {
                        ui.selected = static_cast<uint32_t>(ui.items.size() - 1);
                    }
                }
            }
            SendKeyReply(client, request.session, request, result.handled, host);
            PostUi([session = request.session] { Render(session); });
            return;
        }
        case MsgKind::Select: {
            uint32_t index = 0;
            if (!reader.U32(&index)) return;
            const KeyResult result = CoreEngine::Instance().Select(request.session, index);
            const std::vector<UiCommand> host = ApplyCommands(request.session, result.commands);
            SendKeyReply(client, request.session, request, result.handled, host);
            PostUi([session = request.session] { Render(session); });
            return;
        }
        case MsgKind::CaretRect: {
            RECT caret{};
            if (!ReadCaret(reader, &caret)) return;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it == g_ui.end()) return;
                it->second.caret = caret;
            }
            PostUi([session = request.session] { Render(session); });
            return;
        }
        case MsgKind::HideCandidates: {
            HideStrip(request.session);
            return;
        }
        case MsgKind::Focus: {
            const bool focused = request.flags != 0;
            CoreEngine::Instance().Focus(request.session, focused);
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                if (focused) {
                    g_active_session = request.session;
                } else if (g_active_session == request.session) {
                    g_active_session = 0;
                }
            }
            std::vector<UiCommand> commands;
            if (!focused) {
                // A global hotkey must not leave the list floating over an app
                // that no longer owns the input focus.
                CloseClipboardList(request.session);
                // A half-typed address would be lost with the strip; hand the
                // shell its commit so this reply can carry it out while the
                // document is still reachable.
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    const auto it = g_ui.find(request.session);
                    if (it != g_ui.end()) {
                        SessionUi& ui = it->second;
                        if (ui.url_mode && !ui.url_text.empty()) {
                            UiCommand commit;
                            commit.kind = UiKind::Commit;
                            commit.text = ToUtf8(ui.url_text);
                            commands.push_back(std::move(commit));
                        }
                        ui.url_mode = false;
                        ui.url_text.clear();
                        ui.composition.clear();
                        ClearCandidates(ui);
                        ui.clipboard_mode = false;
                        ui.clipboard_query.clear();
                        ui.clipboard_filter = 0;
                        ui.clipboard_multi.clear();
                    }
                }
                CoreEngine::Instance().Reset(request.session);
                PostUi([session = request.session] {
                    if (g_shown == session) {
                        g_window.Hide();
                        g_shown = 0;
                    }
                });
            } else {
                EnsureClipboardHotkey();
            }
            Message reply = Reply(MsgKind::FocusReply, request);
            reply.flags = 1;
            ByteWriter writer;
            EncodeCommands(writer, commands);
            AppendInputState(writer, request.session);
            reply.payload = std::move(writer.data());
            SendTo(client, reply);
            return;
        }
        case MsgKind::Reset: {
            CoreEngine::Instance().Reset(request.session);
            // The chain dropped its buffer, so no preedit is left to select in.
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    it->second.selected = 0;
                    it->second.composition.clear();
                    it->second.clipboard_mode = false;
                    it->second.clipboard_query.clear();
                    it->second.clipboard_filter = 0;
                }
            }
            PushInputState(request.session);
            return;
        }
        case MsgKind::UpdateContext: {
            std::string app;
            uint32_t field_type = 0, host_caps = 0;
            if (!reader.Str(&app) || !reader.U32(&field_type) || !reader.U32(&host_caps)) {
                return;
            }
            CoreEngine::Instance().UpdateContext(request.session, ToWide(app), field_type,
                                                 host_caps);
            return;
        }
        case MsgKind::Surrounding: {
            // The shell reports the text around the caret after an edit. It is
            // a push, not a request: whatever the predict plugins emit drives
            // the strip here.
            std::string before, after;
            if (!reader.Str(&before) || !reader.Str(&after)) return;
            {
                // An address owns the strip; prediction must not cover it.
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end() && it->second.url_mode) return;
            }
            const KeyResult result =
                CoreEngine::Instance().Surrounding(request.session, before, after);
            PushHostCommands(request.session,
                             ApplyCommands(request.session, result.commands));
            PostUi([session = request.session] { Render(session); });
            return;
        }
        case MsgKind::ReloadSettings: {
            // An empty chain means "just re-read the settings"; a named chain
            // also switches. Either way the reply carries fresh settings,
            // which is the only way a packaged host can see them.
            std::string chain;
            uint32_t page_size = 0;
            if (reader.Str(&chain) && reader.U32(&page_size) && !chain.empty()) {
                CoreEngine::Instance().SwitchChain(chain);
            }
            // Plugin settings live in the chain overlay (custom.cbor); the
            // scheme id does not change when they are edited, so always
            // re-read the chain file before answering with fresh settings.
            CoreEngine::Instance().ReloadActiveChain();
            RefreshClipboardPolicy();
            {
                const ClipboardPolicy policy = CurrentPolicy();
                CollectClipAssets(policy.max_items, policy.retention_days);
            }
            PostUi([] {
                ApplyClipboardHotkey();
                g_window.SetClipboardStyle(PanelStyle());
                if (g_shown) Render(g_shown);
            });
            SendTo(client, HelloReply(request));
            return;
        }
        case MsgKind::SetMode: {
            // Ctrl+Space, the touch keyboard or an IME-aware app changed the
            // compartment. The engine owns the decision, the persistence and
            // the strip; the caret only places the badge. The reply carries
            // the commits so the shell can apply them synchronously, before
            // TSF tears the composition down for an input-mode change.
            RECT caret{};
            if (!ReadCaret(reader, &caret)) return;
            const std::vector<UiCommand> commands =
                ChangeMode(request.session, request.flags != 0, &caret);
            SendKeyReply(client, request.session, request, true, commands);
            return;
        }
        case MsgKind::ClipboardOps: {
            uint32_t op_value = 0;
            std::string path;
            if (!reader.U32(&op_value) || !reader.Str(&path)) return;
            const auto op = static_cast<ClipboardOp>(op_value);
            int32_t status = PIME_OK;
            std::wstring message;
            const std::wstring dir = ToWide(path);
            if (op == ClipboardOp::Export) {
                if (!EnsureDirectory(dir)) {
                    status = PIME_INVALID;
                    message = L"无法创建导出目录";
                } else {
                    std::string history;
                    if (!CoreEngine::Instance().StoreGet(kClipboardAlias,
                                                         "history", &history)) {
                        history = "[]";
                    }
                    const std::vector<uint8_t> bytes(history.begin(),
                                                     history.end());
                    if (!WriteFileBytes(PathJoin(dir, L"history.json"), bytes)) {
                        status = PIME_INVALID;
                        message = L"写入 history.json 失败";
                    } else if (!CopyDirectory(ClipboardDir(),
                                              PathJoin(dir, L"assets"))) {
                        status = PIME_INVALID;
                        message = L"复制剪贴板缓存失败";
                    } else {
                        message = L"已导出剪贴板历史与缓存";
                    }
                }
            } else if (op == ClipboardOp::Import) {
                std::vector<uint8_t> bytes;
                if (!ReadFileBytes(PathJoin(dir, L"history.json"), &bytes)) {
                    status = PIME_NOT_FOUND;
                    message = L"目录中没有 history.json";
                } else {
                    CopyDirectory(PathJoin(dir, L"assets"), ClipboardDir());
                    const std::string history(bytes.begin(), bytes.end());
                    if (!CoreEngine::Instance().StoreSet(kClipboardAlias,
                                                         "history", history)) {
                        status = PIME_INVALID;
                        message = L"写入剪贴板历史失败";
                    } else {
                        ReloadAssetIndex();
                        const ClipboardPolicy policy = CurrentPolicy();
                        CollectClipAssets(policy.max_items,
                                          policy.retention_days);
                        message = L"已导入剪贴板历史";
                    }
                }
            } else if (op == ClipboardOp::Clear) {
                if (!CoreEngine::Instance().StoreSet(kClipboardAlias,
                                                     "history", "[]")) {
                    status = PIME_INVALID;
                    message = L"清空剪贴板历史失败";
                } else {
                    ClearClipAssets();
                    if (g_shown) {
                        const SessionId session = g_shown;
                        PostUi([session] { Render(session); });
                    }
                    message = L"已清空剪贴板历史与缓存";
                }
            }
            Message reply = Reply(MsgKind::ClipboardOps, request);
            ByteWriter writer;
            writer.I32(status);
            writer.Str(ToUtf8(message));
            reply.payload = std::move(writer.data());
            SendTo(client, reply);
            return;
        }
        case MsgKind::UserDict: {
            uint32_t op_value = 0;
            if (!reader.U32(&op_value)) return;
            const auto op = static_cast<UserDictOp>(op_value);
            UserDictReply result;
            switch (op) {
                case UserDictOp::List: {
                    uint32_t offset = 0, limit = 0;
                    if (!reader.U32(&offset) || !reader.U32(&limit)) return;
                    CoreEngine::Instance().UserDictList(offset, limit, &result);
                    break;
                }
                case UserDictOp::Delete: {
                    std::string code, word;
                    if (!reader.Str(&code) || !reader.Str(&word)) return;
                    CoreEngine::Instance().UserDictDelete(code, word, &result);
                    break;
                }
                case UserDictOp::Clear:
                    CoreEngine::Instance().UserDictClear(&result);
                    break;
                case UserDictOp::BatchSet: {
                    std::vector<UserWord> words;
                    if (!DecodeUserWords(reader, &words)) return;
                    CoreEngine::Instance().UserDictSet(words, &result);
                    break;
                }
                default:
                    return;
            }
            if (result.status != PIME_OK) {
                WriteLog(LogLevel::Warn, "dict",
                         "op " + std::to_string(op_value) + ": " +
                             pime_status_string(
                                 static_cast<pime_status>(result.status)));
            }
            Message reply = Reply(MsgKind::UserDictReply, request);
            ByteWriter writer;
            EncodeUserDictReply(writer, result);
            reply.payload = std::move(writer.data());
            SendTo(client, reply);
            return;
        }
        case MsgKind::EngineVersion:
            SendTo(client, HelloReply(request));
            return;
        case MsgKind::RestartRequest:
            // The installer staged a new build and wants this process gone so
            // the files can be replaced. Reply first, then quit on the UI
            // thread, which is where the message pump and window live.
            WriteLog(LogLevel::Info, "engine", "restart requested");
            SendTo(client, Reply(MsgKind::EngineVersion, request));
            PostMessageW(g_wake, kEngineQuitMessage, 0, 0);
            return;
        default:
            return;
    }
}

void ClientLoop(Client* client) {
    WriteLog(LogLevel::Info, "ipc", "client attached");
    Message message;
    while (ReadMessage(client->pipe, &message)) {
        HandleMessage(client, message);
    }
    std::vector<SessionId> gone;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        for (auto it = g_session_owner.begin(); it != g_session_owner.end();) {
            if (it->second == client) {
                g_ui.erase(it->first);
                gone.push_back(it->first);
                it = g_session_owner.erase(it);
            } else {
                ++it;
            }
        }
        g_clients.erase(client);
    }
    PostUi([gone] {
        for (SessionId session : gone) {
            if (g_shown != session) continue;
            g_window.Hide();
            g_shown = 0;
        }
    });
    CloseHandle(client->pipe);
    delete client;
}

DWORD WINAPI ServeThread(void*) {
    const std::wstring name = EnginePipeName();
    for (;;) {
        HANDLE pipe = CreateNamedPipeW(
            name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
            1 << 20, 1 << 20, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            WriteLog(LogLevel::Error, "ipc", "CreateNamedPipe failed");
            return 0;
        }
        OVERLAPPED connect{};
        connect.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL connected = ConnectNamedPipe(pipe, &connect);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                connected = WaitForSingleObject(connect.hEvent, INFINITE) == WAIT_OBJECT_0;
            } else {
                connected = err == ERROR_PIPE_CONNECTED;
            }
        }
        CloseHandle(connect.hEvent);
        if (!connected) {
            CloseHandle(pipe);
            continue;
        }
        auto* client = new Client();
        client->pipe = pipe;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_clients.insert(client);
        }
        client->reader = std::thread(ClientLoop, client);
        client->reader.detach();
    }
}

bool AlreadyRunning() {
    std::wstring name = EnginePipeName();
    const size_t slash = name.rfind(L'\\');
    if (slash != std::wstring::npos) name = name.substr(slash + 1);
    name = L"Local\\" + name + L"-singleton";
    HANDLE mutex = CreateMutexW(nullptr, TRUE, name.c_str());
    if (!mutex) return true;
    if (GetLastError() == ERROR_ALREADY_EXISTS) return true;
    return false;  // mutex stays alive for the process lifetime
}

void RunServer() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InitLog(DataDirectory());

    if (AlreadyRunning()) {
        WriteLog(LogLevel::Info, "engine", "already running");
        ExitProcess(0);
    }

    WriteLog(LogLevel::Info, "engine",
             std::string("build ") + __DATE__ + " " + __TIME__ + " exe=" +
                 ToUtf8(ModulePath(nullptr)));

    g_settings = LoadSettings();
    EngineConfig config;
    config.resources_dir = ModuleDirectory(nullptr);
    config.data_dir = DataDirectory();
    config.chain = ToUtf8(g_settings.chain);
    if (!CoreEngine::Instance().Start(config)) {
        WriteLog(LogLevel::Error, "engine", "pime-core failed to start");
        ExitProcess(1);
    }
    RefreshClipboardPolicy();
    LoadAssetIndex();
    {
        const ClipboardPolicy policy = CurrentPolicy();
        CollectClipAssets(policy.max_items, policy.retention_days);
        SaveAssetIndex();
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WakeProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PimeEngineWake";
    RegisterClassExW(&wc);
    g_wake = CreateWindowExW(0, L"PimeEngineWake", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                             nullptr, wc.hInstance, nullptr);

    // Clipboard: the engine owns the platform side (read text, watch changes,
    // Win+V); the chain's plugin keeps the history and builds the list. The
    // hidden session has no TSF owner; its only job is running UPDATE events.
    if (!AddClipboardFormatListener(g_wake)) {
        WriteLog(LogLevel::Warn, "engine",
                 "AddClipboardFormatListener failed err=" +
                     std::to_string(GetLastError()));
    }
    ApplyClipboardHotkey();
    g_copy_hook = SetWindowsHookExW(WH_KEYBOARD_LL, CopyChordProc,
                                    GetModuleHandleW(nullptr), 0);
    if (!g_copy_hook) {
        WriteLog(LogLevel::Warn, "engine",
                 "double-copy hook failed err=" +
                     std::to_string(GetLastError()));
    }
    g_clipboard_session = CoreEngine::Instance().OpenSession(
        g_wake, L"pime-clipboard", 0, 0, 0);

    // The strip lives here now, not in the host: replacing this process is
    // what makes the candidate window hot-updatable.
    g_window.SetDark(DarkFor(g_settings.theme));
    g_window.SetStyle(g_settings.candidate_vertical != 0,
                      g_settings.candidate_font);
    g_window.SetClipboardStyle(PanelStyle());
    WriteLog(LogLevel::Info, "engine",
             g_window.Create(&g_ui_delegate) ? "candidate window created"
                                             : "candidate window create failed");

    CloseHandle(CreateThread(nullptr, 0, ServeThread, nullptr, 0, nullptr));
    WriteLog(LogLevel::Info, "engine", "serving " + ToUtf8(EnginePipeName()));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

}  // namespace
}  // namespace pimewin

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool serve = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--serve") == 0) serve = true;
    }
    if (argv) LocalFree(argv);
    if (!serve) return 0;
    pimewin::RunServer();
    return 0;
}
