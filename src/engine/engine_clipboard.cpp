// Clipboard & Content Hub controller for pime_engine.exe: non-blocking capture
// pipeline, offline OCR indexing, reliable physical-modifier hotkey hook,
// DeskBox-faithful Fluent 2 polymorphic card UX, ordered multi-select & merge
// copy, interactive sequential paste queue, lossless undo stack, and 0ms TSF
// direct commits.
#include "engine/engine_internal.h"

#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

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

// Soft-deleted asset IDs retained on disk so Ctrl+Z / [↶ 撤销] restores images,
// rich HTML/RTF, and external large text payloads losslessly.
std::set<std::wstring> g_soft_deleted_ids;

// Sticky 1-click Standard Card View vs Compact Single-Line View toggle override.
bool g_layout_override_set = false;
bool g_layout_override_standard = true;
std::string g_last_setting_panel_layout;

UINT g_hotkey_mods = MOD_CONTROL | MOD_ALT;
UINT g_hotkey_vk = 'V';
bool g_hotkey_off = false;
DWORD g_hotkey_last_err = 0;

HWND g_paste_target_hwnd = nullptr;
SessionId g_paste_tsf_session = 0;
std::atomic<SessionId> g_active_clipboard_panel_session{0};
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

// Interactive Sequential Paste Queue (protected by g_clip_meta_mutex).
bool g_paste_queue_live = false;
bool g_paste_queue_auto_timer = false;
std::deque<ClipMeta> g_paste_queue;

int g_deferred_paste_attempts = 0;
bool g_deferred_paste_need_settle = false;

void PopUtf8Scalar(std::string* text) {
    size_t i = text->size();
    while (i > 0 &&
           (static_cast<unsigned char>((*text)[i - 1]) & 0xC0) == 0x80) {
        --i;
    }
    if (i > 0) --i;
    text->erase(i);
}

void PurgeOverwrittenSoftDeletesLocked(std::set<std::wstring>* to_purge) {
    to_purge->swap(g_soft_deleted_ids);
}

void ExecuteSoftDeletePurge(const std::set<std::wstring>& candidates) {
    if (candidates.empty()) return;
    std::string history;
    if (!CoreEngine::Instance().StoreGet(kClipboardAlias, "history",
                                         &history)) {
        history.clear();
    }
    bool removed_any = false;
    for (const std::wstring& id : candidates) {
        if (id.empty()) continue;
        const std::string needle = "\"id\":\"" + ToUtf8(id) + "\"";
        if (history.find(needle) == std::string::npos) {
            RemoveClipAssets(id);
            removed_any = true;
        }
    }
    if (removed_any) SaveAssetIndex();
}

std::wstring FormatQueueHeadPreview(const ClipMeta& head) {
    if (head.kind == L"image") {
        if (head.img_w > 0 && head.img_h > 0) {
            return L"[图片 " + std::to_wstring(head.img_w) + L"×" +
                   std::to_wstring(head.img_h) + L"]";
        }
        return L"[图片]";
    }
    std::wstring raw = !head.preview.empty() ? head.preview : head.text;
    std::wstring out;
    out.reserve(std::min<size_t>(raw.size(), 52));
    bool ws = true;
    for (wchar_t c : raw) {
        if (c == L'\r' || c == L'\n' || c == L'\t' || c == L' ') {
            if (!ws) {
                out.push_back(L' ');
                ws = true;
            }
        } else {
            out.push_back(c);
            ws = false;
        }
        if (out.size() >= 48) {
            out += L"…";
            break;
        }
    }
    return out;
}

RECT ResolveBestCaretRect(const RECT& session_caret, HWND target_hwnd) {
    if (session_caret.left != 0 || session_caret.top != 0 ||
        session_caret.right != 0 || session_caret.bottom != 0) {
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
    return RECT{0, 0, 0, 0};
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
        self_rid = IsElevated() ? SECURITY_MANDATORY_HIGH_RID
                                : SECURITY_MANDATORY_MEDIUM_RID;
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    SetLastError(0);
    const DWORD target_rid = ProcessIntegrityRid(proc);
    const DWORD token_err = GetLastError();
    CloseHandle(proc);
    if (target_rid == 0) {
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
                 need_settle ? 50 : kDeferredPasteDelayMs, nullptr);
    }
}

void NoteCurrentClipboardId(const std::wstring& id) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
    g_last_clip_id = id;
}

}  // namespace

std::wstring CurrentLiveClipboardId() {
    std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
    return g_last_clip_id;
}

void PopulateClipboardOverlayMarks(SessionUi* ui, bool* out_queue_active,
                                   int* out_queue_count,
                                   std::wstring* out_queue_preview) {
    if (!ui) return;
    std::wstring live_id;
    bool q_active = false;
    int q_count = 0;
    std::wstring q_preview;
    std::unordered_map<std::wstring, int> queue_orders;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        live_id = g_last_clip_id;
        q_active = g_paste_queue_live || !g_paste_queue.empty();
        q_count = static_cast<int>(g_paste_queue.size());
        if (!g_paste_queue.empty()) {
            q_preview = FormatQueueHeadPreview(g_paste_queue.front());
            int ord = 0;
            for (const ClipMeta& qm : g_paste_queue) {
                ++ord;
                if (!qm.id.empty() && queue_orders.find(qm.id) == queue_orders.end()) {
                    queue_orders[qm.id] = ord;
                }
            }
        }
    }

    std::unordered_map<std::wstring, int> multi_orders;
    for (size_t i = 0; i < ui->clipboard_multi_order.size(); ++i) {
        multi_orders[ui->clipboard_multi_order[i]] = static_cast<int>(i + 1);
    }

    bool assigned_live = false;
    for (CandidateItem& item : ui->all_items) {
        if (!item.clip_entry || item.clip.id.empty()) {
            item.clip_selected = false;
            item.multi_order = 0;
            item.queue_order = 0;
            item.is_current_clip = false;
            continue;
        }
        const auto mit = multi_orders.find(item.clip.id);
        if (mit != multi_orders.end()) {
            item.clip_selected = true;
            item.multi_order = mit->second;
        } else {
            item.clip_selected = false;
            item.multi_order = 0;
        }
        const auto qit = queue_orders.find(item.clip.id);
        item.queue_order = (qit != queue_orders.end()) ? qit->second : 0;

        if (!assigned_live && !live_id.empty() && item.clip.id == live_id) {
            item.is_current_clip = true;
            assigned_live = true;
        } else {
            item.is_current_clip = false;
        }
    }

    if (out_queue_active) *out_queue_active = q_active;
    if (out_queue_count) *out_queue_count = q_count;
    if (out_queue_preview) *out_queue_preview = std::move(q_preview);
}

void FlushSoftDeletedClipAssets() {
    std::set<std::wstring> pending;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        PurgeOverwrittenSoftDeletesLocked(&pending);
    }
    ExecuteSoftDeletePurge(pending);
}

bool ClipboardPanelActive(SessionId* out_session) {
    const SessionId sid =
        g_active_clipboard_panel_session.load(std::memory_order_relaxed);
    if (!sid) return false;
    if (out_session) *out_session = sid;
    return true;
}

void SyncClipboardMouseHook(bool want) {
    if (!IsUiThread()) {
        PostUi([want] { SyncClipboardMouseHook(want); });
        return;
    }
    if (want && !g_mouse_hook) {
        g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, ClipboardMouseHookProc,
                                         GetModuleHandleW(nullptr), 0);
    } else if (!want && g_mouse_hook) {
        UnhookWindowsHookEx(g_mouse_hook);
        g_mouse_hook = nullptr;
    }
}

bool ClipboardModalOpen() { return g_modal_depth.load() > 0; }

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
    const std::string layout_str = PolicyText("panel_layout", "split");
    const bool setting_standard = (layout_str != "compact");
    policy.capture_text = PolicyBool("capture_text", true);
    policy.capture_images = PolicyBool("capture_images", true);
    policy.ocr_images = PolicyBool("ocr_images", true);
    policy.capture_files = PolicyBool("capture_files", true);
    policy.source_app = PolicyBool("source_app", true);
    policy.move_to_top = PolicyBool("move_to_top", true);
    policy.fetch_url_titles = PolicyBool("fetch_url_titles", true);
    policy.tabs[0] = true;                              // 全部
    policy.tabs[1] = true;                              // 文本
    policy.tabs[2] = PolicyBool("tabs_code", true);     // 代码
    policy.tabs[3] = PolicyBool("tabs_images", true);   // 图片
    policy.tabs[4] = PolicyBool("tabs_links", true);    // 链接
    policy.tabs[5] = PolicyBool("tabs_files", true);    // 文件
    policy.tabs[6] = PolicyBool("tabs_pinned", true);   // 收藏
    policy.tabs[7] = PolicyBool("tabs_hub", true);      // 百宝箱
    policy.secret_mode = PolicyText("secret_mode", "mask");
    policy.click_behavior = PolicyText("click_behavior", "paste_single");
    policy.double_copy = PolicyText("double_copy", "none");
    policy.hotkey = PolicyText("hotkey", "ctrl_alt_v");
    policy.excluded_apps = PolicyText("excluded_apps", "");
    policy.max_items = std::max(5u, PolicyUint("max_items", 300));
    policy.retention_days = PolicyUint("retention_days", 30);
    policy.inline_chars = std::max(64u, PolicyUint("inline_chars", 4096));
    policy.max_image_mb = std::max(1u, PolicyUint("max_image_mb", 32));
    const std::string density = PolicyText("density", "standard");
    policy.density = density == "compact" ? 0u : density == "relaxed" ? 2u : 1u;

    const std::wstring reg_base = ToUtf8(RegistryGetString(
        HKEY_CURRENT_USER, L"Software\\PIME", L"ClipboardViewModeBase", L"")) ==
                                          layout_str
                                      ? ToWide(layout_str)
                                      : std::wstring();
    DWORD reg_ov = RegistryGetDword(HKEY_CURRENT_USER, L"Software\\PIME",
                                    L"ClipboardViewModeOverride", 0);
    if (reg_base.empty()) {
        RegistrySetString(HKEY_CURRENT_USER, L"Software\\PIME",
                          L"ClipboardViewModeBase", ToWide(layout_str));
        if (!g_last_setting_panel_layout.empty() &&
            g_last_setting_panel_layout != layout_str) {
            reg_ov = 0;
            RegistrySetDword(HKEY_CURRENT_USER, L"Software\\PIME",
                             L"ClipboardViewModeOverride", 0);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_last_setting_panel_layout = layout_str;
        if (reg_ov == 1 || reg_ov == 2) {
            g_layout_override_set = true;
            g_layout_override_standard = (reg_ov == 2);
        } else {
            g_layout_override_set = false;
        }
        policy.split_layout = g_layout_override_set ? g_layout_override_standard
                                                    : setting_standard;
        g_policy = policy;
        g_policy_ready = true;
    }
    WriteLog(LogLevel::Info, "clipboard",
             "policy enabled=" + std::to_string(policy.enabled ? 1 : 0) +
                 " paused=" + std::to_string(policy.paused ? 1 : 0) +
                 " standard_view=" +
                 std::to_string(policy.split_layout ? 1 : 0) +
                 " ocr=" + std::to_string(policy.ocr_images ? 1 : 0) +
                 " items=" + std::to_string(policy.max_items) +
                 " retention=" + std::to_string(policy.retention_days) +
                 " hotkey=[" + policy.hotkey + "] secret=[" +
                 policy.secret_mode + "] click=[" + policy.click_behavior +
                 "] density=" + std::to_string(policy.density));
}

int ClipboardRowsForDensity(uint32_t density) {
    if (density == 0) return 9;
    if (density == 2) return 5;
    return 6;
}

int ClipboardRows() {
    return ClipboardRowsForDensity(CurrentPolicy().density);
}

ClipboardStyle PanelStyle() {
    const ClipboardPolicy policy = CurrentPolicy();
    ClipboardStyle style;
    style.density = policy.density;
    style.show_source = policy.source_app;
    style.paused = policy.paused;
    style.split_layout = policy.split_layout;
    for (int i = 0; i < kClipTabCount; ++i) style.tabs[i] = policy.tabs[i];
    return style;
}

void ToggleClipboardPanelLayout() {
    bool now_standard = true;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_policy.split_layout = !g_policy.split_layout;
        g_layout_override_set = true;
        g_layout_override_standard = g_policy.split_layout;
        now_standard = g_policy.split_layout;
        if (g_shown) {
            const auto it = g_ui.find(g_shown);
            if (it != g_ui.end()) it->second.clipboard_scroll_to_sel = true;
        }
    }
    RegistrySetDword(HKEY_CURRENT_USER, L"Software\\PIME",
                     L"ClipboardViewModeOverride", now_standard ? 2u : 1u);
    g_window.SetClipboardStyle(PanelStyle());
    if (g_shown && g_window.showing_clipboard()) {
        Render(g_shown);
        g_window.ShowClipboardToast(now_standard ? L"标准多态卡片视图"
                                                 : L"紧凑单行列表视图");
    }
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
                     " err=" + std::to_string(err) +
                     " (using WH_KEYBOARD_LL physical fallback)");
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
        vk = 'V';
    } else if (policy.hotkey == "alt_v") {
        mods = MOD_ALT;
        vk = 'V';
    } else if (policy.hotkey == "ctrl_shift_v") {
        mods = MOD_CONTROL | MOD_SHIFT;
        vk = 'V';
    } else if (policy.hotkey == "alt_c") {
        mods = MOD_ALT;
        vk = 'C';
    } else if (policy.hotkey == "ctrl_alt_v") {
        mods = MOD_CONTROL | MOD_ALT;
        vk = 'V';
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
    NoteCurrentClipboardId(meta.id);
    if (meta.kind != L"hub") {
        ClipFields used;
        used["op"] = "used";
        used["id"] = ClipEscape(meta.id);
        SendClipboardCommand(session, used);
    }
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
        if (g_paste_queue_live) {
            g_paste_queue.push_back(meta);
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
    FlushSoftDeletedClipAssets();
    std::lock_guard<std::mutex> lock(g_worker_mutex);
    g_worker_running = false;
}

namespace {

std::atomic<bool> g_ll_shift_down{false};
std::atomic<bool> g_ll_ctrl_down{false};
std::atomic<bool> g_ll_alt_down{false};
std::atomic<bool> g_ll_win_down{false};
std::atomic<bool> g_ll_shift_chord{false};
std::atomic<bool> g_ll_last_shift_up_chord{false};
std::atomic<uint64_t> g_ll_last_shift_up_tick{0};
std::atomic<uint64_t> g_ll_last_chord_tick{0};

bool OtherModifierOrMouseDown(bool check_mouse_history) {
    const SHORT mouse_mask = check_mouse_history ? static_cast<SHORT>(0x8001)
                                                 : static_cast<SHORT>(0x8000);
    return g_ll_ctrl_down.load(std::memory_order_relaxed) ||
           g_ll_alt_down.load(std::memory_order_relaxed) ||
           g_ll_win_down.load(std::memory_order_relaxed) ||
           (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0 ||
           (GetAsyncKeyState(VK_LBUTTON) & mouse_mask) != 0 ||
           (GetAsyncKeyState(VK_RBUTTON) & mouse_mask) != 0 ||
           (GetAsyncKeyState(VK_MBUTTON) & mouse_mask) != 0;
}

void InjectMenuSuppressMask() {
    INPUT mask[2] = {};
    mask[0].type = INPUT_KEYBOARD;
    mask[0].ki.wVk = 0xFF;
    mask[1].type = INPUT_KEYBOARD;
    mask[1].ki.wVk = 0xFF;
    mask[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, mask, sizeof(INPUT));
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
            const bool is_ctrl = info->vkCode == VK_LCONTROL ||
                                 info->vkCode == VK_RCONTROL ||
                                 info->vkCode == VK_CONTROL;
            const bool is_alt = info->vkCode == VK_LMENU ||
                                info->vkCode == VK_RMENU ||
                                info->vkCode == VK_MENU;
            const bool is_win =
                info->vkCode == VK_LWIN || info->vkCode == VK_RWIN;
            const bool is_shift = info->vkCode == VK_LSHIFT ||
                                  info->vkCode == VK_RSHIFT ||
                                  info->vkCode == VK_SHIFT;

            if (is_ctrl) {
                g_ll_ctrl_down.store(is_down, std::memory_order_relaxed);
            }
            if (is_alt) {
                g_ll_alt_down.store(is_down, std::memory_order_relaxed);
                if (is_up) s_alt_menu_masked = false;
            }
            if (is_win) {
                g_ll_win_down.store(is_down, std::memory_order_relaxed);
            }
            if (is_down && !is_ctrl &&
                g_ll_ctrl_down.load(std::memory_order_relaxed) &&
                (GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0 &&
                (GetAsyncKeyState(VK_LCONTROL) & 0x8000) == 0 &&
                (GetAsyncKeyState(VK_RCONTROL) & 0x8000) == 0) {
                g_ll_ctrl_down.store(false, std::memory_order_relaxed);
            }
            if (is_down && !is_alt &&
                g_ll_alt_down.load(std::memory_order_relaxed) &&
                (info->flags & LLKHF_ALTDOWN) == 0 &&
                (GetAsyncKeyState(VK_MENU) & 0x8000) == 0 &&
                (GetAsyncKeyState(VK_LMENU) & 0x8000) == 0 &&
                (GetAsyncKeyState(VK_RMENU) & 0x8000) == 0) {
                g_ll_alt_down.store(false, std::memory_order_relaxed);
            }
            if (is_down && !is_win &&
                g_ll_win_down.load(std::memory_order_relaxed) &&
                (GetAsyncKeyState(VK_LWIN) & 0x8000) == 0 &&
                (GetAsyncKeyState(VK_RWIN) & 0x8000) == 0) {
                g_ll_win_down.store(false, std::memory_order_relaxed);
            }

            if (is_up && digit_idx >= 0 && s_alt_digit_swallowed[digit_idx]) {
                s_alt_digit_swallowed[digit_idx] = false;
                return 1;
            }
            if (is_shift) {
                if (is_down) {
                    if (!g_ll_shift_down.load(std::memory_order_relaxed)) {
                        s_shift_vk = info->vkCode;
                        g_ll_shift_down.store(true, std::memory_order_relaxed);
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
            const bool ctrl =
                g_ll_ctrl_down.load(std::memory_order_relaxed) ||
                (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0;
            const bool alt =
                g_ll_alt_down.load(std::memory_order_relaxed) ||
                (info->flags & LLKHF_ALTDOWN) != 0 ||
                wparam == WM_SYSKEYDOWN ||
                (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_LMENU) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
            const bool shift =
                g_ll_shift_down.load(std::memory_order_relaxed) ||
                (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool win =
                g_ll_win_down.load(std::memory_order_relaxed) ||
                (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;

            if (digit_idx >= 0 && alt && !ctrl && !shift && !win) {
                const uint32_t digit_vk =
                    static_cast<uint32_t>('0' + digit_idx);
                SessionId target_session = 0;
                if (CanInterceptAltDigitNow(digit_vk, &target_session)) {
                    s_alt_digit_swallowed[digit_idx] = true;
                    if (!s_alt_menu_masked) {
                        s_alt_menu_masked = true;
                        InjectMenuSuppressMask();
                    }
                    PostUi([target_session, digit_vk] {
                        DispatchHookAltDigit(target_session, digit_vk);
                    });
                    return 1;
                }
            }

            if (!g_clipboard_hotkey && !g_hotkey_off &&
                info->vkCode == g_hotkey_vk && CurrentPolicy().enabled) {
                const bool want_ctrl = (g_hotkey_mods & MOD_CONTROL) != 0;
                const bool want_alt = (g_hotkey_mods & MOD_ALT) != 0;
                const bool want_win = (g_hotkey_mods & MOD_WIN) != 0;
                const bool want_shift = (g_hotkey_mods & MOD_SHIFT) != 0;
                if (ctrl == want_ctrl && alt == want_alt && win == want_win &&
                    shift == want_shift) {
                    if (!s_hotkey_down) {
                        s_hotkey_down = true;
                        if (want_shift) NoteShiftedKey();
                        if (want_win || want_alt) {
                            s_alt_menu_masked = true;
                            InjectMenuSuppressMask();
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
        if (g_deferred_paste_need_settle && g_wake) {
            g_deferred_paste_need_settle = false;
            SetTimer(g_wake, kDeferredPasteTimer, 55, nullptr);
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
    bool step_more = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        step_more = g_paste_queue_auto_timer && !g_paste_queue.empty();
    }
    if (step_more && g_wake) {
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

    SessionId live_tsf = 0;
    SessionId fallback_tsf = 0;
    bool reset_matched_composition = false;
    RECT matched_caret{};
    SessionId session = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const SessionId cand = g_active_session;
        auto it = (cand != 0 && cand != g_clipboard_session)
                      ? g_ui.find(cand)
                      : g_ui.end();
        if (it != g_ui.end() && norm_app(it->second.app) == "pime_engine") {
            it = g_ui.end();
        }
        if (it != g_ui.end() && !fg_norm.empty() && !it->second.app.empty() &&
            fg_norm != norm_app(it->second.app)) {
            it = g_ui.end();
        }
        if (it != g_ui.end()) {
            live_tsf = it->first;
            matched_caret = it->second.caret;
            if (!it->second.composition.empty() || it->second.url_mode) {
                reset_matched_composition = true;
                it->second.composition.clear();
                it->second.composition_cursor = 0;
                it->second.url_mode = false;
                it->second.url_text.clear();
                ClearCandidates(it->second);
            }
        } else if (!fg_norm.empty() && fg_norm != "pime_engine") {
            for (const auto& entry : g_ui) {
                if (entry.first == g_clipboard_session) continue;
                const std::string entry_norm = norm_app(entry.second.app);
                if (!entry_norm.empty() && entry_norm != "pime_engine" &&
                    entry_norm == fg_norm && entry.first > fallback_tsf) {
                    fallback_tsf = entry.first;
                }
            }
        }
    }

    const SessionId matched_tsf = live_tsf ? live_tsf : fallback_tsf;
    const bool standalone = (live_tsf == 0);
    const RECT resolved_caret =
        ResolveBestCaretRect(matched_caret, g_paste_target_hwnd);

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_paste_tsf_session = matched_tsf;
        session = g_clipboard_session ? g_clipboard_session : matched_tsf;
        if (!session) {
            WriteLog(LogLevel::Warn, "clipboard",
                     "open failed (no clipboard session)");
            return;
        }
        SessionUi& ui = g_ui[session];
        ui.page_size = CoreEngine::Instance().page_size();
        ui.vertical = g_settings.candidate_vertical != 0;
        ui.clipboard_mode = true;
        ui.clipboard_standalone = standalone;
        ui.clipboard_search_open = false;
        ui.clipboard_preserve_sel = false;
        ui.clipboard_scroll_to_sel = true;
        ui.clipboard_query.clear();
        ui.clipboard_filter = 0;
        ui.clipboard_hub_cat = 0;
        ui.clipboard_first = 0;
        ui.clipboard_multi_mode = false;
        ui.clipboard_multi_order.clear();
        ui.clipboard_multi_anchor.clear();
        ui.selected = 0;
        ui.caret = resolved_caret;
    }

    if (reset_matched_composition && live_tsf) {
        CoreEngine::Instance().Reset(live_tsf);
        UiCommand clear_comp;
        clear_comp.kind = UiKind::Composition;
        clear_comp.text.clear();
        clear_comp.cursor = 0;
        PushHostCommands(live_tsf, {std::move(clear_comp)});
        PushInputState(live_tsf);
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
                it->second.clipboard_search_open = false;
                it->second.clipboard_query.clear();
                it->second.clipboard_filter = 0;
                it->second.clipboard_hub_cat = 0;
                it->second.clipboard_first = 0;
                ClearCandidates(it->second);
            }
        }
        g_active_clipboard_panel_session.store(0, std::memory_order_relaxed);
        PushInputState(session);
        if (matched_tsf && matched_tsf != session) PushInputState(matched_tsf);
        return;
    }

    // Seed CurrentLiveClipboardId on cold start if empty so DeskBox's 3x14
    // CurrentClipboardIndicator lights up immediately on the first summon!
    if (CurrentLiveClipboardId().empty()) {
        const std::wstring os_txt = ReadCurrentOsClipboardText();
        if (!os_txt.empty()) {
            std::wstring matched_id;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(session);
                if (it != g_ui.end()) {
                    for (const CandidateItem& ci : it->second.all_items) {
                        if (!ci.clip_entry || ci.clip.kind == L"hub") continue;
                        if ((!ci.clip.text.empty() && ci.clip.text == os_txt) ||
                            (ci.clip.text.empty() && ci.clip.preview == os_txt)) {
                            matched_id = ci.clip.id;
                            break;
                        }
                    }
                }
            }
            if (!matched_id.empty()) NoteCurrentClipboardId(matched_id);
        }
    }

    g_active_clipboard_panel_session.store(session, std::memory_order_relaxed);
    SyncClipboardMouseHook(true);
    WriteLog(LogLevel::Info, "clipboard",
             "open session=" + std::to_string(session) +
                 " target_tsf=" + std::to_string(matched_tsf));
    PushInputState(session);
    if (matched_tsf && matched_tsf != session) PushInputState(matched_tsf);
    Render(session);
}

void CloseClipboardList(SessionId session) {
    bool was_up = false;
    bool was_standalone = false;
    const SessionId paired_tsf = g_paste_tsf_session;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end() && it->second.clipboard_mode) {
            was_standalone = it->second.clipboard_standalone;
            it->second.clipboard_mode = false;
            it->second.clipboard_standalone = false;
            it->second.clipboard_search_open = false;
            it->second.clipboard_preserve_sel = false;
            it->second.clipboard_scroll_to_sel = true;
            it->second.clipboard_query.clear();
            it->second.clipboard_filter = 0;
            it->second.clipboard_hub_cat = 0;
            it->second.clipboard_first = 0;
            it->second.clipboard_multi_mode = false;
            it->second.clipboard_multi_order.clear();
            it->second.clipboard_multi_anchor.clear();
            ClearCandidates(it->second);
            was_up = true;
        }
    }
    if (g_active_clipboard_panel_session.load(std::memory_order_relaxed) ==
        session) {
        g_active_clipboard_panel_session.store(0, std::memory_order_relaxed);
    }
    SyncClipboardMouseHook(false);
    if (!was_up) return;
    WriteLog(LogLevel::Info, "clipboard",
             "close session=" + std::to_string(session));
    CoreEngine::Instance().Clipboard(session, PIME_CLIPBOARD_CLOSE,
                                     std::string());
    PushInputState(session);
    if (paired_tsf && paired_tsf != session) PushInputState(paired_tsf);
    const HWND restore = was_standalone ? g_paste_target_hwnd : nullptr;
    auto hide_ui = [session, restore] {
        g_window.CloseClipboardPreview();
        Render(session);
        if (restore && IsWindow(restore) &&
            GetForegroundWindow() == g_window.hwnd()) {
            ForceTargetForeground(restore);
        }
    };
    if (IsUiThread()) {
        hide_ui();
    } else {
        PostUi(std::move(hide_ui));
    }
}

void OnTargetSessionFocusLost(SessionId lost_session) {
    if (!lost_session || ClipboardModalOpen()) return;
    SessionId clip_sid = 0;
    if (!ClipboardPanelActive(&clip_sid) || !clip_sid) return;
    bool should_close = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (lost_session == clip_sid) {
            should_close = true;
        } else if (lost_session == g_paste_tsf_session) {
            const auto it = g_ui.find(clip_sid);
            if (it != g_ui.end() && it->second.clipboard_mode &&
                !it->second.clipboard_standalone) {
                should_close = true;
            }
        }
    }
    if (should_close) {
        CloseClipboardList(clip_sid);
    }
}

void NotifyClipboardClosedByCommands(SessionId session) {
    if (g_active_clipboard_panel_session.load(std::memory_order_relaxed) ==
        session) {
        g_active_clipboard_panel_session.store(0, std::memory_order_relaxed);
    }
    SyncClipboardMouseHook(false);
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
    if (!ui.clipboard_multi_order.empty()) {
        std::unordered_map<std::wstring, ClipMeta> by_id;
        for (const CandidateItem& item : ui.all_items) {
            if (item.clip_entry && !item.clip.id.empty()) {
                by_id[item.clip.id] = item.clip;
            }
        }
        for (const std::wstring& id : ui.clipboard_multi_order) {
            const auto fit = by_id.find(id);
            if (fit != by_id.end()) entries.push_back(fit->second);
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
    if (meta.sub == L"template" || HasClipTemplateVars(meta.text)) {
        const std::wstring prev_os = ReadCurrentOsClipboardText();
        std::wstring raw_tpl;
        if (!ReadClipText(meta, &raw_tpl)) raw_tpl = meta.text;
        wrote = WriteClipboardPlainText(ExpandClipTemplate(raw_tpl, prev_os));
    } else if (plain) {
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
        PostUi([] { g_window.ShowClipboardToast(L"写入剪贴板失败"); });
        return;
    }
    NoteCurrentClipboardId(meta.id);
    const std::wstring id = meta.id;
    PostUi([session, id, plain] {
        g_window.FlashClipboardCopied(id);
        Render(session);
        g_window.ShowClipboardToast(plain ? L"已复制纯文本" : L"已复制");
    });
}

void PasteRawClipboardText(SessionId session, const std::wstring& text,
                           bool copy_only) {
    if (text.empty()) return;
    if (!WriteClipboardPlainText(text)) {
        PostUi([] { g_window.ShowClipboardToast(L"写入剪贴板失败"); });
        return;
    }
    if (copy_only) {
        const std::wstring short_val = ClipPreview(text, 24);
        PostUi([short_val] {
            g_window.ShowClipboardToast(L"已复制 " + short_val);
        });
        return;
    }
    bool was_standalone = true;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) was_standalone = it->second.clipboard_standalone;
    }
    const bool uipi_higher = IsTargetHigherIntegrity(g_paste_target_hwnd);
    const SessionId tsf_target = g_paste_tsf_session;
    CloseClipboardList(session);
    if ((!was_standalone || uipi_higher) && tsf_target && text.size() <= 65536) {
        UiCommand cmd;
        cmd.kind = UiKind::Commit;
        cmd.text = ToUtf8(text);
        PushHostCommands(tsf_target, {std::move(cmd)});
    } else {
        PostUi([was_standalone] { ScheduleDeferredPaste(was_standalone); });
    }
}

void PasteClipboardEntry(SessionId session, const ClipMeta& meta, bool plain) {
    if (meta.id.empty() || meta.kind.empty() || meta.kind == L"placeholder") {
        return;
    }
    std::wstring prev_os_clip;
    if (meta.sub == L"template" || HasClipTemplateVars(meta.text)) {
        prev_os_clip = ReadCurrentOsClipboardText();
    }

    bool wrote = false;
    std::wstring resolved_text;
    if (plain && meta.kind == L"image") {
        resolved_text = meta.ocr;
        if (resolved_text.empty()) {
            ExtractClipImageOcr(meta, &resolved_text);
        }
        if (!resolved_text.empty()) {
            wrote = WriteClipboardPlainText(resolved_text);
        } else {
            wrote = WriteClipboardEntry(meta, false);
        }
    } else if (meta.sub == L"template" || HasClipTemplateVars(meta.text)) {
        std::wstring raw_tpl;
        if (!ReadClipText(meta, &raw_tpl)) raw_tpl = meta.text;
        resolved_text = ExpandClipTemplate(raw_tpl, prev_os_clip);
        wrote = WriteClipboardPlainText(resolved_text);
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
        PostUi([] { g_window.ShowClipboardToast(L"写入剪贴板失败"); });
        return;
    }
    NoteCurrentClipboardId(meta.id);

    bool was_standalone = true;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) was_standalone = it->second.clipboard_standalone;
    }
    const bool uipi_higher = IsTargetHigherIntegrity(g_paste_target_hwnd);
    const SessionId commit_sid =
        !was_standalone ? g_paste_tsf_session
                        : (uipi_higher ? g_paste_tsf_session : 0);

    std::wstring direct_commit;
    if (commit_sid) {
        if (!resolved_text.empty()) {
            direct_commit = resolved_text;
        } else if (meta.kind == L"text" || meta.kind == L"hub" ||
                   (plain && meta.kind != L"image") ||
                   (meta.kind == L"rich" && uipi_higher)) {
            ReadClipText(meta, &direct_commit);
        }
    }
    const bool use_tsf_commit =
        commit_sid != 0 && !direct_commit.empty() &&
        direct_commit.size() <= 65536;

    WriteLog(LogLevel::Info, "clipboard",
             "paste kind=[" + ToUtf8(meta.kind) + "] sub=[" +
                 ToUtf8(meta.sub) + "] plain=" + std::to_string(plain ? 1 : 0) +
                 " via=" + (use_tsf_commit ? "tsf_commit" : "ctrl_v") +
                 " uipi=" + std::to_string(uipi_higher ? 1 : 0));

    if (meta.kind != L"hub") {
        ClipFields used;
        used["op"] = "used";
        used["id"] = ClipEscape(meta.id);
        SendClipboardCommand(session, used);
    }
    CloseClipboardList(session);
    if (use_tsf_commit) {
        UiCommand cmd;
        cmd.kind = UiKind::Commit;
        cmd.text = ToUtf8(direct_commit);
        PushHostCommands(commit_sid, {std::move(cmd)});
    } else {
        PostUi([was_standalone] { ScheduleDeferredPaste(was_standalone); });
    }
}

void RunClipboardQuickAction(SessionId session, int index) {
    ClipMeta meta;
    if (!RowMeta(session, index, &meta)) return;
    if (meta.sub == L"url" || !meta.url.empty()) {
        OpenClipUrl(meta);
        return;
    }
    if (meta.kind == L"image") {
        ModalScope modal;
        SaveClipImage(g_window.hwnd(), meta);
        return;
    }
    if (meta.kind == L"files") {
        RevealClipInExplorer(meta);
        return;
    }
    if (!meta.otp.empty() || meta.sub == L"math" || meta.sub == L"timestamp") {
        std::wstring full_text;
        ReadClipText(meta, &full_text);
        const ClipInsight insight = EvaluateClipInsight(meta, full_text);
        const std::wstring val =
            !insight.paste_value.empty() ? insight.paste_value : meta.otp;
        if (!val.empty() && WriteClipboardPlainText(val)) {
            g_window.FlashClipboardCopied(meta.id);
            g_window.ShowClipboardToast(L"已复制 " + ClipPreview(val, 22));
            return;
        }
    }
    CopyClipboardEntry(session, meta, true);
}

void ExtractAndCopyImageOcr(SessionId session, const ClipMeta& meta) {
    if (meta.kind != L"image") return;
    std::wstring ocr_text;
    if (!ExtractClipImageOcr(meta, &ocr_text) || ocr_text.empty()) {
        PostUi([] {
            g_window.ShowClipboardToast(L"未识别到图片文字");
        });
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
    const std::wstring id = meta.id;
    PostUi([id] {
        g_window.FlashClipboardCopied(id);
        g_window.ShowClipboardToast(L"已提取并复制图片文字");
    });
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
        POINT pt{};
        GetCursorPos(&pt);
        ShowClipboardEntryMenu(session, index, pt);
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
        g_window.ShowClipboardToast(now_paused ? L"已暂停记录" : L"已恢复记录");
    }
}

void OpenClipboardSettingsWindow() {
    const std::wstring exe = PathJoin(ModuleDirectory(nullptr), L"pime.exe");
    if (g_shown) CloseClipboardList(g_shown);
    ShellExecuteW(nullptr, L"open", exe.c_str(), L"--page clipboard", nullptr,
                  SW_SHOWNORMAL);
}

void SetClipboardHubCategory(SessionId session, int cat) {
    cat = std::clamp(cat, 0, 4);
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.clipboard_hub_cat = cat;
            it->second.selected = 0;
            it->second.clipboard_first = 0;
            it->second.clipboard_scroll_to_sel = true;
        }
    }
    ClipFields fields;
    fields["op"] = "hub_cat";
    fields["cat"] = std::to_string(cat);
    RunClipboardCommand(session, fields, false);
}

void UndoClipboardAction(SessionId session) {
    int avail = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) avail = it->second.clipboard_undo_count;
    }
    if (avail <= 0) {
        PostUi([] { g_window.ShowClipboardToast(L"没有可撤销的操作"); });
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        g_soft_deleted_ids.clear();
    }
    ClipFields fields;
    fields["op"] = "undo";
    RunClipboardCommand(session, fields, false);
    PostUi([avail] {
        g_window.InvalidateThumbnails();
        g_window.ShowClipboardToast(L"已恢复 " + std::to_wstring(avail) +
                                    L" 条记录");
    });
}

void DeleteClipboardEntries(SessionId session,
                            const std::vector<ClipMeta>& entries) {
    std::vector<ClipMeta> deletable;
    for (const ClipMeta& e : entries) {
        if (e.kind != L"hub") deletable.push_back(e);
    }
    if (deletable.empty()) {
        PostUi([] {
            g_window.ShowClipboardToast(L"百宝箱内置条目无需删除");
        });
        return;
    }

    std::set<std::wstring> overwritten;
    std::wstring ids;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        PurgeOverwrittenSoftDeletesLocked(&overwritten);
        for (const ClipMeta& entry : deletable) {
            if (!ids.empty()) ids.push_back(L',');
            ids += entry.id;
            g_soft_deleted_ids.insert(entry.id);
        }
        g_paste_queue.erase(
            std::remove_if(g_paste_queue.begin(), g_paste_queue.end(),
                           [&](const ClipMeta& qm) {
                               for (const ClipMeta& d : deletable) {
                                   if (qm.id == d.id) return true;
                               }
                               return false;
                           }),
            g_paste_queue.end());
    }
    ExecuteSoftDeletePurge(overwritten);

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            auto& ord = it->second.clipboard_multi_order;
            for (const ClipMeta& entry : deletable) {
                ord.erase(std::remove(ord.begin(), ord.end(), entry.id),
                          ord.end());
            }
            if (ord.empty()) it->second.clipboard_multi_mode = false;
        }
    }
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "delete";
    fields["ids"] = ClipEscape(ids);
    RunClipboardCommand(session, fields, true);
    const size_t count = deletable.size();
    PostUi([count] {
        g_window.ShowClipboardToast(
            count > 1 ? (L"已删除 " + std::to_wstring(count) + L" 项")
                      : L"已删除 (Ctrl+Z 撤销)");
    });
}

void PinClipboardEntries(SessionId session,
                         const std::vector<ClipMeta>& entries, bool pinned) {
    if (entries.empty()) return;
    std::wstring ids;
    bool from_hub = false;
    for (const ClipMeta& entry : entries) {
        if (!ids.empty()) ids.push_back(L',');
        ids += entry.id;
        if (entry.kind == L"hub") {
            from_hub = true;
        } else {
            SetAssetPinned(entry.id, pinned);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.clipboard_multi_mode = false;
            it->second.clipboard_multi_order.clear();
            it->second.clipboard_multi_anchor.clear();
        }
    }
    ClipFields fields;
    fields["op"] = "batch";
    fields["action"] = "pin";
    fields["value"] = pinned ? "1" : "0";
    fields["ids"] = ClipEscape(ids);
    SaveAssetIndex();
    RunClipboardCommand(session, fields, true);
    PostUi([pinned, from_hub] {
        g_window.ShowClipboardToast(
            from_hub ? L"已克隆至收藏"
                     : (pinned ? L"已固定收藏" : L"已取消固定"));
    });
}

void ClearClipboardUnpinned(SessionId session) {
    std::set<std::wstring> overwritten;
    std::set<std::wstring> soft_ids;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            for (const CandidateItem& item : it->second.all_items) {
                if (item.clip_entry && !item.clip.pinned &&
                    item.clip.kind != L"hub" && !item.clip.id.empty()) {
                    soft_ids.insert(item.clip.id);
                }
            }
            it->second.clipboard_multi_mode = false;
            it->second.clipboard_multi_order.clear();
            it->second.clipboard_multi_anchor.clear();
            it->second.selected = 0;
            it->second.clipboard_first = 0;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        PurgeOverwrittenSoftDeletesLocked(&overwritten);
        g_soft_deleted_ids = std::move(soft_ids);
    }
    ExecuteSoftDeletePurge(overwritten);

    ClipFields fields;
    fields["op"] = "clear_unpinned";
    RunClipboardCommand(session, fields, false);
    PostUi([] { g_window.ShowClipboardToast(L"已清空未固定记录"); });
}

// ---- DeskBox Ordered Multi-Select & Merge Copy ----------------------------

void ToggleMultiSelectItem(SessionId session, int index, bool range_select) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end() || !it->second.clipboard_mode) return;
        SessionUi& ui = it->second;
        if (index < 0 || static_cast<size_t>(index) >= ui.all_items.size()) {
            return;
        }
        const CandidateItem& target = ui.all_items[index];
        if (!target.clip_entry || target.clip.id.empty()) return;

        ui.clipboard_multi_mode = true;
        ui.selected = static_cast<uint32_t>(index);
        auto& ord = ui.clipboard_multi_order;

        int anchor_idx = -1;
        if (range_select && !ui.clipboard_multi_anchor.empty()) {
            for (size_t i = 0; i < ui.all_items.size(); ++i) {
                if (ui.all_items[i].clip_entry &&
                    ui.all_items[i].clip.id == ui.clipboard_multi_anchor) {
                    anchor_idx = static_cast<int>(i);
                    break;
                }
            }
        }

        if (range_select && anchor_idx >= 0) {
            const int step = (anchor_idx <= index) ? 1 : -1;
            for (int k = anchor_idx;; k += step) {
                const CandidateItem& ci = ui.all_items[k];
                if (ci.clip_entry && !ci.clip.id.empty() &&
                    std::find(ord.begin(), ord.end(), ci.clip.id) ==
                        ord.end()) {
                    ord.push_back(ci.clip.id);
                }
                if (k == index) break;
            }
            ui.clipboard_multi_anchor = target.clip.id;
        } else {
            const auto eit = std::find(ord.begin(), ord.end(), target.clip.id);
            if (eit != ord.end()) {
                ord.erase(eit);
                if (ui.clipboard_multi_anchor == target.clip.id) {
                    ui.clipboard_multi_anchor =
                        ord.empty() ? std::wstring() : ord.back();
                }
            } else {
                ord.push_back(target.clip.id);
                ui.clipboard_multi_anchor = target.clip.id;
            }
        }
    }
    Render(session);
}

void ExitMultiSelectMode(SessionId session) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end()) return;
        it->second.clipboard_multi_mode = false;
        it->second.clipboard_multi_order.clear();
        it->second.clipboard_multi_anchor.clear();
    }
    Render(session);
}

UINT RunClipboardPopupMenu(SessionId session, HMENU menu, POINT screen) {
    static HWND s_menu_owner = nullptr;
    if (!s_menu_owner || !IsWindow(s_menu_owner)) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"PimeClipMenuHost";
        RegisterClassExW(&wc);
        s_menu_owner = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"PimeClipMenuHost", L"",
            WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    }
    bool standalone = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) standalone = it->second.clipboard_standalone;
    }
    HWND owner = standalone ? g_window.hwnd()
                            : (s_menu_owner ? s_menu_owner : g_window.hwnd());
    if (owner) ForceTargetForeground(owner);
    const UINT cmd = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
        screen.x, screen.y, 0, owner, nullptr);
    if (owner) PostMessageW(owner, WM_NULL, 0, 0);
    if (!standalone && g_paste_target_hwnd && IsWindow(g_paste_target_hwnd)) {
        ForceTargetForeground(g_paste_target_hwnd);
    } else if (standalone && g_window.hwnd() && IsWindow(g_window.hwnd())) {
        ForceTargetForeground(g_window.hwnd());
    }
    return cmd;
}

void MergeCopySelectedEntries(SessionId session, bool show_menu, POINT screen) {
    std::wstring sep = L"\r\n";
    if (show_menu) {
        ModalScope modal;
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 1, L"以换行连接 (\\n)");
        AppendMenuW(menu, MF_STRING, 2, L"以空行连接 (\\n\\n)");
        AppendMenuW(menu, MF_STRING, 3, L"以空格连接");
        AppendMenuW(menu, MF_STRING, 4, L"以逗号连接 (, )");
        const UINT pick = RunClipboardPopupMenu(session, menu, screen);
        DestroyMenu(menu);
        if (pick == 0) return;
        if (pick == 2) sep = L"\r\n\r\n";
        else if (pick == 3) sep = L" ";
        else if (pick == 4) sep = L", ";
    }

    const std::vector<ClipMeta> selected = SelectedEntries(session, -1);
    if (selected.empty()) return;

    std::wstring merged;
    size_t added = 0;
    for (const ClipMeta& m : selected) {
        std::wstring part;
        if (m.kind == L"image") {
            part = m.ocr;
        } else {
            ReadClipText(m, &part);
        }
        while (!part.empty() &&
               (part.back() == L'\r' || part.back() == L'\n')) {
            part.pop_back();
        }
        if (part.empty()) continue;
        if (added > 0) merged += sep;
        merged += part;
        ++added;
    }
    if (merged.empty()) {
        g_window.ShowClipboardToast(L"所选条目没有可合并的文本");
        return;
    }
    if (!WriteClipboardPlainText(merged)) {
        g_window.ShowClipboardToast(L"写入剪贴板失败");
        return;
    }
    ExitMultiSelectMode(session);
    g_window.ShowClipboardToast(L"已合并复制 " + std::to_wstring(added) + L" 项");
}

// ---- Interactive Sequential Paste Queue (DeskBox style) --------------------

void ToggleLivePasteQueue(SessionId session) {
    bool now_active = false;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        if (g_paste_queue_live || !g_paste_queue.empty()) {
            g_paste_queue_live = false;
            g_paste_queue_auto_timer = false;
            g_paste_queue.clear();
            now_active = false;
        } else {
            g_paste_queue_live = true;
            g_paste_queue_auto_timer = false;
            now_active = true;
        }
    }
    if (g_wake) KillTimer(g_wake, kPasteQueueTimer);
    Render(session);
    g_window.ShowClipboardToast(now_active ? L"连续粘贴队列已开启"
                                           : L"连续粘贴队列已关闭");
}

void EnqueuePasteQueueEntries(SessionId session,
                              const std::vector<ClipMeta>& entries) {
    if (entries.empty()) return;
    size_t added = 0;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        g_paste_queue_auto_timer = false;
        for (const ClipMeta& e : entries) {
            if (e.id.empty() || e.kind == L"placeholder") continue;
            g_paste_queue.push_back(e);
            ++added;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.clipboard_multi_mode = false;
            it->second.clipboard_multi_order.clear();
            it->second.clipboard_multi_anchor.clear();
        }
    }
    Render(session);
    if (added > 0) {
        g_window.ShowClipboardToast(L"已加入连续粘贴队列 (" +
                                    std::to_wstring(added) + L" 项)");
    }
}

void PasteNextFromQueue(SessionId session, bool plain) {
    ClipMeta head;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        if (g_paste_queue.empty()) return;
        head = g_paste_queue.front();
        g_paste_queue.pop_front();
        g_paste_queue_auto_timer = false;
    }
    PasteClipboardEntry(session, head, plain);
}

void SkipPasteQueueHead(SessionId session) {
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        if (!g_paste_queue.empty()) g_paste_queue.pop_front();
    }
    Render(session);
}

void StopPasteQueue(SessionId session) {
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        g_paste_queue_live = false;
        g_paste_queue_auto_timer = false;
        g_paste_queue.clear();
    }
    if (g_wake) KillTimer(g_wake, kPasteQueueTimer);
    Render(session);
    g_window.ShowClipboardToast(L"已退出连续粘贴队列");
}

void PasteQueueStep() {
    ClipMeta meta;
    bool empty_after = true;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        if (!g_paste_queue_auto_timer || g_paste_queue.empty()) {
            g_paste_queue_auto_timer = false;
            if (g_wake) KillTimer(g_wake, kPasteQueueTimer);
            return;
        }
        meta = g_paste_queue.front();
        g_paste_queue.pop_front();
        empty_after = g_paste_queue.empty();
        if (empty_after) g_paste_queue_auto_timer = false;
    }
    WriteClipboardEntry(meta, false);
    NoteCurrentClipboardId(meta.id);
    if (meta.kind != L"hub") {
        ClipFields used;
        used["op"] = "used";
        used["id"] = ClipEscape(meta.id);
        SendClipboardCommand(ClipboardSession(), used);
    }
    if (g_paste_target_hwnd && IsWindow(g_paste_target_hwnd)) {
        ForceTargetForeground(g_paste_target_hwnd);
    }
    SendPasteKey();
    if (empty_after && g_wake) KillTimer(g_wake, kPasteQueueTimer);
}

void StartPasteQueue(SessionId session, std::vector<ClipMeta> entries) {
    if (entries.empty()) return;
    if (g_wake) KillTimer(g_wake, kPasteQueueTimer);
    bool was_standalone = true;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) was_standalone = it->second.clipboard_standalone;
    }
    ClipMeta first;
    {
        std::lock_guard<std::mutex> lock(g_clip_meta_mutex);
        g_paste_queue.clear();
        for (auto& entry : entries) g_paste_queue.push_back(std::move(entry));
        first = g_paste_queue.front();
        g_paste_queue.pop_front();
        g_paste_queue_auto_timer = !g_paste_queue.empty();
    }
    WriteClipboardEntry(first, false);
    NoteCurrentClipboardId(first.id);
    if (first.kind != L"hub") {
        ClipFields used;
        used["op"] = "used";
        used["id"] = ClipEscape(first.id);
        SendClipboardCommand(ClipboardSession(), used);
    }
    CloseClipboardList(session);
    PostUi([was_standalone] { ScheduleDeferredPaste(was_standalone); });
}

// ---- shared keyboard handler (TSF + standalone, DeskBox-faithful) ----------

bool HandleClipboardKey(SessionId session, uint32_t keycode, uint32_t modifiers,
                        const std::string& text,
                        std::vector<UiCommand>* out_host_commands) {
    if (out_host_commands) out_host_commands->clear();
    const bool shift = (modifiers & 1) != 0;
    const bool ctrl = (modifiers & 2) != 0;
    const bool alt = (modifiers & 4) != 0;

    // 1. Peek & Quick-Edit view shortcuts.
    if (g_window.clipboard_preview_open()) {
        const int p_idx = g_window.clipboard_preview_index();
        ClipMeta p_meta;
        const bool have_meta = RowMeta(session, p_idx, &p_meta);
        if (keycode == VK_ESCAPE || keycode == VK_BACK ||
            keycode == VK_SPACE || (alt && keycode == VK_RETURN)) {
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
        if (keycode == VK_F2 && have_meta) {
            PostUi([session, p_idx, p_meta] {
                EditClipboardEntry(session, p_idx, p_meta, true);
            });
            return true;
        }
        if ((ctrl && keycode == 'E') && have_meta && p_meta.kind != L"image") {
            PostUi([session, p_idx, p_meta] {
                EditClipboardEntry(session, p_idx, p_meta, false);
            });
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

    // 2. Main Polymorphic Card Stream shortcuts.
    bool do_close = false;
    bool do_search = false;
    bool do_filter = false;
    bool do_hub_cat = false;
    bool do_pin = false;
    bool do_delete = false;
    bool do_copy = false;
    bool do_paste = false;
    bool do_preview = false;
    bool do_open_extra = false;
    bool do_edit = false;
    bool do_note = false;
    bool do_create = false;
    bool do_undo = false;
    bool do_toggle_layout = false;
    uint32_t target_index = 0;
    uint32_t filter_value = 0;
    int hub_cat_value = 0;
    std::string search_query;

    std::string pasted_query_utf8;
    if (ctrl && !alt && keycode == 'V') {
        std::wstring os_clip = ReadCurrentOsClipboardText();
        std::wstring clean;
        clean.reserve(std::min<size_t>(os_clip.size(), 128));
        bool prev_ws = true;
        for (wchar_t wc : os_clip) {
            if (wc == L'\r' || wc == L'\n' || wc == L'\t' || wc == L' ') {
                if (!prev_ws && clean.size() < 128) {
                    clean.push_back(L' ');
                    prev_ws = true;
                }
            } else if (wc >= 0x20) {
                if (clean.size() >= 128) break;
                clean.push_back(wc);
                prev_ws = false;
            }
        }
        while (!clean.empty() && clean.back() == L' ') clean.pop_back();
        pasted_query_utf8 = ToUtf8(clean);
    }

    const int vis_first = g_window.clipboard_rendered_first();
    const int vis_rows = std::max(1, g_window.clipboard_rendered_full_count());

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end() || !it->second.clipboard_mode ||
            !it->second.candidates_up) {
            return false;
        }
        SessionUi& ui = it->second;
        const int total = static_cast<int>(ui.all_items.size());
        ui.clipboard_first = std::clamp(vis_first, 0, std::max(0, total - 1));

        auto clamp_sel = [&]() {
            if (total <= 0) {
                ui.selected = 0;
                ui.clipboard_first = 0;
                return;
            }
            if (static_cast<int>(ui.selected) >= total) {
                ui.selected = static_cast<uint32_t>(total - 1);
            }
            ui.clipboard_scroll_to_sel = true;
        };
        if (total > 0 && static_cast<int>(ui.selected) >= total) {
            ui.selected = static_cast<uint32_t>(total - 1);
        }

        const bool search_active =
            ui.clipboard_search_open || !ui.clipboard_query.empty();

        int digit = 0;
        if ((alt || ctrl) && keycode >= '1' && keycode <= '9') {
            digit = static_cast<int>(keycode - '0');
        } else if (!search_active && !ctrl && !shift) {
            if (text.size() == 1 && text[0] >= '1' && text[0] <= '9') {
                digit = text[0] - '0';
            } else if (keycode >= '1' && keycode <= '9') {
                digit = static_cast<int>(keycode - '0');
            } else if (keycode >= VK_NUMPAD1 && keycode <= VK_NUMPAD9) {
                digit = static_cast<int>(keycode - VK_NUMPAD1) + 1;
            }
        }

        if (keycode == VK_ESCAPE) {
            if (ui.clipboard_multi_mode) {
                ui.clipboard_multi_mode = false;
                ui.clipboard_multi_order.clear();
                ui.clipboard_multi_anchor.clear();
            } else if (!ui.clipboard_query.empty()) {
                ui.clipboard_query.clear();
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.clipboard_scroll_to_sel = true;
                ui.page = 0;
                do_search = true;
            } else if (ui.clipboard_search_open) {
                ui.clipboard_search_open = false;
            } else if (ui.clipboard_filter == 7 && ui.clipboard_hub_cat != 0) {
                ui.clipboard_hub_cat = 0;
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.clipboard_scroll_to_sel = true;
                do_hub_cat = true;
                hub_cat_value = 0;
            } else {
                do_close = true;
            }
        } else if (keycode == VK_BACK) {
            if (!ui.clipboard_query.empty()) {
                PopUtf8Scalar(&ui.clipboard_query);
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.clipboard_scroll_to_sel = true;
                ui.page = 0;
                do_search = true;
            } else if (ui.clipboard_search_open) {
                ui.clipboard_search_open = false;
            }
        } else if (digit > 0 && ((alt || ctrl) || !search_active)) {
            const int slot = ui.clipboard_first + digit - 1;
            if (slot >= 0 && slot < total && ui.all_items[slot].clip_entry) {
                do_paste = true;
                target_index = static_cast<uint32_t>(slot);
            }
        } else if (ctrl && !alt && keycode == 'A' && !search_active) {
            ui.clipboard_multi_mode = true;
            for (const CandidateItem& ci : ui.all_items) {
                if (!ci.clip_entry || ci.clip.id.empty()) continue;
                if (std::find(ui.clipboard_multi_order.begin(),
                              ui.clipboard_multi_order.end(),
                              ci.clip.id) == ui.clipboard_multi_order.end()) {
                    ui.clipboard_multi_order.push_back(ci.clip.id);
                }
            }
            if (!ui.clipboard_multi_order.empty()) {
                ui.clipboard_multi_anchor = ui.clipboard_multi_order.back();
            }
        } else if (ctrl && !alt && keycode == 'V') {
            if (!pasted_query_utf8.empty()) {
                ui.clipboard_search_open = true;
                if (!ui.clipboard_query.empty() &&
                    ui.clipboard_query.back() != ' ') {
                    ui.clipboard_query.push_back(' ');
                }
                ui.clipboard_query += pasted_query_utf8;
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.clipboard_scroll_to_sel = true;
                ui.page = 0;
                do_search = true;
            }
        } else if (ctrl && !alt && keycode == 'F') {
            ui.clipboard_search_open = true;
        } else if (ctrl && !alt && keycode == 'Z') {
            do_undo = true;
        } else if (ctrl && !alt && keycode == 'N') {
            do_create = true;
        } else if (ctrl && !alt && keycode == 'L') {
            do_toggle_layout = true;
        } else if (alt && keycode == VK_RETURN) {
            do_preview = true;
            target_index = ui.selected;
        } else if (keycode == VK_F2) {
            do_note = true;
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
        } else if (keycode == VK_DELETE) {
            do_delete = true;
            target_index = ui.selected;
        } else if (alt && (keycode == VK_LEFT || keycode == VK_RIGHT) &&
                   ui.clipboard_filter == 7) {
            const int dir = keycode == VK_LEFT ? -1 : 1;
            ui.clipboard_hub_cat = (ui.clipboard_hub_cat + dir + 5) % 5;
            ui.selected = 0;
            ui.clipboard_first = 0;
            ui.clipboard_scroll_to_sel = true;
            do_hub_cat = true;
            hub_cat_value = ui.clipboard_hub_cat;
        } else if (keycode == VK_UP || keycode == VK_DOWN) {
            if (keycode == VK_UP && ui.selected > 0) {
                --ui.selected;
            } else if (keycode == VK_DOWN &&
                       ui.selected + 1 < static_cast<uint32_t>(total)) {
                ++ui.selected;
            }
            clamp_sel();
        } else if (keycode == VK_PRIOR || keycode == VK_NEXT) {
            if (total > 0) {
                const int delta = keycode == VK_PRIOR ? -vis_rows : vis_rows;
                ui.selected = static_cast<uint32_t>(std::clamp(
                    static_cast<int>(ui.selected) + delta, 0, total - 1));
                clamp_sel();
            }
        } else if (keycode == VK_HOME || keycode == VK_END) {
            if (total > 0) {
                ui.selected =
                    keycode == VK_HOME ? 0 : static_cast<uint32_t>(total - 1);
                clamp_sel();
            }
        } else if ((keycode == VK_LEFT || keycode == VK_RIGHT ||
                    keycode == VK_TAB) &&
                   (keycode == VK_TAB || ui.clipboard_query.empty())) {
            const int direction =
                (keycode == VK_LEFT || (keycode == VK_TAB && shift)) ? -1 : 1;
            int next = static_cast<int>(ui.clipboard_filter);
            for (int step = 0; step < kClipTabCount; ++step) {
                next = (next + direction + kClipTabCount) % kClipTabCount;
                if (g_policy.tabs[next]) break;
            }
            ui.clipboard_filter = static_cast<uint32_t>(next);
            ui.clipboard_search_open = false;
            if (ui.clipboard_filter != 7) ui.clipboard_hub_cat = 0;
            ui.selected = 0;
            ui.clipboard_first = 0;
            ui.clipboard_scroll_to_sel = true;
            do_filter = true;
            filter_value = ui.clipboard_filter;
        } else if (keycode == VK_RETURN) {
            if (ui.selected < ui.all_items.size() &&
                ui.all_items[ui.selected].clip_entry) {
                do_paste = true;
                target_index = ui.selected;
            }
        } else if (keycode == VK_SPACE || text == " ") {
            // DeskBox Spacebar behavior: toggles Peek/Quick-Edit when search is
            // closed, or separates multi-keyword search tokens when searching!
            if (!search_active) {
                do_preview = true;
                target_index = ui.selected;
            } else if (!ui.clipboard_query.empty()) {
                ui.clipboard_query.push_back(' ');
                ui.selected = 0;
                ui.clipboard_first = 0;
                ui.clipboard_scroll_to_sel = true;
                ui.page = 0;
                do_search = true;
            }
        } else if (!ctrl && !alt && text == "/" && !search_active) {
            // DeskBox '/' shortcut opens Search Bar cleanly
            ui.clipboard_search_open = true;
        } else if (!ctrl && !alt && !text.empty()) {
            ui.clipboard_search_open = true;
            ui.clipboard_query += text;
            ui.selected = 0;
            ui.clipboard_first = 0;
            ui.clipboard_scroll_to_sel = true;
            ui.page = 0;
            do_search = true;
        }
        search_query = ui.clipboard_query;
    }

    if (do_close) {
        CloseClipboardList(session);
        return true;
    }
    if (do_undo) {
        UndoClipboardAction(session);
        return true;
    }
    if (do_create) {
        PostUi([session] { CreateNewClipboardEntry(session); });
        return true;
    }
    if (do_toggle_layout) {
        PostUi([] { ToggleClipboardPanelLayout(); });
        return true;
    }
    if (do_hub_cat) {
        SetClipboardHubCategory(session, hub_cat_value);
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
        PostUi([session, target_index] {
            RunClipboardQuickAction(session, static_cast<int>(target_index));
        });
        return true;
    }
    if (do_edit || do_note) {
        ClipMeta meta;
        if (RowMeta(session, static_cast<int>(target_index), &meta)) {
            const bool note_only = do_note || (meta.kind == L"image");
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

// ---- modal prompt / create / edit / import ---------------------------------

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
    RECT owner_rect{0, 0, 520, 420};
    if (owner) GetWindowRect(owner, &owner_rect);
    const int width = 520;
    const int height = 114 + edit_h + (multiline ? 26 : 0);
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
                    12, width - 32, 26, window, nullptr,
                    GetModuleHandleW(nullptr), nullptr);
    DWORD style = WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL;
    if (multiline) {
        style |= ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL;
    }
    state.edit = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", state.value.c_str(), style, 16, 44,
        width - 32, edit_h, window, reinterpret_cast<HMENU>(1001),
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(state.edit, WM_SETFONT,
                 reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
                 TRUE);
    const int button_y = 44 + edit_h + 10;
    CreateWindowExW(0, L"BUTTON", L"保存",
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

void CreateNewClipboardEntry(SessionId session) {
    std::wstring text;
    const wchar_t* title = L"新建剪贴板条目 / 常用短语模板";
    const wchar_t* hint =
        L"支持多行文本、代码及动态变量（{{date}} {{time}} {{datetime}} {{uuid}} {{clipboard}}），自动收藏。";
    if (!PromptText(g_window.hwnd(), title, hint, true, &text) || text.empty()) {
        Render(session);
        return;
    }

    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    const uint64_t now_ms =
        (ui.QuadPart > 116444736000000000ull)
            ? ((ui.QuadPart - 116444736000000000ull) / 10000ull)
            : GetTickCount64();

    const std::wstring id = L"usr_" + std::to_wstring(now_ms);
    const std::string utf8 = ToUtf8(text);
    const std::vector<uint8_t> bytes(utf8.begin(), utf8.end());
    std::wstring relative = L"payloads\\" + id + L".txt";
    EnsureDirectory(ClipboardAssetPath(L"payloads"));
    WriteFileBytes(ClipboardAssetPath(relative), bytes);
    RememberAsset(id, now_ms, bytes.size(), true);
    SaveAssetIndex();

    const ClipboardPolicy policy = CurrentPolicy();
    ClipFields fields;
    fields["op"] = "create";
    fields["id"] = ClipEscape(id);
    fields["text"] = ClipEscape(
        static_cast<uint32_t>(text.size()) <= policy.inline_chars
            ? text
            : text.substr(0, policy.inline_chars));
    fields["text_file"] = ClipEscape(relative);
    fields["app"] = ClipEscape(L"手动新建");
    fields["time"] = std::to_string(now_ms);
    fields["pinned"] = "1";
    RunClipboardCommand(session, fields, false);
    g_window.ShowClipboardToast(L"已新建并固定收藏");
}

void EditClipboardEntry(SessionId session, int index, const ClipMeta& meta,
                        bool note) {
    std::wstring text;
    if (note) {
        text = meta.note;
    } else {
        ReadClipText(meta, &text);
    }
    const bool from_hub = (meta.kind == L"hub");
    const wchar_t* title =
        note ? L"备注 / 搜索别名"
             : (from_hub ? L"基于百宝箱模板自定义并收藏" : L"编辑剪贴板条目");
    const wchar_t* hint =
        note ? L"备注支持直接检索（含拼音首字母），并显示在卡片头部。"
             : L"修改后正文和预览同步保存（支持 {{date}}、{{time}}、{{uuid}} 等动态变量）。";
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
        if (g_window.clipboard_preview_open() &&
            g_window.clipboard_preview_index() == index) {
            ClipMeta refreshed = meta;
            RowMeta(session, index, &refreshed);
            std::wstring full_body;
            if (refreshed.kind != L"image") ReadClipText(refreshed, &full_body);
            g_window.OpenClipboardPreview(index, refreshed, full_body);
        }
        g_window.ShowClipboardToast(from_hub ? L"已克隆至收藏并更新备注"
                                             : L"备注已保存");
        return;
    }
    const ClipboardPolicy policy = CurrentPolicy();
    std::wstring relative = meta.text_file;
    const std::string utf8 = ToUtf8(text);
    const std::vector<uint8_t> bytes(utf8.begin(), utf8.end());
    if (!from_hub) {
        if (relative.empty()) relative = L"payloads\\" + meta.id + L".txt";
        EnsureDirectory(ClipboardAssetPath(L"payloads"));
        WriteFileBytes(ClipboardAssetPath(relative), bytes);
        RememberAsset(meta.id, meta.time_ms, bytes.size(), meta.pinned);
        SaveAssetIndex();
    }
    fields["op"] = "edit";
    fields["text"] = ClipEscape(
        (from_hub || static_cast<uint32_t>(text.size()) <= policy.inline_chars)
            ? text
            : text.substr(0, policy.inline_chars));
    if (!relative.empty()) fields["text_file"] = ClipEscape(relative);
    fields["preview"] = ClipEscape(ClipPreview(text, 160));
    fields["bytes"] = std::to_string(bytes.size());
    std::wstring color_hex;
    if (ParseColorText(text, &color_hex)) {
        fields["color"] = ClipEscape(color_hex);
    }
    RunClipboardCommand(session, fields, true);
    if (g_window.clipboard_preview_open() &&
        g_window.clipboard_preview_index() == index) {
        ClipMeta refreshed = meta;
        RowMeta(session, index, &refreshed);
        g_window.OpenClipboardPreview(index, refreshed, text);
    }
    g_window.ShowClipboardToast(from_hub ? L"已保存为自定义收藏"
                                         : L"条目内容已保存");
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

// ---- DeskBox Restrained Context Menu & 18 Developer Transforms -------------

enum : UINT {
    kClipMenuPreview = 1,
    kClipMenuPaste,
    kClipMenuPastePlain,
    kClipMenuInsightPaste,
    kClipMenuColorHex,
    kClipMenuColorRgb,
    kClipMenuColorHsl,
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
    kClipMenuEnqueueQueue,
    kClipMenuEnterMulti,
    kClipMenuAutoQueue,
    kClipMenuBatchPin,
    kClipMenuBatchDelete,
    kClipMenuBatchEnqueue,
    kClipMenuBatchMerge,
    kClipMenuCreateNew,
    kClipMenuUndo,
    kClipMenuToggleLayout,
    kClipMenuTogglePause,
    kClipMenuClearUnpinned,
    kClipMenuImport,
    kClipMenuSettings,
    kClipMenuJsonPretty,
    kClipMenuJsonMinify,
    kClipMenuPangu,
    kClipMenuSortUnique,
    kClipMenuNamingCycle,
    kClipMenuMdCode,
    kClipMenuMdQuote,
    kClipMenuExtractUrls,
    kClipMenuExtractNumbers,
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

void TransformAndCopyOrPaste(SessionId session, const ClipMeta& meta,
                             ClipTransform kind, bool also_paste) {
    std::wstring text;
    if (!ReadClipText(meta, &text) || text.empty()) return;
    const std::wstring converted = TransformClipText(text, kind);
    if (converted.empty()) {
        g_window.ShowClipboardToast(L"未提取到匹配内容");
        return;
    }
    if (converted == text && !also_paste) {
        g_window.ShowClipboardToast(L"当前内容无需转换");
        return;
    }
    if (also_paste) {
        PasteRawClipboardText(session, converted, false);
        return;
    }
    WriteClipboardPlainText(converted);
    g_window.FlashClipboardCopied(meta.id);
    g_window.ShowClipboardToast(L"已转换并复制：" + ClipPreview(converted, 22));
}

void ShowClipboardEntryMenu(SessionId session, int index, POINT screen) {
    ModalScope modal;
    ClipMeta meta;
    if (!RowMeta(session, index, &meta)) return;
    bool in_multi = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            it->second.selected = static_cast<uint32_t>(index);
            it->second.clipboard_scroll_to_sel = false;
            in_multi = it->second.clipboard_multi_mode;
        }
    }
    Render(session);

    std::wstring full_text;
    if (meta.kind != L"image") ReadClipText(meta, &full_text);
    const ClipInsight insight = EvaluateClipInsight(meta, full_text);

    const std::vector<ClipMeta> selected = SelectedEntries(session, index);
    const bool batch = selected.size() > 1;
    const bool is_hub = (meta.kind == L"hub");

    HMENU menu = CreatePopupMenu();
    // 1. Primary Paste / Plain Paste
    AppendMenuW(menu, MF_STRING, kClipMenuPaste,
                (meta.sub == L"template" || HasClipTemplateVars(meta.text))
                    ? L"展开动态变量并粘贴\tEnter"
                    : L"粘贴\tEnter");
    if (meta.kind == L"text" || meta.kind == L"rich" || meta.kind == L"files" ||
        meta.kind == L"hub") {
        AppendMenuW(menu, MF_STRING, kClipMenuPastePlain,
                    L"粘贴纯文本\tShift+Enter");
    }
    AppendMenuW(menu, MF_STRING, kClipMenuCopy, L"仅复制\tCtrl+C");

    // 2. Dynamic Contextual Action (DeskBox BuildContextualActionItem)
    if (!meta.url.empty()) {
        AppendMenuW(menu, MF_STRING, kClipMenuOpenLink, L"打开链接");
    } else if (meta.kind == L"image") {
        AppendMenuW(menu, MF_STRING, kClipMenuOcrImage,
                    L"提取图片文字 (OCR)\tCtrl+O");
        AppendMenuW(menu, MF_STRING, kClipMenuSaveImage, L"图片另存为…");
    } else if (meta.kind == L"files") {
        AppendMenuW(menu, MF_STRING, kClipMenuReveal,
                    L"在文件资源管理器中显示\tCtrl+O");
        AppendMenuW(menu, MF_STRING, kClipMenuCopyFiles, L"复制文件路径");
    }

    if (insight.kind == ClipInsightKind::Color) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (!insight.color_chips[0].empty()) {
            AppendMenuW(menu, MF_STRING, kClipMenuColorHex,
                        (L"复制 HEX：" + insight.color_chips[0]).c_str());
        }
        if (!insight.color_chips[1].empty()) {
            AppendMenuW(menu, MF_STRING, kClipMenuColorRgb,
                        (L"复制 RGB：" + insight.color_chips[1]).c_str());
        }
        if (!insight.color_chips[2].empty()) {
            AppendMenuW(menu, MF_STRING, kClipMenuColorHsl,
                        (L"复制 HSL：" + insight.color_chips[2]).c_str());
        }
    } else if (insight.kind != ClipInsightKind::None &&
               !insight.paste_value.empty()) {
        const std::wstring item_lbl =
            (insight.action_label.empty() ? L"粘贴衍生结果"
                                          : insight.action_label) +
            L" (" + ClipPreview(insight.headline, 22) + L")";
        AppendMenuW(menu, MF_STRING, kClipMenuInsightPaste, item_lbl.c_str());
    }

    // 3. Smart Clean & Developer Transforms
    if (meta.kind == L"text" || meta.kind == L"rich" || meta.kind == L"hub") {
        HMENU transform = CreatePopupMenu();
        AppendMenuW(transform, MF_STRING, kClipMenuUntrack,
                    L"复制纯净链接 (去除跟踪参数)");
        AppendMenuW(transform, MF_STRING, kClipMenuJsonPretty,
                    L"格式化 JSON 并复制");
        AppendMenuW(transform, MF_STRING, kClipMenuJsonMinify,
                    L"压缩 JSON 并复制");
        AppendMenuW(transform, MF_STRING, kClipMenuPdfLines,
                    L"合并 PDF 断行并复制");
        AppendMenuW(transform, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(transform, MF_STRING, kClipMenuPangu,
                    L"中英文自动加空格 (盘古排版)");
        AppendMenuW(transform, MF_STRING, kClipMenuCleanWs,
                    L"清理空白与多余空行");
        AppendMenuW(transform, MF_STRING, kClipMenuSortUnique,
                    L"按行排序并去重");
        AppendMenuW(transform, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(transform, MF_STRING, kClipMenuNamingCycle,
                    L"变量命名风格切换 (camel/snake/kebab)");
        AppendMenuW(transform, MF_STRING, kClipMenuToUpper, L"转为大写");
        AppendMenuW(transform, MF_STRING, kClipMenuToLower, L"转为小写");
        AppendMenuW(transform, MF_STRING, kClipMenuMdCode,
                    L"包装为 Markdown 代码块");
        AppendMenuW(transform, MF_STRING, kClipMenuMdQuote,
                    L"包装为 Markdown 引用");
        AppendMenuW(transform, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(transform, MF_STRING, kClipMenuExtractUrls, L"提取全部链接");
        AppendMenuW(transform, MF_STRING, kClipMenuExtractNumbers,
                    L"提取全部数字");
        AppendMenuW(transform, MF_STRING, kClipMenuBase64Enc, L"Base64 编码");
        AppendMenuW(transform, MF_STRING, kClipMenuBase64Dec, L"Base64 解码");
        AppendMenuW(transform, MF_STRING, kClipMenuUrlEnc, L"URL 编码");
        AppendMenuW(transform, MF_STRING, kClipMenuUrlDec, L"URL 解码");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(transform),
                    L"文本净化与开发转换");
    }

    // 4. Peek, Edit, Note & Pin
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kClipMenuPreview,
                g_window.clipboard_preview_open() ? L"退出预览\tSpace"
                                                  : L"预览与详情\tSpace");
    AppendMenuW(menu, MF_STRING, kClipMenuNote, L"备注与搜索别名…\tF2");
    if (meta.kind == L"text" || meta.kind == L"rich" || meta.kind == L"files" ||
        meta.kind == L"hub") {
        AppendMenuW(menu, MF_STRING, kClipMenuEdit,
                    is_hub ? L"自定义此模板…\tCtrl+E" : L"编辑内容…\tCtrl+E");
    }
    AppendMenuW(menu, MF_STRING | (meta.pinned ? MF_CHECKED : 0), kClipMenuPin,
                is_hub ? L"克隆至收藏\tCtrl+P"
                       : (meta.pinned ? L"取消固定\tCtrl+P" : L"固定\tCtrl+P"));

    // 5. Paste Queue & Multi-Select Workflow Handoffs
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (batch) {
        AppendMenuW(menu, MF_STRING, kClipMenuBatchMerge, L"合并复制所选");
        AppendMenuW(menu, MF_STRING, kClipMenuBatchEnqueue,
                    L"所选加入连续粘贴队列");
        AppendMenuW(menu, MF_STRING, kClipMenuAutoQueue, L"一键依次自动粘贴所选");
        AppendMenuW(
            menu, MF_STRING, kClipMenuBatchPin,
            (L"批量固定所选 (" + std::to_wstring(selected.size()) + L" 项)")
                .c_str());
        AppendMenuW(menu, MF_STRING, kClipMenuBatchDelete, L"批量删除所选");
    } else {
        AppendMenuW(menu, MF_STRING, kClipMenuEnqueueQueue,
                    L"加入连续粘贴队列");
        if (!in_multi) {
            AppendMenuW(menu, MF_STRING, kClipMenuEnterMulti, L"多选批量操作");
        }
    }

    if (!is_hub) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kClipMenuDelete, L"删除\tDelete");
    }

    const bool shift_held = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const UINT command = RunClipboardPopupMenu(session, menu, screen);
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
        case kClipMenuInsightPaste:
            PasteRawClipboardText(session, insight.paste_value, false);
            break;
        case kClipMenuColorHex:
            PasteRawClipboardText(session, insight.color_chips[0], true);
            break;
        case kClipMenuColorRgb:
            PasteRawClipboardText(session, insight.color_chips[1], true);
            break;
        case kClipMenuColorHsl:
            PasteRawClipboardText(session, insight.color_chips[2], true);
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
            g_window.FlashClipboardCopied(meta.id);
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
        case kClipMenuEnqueueQueue:
            EnqueuePasteQueueEntries(session, {meta});
            break;
        case kClipMenuBatchEnqueue:
            EnqueuePasteQueueEntries(session, selected);
            break;
        case kClipMenuEnterMulti:
            ToggleMultiSelectItem(session, index, false);
            break;
        case kClipMenuBatchMerge:
            MergeCopySelectedEntries(session, false, screen);
            break;
        case kClipMenuAutoQueue:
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
            TransformAndCopyOrPaste(session, meta, ClipTransform::JsonPretty,
                                    shift_held);
            break;
        case kClipMenuJsonMinify:
            TransformAndCopyOrPaste(session, meta, ClipTransform::JsonMinify,
                                    shift_held);
            break;
        case kClipMenuPangu:
            TransformAndCopyOrPaste(session, meta, ClipTransform::PanguSpacing,
                                    shift_held);
            break;
        case kClipMenuSortUnique:
            TransformAndCopyOrPaste(session, meta,
                                    ClipTransform::SortUniqueLines, shift_held);
            break;
        case kClipMenuNamingCycle:
            TransformAndCopyOrPaste(session, meta, ClipTransform::NamingCycle,
                                    shift_held);
            break;
        case kClipMenuMdCode:
            TransformAndCopyOrPaste(session, meta, ClipTransform::MarkdownCode,
                                    shift_held);
            break;
        case kClipMenuMdQuote:
            TransformAndCopyOrPaste(session, meta, ClipTransform::MarkdownQuote,
                                    shift_held);
            break;
        case kClipMenuExtractUrls:
            TransformAndCopyOrPaste(session, meta, ClipTransform::ExtractUrls,
                                    shift_held);
            break;
        case kClipMenuExtractNumbers:
            TransformAndCopyOrPaste(session, meta,
                                    ClipTransform::ExtractNumbers, shift_held);
            break;
        case kClipMenuUntrack:
            TransformAndCopyOrPaste(session, meta, ClipTransform::UntrackUrl,
                                    shift_held);
            break;
        case kClipMenuPdfLines:
            TransformAndCopyOrPaste(session, meta, ClipTransform::MergePdfLines,
                                    shift_held);
            break;
        case kClipMenuCleanWs:
            TransformAndCopyOrPaste(session, meta,
                                    ClipTransform::CleanWhitespace, shift_held);
            break;
        case kClipMenuToUpper:
            TransformAndCopyOrPaste(session, meta, ClipTransform::ToUpper,
                                    shift_held);
            break;
        case kClipMenuToLower:
            TransformAndCopyOrPaste(session, meta, ClipTransform::ToLower,
                                    shift_held);
            break;
        case kClipMenuBase64Enc:
            TransformAndCopyOrPaste(session, meta, ClipTransform::Base64Encode,
                                    shift_held);
            break;
        case kClipMenuBase64Dec:
            TransformAndCopyOrPaste(session, meta, ClipTransform::Base64Decode,
                                    shift_held);
            break;
        case kClipMenuUrlEnc:
            TransformAndCopyOrPaste(session, meta, ClipTransform::UrlEncode,
                                    shift_held);
            break;
        case kClipMenuUrlDec:
            TransformAndCopyOrPaste(session, meta, ClipTransform::UrlDecode,
                                    shift_held);
            break;
        default:
            break;
    }
}

void ShowClipboardEmptyMenu(SessionId session, POINT screen) {
    ModalScope modal;
    const ClipboardPolicy policy = CurrentPolicy();
    int undo_cnt = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) undo_cnt = it->second.clipboard_undo_count;
    }
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kClipMenuCreateNew,
                L"新建剪贴板条目 / 模板…\tCtrl+N");
    if (undo_cnt > 0) {
        AppendMenuW(
            menu, MF_STRING, kClipMenuUndo,
            (L"撤销上次删除 (" + std::to_wstring(undo_cnt) + L" 项)\tCtrl+Z")
                .c_str());
    }
    AppendMenuW(menu, MF_STRING | (!policy.split_layout ? MF_CHECKED : 0),
                kClipMenuToggleLayout, L"紧凑单行视图\tCtrl+L");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (policy.paused ? MF_CHECKED : 0),
                kClipMenuTogglePause,
                policy.paused ? L"恢复记录剪贴板" : L"暂停记录剪贴板");
    AppendMenuW(menu, MF_STRING, kClipMenuImport, L"导入文件…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kClipMenuClearUnpinned,
                L"清空所有未固定记录");
    AppendMenuW(menu, MF_STRING, kClipMenuSettings, L"剪贴板设置…");
    const UINT command = RunClipboardPopupMenu(session, menu, screen);
    DestroyMenu(menu);
    switch (command) {
        case kClipMenuCreateNew:
            CreateNewClipboardEntry(session);
            break;
        case kClipMenuUndo:
            UndoClipboardAction(session);
            break;
        case kClipMenuToggleLayout:
            ToggleClipboardPanelLayout();
            break;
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
