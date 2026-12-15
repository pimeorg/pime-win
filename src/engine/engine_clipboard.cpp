// Clipboard controller for pime_engine.exe: capture policy, hotkey,
// double-copy chord hook, panel actions, paste queue and context menus.
#include "engine/engine_internal.h"

#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <thread>

#include <pime/core.h>
#include <pime/hal.h>

#include "common/log.h"
#include "common/win_util.h"

namespace pimewin {

ClipboardPolicy g_policy;
bool g_policy_ready = false;
HHOOK g_copy_hook = nullptr;
bool g_clipboard_hotkey = false;

namespace {
std::wstring g_last_clip_id;
uint64_t g_last_copy_tick = 0;
uint64_t g_last_ctrl_c_tick = 0;
UINT g_hotkey_mods = MOD_WIN;
UINT g_hotkey_vk = 'V';
bool g_hotkey_off = false;
DWORD g_hotkey_last_err = 0;
}  // namespace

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

// Registers the hotkey named by the clipboard setting. Called at startup and
// from focus changes: if Explorer released Win+V after the engine started, the
// next focus picks it up without restarting the engine.
bool RegisterClipboardHotkey() {
    if (g_clipboard_hotkey) return true;
    if (g_hotkey_off) return true;
    if (RegisterHotKey(g_wake, kClipboardHotkeyId, g_hotkey_mods, g_hotkey_vk)) {
        g_clipboard_hotkey = true;
        g_hotkey_last_err = 0;
        WriteLog(LogLevel::Info, "engine",
                 "clipboard hotkey registered mods=" +
                     std::to_string(g_hotkey_mods) +
                     " vk=" + std::to_string(g_hotkey_vk));
        return true;
    }
    const DWORD err = GetLastError();
    if (err != g_hotkey_last_err) {
        g_hotkey_last_err = err;
        WriteLog(LogLevel::Warn, "engine",
                 "clipboard hotkey unavailable mods=" +
                     std::to_string(g_hotkey_mods) +
                     " vk=" + std::to_string(g_hotkey_vk) +
                     " err=" + std::to_string(err));
    }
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
    g_hotkey_last_err = 0;
    if (!off) RegisterClipboardHotkey();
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
        if (it == g_ui.end() || !it->second.composition.empty() ||
            it->second.url_mode) {
            WriteLog(LogLevel::Info, "clipboard",
                     "open ignored active=" + std::to_string(session) +
                         (it == g_ui.end() ? " (no session)"
                                           : " (composing)"));
            return;
        }
        it->second.clipboard_mode = true;
        it->second.clipboard_query.clear();
        it->second.clipboard_filter = 0;
        it->second.clipboard_first = 0;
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
                it->second.clipboard_first = 0;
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
            it->second.clipboard_first = 0;
            it->second.clipboard_multi.clear();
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
    (void)session;
    if (plain) {
        ClipMeta text = meta;
        text.kind = L"text";
        text.html_file.clear();
        text.rtf_file.clear();
        WriteClipboardEntry(text, true);
    } else {
        WriteClipboardEntry(meta, false);
    }
    // Keep the list order stable on single-click copy so a fast double-click
    // still hits the same entry before pasting.
    g_window.ShowClipboardToast(plain ? L"已复制为纯文本" : L"已复制到剪贴板");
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
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            for (const ClipMeta& entry : entries) {
                it->second.clipboard_multi.erase(entry.id);
            }
        }
    }
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "delete";
    fields["ids"] = ClipEscape(ids);
    SaveAssetIndex();
    RunClipboardCommand(session, fields);
    g_window.ShowClipboardToast(entries.size() > 1
                                    ? L"已删除 " +
                                          std::to_wstring(entries.size()) +
                                          L" 项"
                                    : L"已删除");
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
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) it->second.clipboard_multi.clear();
    }
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "pin";
    fields["value"] = pinned ? "1" : "0";
    fields["ids"] = ClipEscape(ids);
    SaveAssetIndex();
    RunClipboardCommand(session, fields);
    g_window.ShowClipboardToast(pinned ? L"已收藏" : L"已取消收藏");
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

}  // namespace pimewin
