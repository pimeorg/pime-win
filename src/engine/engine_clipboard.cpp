// Clipboard controller for pime_engine.exe: non-blocking capture pipeline,
// offline OCR indexing, global anywhere hotkey toggle, click-outside hook,
// detail preview, rich transforms, paste queue and context menus.
#include "engine/engine_internal.h"

#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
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

std::mutex g_clip_meta_mutex;
std::wstring g_last_clip_id;
uint64_t g_last_copy_tick = 0;
uint64_t g_last_ctrl_c_tick = 0;
bool g_pending_double_copy_pin = false;
DWORD g_last_captured_seq = 0;

UINT g_hotkey_mods = MOD_CONTROL | MOD_ALT;
UINT g_hotkey_vk = 'V';
bool g_hotkey_off = false;
DWORD g_hotkey_last_err = 0;

HWND g_paste_target_hwnd = nullptr;
HHOOK g_mouse_hook = nullptr;
std::atomic<int> g_modal_depth{0};

struct ModalScope {
    ModalScope() { ++g_modal_depth; }
    ~ModalScope() { --g_modal_depth; }
};

// Persistent background worker for heavy WIC image encode, disk I/O & OCR.
std::mutex g_worker_mutex;
std::condition_variable g_worker_cv;
std::deque<ClipboardSnapshot> g_worker_queue;
std::thread g_worker_thread;
bool g_worker_running = false;
bool g_worker_stopping = false;

void PopUtf8Scalar(std::string* text) {
    size_t i = text->size();
    while (i > 0 &&
           (static_cast<unsigned char>((*text)[i - 1]) & 0xC0) == 0x80) {
        --i;
    }
    if (i > 0) --i;
    text->erase(i);
}

RECT ResolveBestCaretRect(const RECT& session_caret, HWND target_hwnd) {
    if (session_caret.right != 0 || session_caret.bottom != 0) {
        return session_caret;
    }
    if (target_hwnd && IsWindow(target_hwnd)) {
        const DWORD tid = GetWindowThreadProcessId(target_hwnd, nullptr);
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        if (tid && GetGUIThreadInfo(tid, &gui) && gui.hwndCaret &&
            (gui.rcCaret.right > gui.rcCaret.left ||
             gui.rcCaret.bottom > gui.rcCaret.top)) {
            POINT tl{gui.rcCaret.left, gui.rcCaret.top};
            POINT br{gui.rcCaret.right, gui.rcCaret.bottom};
            if (ClientToScreen(gui.hwndCaret, &tl) &&
                ClientToScreen(gui.hwndCaret, &br)) {
                if (br.y <= tl.y) br.y = tl.y + 22;
                return RECT{tl.x, tl.y, br.x, br.y};
            }
        }
    }
    POINT pt{};
    GetCursorPos(&pt);
    return RECT{pt.x, pt.y, pt.x, pt.y + 18};
}

LRESULT CALLBACK ClipboardMouseHookProc(int code, WPARAM wparam,
                                        LPARAM lparam) {
    if (code == HC_ACTION &&
        (wparam == WM_LBUTTONDOWN || wparam == WM_RBUTTONDOWN ||
         wparam == WM_MBUTTONDOWN || wparam == WM_NCLBUTTONDOWN ||
         wparam == WM_NCRBUTTONDOWN)) {
        if (g_modal_depth.load() == 0 && g_window.showing_clipboard()) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
            RECT bounds{};
            if (ms && g_window.hwnd() &&
                GetWindowRect(g_window.hwnd(), &bounds) &&
                !PtInRect(&bounds, ms->pt)) {
                const SessionId shown = g_shown;
                if (shown) {
                    PostUi([shown] { CloseClipboardList(shown); });
                }
            }
        }
    }
    return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
}

int g_deferred_paste_attempts = 0;
bool g_deferred_paste_need_settle = false;
std::deque<ClipMeta> g_paste_queue;

DWORD ProcessIntegrityRid(HANDLE process) {
    if (!process) return 0;
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return 0;
    DWORD len = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD rid = 0;
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        if (GetTokenInformation(token, TokenIntegrityLevel, buf.data(), len,
                                &len)) {
            const auto* label =
                reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
            if (label->Label.Sid) {
                const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
                if (count > 0) {
                    rid = *GetSidSubAuthority(label->Label.Sid, count - 1);
                }
            }
        }
    }
    CloseHandle(token);
    return rid;
}

bool IsTargetHigherIntegrity(HWND target) {
    if (!target || !IsWindow(target)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(target, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;
    DWORD self_rid = ProcessIntegrityRid(GetCurrentProcess());
    if (!self_rid) {
        // A token duplicated from an elevated Administrator context and
        // downgraded to Medium IL can retain an Admin-only DACL, causing
        // OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY) to fail.
        self_rid = IsElevated() ? SECURITY_MANDATORY_HIGH_RID
                                : SECURITY_MANDATORY_MEDIUM_RID;
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        // Access denied opening target process usually means higher IL.
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    SetLastError(0);
    const DWORD target_rid = ProcessIntegrityRid(proc);
    const DWORD token_err = GetLastError();
    CloseHandle(proc);
    if (target_rid == 0) {
        // Medium-IL caller can OpenProcess(QUERY_LIMITED) on a High-IL process
        // but OpenProcessToken(TOKEN_QUERY) fails with ERROR_ACCESS_DENIED.
        return token_err == ERROR_ACCESS_DENIED;
    }
    return target_rid > self_rid;
}

void ForceTargetForeground(HWND target) {
    if (!target || !IsWindow(target)) return;
    const HWND fg = GetForegroundWindow();
    if (fg == target) return;
    const DWORD cur_tid = GetCurrentThreadId();
    const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD target_tid = GetWindowThreadProcessId(target, nullptr);
    const bool att_fg =
        fg_tid && fg_tid != cur_tid && AttachThreadInput(cur_tid, fg_tid, TRUE);
    const bool att_target = target_tid && target_tid != cur_tid &&
                            target_tid != fg_tid &&
                            AttachThreadInput(cur_tid, target_tid, TRUE);
    BringWindowToTop(target);
    SetForegroundWindow(target);
    if (att_target) AttachThreadInput(cur_tid, target_tid, FALSE);
    if (att_fg) AttachThreadInput(cur_tid, fg_tid, FALSE);
}

void ScheduleDeferredPaste(bool need_settle = false) {
    g_deferred_paste_attempts = 0;
    g_deferred_paste_need_settle = need_settle;
    if (g_wake) {
        SetTimer(g_wake, kDeferredPasteTimer,
                 need_settle ? 60 : kDeferredPasteDelayMs, nullptr);
    }
}

}  // namespace

void SyncClipboardMouseHook(bool want) {
    if (want && !g_mouse_hook) {
        g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, ClipboardMouseHookProc,
                                         GetModuleHandleW(nullptr), 0);
    } else if (!want && g_mouse_hook) {
        UnhookWindowsHookEx(g_mouse_hook);
        g_mouse_hook = nullptr;
    }
}

bool ClipboardModalOpen() {
    return g_modal_depth.load() > 0;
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

void RefreshClipboardPolicy() {
    ClipboardPolicy policy;
    policy.enabled = PolicyBool("enabled", true);
    policy.paused = PolicyBool("paused", false);
    policy.capture_text = PolicyBool("capture_text", true);
    policy.capture_images = PolicyBool("capture_images", true);
    policy.ocr_images = PolicyBool("ocr_images", true);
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
    policy.click_behavior = PolicyText("click_behavior", "paste_single");
    policy.double_copy = PolicyText("double_copy", "none");
    policy.hotkey = PolicyText("hotkey", "ctrl_alt_v");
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
                 " ocr=" + std::to_string(policy.ocr_images ? 1 : 0) +
                 " items=" + std::to_string(policy.max_items) +
                 " retention=" + std::to_string(policy.retention_days) +
                 " hotkey=[" + policy.hotkey + "] secret=[" +
                 policy.secret_mode + "] click=[" + policy.click_behavior +
                 "] density=" + std::to_string(policy.density));
}

int ClipboardRows() {
    const uint32_t density = CurrentPolicy().density;
    if (density == 0) return 8;
    if (density == 2) return 5;
    return 6;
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
        while (head < line.size() && (line[head] == ' ' || line[head] == '\t')) {
            ++head;
        }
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

bool RegisterClipboardHotkey() {
    if (g_clipboard_hotkey) return true;
    if (g_hotkey_off) return true;
    if (RegisterHotKey(g_wake, kClipboardHotkeyId,
                       g_hotkey_mods | MOD_NOREPEAT, g_hotkey_vk)) {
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
    PostUi([] {
        RegisterClipboardHotkey();
        SyncCopyHook();
    });
}

bool ClipboardHotkeyNeedsHookFallback() {
    return !g_hotkey_off && !g_clipboard_hotkey;
}

void ApplyClipboardHotkey() {
    const ClipboardPolicy policy = CurrentPolicy();
    UINT mods = MOD_CONTROL | MOD_ALT;
    UINT vk = 'V';
    bool off = false;
    if (policy.hotkey == "win_v") {
        mods = MOD_WIN;
    } else if (policy.hotkey == "alt_v") {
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

void ExecuteClipboardEntry(SessionId session, const ClipMeta& meta) {
    if (meta.id.empty() || meta.kind.empty() || meta.kind == L"placeholder") {
        return;
    }
    WriteClipboardEntry(meta, false);
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    SendClipboardCommand(session, used);
    PostUi([] { ScheduleDeferredPaste(); });
}

SessionId ClipboardSession() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_clipboard_session;
}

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

// ---- background capture & OCR worker ---------------------------------------

namespace {

void ProcessCapturedSnapshot(ClipboardSnapshot&& snapshot) {
    const ClipboardPolicy policy = CurrentPolicy();
    if (!policy.enabled || policy.paused) return;

    CaptureOptions options;
    options.capture_text = policy.capture_text;
    options.capture_images = policy.capture_images;
    options.capture_files = policy.capture_files;
    options.max_image_mb = policy.max_image_mb;
    options.inline_chars = policy.inline_chars;

    ClipMeta meta;
    std::wstring reason;
    if (!MaterializeClipboardSnapshot(std::move(snapshot), options, &meta,
                                      &reason)) {
        if (!reason.empty() && reason != L"unsupported" &&
            reason != L"private" && reason != L"cut") {
            WriteLog(LogLevel::Debug, "clipboard", "skip: " + ToUtf8(reason));
        }
        return;
    }
    if (!policy.source_app) {
        meta.app.clear();
        meta.app_path.clear();
    }

    const SessionId session = ClipboardSession();
    if (!session) return;

    bool pin_now = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        g_last_clip_id = meta.id;
        g_last_copy_tick = GetTickCount64();
        if (g_pending_double_copy_pin) {
            pin_now = true;
            g_pending_double_copy_pin = false;
        }
    }
    if (pin_now) {
        meta.pinned = true;
        SetAssetPinned(meta.id, true);
        SaveAssetIndex();
    }

    ClipFields fields = ClipFieldsFrom(meta);
    fields["op"] = "add";
    CoreEngine::Instance().Clipboard(session, PIME_CLIPBOARD_UPDATE,
                                     EncodeClipFields(fields, true));

    PostUi([] {
        if (g_shown && g_window.showing_clipboard()) {
            RefreshClipboardPanel(g_shown);
        }
    });

    // Offline image OCR indexing right on the background worker.
    if (policy.ocr_images && meta.kind == L"image" && meta.ocr.empty()) {
        std::wstring ocr_text;
        if (ExtractClipImageOcr(meta, &ocr_text) && !ocr_text.empty()) {
            ClipFields ocr_cmd;
            ocr_cmd["op"] = "set_ocr";
            ocr_cmd["id"] = ClipEscape(meta.id);
            ocr_cmd["ocr"] = ClipEscape(ocr_text);
            SendClipboardCommand(session, ocr_cmd);
            PostUi([] {
                if (g_shown && g_window.showing_clipboard()) {
                    RefreshClipboardPanel(g_shown);
                }
            });
        }
    }

    // Background URL title resolution.
    if (policy.fetch_url_titles && meta.sub == L"url" && !meta.url.empty()) {
        const std::wstring title = FetchUrlTitle(meta.url);
        if (!title.empty()) {
            ClipFields title_cmd;
            title_cmd["op"] = "set_title";
            title_cmd["id"] = ClipEscape(meta.id);
            title_cmd["title"] = ClipEscape(title);
            SendClipboardCommand(session, title_cmd);
            PostUi([] {
                if (g_shown && g_window.showing_clipboard()) {
                    RefreshClipboardPanel(g_shown);
                }
            });
        }
    }

    CollectClipAssets(policy.max_items, policy.retention_days);
}

void ClipboardWorkerLoop() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        ClipboardSnapshot next;
        {
            std::unique_lock<std::mutex> lock(g_worker_mutex);
            g_worker_cv.wait(lock, [] {
                return g_worker_stopping || !g_worker_queue.empty();
            });
            if (g_worker_stopping && g_worker_queue.empty()) break;
            next = std::move(g_worker_queue.front());
            g_worker_queue.pop_front();
        }
        ProcessCapturedSnapshot(std::move(next));
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

}  // namespace

void StartClipboardWorker() {
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    if (g_worker_running) return;
    g_worker_stopping = false;
    g_worker_running = true;
    g_worker_thread = std::thread(ClipboardWorkerLoop);
}

void StopClipboardWorker() {
    {
        std::lock_guard<std::mutex> lock(g_worker_mutex);
        if (!g_worker_running) return;
        g_worker_stopping = true;
        g_worker_queue.clear();
    }
    g_worker_cv.notify_all();
    if (g_worker_thread.joinable()) g_worker_thread.join();
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    g_worker_running = false;
}

namespace {

std::atomic<bool> g_ll_shift_down{false};
std::atomic<bool> g_ll_shift_chord{false};
std::atomic<bool> g_ll_last_shift_up_chord{false};
std::atomic<uint64_t> g_ll_last_shift_up_tick{0};
std::atomic<uint64_t> g_ll_last_chord_tick{0};

bool OtherModifierOrMouseDown(bool check_mouse_history) {
    const SHORT mouse_mask = check_mouse_history ? static_cast<SHORT>(0x8001)
                                                 : static_cast<SHORT>(0x8000);
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_LBUTTON) & mouse_mask) != 0 ||
           (GetAsyncKeyState(VK_RBUTTON) & mouse_mask) != 0 ||
           (GetAsyncKeyState(VK_MBUTTON) & mouse_mask) != 0;
}

}  // namespace

void NoteShiftedKey() {
    g_ll_shift_chord.store(true, std::memory_order_relaxed);
    g_ll_last_chord_tick.store(GetTickCount64(), std::memory_order_relaxed);
}

bool ShiftTapUsedAsChord() {
    const uint64_t now = GetTickCount64();
    const uint64_t chord_tick =
        g_ll_last_chord_tick.load(std::memory_order_relaxed);
    if (chord_tick != 0 && now - chord_tick <= 600) {
        return true;
    }
    if (g_ll_shift_down.load(std::memory_order_relaxed)) {
        return g_ll_shift_chord.load(std::memory_order_relaxed) ||
               OtherModifierOrMouseDown(true);
    }
    const uint64_t up_tick =
        g_ll_last_shift_up_tick.load(std::memory_order_relaxed);
    if (up_tick != 0 && now - up_tick <= 1000) {
        return g_ll_last_shift_up_chord.load(std::memory_order_relaxed);
    }
    return false;
}

// Double Ctrl+C pin gesture + low-level hotkey fallback when RegisterHotKey
// is blocked by Explorer (Win+V) or another app (ERROR_HOTKEY_ALREADY_REGISTERED),
// plus physical Shift-chord tracking so Shift combos never trigger mode toggle.
LRESULT CALLBACK CopyChordProc(int code, WPARAM wparam, LPARAM lparam) {
    static bool s_c_down = false;
    static bool s_hotkey_down = false;
    static DWORD s_shift_vk = 0;
    static bool s_alt_digit_swallowed[10] = {};
    static bool s_alt_menu_masked = false;
    if (code == HC_ACTION && lparam) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        const bool is_down = (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN);
        const bool is_up = (wparam == WM_KEYUP || wparam == WM_SYSKEYUP);
        const bool injected = (info->flags & LLKHF_INJECTED) != 0;

        int digit_idx = -1;
        if (info->vkCode >= '0' && info->vkCode <= '9') {
            digit_idx = static_cast<int>(info->vkCode - '0');
        } else if (info->vkCode >= VK_NUMPAD0 && info->vkCode <= VK_NUMPAD9) {
            digit_idx = static_cast<int>(info->vkCode - VK_NUMPAD0);
        }

        if (!injected) {
            if (is_up && (info->vkCode == VK_MENU ||
                          info->vkCode == VK_LMENU ||
                          info->vkCode == VK_RMENU)) {
                s_alt_menu_masked = false;
            }
            if (is_up && digit_idx >= 0 && s_alt_digit_swallowed[digit_idx]) {
                s_alt_digit_swallowed[digit_idx] = false;
                return 1;
            }
            const bool is_shift = info->vkCode == VK_LSHIFT ||
                                  info->vkCode == VK_RSHIFT ||
                                  info->vkCode == VK_SHIFT;
            if (is_shift) {
                if (is_down) {
                    if (!g_ll_shift_down.load(std::memory_order_relaxed)) {
                        s_shift_vk = info->vkCode;
                        g_ll_shift_down.store(true, std::memory_order_relaxed);
                        // Clear sticky LSB on mouse buttons and record if any
                        // modifier or mouse button is already held.
                        const bool held = OtherModifierOrMouseDown(false);
                        g_ll_shift_chord.store(held, std::memory_order_relaxed);
                    } else if (s_shift_vk != 0 && info->vkCode != s_shift_vk) {
                        NoteShiftedKey();
                    }
                } else if (is_up) {
                    const bool chord =
                        g_ll_shift_chord.load(std::memory_order_relaxed) ||
                        OtherModifierOrMouseDown(true);
                    g_ll_last_shift_up_chord.store(chord,
                                                   std::memory_order_relaxed);
                    g_ll_last_shift_up_tick.store(GetTickCount64(),
                                                  std::memory_order_relaxed);
                    g_ll_shift_down.store(false, std::memory_order_relaxed);
                    g_ll_shift_chord.store(false, std::memory_order_relaxed);
                    s_shift_vk = 0;
                }
            } else if (is_down &&
                       (g_ll_shift_down.load(std::memory_order_relaxed) ||
                        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)) {
                NoteShiftedKey();
            }
        }
        if (info->vkCode == 'C' && is_up) s_c_down = false;
        if (info->vkCode == g_hotkey_vk && is_up && s_hotkey_down) {
            s_hotkey_down = false;
            if (!injected && !g_clipboard_hotkey && !g_hotkey_off) {
                return 1;
            }
        }

        if (!injected && is_down) {
            if (digit_idx >= 0) {
                const bool alt =
                    (info->flags & LLKHF_ALTDOWN) != 0 ||
                    wparam == WM_SYSKEYDOWN ||
                    (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
                    (GetAsyncKeyState(VK_LMENU) & 0x8000) != 0 ||
                    (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
                const bool ctrl =
                    (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
                    (GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0 ||
                    (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0;
                const bool shift =
                    g_ll_shift_down.load(std::memory_order_relaxed) ||
                    (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool win =
                    (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                    (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                if (alt && !ctrl && !shift && !win) {
                    const uint32_t digit_vk =
                        static_cast<uint32_t>('0' + digit_idx);
                    SessionId target_session = 0;
                    if (CanInterceptAltDigitNow(digit_vk, &target_session)) {
                        s_alt_digit_swallowed[digit_idx] = true;
                        if (!s_alt_menu_masked) {
                            s_alt_menu_masked = true;
                            // Mask Win32 SC_KEYMENU menu-bar focus steal on Alt release.
                            INPUT mask[2] = {};
                            mask[0].type = INPUT_KEYBOARD;
                            mask[0].ki.wVk = 0xFF;
                            mask[1].type = INPUT_KEYBOARD;
                            mask[1].ki.wVk = 0xFF;
                            mask[1].ki.dwFlags = KEYEVENTF_KEYUP;
                            SendInput(2, mask, sizeof(INPUT));
                        }
                        PostUi([target_session, digit_vk] {
                            DispatchHookAltDigit(target_session, digit_vk);
                        });
                        return 1;
                    }
                }
            }

            if (!g_clipboard_hotkey && !g_hotkey_off &&
                info->vkCode == g_hotkey_vk && CurrentPolicy().enabled) {
                const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                                 (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                const bool want_ctrl = (g_hotkey_mods & MOD_CONTROL) != 0;
                const bool want_alt = (g_hotkey_mods & MOD_ALT) != 0;
                const bool want_win = (g_hotkey_mods & MOD_WIN) != 0;
                const bool want_shift = (g_hotkey_mods & MOD_SHIFT) != 0;
                if (ctrl == want_ctrl && alt == want_alt && win == want_win &&
                    shift == want_shift) {
                    if (!s_hotkey_down) {
                        s_hotkey_down = true;
                        if (want_win) {
                            // Suppress Windows Start Menu popup on Win release.
                            INPUT mask[2] = {};
                            mask[0].type = INPUT_KEYBOARD;
                            mask[0].ki.wVk = 0xFF;
                            mask[1].type = INPUT_KEYBOARD;
                            mask[1].ki.wVk = 0xFF;
                            mask[1].ki.dwFlags = KEYEVENTF_KEYUP;
                            SendInput(2, mask, sizeof(INPUT));
                        }
                        if (g_wake) {
                            PostMessageW(g_wake, WM_HOTKEY, kClipboardHotkeyId,
                                         0);
                        }
                    }
                    return 1;
                }
            }

            if (info->vkCode == 'C' && !s_c_down) {
                s_c_down = true;
                const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                const bool win = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                                 (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                if (ctrl && !shift && !alt && !win) {
                    const uint64_t now = GetTickCount64();
                    if (CurrentPolicy().double_copy == "pin" &&
                        g_last_ctrl_c_tick && now - g_last_ctrl_c_tick <= 700) {
                        std::wstring id;
                        {
                            std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
                            if (now - g_last_copy_tick <= 700 &&
                                !g_last_clip_id.empty()) {
                                id = g_last_clip_id;
                            } else {
                                g_pending_double_copy_pin = true;
                            }
                        }
                        if (!id.empty()) {
                            PostUi([id] { PinClipboardById(id, true); });
                        }
                        g_last_ctrl_c_tick = 0;
                    } else {
                        g_last_ctrl_c_tick = now;
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_copy_hook, code, wparam, lparam);
}

void OnClipboardUpdate() {
    if (ClipboardWriteIsOurs()) return;
    const ClipboardPolicy policy = CurrentPolicy();
    if (!policy.enabled || policy.paused) return;
    if (g_wake) {
        SetTimer(g_wake, kClipboardCaptureTimer, kClipboardDebounceMs, nullptr);
    }
}

void OnClipboardCaptureTick() {
    if (g_wake) KillTimer(g_wake, kClipboardCaptureTimer);
    if (ClipboardWriteIsOurs()) return;
    const ClipboardPolicy policy = CurrentPolicy();
    if (!policy.enabled || policy.paused) return;

    const DWORD seq = GetClipboardSequenceNumber();
    if (seq != 0 && seq == g_last_captured_seq) return;

    std::wstring app;
    std::wstring app_path;
    ForegroundApp(&app, &app_path);
    if (ExcludedApp(ToUtf8(app_path), ToUtf8(app))) {
        g_last_captured_seq = seq;
        return;
    }

    CaptureOptions options;
    options.capture_text = policy.capture_text;
    options.capture_images = policy.capture_images;
    options.capture_files = policy.capture_files;
    options.max_image_mb = policy.max_image_mb;
    options.inline_chars = policy.inline_chars;

    ClipboardSnapshot snapshot;
    std::wstring reason;
    if (!SnapshotClipboard(options, &snapshot, &reason)) {
        if (reason != L"open") g_last_captured_seq = seq;
        return;
    }
    g_last_captured_seq = snapshot.sequence ? snapshot.sequence : seq;
    snapshot.app = std::move(app);
    snapshot.app_path = std::move(app_path);

    StartClipboardWorker();
    {
        std::lock_guard<std::mutex> lock(g_worker_mutex);
        if (g_worker_queue.size() >= 16) g_worker_queue.pop_front();
        g_worker_queue.push_back(std::move(snapshot));
    }
    g_worker_cv.notify_one();
}

void OnDeferredPasteTick() {
    if (g_wake) KillTimer(g_wake, kDeferredPasteTimer);
    bool fg_match = true;
    if (g_paste_target_hwnd && IsWindow(g_paste_target_hwnd)) {
        const HWND cur_fg = GetForegroundWindow();
        if (cur_fg != g_paste_target_hwnd) {
            ForceTargetForeground(g_paste_target_hwnd);
            g_deferred_paste_need_settle = true;
            if (GetForegroundWindow() != g_paste_target_hwnd &&
                ++g_deferred_paste_attempts < 10 && g_wake) {
                SetTimer(g_wake, kDeferredPasteTimer, 25, nullptr);
                return;
            }
        }
        // After restoring focus from standalone popup, give multi-process
        // hosts (Chrome/Electron) a short settle window to re-focus their
        // inner input control before synthesizing Ctrl+V.
        if (g_deferred_paste_need_settle && g_wake) {
            g_deferred_paste_need_settle = false;
            SetTimer(g_wake, kDeferredPasteTimer, 70, nullptr);
            return;
        }
        fg_match = (GetForegroundWindow() == g_paste_target_hwnd);
    }
    const bool uipi_higher = IsTargetHigherIntegrity(g_paste_target_hwnd);
    const bool sent = SendPasteKey();
    WriteLog((sent && !uipi_higher) ? LogLevel::Info : LogLevel::Warn,
             "clipboard",
             "send_paste ok=" + std::to_string(sent ? 1 : 0) +
                 " fg_match=" + std::to_string(fg_match ? 1 : 0) +
                 " uipi_blocked=" + std::to_string(uipi_higher ? 1 : 0));
    if (!g_paste_queue.empty() && g_wake) {
        SetTimer(g_wake, kPasteQueueTimer, kPasteQueueStepMs, nullptr);
    }
}

// ---- summon / dismiss ------------------------------------------------------

void OpenClipboardList() {
    const ClipboardPolicy policy = CurrentPolicy();
    if (!policy.enabled) {
        WriteLog(LogLevel::Info, "clipboard", "open ignored (disabled)");
        return;
    }

    // Pressing the hotkey while the clipboard panel is already visible toggles
    // it closed, matching Win+V / quick-paste muscle memory.
    if (g_window.showing_clipboard() && g_shown) {
        CloseClipboardList(g_shown);
        return;
    }

    const HWND fg = GetForegroundWindow();
    DWORD fg_pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fg_pid);
    if (fg && fg != g_window.hwnd() && fg != g_wake &&
        fg_pid != GetCurrentProcessId()) {
        g_paste_target_hwnd = fg;
    }

    std::wstring fg_app_w;
    ForegroundApp(&fg_app_w, nullptr);
    const std::string fg_app = ToUtf8(fg_app_w);
    auto norm_app = [](std::string s) {
        const size_t slash = s.find_last_of("\\/");
        if (slash != std::string::npos) s.erase(0, slash + 1);
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        }
        if (s.size() > 4 && s.compare(s.size() - 4, 4, ".exe") == 0) {
            s.resize(s.size() - 4);
        }
        return s;
    };
    const std::string fg_norm = norm_app(fg_app);

    SessionId session = 0;
    bool standalone = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        session = g_active_session;
        auto it = g_ui.find(session);
        // Guard against stale TSF sessions (e.g. app switched to a non-TSF
        // window like Terminal/Explorer without firing OnBlur) and never treat
        // an internal pime_engine session as the external TSF target.
        if (it != g_ui.end() && norm_app(it->second.app) == "pime_engine") {
            it = g_ui.end();
        }
        if (it != g_ui.end() && !fg_norm.empty() && !it->second.app.empty() &&
            fg_norm != norm_app(it->second.app)) {
            WriteLog(LogLevel::Info, "clipboard",
                     "stale active session=" + std::to_string(session) +
                         " app=[" + it->second.app + "] fg=[" + fg_app + "]");
            it = g_ui.end();
        }
        if (it == g_ui.end() && !fg_norm.empty() && fg_norm != "pime_engine") {
            SessionId best = 0;
            for (const auto& entry : g_ui) {
                if (entry.first == g_clipboard_session) continue;
                const std::string entry_norm = norm_app(entry.second.app);
                if (!entry_norm.empty() && entry_norm != "pime_engine" &&
                    entry_norm == fg_norm && entry.first > best) {
                    best = entry.first;
                }
            }
            if (best) {
                session = best;
                g_active_session = best;
                it = g_ui.find(best);
            }
        }
        if (it != g_ui.end()) {
            // Never clobber an active pinyin composition or URL strip.
            if (!it->second.composition.empty() || it->second.url_mode) {
                WriteLog(LogLevel::Info, "clipboard",
                         "open ignored (composing)");
                return;
            }
        } else {
            // No TSF edit focus (Desktop, Explorer, Terminal, English layout):
            // open in standalone focusable popup mode on g_clipboard_session!
            session = g_clipboard_session;
            if (!session) {
                WriteLog(LogLevel::Warn, "clipboard",
                         "open failed (no clipboard session)");
                return;
            }
            standalone = true;
            SessionUi& sui = g_ui[session];
            sui.page_size = CoreEngine::Instance().page_size();
            sui.vertical = g_settings.candidate_vertical != 0;
            sui.caret = RECT{};
            it = g_ui.find(session);
        }

        SessionUi& ui = it->second;
        ui.clipboard_mode = true;
        ui.clipboard_standalone = standalone;
        ui.clipboard_digit_search = false;
        ui.clipboard_preserve_sel = false;
        ui.clipboard_query.clear();
        ui.clipboard_filter = 0;
        ui.clipboard_first = 0;
        ui.clipboard_multi.clear();
        ui.selected = 0;
        ui.caret = ResolveBestCaretRect(standalone ? RECT{} : ui.caret,
                                        g_paste_target_hwnd);
    }

    const KeyResult result = CoreEngine::Instance().Clipboard(
        session, PIME_CLIPBOARD_OPEN, std::string());
    PushHostCommands(session, ApplyCommands(session, result.commands));
    bool up = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        up = it != g_ui.end() && it->second.clipboard_mode &&
             it->second.candidates_up && !it->second.all_items.empty();
    }
    if (!up) {
        WriteLog(LogLevel::Warn, "clipboard",
                 "open aborted session=" + std::to_string(session) +
                     " (empty or closed by plugin)");
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it != g_ui.end()) {
                it->second.clipboard_mode = false;
                it->second.clipboard_standalone = false;
                it->second.clipboard_digit_search = false;
                it->second.clipboard_query.clear();
                it->second.clipboard_filter = 0;
                it->second.clipboard_first = 0;
                ClearCandidates(it->second);
            }
        }
        PushInputState(session);
        return;
    }
    SyncClipboardMouseHook(true);
    WriteLog(LogLevel::Info, "clipboard",
             "open session=" + std::to_string(session) +
                 (standalone ? " (standalone)" : " (tsf)"));
    PushInputState(session);
    Render(session);
}

void CloseClipboardList(SessionId session) {
    bool was_up = false;
    bool was_standalone = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end() && it->second.clipboard_mode) {
            was_standalone = it->second.clipboard_standalone;
            it->second.clipboard_mode = false;
            it->second.clipboard_standalone = false;
            it->second.clipboard_digit_search = false;
            it->second.clipboard_preserve_sel = false;
            it->second.clipboard_query.clear();
            it->second.clipboard_filter = 0;
            it->second.clipboard_first = 0;
            it->second.clipboard_multi.clear();
            ClearCandidates(it->second);
            was_up = true;
        }
    }
    SyncClipboardMouseHook(false);
    if (!was_up) return;
    WriteLog(LogLevel::Info, "clipboard",
             "close session=" + std::to_string(session));
    CoreEngine::Instance().Clipboard(session, PIME_CLIPBOARD_CLOSE,
                                     std::string());
    PushInputState(session);
    const HWND restore = was_standalone ? g_paste_target_hwnd : nullptr;
    PostUi([session, restore] {
        g_window.CloseClipboardPreview();
        Render(session);
        if (restore && IsWindow(restore) &&
            GetForegroundWindow() == g_window.hwnd()) {
            ForceTargetForeground(restore);
        }
    });
}

// ---- clipboard panel actions ----------------------------------------------

void RunClipboardCommand(SessionId session, const ClipFields& fields,
                         bool preserve_selection) {
    if (preserve_selection) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) it->second.clipboard_preserve_sel = true;
    }
    const KeyResult result = SendClipboardCommand(session, fields);
    PushHostCommands(session, ApplyCommands(session, result.commands));
    PostUi([session] { Render(session); });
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
            if (item.clip_entry && ui.clipboard_multi.count(item.clip.id)) {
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
    if (meta.kind == L"image" && plain) {
        ExtractAndCopyImageOcr(session, meta);
        return;
    }
    bool wrote = false;
    if (plain) {
        ClipMeta text = meta;
        text.kind = L"text";
        text.html_file.clear();
        text.rtf_file.clear();
        wrote = WriteClipboardEntry(text, true);
    } else {
        wrote = WriteClipboardEntry(meta, false);
    }
    if (!wrote) {
        WriteLog(LogLevel::Warn, "clipboard",
                 "copy failed kind=[" + ToUtf8(meta.kind) + "]");
        PostUi([] { g_window.ShowClipboardToast(L"写入剪贴板失败，请重试"); });
        return;
    }
    PostUi([plain] {
        g_window.ShowClipboardToast(plain ? L"已复制为纯文本"
                                          : L"已复制到剪贴板");
    });
}

void PasteClipboardEntry(SessionId session, const ClipMeta& meta, bool plain) {
    if (meta.id.empty() || meta.kind.empty() || meta.kind == L"placeholder") {
        return;
    }
    bool wrote = false;
    if (plain && meta.kind == L"image" && meta.ocr.empty()) {
        std::wstring ocr_text;
        if (ExtractClipImageOcr(meta, &ocr_text) && !ocr_text.empty()) {
            wrote = WriteClipboardPlainText(ocr_text);
        } else {
            wrote = WriteClipboardEntry(meta, false);
        }
    } else if (plain) {
        ClipMeta plain_meta = meta;
        if (plain_meta.kind != L"image") plain_meta.kind = L"text";
        plain_meta.html_file.clear();
        plain_meta.rtf_file.clear();
        wrote = WriteClipboardEntry(plain_meta, true);
    } else {
        wrote = WriteClipboardEntry(meta, false);
    }
    if (!wrote) {
        WriteLog(LogLevel::Warn, "clipboard",
                 "paste write failed kind=[" + ToUtf8(meta.kind) + "]");
        PostUi([] { g_window.ShowClipboardToast(L"写入剪贴板失败，请重试"); });
        return;
    }
    bool was_standalone = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) was_standalone = it->second.clipboard_standalone;
    }
    const bool uipi_higher = IsTargetHigherIntegrity(g_paste_target_hwnd);
    // In TSF mode, commit text directly into the host edit context via IPC so
    // pasting text never depends on SendInput or gets silently dropped by UIPI
    // when the target app (e.g. elevated Chrome/Terminal) has higher integrity.
    std::wstring direct_commit;
    if (!was_standalone) {
        if (meta.kind == L"text" ||
            (plain && meta.kind != L"image") ||
            (meta.kind == L"rich" && uipi_higher)) {
            ReadClipText(meta, &direct_commit);
        } else if (plain && meta.kind == L"image") {
            if (!meta.ocr.empty()) {
                direct_commit = meta.ocr;
            } else {
                ExtractClipImageOcr(meta, &direct_commit);
            }
        }
    }
    const bool use_tsf_commit =
        !direct_commit.empty() && direct_commit.size() <= 65536;
    WriteLog(LogLevel::Info, "clipboard",
             "paste kind=[" + ToUtf8(meta.kind) + "] plain=" +
                 std::to_string(plain ? 1 : 0) +
                 " standalone=" + std::to_string(was_standalone ? 1 : 0) +
                 " via=" + (use_tsf_commit ? "tsf_commit" : "ctrl_v") +
                 " uipi=" + std::to_string(uipi_higher ? 1 : 0));
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    SendClipboardCommand(session, used);
    CloseClipboardList(session);
    if (use_tsf_commit) {
        UiCommand cmd;
        cmd.kind = UiKind::Commit;
        cmd.text = ToUtf8(direct_commit);
        PushHostCommands(session, {std::move(cmd)});
    } else {
        PostUi([was_standalone] { ScheduleDeferredPaste(was_standalone); });
    }
}

void ExtractAndCopyImageOcr(SessionId session, const ClipMeta& meta) {
    if (meta.kind != L"image") return;
    std::wstring ocr_text;
    if (!ExtractClipImageOcr(meta, &ocr_text) || ocr_text.empty()) {
        PostUi([] { g_window.ShowClipboardToast(L"图片中未识别到可复制的文字"); });
        return;
    }
    WriteClipboardPlainText(ocr_text);
    if (meta.ocr.empty()) {
        ClipFields cmd;
        cmd["op"] = "set_ocr";
        cmd["id"] = ClipEscape(meta.id);
        cmd["ocr"] = ClipEscape(ocr_text);
        RunClipboardCommand(session, cmd, true);
    }
    PostUi([] { g_window.ShowClipboardToast(L"已提取并复制图片文字 (OCR)"); });
}

void ToggleClipboardPreview(SessionId session, int index) {
    if (g_window.clipboard_preview_open()) {
        g_window.CloseClipboardPreview();
        return;
    }
    ClipMeta meta;
    if (!RowMeta(session, index, &meta)) return;
    std::wstring full_text;
    if (meta.kind != L"image") {
        ReadClipText(meta, &full_text);
    }
    g_window.OpenClipboardPreview(index, meta, full_text);
}

void RunClipboardPreviewAction(SessionId session, int index, int action) {
    ClipMeta meta;
    if (!RowMeta(session, index, &meta)) return;
    if (action == 0) {
        PasteClipboardEntry(session, meta, false);
    } else if (action == 1) {
        if (meta.kind == L"image") {
            ExtractAndCopyImageOcr(session, meta);
        } else {
            PasteClipboardEntry(session, meta, true);
        }
    } else if (action == 2) {
        CopyClipboardEntry(session, meta, false);
    } else if (action == 3) {
        if (meta.kind == L"image") {
            ModalScope modal;
            SaveClipImage(g_window.hwnd(), meta);
        } else if (meta.kind == L"files") {
            RevealClipInExplorer(meta);
        } else if (!meta.url.empty()) {
            OpenClipUrl(meta);
        } else {
            EditClipboardEntry(session, index, meta, false);
        }
    }
}

void ToggleClipboardPause() {
    bool now_paused = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_policy.paused = !g_policy.paused;
        now_paused = g_policy.paused;
    }
    ClipFields cmd;
    cmd["op"] = "set_paused";
    cmd["value"] = now_paused ? "1" : "0";
    SendClipboardCommand(ClipboardSession(), cmd);
    g_window.SetClipboardStyle(PanelStyle());
    if (g_shown && g_window.showing_clipboard()) {
        RefreshClipboardPanel(g_shown);
        g_window.ShowClipboardToast(now_paused ? L"已暂停记录剪贴板"
                                               : L"已恢复记录剪贴板");
    }
}

void OpenClipboardSettingsWindow() {
    const std::wstring exe = PathJoin(ModuleDirectory(nullptr), L"pime.exe");
    if (g_shown) CloseClipboardList(g_shown);
    ShellExecuteW(nullptr, L"open", exe.c_str(), L"--page clipboard", nullptr,
                  SW_SHOWNORMAL);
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
    RunClipboardCommand(session, fields, true);
    const size_t count = entries.size();
    PostUi([count] {
        g_window.ShowClipboardToast(
            count > 1 ? L"已删除 " + std::to_wstring(count) + L" 项"
                      : L"已删除");
    });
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
    RunClipboardCommand(session, fields, true);
    PostUi([pinned] {
        g_window.ShowClipboardToast(pinned ? L"已固定到收藏" : L"已取消固定");
    });
}

void ClearClipboardUnpinned(SessionId session) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.clipboard_multi.clear();
            it->second.selected = 0;
            it->second.clipboard_first = 0;
        }
    }
    ClearUnpinnedClipAssets();
    ClipFields fields;
    fields["op"] = "clear_unpinned";
    RunClipboardCommand(session, fields, false);
    const ClipboardPolicy policy = CurrentPolicy();
    CollectClipAssets(policy.max_items, policy.retention_days);
    PostUi([] {
        g_window.InvalidateThumbnails();
        g_window.ShowClipboardToast(L"已清空未固定记录");
    });
}

// ---- shared keyboard handler (TSF + standalone) ----------------------------

bool HandleClipboardKey(SessionId session, uint32_t keycode, uint32_t modifiers,
                        const std::string& text,
                        std::vector<UiCommand>* out_host_commands) {
    if (out_host_commands) out_host_commands->clear();
    const bool shift = (modifiers & 1) != 0;
    const bool ctrl = (modifiers & 2) != 0;
    const bool alt = (modifiers & 4) != 0;

    // 1. Detail preview mode shortcuts.
    if (g_window.clipboard_preview_open()) {
        const int p_idx = g_window.clipboard_preview_index();
        ClipMeta p_meta;
        const bool have_meta = RowMeta(session, p_idx, &p_meta);
        if (keycode == VK_ESCAPE || keycode == VK_BACK || keycode == VK_F2 ||
            (alt && keycode == VK_RETURN)) {
            PostUi([] { g_window.CloseClipboardPreview(); });
            return true;
        }
        if (keycode == VK_RETURN && have_meta) {
            PasteClipboardEntry(session, p_meta, shift);
            return true;
        }
        if (ctrl && keycode == 'C' && have_meta) {
            CopyClipboardEntry(session, p_meta, shift);
            return true;
        }
        if (ctrl && keycode == 'P' && have_meta) {
            PinClipboardEntries(session, {p_meta}, !p_meta.pinned);
            return true;
        }
        if (ctrl && keycode == 'O' && have_meta) {
            if (p_meta.kind == L"image") ExtractAndCopyImageOcr(session, p_meta);
            else if (p_meta.kind == L"files") RevealClipInExplorer(p_meta);
            else if (!p_meta.url.empty()) OpenClipUrl(p_meta);
            return true;
        }
        if (keycode == VK_UP || keycode == VK_DOWN || keycode == VK_PRIOR ||
            keycode == VK_NEXT) {
            int delta = 0;
            if (keycode == VK_UP) delta = -2;
            else if (keycode == VK_DOWN) delta = 2;
            else if (keycode == VK_PRIOR) delta = -10;
            else if (keycode == VK_NEXT) delta = 10;
            PostUi([delta] { g_window.ScrollClipboardPreview(delta); });
            return true;
        }
        return true;
    }

    // 2. List mode shortcuts & type-to-filter.
    bool do_close = false;
    bool do_search = false;
    bool do_filter = false;
    bool do_pin = false;
    bool do_delete = false;
    bool do_copy = false;
    bool do_paste = false;
    bool do_preview = false;
    bool do_open_extra = false;
    bool do_edit = false;
    bool toggled_digit_mode = false;
    bool digit_mode_val = false;
    uint32_t target_index = 0;
    uint32_t filter_value = 0;
    std::string search_query;

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end() || !it->second.clipboard_mode ||
            !it->second.candidates_up) {
            return false;
        }
        SessionUi& ui = it->second;
        const int total = static_cast<int>(ui.all_items.size());
        const int rows = std::max(1, std::min(total, ClipboardRows()));
        auto sync_scroll = [&]() {
            if (total <= 0) {
                ui.selected = 0;
                ui.clipboard_first = 0;
                return;
            }
            if (static_cast<int>(ui.selected) >= total) {
                ui.selected = static_cast<uint32_t>(total - 1);
            }
            if (static_cast<int>(ui.selected) < ui.clipboard_first) {
                ui.clipboard_first = static_cast<int>(ui.selected);
            }
            if (static_cast<int>(ui.selected) >= ui.clipboard_first + rows) {
                ui.clipboard_first =
                    static_cast<int>(ui.selected) - rows + 1;
            }
            const int max_first = std::max(0, total - rows);
            ui.clipboard_first = std::clamp(ui.clipboard_first, 0, max_first);
        };
        sync_scroll();

        const bool literal_digits =
            ui.clipboard_digit_search ||
            (!ui.clipboard_query.empty() && ui.clipboard_query[0] == '/');

        int digit = 0;
        if (!ctrl && text.size() == 1 && text[0] >= '1' && text[0] <= '9') {
            digit = text[0] - '0';
        } else if (!ctrl && keycode >= '1' && keycode <= '9' &&
                   (alt || !shift ||
                    (ui.clipboard_query.empty() && !literal_digits))) {
            digit = static_cast<int>(keycode - '0');
        } else if (!ctrl && keycode >= VK_NUMPAD1 && keycode <= VK_NUMPAD9) {
            digit = static_cast<int>(keycode - VK_NUMPAD1) + 1;
        }

        if (keycode == VK_ESCAPE) {
            if (!ui.clipboard_multi.empty()) {
                ui.clipboard_multi.clear();
            } else if (!ui.clipboard_query.empty() ||
                       ui.clipboard_digit_search) {
                ui.clipboard_query.clear();
                ui.clipboard_digit_search = false;
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.page = 0;
                do_search = true;
            } else {
                do_close = true;
            }
        } else if (keycode == VK_BACK) {
            if (!ui.clipboard_query.empty()) {
                PopUtf8Scalar(&ui.clipboard_query);
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.page = 0;
                do_search = true;
            } else if (ui.clipboard_digit_search) {
                ui.clipboard_digit_search = false;
            }
        } else if ((alt && keycode == VK_RETURN) || keycode == VK_F2) {
            do_preview = true;
            target_index = ui.selected;
        } else if (ctrl && keycode == 'P') {
            do_pin = true;
            target_index = ui.selected;
        } else if (ctrl && keycode == 'C') {
            do_copy = true;
            target_index = ui.selected;
        } else if (ctrl && keycode == 'O') {
            do_open_extra = true;
            target_index = ui.selected;
        } else if ((ctrl && keycode == 'E') || keycode == VK_F4) {
            do_edit = true;
            target_index = ui.selected;
        } else if (ctrl && keycode == 'F') {
            ui.clipboard_digit_search = !ui.clipboard_digit_search;
            toggled_digit_mode = true;
            digit_mode_val = ui.clipboard_digit_search;
        } else if (keycode == VK_DELETE) {
            do_delete = true;
            target_index = ui.selected;
        } else if (keycode == VK_UP || keycode == VK_DOWN) {
            if (keycode == VK_UP && ui.selected > 0) {
                --ui.selected;
            } else if (keycode == VK_DOWN &&
                       ui.selected + 1 < static_cast<uint32_t>(total)) {
                ++ui.selected;
            }
            sync_scroll();
        } else if (keycode == VK_PRIOR || keycode == VK_NEXT) {
            if (total > 0) {
                const int delta = keycode == VK_PRIOR ? -rows : rows;
                ui.selected = static_cast<uint32_t>(std::clamp(
                    static_cast<int>(ui.selected) + delta, 0, total - 1));
                sync_scroll();
            }
        } else if (keycode == VK_HOME || keycode == VK_END) {
            if (total > 0) {
                ui.selected =
                    keycode == VK_HOME ? 0 : static_cast<uint32_t>(total - 1);
                sync_scroll();
            }
        } else if (keycode == VK_LEFT || keycode == VK_RIGHT ||
                   keycode == VK_TAB) {
            const ClipboardPolicy policy = CurrentPolicy();
            const int direction =
                (keycode == VK_LEFT || (keycode == VK_TAB && shift)) ? -1 : 1;
            int next = static_cast<int>(ui.clipboard_filter);
            for (int step = 0; step < 6; ++step) {
                next = (next + direction + 6) % 6;
                if (policy.tabs[next]) break;
            }
            ui.clipboard_filter = static_cast<uint32_t>(next);
            ui.selected = 0;
            ui.clipboard_first = 0;
            do_filter = true;
            filter_value = ui.clipboard_filter;
        } else if (keycode == VK_RETURN) {
            if (ui.selected < ui.all_items.size() &&
                ui.all_items[ui.selected].clip_entry) {
                do_paste = true;
                target_index = ui.selected;
            }
        } else if (keycode == VK_SPACE || text == " ") {
            // Space pastes immediately when query is empty; when query already
            // has text, Space separates multi-keyword search tokens!
            if (ui.clipboard_query.empty() && !ui.clipboard_digit_search) {
                if (ui.selected < ui.all_items.size() &&
                    ui.all_items[ui.selected].clip_entry) {
                    do_paste = true;
                    target_index = ui.selected;
                }
            } else {
                ui.clipboard_query.push_back(' ');
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.page = 0;
                do_search = true;
            }
        } else if (digit > 0 && (alt || !literal_digits)) {
            const int slot = ui.clipboard_first + digit - 1;
            if (slot >= 0 && slot < total && ui.all_items[slot].clip_entry) {
                do_paste = true;
                target_index = static_cast<uint32_t>(slot);
            }
        } else if (!ctrl && !alt && !text.empty()) {
            ui.clipboard_query += text;
            ui.selected = 0;
            ui.clipboard_first = 0;
            ui.page = 0;
            do_search = true;
        }
        search_query = ui.clipboard_query;
    }

    if (do_close) {
        CloseClipboardList(session);
        return true;
    }
    if (toggled_digit_mode) {
        PostUi([session, digit_mode_val] {
            Render(session);
            g_window.ShowClipboardToast(
                digit_mode_val ? L"已开启数字搜索模式（0-9 输入搜索词，Alt+1-9 粘贴）"
                               : L"已恢复 1-9 数字快捷键粘贴");
        });
        return true;
    }
    if (do_search) {
        const KeyResult result = CoreEngine::Instance().Clipboard(
            session, PIME_CLIPBOARD_SEARCH, search_query);
        std::vector<UiCommand> host = ApplyCommands(session, result.commands);
        if (out_host_commands) *out_host_commands = std::move(host);
        PostUi([session] { Render(session); });
        return true;
    }
    if (do_filter) {
        const KeyResult result = CoreEngine::Instance().ClipboardAction(
            session, PIME_CLIPBOARD_FILTER, 0, filter_value);
        std::vector<UiCommand> host = ApplyCommands(session, result.commands);
        if (out_host_commands) *out_host_commands = std::move(host);
        PostUi([session] { Render(session); });
        return true;
    }
    if (do_paste) {
        ClipMeta meta;
        if (RowMeta(session, static_cast<int>(target_index), &meta)) {
            PasteClipboardEntry(session, meta, shift);
        }
        return true;
    }
    if (do_copy) {
        ClipMeta meta;
        if (RowMeta(session, static_cast<int>(target_index), &meta)) {
            CopyClipboardEntry(session, meta, shift);
        }
        return true;
    }
    if (do_preview) {
        PostUi([session, target_index] {
            ToggleClipboardPreview(session, static_cast<int>(target_index));
        });
        return true;
    }
    if (do_open_extra) {
        ClipMeta meta;
        if (RowMeta(session, static_cast<int>(target_index), &meta)) {
            if (meta.kind == L"image") ExtractAndCopyImageOcr(session, meta);
            else if (meta.kind == L"files") RevealClipInExplorer(meta);
            else if (!meta.url.empty()) OpenClipUrl(meta);
        }
        return true;
    }
    if (do_edit) {
        ClipMeta meta;
        if (RowMeta(session, static_cast<int>(target_index), &meta)) {
            const bool note_only = (meta.kind == L"image");
            PostUi([session, target_index, meta, note_only] {
                EditClipboardEntry(session, static_cast<int>(target_index),
                                   meta, note_only);
            });
        }
        return true;
    }
    if (do_pin || do_delete) {
        const std::vector<ClipMeta> entries =
            SelectedEntries(session, static_cast<int>(target_index));
        if (!entries.empty()) {
            if (do_pin) {
                bool all_pinned = true;
                for (const ClipMeta& e : entries) {
                    if (!e.pinned) all_pinned = false;
                }
                PinClipboardEntries(session, entries, !all_pinned);
            } else {
                DeleteClipboardEntries(session, entries);
            }
        }
        return true;
    }

    PostUi([session] { Render(session); });
    return true;
}

// ---- modal prompt / edit / import ------------------------------------------

struct PromptState {
    HWND window = nullptr;
    HWND edit = nullptr;
    bool done = false;
    bool ok = false;
    std::wstring value;
};

LRESULT CALLBACK PromptProc(HWND hwnd, UINT message, WPARAM wparam,
                            LPARAM lparam) {
    auto* state =
        reinterpret_cast<PromptState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
    ModalScope modal;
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
    const int x =
        owner_rect.left + (owner_rect.right - owner_rect.left - width) / 2;
    const int y =
        owner_rect.top + (owner_rect.bottom - owner_rect.top - height) / 2;

    HWND window = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, title,
        WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, width, height, owner, nullptr,
        GetModuleHandleW(nullptr), &state);
    if (!window) return false;
    SendMessageW(window, WM_SETTEXT, 0,
                 reinterpret_cast<LPARAM>(title ? title : L"PIME"));

    CreateWindowExW(0, L"STATIC", hint ? hint : L"", WS_CHILD | WS_VISIBLE, 16,
                    12, width - 32, 24, window, nullptr,
                    GetModuleHandleW(nullptr), nullptr);
    DWORD style = WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL;
    if (multiline) {
        style |= ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL;
    }
    state.edit = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", state.value.c_str(), style, 16, 42,
        width - 32, edit_h, window, reinterpret_cast<HMENU>(1001),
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
    CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                    width - 100, button_y, 80, 28, window,
                    reinterpret_cast<HMENU>(IDCANCEL),
                    GetModuleHandleW(nullptr), nullptr);

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(window, SW_SHOW);
    SetForegroundWindow(window);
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
        const LONG_PTR ex = GetWindowLongPtrW(owner, GWL_EXSTYLE);
        if ((ex & WS_EX_NOACTIVATE) == 0) {
            SetForegroundWindow(owner);
            SetFocus(owner);
        } else if (g_paste_target_hwnd && IsWindow(g_paste_target_hwnd)) {
            ForceTargetForeground(g_paste_target_hwnd);
        }
    }
    if (state.ok && value) *value = state.value;
    return state.ok;
}

void RefreshClipboardPanel(SessionId session) {
    ClipFields fields;
    fields["op"] = "refresh";
    RunClipboardCommand(session, fields, true);
}

void EditClipboardEntry(SessionId session, int index, const ClipMeta& meta,
                        bool note) {
    std::wstring text;
    if (note) {
        text = meta.note;
    } else {
        ReadClipText(meta, &text);
    }
    const wchar_t* title = note ? L"备注 / 搜索别名" : L"编辑剪贴板条目";
    const wchar_t* hint =
        note ? L"备注支持直接检索（含汉字拼音首字母），并显示在条目下方。"
             : L"修改后正文和预览会同步保存。";
    if (!PromptText(g_window.hwnd(), title, hint, !note, &text)) {
        Render(session);
        return;
    }
    ClipFields fields;
    fields["id"] = ClipEscape(meta.id);
    fields["index"] = std::to_string(index);
    if (note) {
        fields["op"] = "note";
        fields["text"] = ClipEscape(text);
        RunClipboardCommand(session, fields, true);
        g_window.ShowClipboardToast(L"备注已更新");
        return;
    }
    const ClipboardPolicy policy = CurrentPolicy();
    std::wstring relative = meta.text_file;
    if (relative.empty()) relative = L"payloads\\" + meta.id + L".txt";
    const std::string utf8 = ToUtf8(text);
    const std::vector<uint8_t> bytes(utf8.begin(), utf8.end());
    EnsureDirectory(ClipboardAssetPath(L"payloads"));
    WriteFileBytes(ClipboardAssetPath(relative), bytes);
    fields["op"] = "edit";
    fields["text"] = ClipEscape(
        static_cast<uint32_t>(text.size()) <= policy.inline_chars ? text : L"");
    fields["text_file"] = ClipEscape(relative);
    fields["preview"] = ClipEscape(ClipPreview(text, 120));
    fields["bytes"] = std::to_string(bytes.size());
    std::wstring color_hex;
    if (ParseColorText(text, &color_hex)) {
        fields["color"] = ClipEscape(color_hex);
    }
    RememberAsset(meta.id, meta.time_ms, bytes.size(), meta.pinned);
    SaveAssetIndex();
    RunClipboardCommand(session, fields, true);
    if (g_window.clipboard_preview_open() &&
        g_window.clipboard_preview_index() == index) {
        ClipMeta refreshed = meta;
        RowMeta(session, index, &refreshed);
        g_window.OpenClipboardPreview(index, refreshed, text);
    }
    g_window.ShowClipboardToast(L"条目内容已保存");
}

void ImportClipboardFiles(SessionId session) {
    ModalScope modal;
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

void PasteQueueStep() {
    if (g_paste_queue.empty()) {
        if (g_wake) KillTimer(g_wake, kPasteQueueTimer);
        return;
    }
    const ClipMeta meta = g_paste_queue.front();
    g_paste_queue.pop_front();
    WriteClipboardEntry(meta, false);
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(meta.id);
    SendClipboardCommand(ClipboardSession(), used);
    if (g_paste_target_hwnd && IsWindow(g_paste_target_hwnd)) {
        ForceTargetForeground(g_paste_target_hwnd);
    }
    SendPasteKey();
    if (g_paste_queue.empty() && g_wake) KillTimer(g_wake, kPasteQueueTimer);
}

void StartPasteQueue(SessionId session, std::vector<ClipMeta> entries) {
    if (entries.empty()) return;
    if (g_wake) KillTimer(g_wake, kPasteQueueTimer);
    bool was_standalone = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) was_standalone = it->second.clipboard_standalone;
    }
    g_paste_queue.clear();
    for (auto& entry : entries) g_paste_queue.push_back(std::move(entry));
    const ClipMeta first = g_paste_queue.front();
    g_paste_queue.pop_front();
    WriteClipboardEntry(first, false);
    ClipFields used;
    used["op"] = "used";
    used["id"] = ClipEscape(first.id);
    SendClipboardCommand(ClipboardSession(), used);
    CloseClipboardList(session);
    // First item is pasted on kDeferredPasteTimer; OnDeferredPasteTick chains
    // kPasteQueueTimer for remaining items after focus restoration finishes.
    PostUi([was_standalone] { ScheduleDeferredPaste(was_standalone); });
}

// ---- context menus ---------------------------------------------------------

enum : UINT {
    kClipMenuPreview = 1,
    kClipMenuPaste,
    kClipMenuPastePlain,
    kClipMenuCopy,
    kClipMenuCopyPlain,
    kClipMenuOcrImage,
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
    kClipMenuTogglePause,
    kClipMenuClearUnpinned,
    kClipMenuImport,
    kClipMenuSettings,
    kClipMenuJsonPretty,
    kClipMenuJsonMinify,
    kClipMenuUntrack,
    kClipMenuPdfLines,
    kClipMenuCleanWs,
    kClipMenuToUpper,
    kClipMenuToLower,
    kClipMenuBase64Enc,
    kClipMenuBase64Dec,
    kClipMenuUrlEnc,
    kClipMenuUrlDec,
};

void TransformAndCopy(const ClipMeta& meta, ClipTransform kind) {
    std::wstring text;
    if (!ReadClipText(meta, &text) || text.empty()) return;
    const std::wstring converted = TransformClipText(text, kind);
    if (converted == text) {
        g_window.ShowClipboardToast(L"当前内容无需转换");
        return;
    }
    WriteClipboardPlainText(converted);
    g_window.ShowClipboardToast(L"已转换并复制到剪贴板");
}

void ShowClipboardEntryMenu(SessionId session, int index, POINT screen) {
    ModalScope modal;
    ClipMeta meta;
    if (!RowMeta(session, index, &meta)) return;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.selected = static_cast<uint32_t>(index);
        }
    }
    Render(session);

    const std::vector<ClipMeta> selected = SelectedEntries(session, index);
    const bool batch = selected.size() > 1;

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kClipMenuPaste, L"粘贴\tEnter");
    if (meta.kind == L"text" || meta.kind == L"rich" || meta.kind == L"files") {
        AppendMenuW(menu, MF_STRING, kClipMenuPastePlain,
                    L"无格式纯文本粘贴\tShift+Enter");
    }
    AppendMenuW(menu, MF_STRING, kClipMenuCopy, L"仅复制\tCtrl+C");
    if (meta.kind == L"text" || meta.kind == L"rich") {
        AppendMenuW(menu, MF_STRING, kClipMenuCopyPlain,
                    L"复制为纯文本\tCtrl+Shift+C");
    }
    AppendMenuW(menu, MF_STRING, kClipMenuPreview,
                g_window.clipboard_preview_open() ? L"退出详情预览\tAlt+Enter"
                                                  : L"查看详情 / 大图预览\tAlt+Enter");

    if (meta.kind == L"image") {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kClipMenuOcrImage,
                    L"提取并复制图片文字 (OCR)\tCtrl+O");
        AppendMenuW(menu, MF_STRING, kClipMenuSaveImage, L"图片另存为…");
    }
    if (meta.kind == L"files") {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kClipMenuCopyFiles, L"复制文件路径");
        AppendMenuW(menu, MF_STRING, kClipMenuReveal,
                    L"在资源管理器中显示\tCtrl+O");
    }
    if (!meta.url.empty()) {
        AppendMenuW(menu, MF_STRING, kClipMenuOpenLink, L"打开链接\tCtrl+O");
    }
    if (meta.kind == L"text" || meta.kind == L"rich") {
        HMENU transform = CreatePopupMenu();
        AppendMenuW(transform, MF_STRING, kClipMenuJsonPretty, L"JSON 格式化");
        AppendMenuW(transform, MF_STRING, kClipMenuJsonMinify, L"JSON 压缩");
        AppendMenuW(transform, MF_STRING, kClipMenuUntrack,
                    L"去除链接跟踪参数");
        AppendMenuW(transform, MF_STRING, kClipMenuPdfLines, L"修复 PDF 断行");
        AppendMenuW(transform, MF_STRING, kClipMenuCleanWs,
                    L"清理多余空白与空行");
        AppendMenuW(transform, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(transform, MF_STRING, kClipMenuToUpper,
                    L"转为大写 (UPPER)");
        AppendMenuW(transform, MF_STRING, kClipMenuToLower,
                    L"转为小写 (lower)");
        AppendMenuW(transform, MF_STRING, kClipMenuBase64Enc, L"Base64 编码");
        AppendMenuW(transform, MF_STRING, kClipMenuBase64Dec, L"Base64 解码");
        AppendMenuW(transform, MF_STRING, kClipMenuUrlEnc, L"URL 编码");
        AppendMenuW(transform, MF_STRING, kClipMenuUrlDec, L"URL 解码");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(transform),
                    L"文本转换与净化");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kClipMenuNote, L"备注 / 搜索别名…");
    if (meta.kind == L"text" || meta.kind == L"rich" || meta.kind == L"files") {
        AppendMenuW(menu, MF_STRING, kClipMenuEdit, L"编辑文本…\tCtrl+E");
    }
    AppendMenuW(menu, MF_STRING | (meta.pinned ? MF_CHECKED : 0), kClipMenuPin,
                L"固定收藏\tCtrl+P");
    AppendMenuW(menu, MF_STRING, kClipMenuDelete, L"删除\tDelete");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (batch) {
        AppendMenuW(
            menu, MF_STRING, kClipMenuBatchPin,
            (L"固定所选（" + std::to_wstring(selected.size()) + L" 项）")
                .c_str());
        AppendMenuW(menu, MF_STRING, kClipMenuBatchQueue, L"依次连续粘贴所选");
        AppendMenuW(menu, MF_STRING, kClipMenuBatchDelete, L"批量删除所选");
    } else {
        AppendMenuW(menu, MF_STRING, kClipMenuQueue, L"连续粘贴此项");
    }

    const UINT command = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
        screen.x, screen.y, 0, g_window.hwnd(), nullptr);
    DestroyMenu(menu);

    switch (command) {
        case kClipMenuPreview:
            ToggleClipboardPreview(session, index);
            break;
        case kClipMenuPaste:
            PasteClipboardEntry(session, meta, false);
            break;
        case kClipMenuPastePlain:
            PasteClipboardEntry(session, meta, true);
            break;
        case kClipMenuCopy:
            CopyClipboardEntry(session, meta, false);
            break;
        case kClipMenuCopyPlain:
            CopyClipboardEntry(session, meta, true);
            break;
        case kClipMenuOcrImage:
            ExtractAndCopyImageOcr(session, meta);
            break;
        case kClipMenuCopyFiles: {
            std::wstring text;
            ReadClipText(meta, &text);
            WriteClipboardPlainText(text);
            g_window.ShowClipboardToast(L"已复制文件路径");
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
        case kClipMenuBatchPin: {
            bool all_pinned = true;
            for (const ClipMeta& entry : selected) {
                if (!entry.pinned) all_pinned = false;
            }
            PinClipboardEntries(session, selected, !all_pinned);
            break;
        }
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
        case kClipMenuCleanWs:
            TransformAndCopy(meta, ClipTransform::CleanWhitespace);
            break;
        case kClipMenuToUpper:
            TransformAndCopy(meta, ClipTransform::ToUpper);
            break;
        case kClipMenuToLower:
            TransformAndCopy(meta, ClipTransform::ToLower);
            break;
        case kClipMenuBase64Enc:
            TransformAndCopy(meta, ClipTransform::Base64Encode);
            break;
        case kClipMenuBase64Dec:
            TransformAndCopy(meta, ClipTransform::Base64Decode);
            break;
        case kClipMenuUrlEnc:
            TransformAndCopy(meta, ClipTransform::UrlEncode);
            break;
        case kClipMenuUrlDec:
            TransformAndCopy(meta, ClipTransform::UrlDecode);
            break;
        default:
            break;
    }
}

void ShowClipboardEmptyMenu(SessionId session, POINT screen) {
    ModalScope modal;
    const ClipboardPolicy policy = CurrentPolicy();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (policy.paused ? MF_CHECKED : 0),
                kClipMenuTogglePause,
                policy.paused ? L"恢复记录剪贴板" : L"暂停记录剪贴板");
    AppendMenuW(menu, MF_STRING, kClipMenuImport, L"导入文件到剪贴板…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kClipMenuClearUnpinned, L"清空所有未固定记录");
    AppendMenuW(menu, MF_STRING, kClipMenuSettings, L"打开剪贴板设置…");
    const UINT command = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
        screen.x, screen.y, 0, g_window.hwnd(), nullptr);
    DestroyMenu(menu);
    switch (command) {
        case kClipMenuTogglePause:
            ToggleClipboardPause();
            break;
        case kClipMenuImport:
            ImportClipboardFiles(session);
            break;
        case kClipMenuClearUnpinned:
            ClearClipboardUnpinned(session);
            break;
        case kClipMenuSettings:
            OpenClipboardSettingsWindow();
            break;
        default:
            break;
    }
}

}  // namespace pimewin
