// pime_engine.exe --serve: owns pime-core for every TSF host on this desktop.
//
// The shell (pime_tsf.dll) speaks the framing in common/ipc.h over a named
// pipe. Every pime-core call is marshalled onto CoreEngine's owner thread by
// CoreEngine::Run, so a pipe reader thread may call straight through.
#include <windows.h>
#include <commdlg.h>
#include <sddl.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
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
#include "engine/page_slicer.h"
#include "ui/candidate_window.h"
#include "engine/engine_internal.h"

namespace pimewin {

struct Client {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::mutex write_mutex;
    std::thread reader;
};


// v-prefixed number/math expression ("v123", "v1+2") keeps ASCII operators
// (+ - = ...) as input and uses letters a..i to select candidates. Words like
// "vip", "vue", "vscode", "video", "vim" start with 'v' + letter and are NOT v-mode.
bool IsVMode(const std::string& composition) {
    if (composition.size() < 2 ||
        (composition[0] != 'v' && composition[0] != 'V')) {
        return false;
    }
    size_t idx = 1;
    while (idx < composition.size() &&
           (composition[idx] == ' ' || composition[idx] == '\'')) {
        ++idx;
    }
    if (idx >= composition.size()) return false;
    const char c1 = composition[idx];
    return (c1 >= '0' && c1 <= '9') || c1 == '+' || c1 == '-' ||
           c1 == '.' || c1 == '(';
}

bool IsVLead(const std::string& composition) {
    return composition.size() == 1 &&
           (composition[0] == 'v' || composition[0] == 'V');
}

std::string StripPreeditSpaces(const std::string& comp) {
    std::string out;
    out.reserve(comp.size());
    for (char ch : comp) {
        if (ch == ' ' || ch == '\'') continue;
        out.push_back(ch);
    }
    return out;
}


bool IsSelfEngineApp(std::string s) {
    const size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos) s.erase(0, slash + 1);
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return s == "pime_engine" || s == "pime_engine.exe";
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

Settings CurrentSettings() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_settings;
}


bool DarkFor(uint32_t theme) {
    if (theme == 1) return false;
    if (theme == 2) return true;
    return !SystemUsesLightTheme();
}

// The host used to compute the page itself; the engine does now, from the same
// keys, because only it renders the page arrows.
uint32_t PageAfter(uint32_t page, uint32_t vkey, bool minus_equal,
                   bool shifted) {
    switch (vkey) {
        case VK_PRIOR:
            return page > 0 ? page - 1 : 0;
        case VK_NEXT:
            return page + 1;
        case VK_OEM_MINUS:
        case VK_SUBTRACT:
            return (!shifted && minus_equal) ? (page > 0 ? page - 1 : 0) : 0;
        case VK_OEM_PLUS:
        case VK_ADD:
            return (!shifted && minus_equal) ? page + 1 : 0;
        case VK_LEFT:
        case VK_RIGHT:
        case VK_HOME:
        case VK_END:
            return page;
        default:
            return 0;
    }
}

void ClearCandidates(SessionUi& ui) {
    ui.items.clear();
    ui.item_rows.clear();
    ui.item_centers.clear();
    ui.visual_rows = 1;
    ui.all_items.clear();
    ui.candidates_up = false;
    ui.page = 0;
    ui.page_start = 0;
    ui.has_next = false;
    ui.selected = 0;
    ui.editing_preedit = false;
    ui.preedit_edge_tick = 0;
}

// Cuts the visible page out of the chain's full batch. Short words stay on a
// compact single horizontal strip (`page_size` items), while long sentences
// automatically flex-wrap across up to 4 rows (up to 9 labeled slots `1..9`).
void SlicePage(SessionUi& ui) {
    PageSliceResult sliced = ComputeCandidatePageSlice(
        ui.all_items, ui.page, ui.page_size, ui.vertical, ui.show_labels,
        IsVMode(ui.composition));
    ui.page = sliced.page;
    ui.page_start = sliced.page_start;
    ui.has_next = sliced.has_next;
    ui.visual_rows = sliced.visual_rows;
    ui.items = std::move(sliced.items);
    ui.item_rows = std::move(sliced.item_rows);
    ui.item_centers = std::move(sliced.item_centers);
    if (ui.selected >= ui.items.size()) {
        ui.selected = ui.items.empty()
                          ? 0
                          : static_cast<uint32_t>(ui.items.size() - 1);
    }
}

bool IsUiThread() {
    return g_wake &&
           GetCurrentThreadId() == GetWindowThreadProcessId(g_wake, nullptr);
}

// Runs `task` on the UI thread, where the layered window and D2D live.
void PostUi(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_ui_tasks.push_back(std::move(task));
    }
    if (g_wake) PostMessageW(g_wake, kEngineUiMessage, 0, 0);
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
    const bool modal_open = ClipboardModalOpen();
    if (!modal_open && IsSelfEngineApp(ui.app)) {
        // Never let pime_tsf.dll loaded inside pime_engine.exe intercept
        // CandidateWindow's own standalone keyboard input or trigger
        // synchronous self-IPC pipe calls on the UI thread.
        return state;
    }
    const bool clip_active =
        !modal_open && (ui.clipboard_mode || ClipboardPanelActive(nullptr));
    if (ui.chinese) state.flags |= kInputChinese;
    if (!ui.composition.empty()) state.flags |= kInputComposing;
    if (ui.candidates_up) state.flags |= kInputCandidates;
    if (clip_active) state.flags |= kInputClipboard;
    if (ui.url_mode) state.flags |= kInputStrip;
    if (clip_active) {
        state.claim = kKeyClassLetter | kKeyClassDigit | kKeyClassSpace |
                      kKeyClassEnter | kKeyClassEscape | kKeyClassBackspace |
                      kKeyClassDelete | kKeyClassArrow | kKeyClassPaging |
                      kKeyClassHomeEnd | kKeyClassTab | kKeyClassPrintable;
        // Clipboard workspace shortcuts: Ctrl+A/P/C/O/E/F/V/Z/N/L, Alt+Enter/Arrows, F2/F4, Alt/Ctrl+1..9.
        state.claim_keys.push_back(InputClaimKey{'A', 2});
        state.claim_keys.push_back(InputClaimKey{'P', 2});
        state.claim_keys.push_back(InputClaimKey{'C', 2});
        state.claim_keys.push_back(InputClaimKey{'O', 2});
        state.claim_keys.push_back(InputClaimKey{'E', 2});
        state.claim_keys.push_back(InputClaimKey{'F', 2});
        state.claim_keys.push_back(InputClaimKey{'V', 2});
        state.claim_keys.push_back(InputClaimKey{'Z', 2});
        state.claim_keys.push_back(InputClaimKey{'N', 2});
        state.claim_keys.push_back(InputClaimKey{'L', 2});
        state.claim_keys.push_back(InputClaimKey{VK_RETURN, 4});
        state.claim_keys.push_back(InputClaimKey{VK_LEFT, 4});
        state.claim_keys.push_back(InputClaimKey{VK_RIGHT, 4});
        state.claim_keys.push_back(InputClaimKey{VK_UP, 4});
        state.claim_keys.push_back(InputClaimKey{VK_DOWN, 4});
        state.claim_keys.push_back(InputClaimKey{VK_F2, 0});
        state.claim_keys.push_back(InputClaimKey{VK_F4, 0});
        for (uint32_t k = '1'; k <= '9'; ++k) {
            state.claim_keys.push_back(InputClaimKey{k, 2});
            state.claim_keys.push_back(InputClaimKey{k, 4});
        }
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
                      kKeyClassHomeEnd | kKeyClassTab | kKeyClassPrintable;
        // Ctrl+Left/Right and Shift+Tab jump across Pinyin syllables; holding
        // Alt places function keys (Space, Enter), digits (0..9 & Numpad 0..9),
        // and punctuation/operators inline into the active composition.
        state.claim_keys.push_back(InputClaimKey{VK_LEFT, 2});
        state.claim_keys.push_back(InputClaimKey{VK_RIGHT, 2});
        state.claim_keys.push_back(InputClaimKey{VK_TAB, 1});
        state.claim_keys.push_back(InputClaimKey{VK_SPACE, 4});
        state.claim_keys.push_back(InputClaimKey{VK_RETURN, 4});
        for (uint32_t k = '0'; k <= '9'; ++k) {
            state.claim_keys.push_back(InputClaimKey{k, 4});
            state.claim_keys.push_back(InputClaimKey{k, 5});
        }
        for (uint32_t k = VK_NUMPAD0; k <= VK_NUMPAD9; ++k) {
            state.claim_keys.push_back(InputClaimKey{k, 4});
        }
        for (uint32_t k : {VK_MULTIPLY, VK_ADD, VK_SUBTRACT, VK_DECIMAL,
                           VK_DIVIDE}) {
            state.claim_keys.push_back(InputClaimKey{k, 4});
        }
        for (uint32_t k : {VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS,
                           VK_OEM_PERIOD, VK_OEM_2, VK_OEM_3, VK_OEM_4,
                           VK_OEM_5, VK_OEM_6, VK_OEM_7}) {
            state.claim_keys.push_back(InputClaimKey{k, 4});
            state.claim_keys.push_back(InputClaimKey{k, 5});
        }
    } else {
        // Idle Chinese: start a preedit or convert a mark. Alt + OEM symbol
        // and Alt + Shift + digit/OEM symbol directly output English symbols.
        state.claim = kKeyClassLetter | kKeyClassPrintable;
        if (ui.candidates_up) state.claim |= kKeyClassEscape;
        if (ui.field_type != PIME_FIELD_PASSWORD) {
            for (uint32_t k = '0'; k <= '9'; ++k) {
                state.claim_keys.push_back(InputClaimKey{k, 5});
            }
            for (uint32_t k : {VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA,
                               VK_OEM_MINUS, VK_OEM_PERIOD, VK_OEM_2,
                               VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6,
                               VK_OEM_7}) {
                state.claim_keys.push_back(InputClaimKey{k, 4});
                state.claim_keys.push_back(InputClaimKey{k, 5});
            }
        }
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
    uint32_t composition_cursor = 0;
    bool composition_changed = false;
    bool show = false;
    bool hide = false;
    bool clip_commit = false;
    bool strip_set = false;
    std::string strip_text;
    int parsed_tab_counts[kClipTabCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
    bool have_tab_counts = false;
    int parsed_hub_cat = -1;
    int parsed_undo_count = 0;
    bool have_clip_extras = false;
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
                    if (DecodeClipFields(candidate.label, &fields)) {
                        if (!have_tab_counts &&
                            ParseClipTabCounts(fields, parsed_tab_counts)) {
                            have_tab_counts = true;
                        }
                        if (!have_clip_extras) {
                            ParseClipListExtras(fields, &parsed_hub_cat,
                                                &parsed_undo_count);
                            have_clip_extras = true;
                        }
                        if (!fields["id"].empty()) {
                            item.clip = ClipMetaFrom(fields);
                            item.clip_entry = true;
                            if (!item.clip.image_file.empty() &&
                                !ClipboardAssetExists(item.clip.image_file)) {
                                item.clip.missing = true;
                            } else if (item.clip.text.empty() &&
                                       !item.clip.text_file.empty() &&
                                       !ClipboardAssetExists(
                                           item.clip.text_file)) {
                                item.clip.missing = true;
                            }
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
                composition_cursor = command.cursor;
                composition_changed = true;
                host.push_back(command);
                break;
            case UiKind::Commit:
                composition.clear();
                composition_cursor = 0;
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
            case UiKind::Strip:
                strip_set = true;
                strip_text = command.text;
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
        const bool preserve_sel = ui.clipboard_preserve_sel;
        const uint32_t prev_selected = ui.selected;
        const int prev_first = ui.clipboard_first;
        ui.clipboard_preserve_sel = false;
        if (have_tab_counts) {
            for (int i = 0; i < kClipTabCount; ++i) {
                ui.clipboard_tab_counts[i] = parsed_tab_counts[i];
            }
        }
        if (have_clip_extras) {
            if (parsed_hub_cat >= 0) ui.clipboard_hub_cat = parsed_hub_cat;
            ui.clipboard_undo_count = parsed_undo_count;
        }
        if (composition_changed) {
            const bool text_changed = (composition != ui.composition);
            if (text_changed) ui.page = 0;
            ui.composition = std::move(composition);
            ui.composition_cursor = composition_cursor;
            if (ui.composition.empty()) {
                ui.editing_preedit = false;
                ui.preedit_edge_tick = 0;
            } else if (ui.composition_cursor < ui.composition.size()) {
                ui.editing_preedit = true;
            } else if (text_changed) {
                ui.editing_preedit = false;
                ui.preedit_edge_tick = 0;
            }
        }
        if (strip_set) {
            ui.url_mode = !strip_text.empty();
            ui.url_text = ToWide(strip_text);
            if (ui.url_mode) ClearCandidates(ui);
        }
        const bool is_idle_calc =
            !items.empty() && items[0].comment == L"\u8BA1\u7B97\u7ED3\u679C";
        if (committed || hide || !show || items.empty() ||
            (ui.suppress_prediction && ui.composition.empty() &&
             !clipboard_was && !is_idle_calc)) {
            ClearCandidates(ui);
            if (clipboard_was) {
                ui.clipboard_mode = false;
                ui.clipboard_standalone = false;
                ui.clipboard_search_open = false;
                ui.clipboard_query.clear();
                ui.clipboard_filter = 0;
                ui.clipboard_hub_cat = 0;
                ui.clipboard_first = 0;
                ui.clipboard_multi_mode = false;
                ui.clipboard_multi_order.clear();
                ui.clipboard_multi_anchor.clear();
                clipboard_closed = true;
            }
        } else {
            ui.all_items = std::move(items);
            if (!ui.clipboard_multi_order.empty()) {
                std::set<std::wstring> alive;
                for (const CandidateItem& item : ui.all_items) {
                    if (item.clip_entry && !item.clip.id.empty()) {
                        alive.insert(item.clip.id);
                    }
                }
                ui.clipboard_multi_order.erase(
                    std::remove_if(ui.clipboard_multi_order.begin(),
                                   ui.clipboard_multi_order.end(),
                                   [&](const std::wstring& id) {
                                       return alive.count(id) == 0;
                                   }),
                    ui.clipboard_multi_order.end());
                if (ui.clipboard_multi_order.empty()) {
                    ui.clipboard_multi_mode = false;
                }
            }
            ui.show_labels =
                !ui.all_items.empty() && !ui.all_items[0].label.empty();
            ui.candidates_up = true;
            if (clipboard_was && preserve_sel && !ui.all_items.empty()) {
                const int total = static_cast<int>(ui.all_items.size());
                ui.selected = std::min<uint32_t>(
                    prev_selected, static_cast<uint32_t>(total - 1));
                ui.clipboard_first =
                    std::clamp(prev_first, 0, std::max(0, total - 1));
            } else {
                ui.selected = 0;
                ui.clipboard_scroll_to_sel = true;
            }
            // Keep idle prediction suppressed on desktop whenever composition
            // returns to empty so cursor clicks/arrows never flash unsolicited popups.
            ui.suppress_prediction = ui.composition.empty();
            // A composition starting while the clipboard list was up means
            // the user typed: the list is no longer the active mode, even
            // though this batch carries the new pinyin candidates.
            if (clipboard_was && composition_changed) {
                ui.clipboard_mode = false;
                ui.clipboard_standalone = false;
                ui.clipboard_search_open = false;
                ui.clipboard_query.clear();
                ui.clipboard_filter = 0;
                ui.clipboard_first = 0;
                ui.clipboard_multi_mode = false;
                ui.clipboard_multi_order.clear();
                ui.clipboard_multi_anchor.clear();
                clipboard_closed = true;
            }
            SlicePage(ui);
        }
        if (committed || ui.composition.empty()) ui.suppress_prediction = true;
    }
    if (clipboard_closed) {
        NotifyClipboardClosedByCommands(session);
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
    bool was_clip = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it != g_ui.end()) {
            was_clip = it->second.clipboard_mode;
            ClearCandidates(it->second);
            it->second.clipboard_mode = false;
            it->second.clipboard_standalone = false;
            it->second.clipboard_search_open = false;
            it->second.clipboard_preserve_sel = false;
            it->second.clipboard_query.clear();
            it->second.clipboard_filter = 0;
            it->second.clipboard_first = 0;
            it->second.clipboard_multi_mode = false;
            it->second.clipboard_multi_order.clear();
            it->second.clipboard_multi_anchor.clear();
            it->second.composition.clear();
            it->second.composition_cursor = 0;
            it->second.editing_preedit = false;
            it->second.preedit_edge_tick = 0;
            it->second.url_mode = false;
            it->second.url_text.clear();
        }
    }
    if (was_clip) NotifyClipboardClosedByCommands(session);
    PostUi([session] {
        if (g_shown == session) {
            g_window.CloseClipboardPreview();
            g_window.Hide();
            g_shown = 0;
        }
    });
}

// Draws the strip from the session's state. UI thread only.
void Render(SessionId session, bool badge) {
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
        bool queue_active = false;
        int queue_count = 0;
        std::wstring queue_preview;
        PopulateClipboardOverlayMarks(&ui, &queue_active, &queue_count,
                                      &queue_preview);
        g_window.SetClipboardStyle(PanelStyle());
        g_window.SetClipboardQueueState(queue_active, queue_count,
                                        queue_preview);
        g_window.ShowClipboard(ui.all_items, ui.clipboard_tab_counts,
                               ToWide(ui.clipboard_query), ui.clipboard_filter,
                               static_cast<int>(ui.selected),
                               ui.clipboard_first, ui.caret,
                               ui.clipboard_standalone,
                               ui.clipboard_search_open,
                               ui.clipboard_hub_cat,
                               ui.clipboard_undo_count,
                               ui.clipboard_multi_mode,
                               static_cast<int>(ui.clipboard_multi_order.size()),
                               ui.clipboard_scroll_to_sel);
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
    std::wstring wide_preedit;
    uint32_t wide_cursor = 0;
    if (!ui.composition.empty() && !IsVMode(ui.composition)) {
        const uint32_t clamped_cur = std::min<uint32_t>(
            ui.composition_cursor, static_cast<uint32_t>(ui.composition.size()));
        wide_preedit = ToWide(ui.composition);
        wide_cursor = static_cast<uint32_t>(
            ToWide(ui.composition.substr(0, clamped_cur)).size());
    }
    g_window.ShowCandidates(ui.items, static_cast<int>(ui.page), ui.page > 0,
                            ui.has_next, caret, selected, wide_preedit,
                            wide_cursor,
                            !ui.composition.empty() && ui.editing_preedit);
    g_shown = session;
}

// The engine owns 中/英: Shift taps, the strip chip, the compartment and the
// per-app memory all land here. Leaving Chinese flushes what is buffered the
// way a desktop IME does (raw pinyin, or the address in the strip) so the
// shell only has to apply the resulting commit.
std::vector<UiCommand> ChangeMode(SessionId session, bool chinese,
                                  const RECT* badge_caret) {
    std::vector<UiCommand> commands;
    bool need_shift_flush = false;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end() || it->second.chinese == chinese) {
            return commands;
        }
        if (!chinese && !it->second.url_mode && !it->second.composition.empty()) {
            need_shift_flush = true;
        }
    }
    std::string shift_committed;
    if (need_shift_flush) {
        KeyEvent shift_ev;
        shift_ev.keycode = VK_SHIFT;
        shift_ev.action = PIME_KEY_DOWN;
        const KeyResult flushed = CoreEngine::Instance().Key(session, shift_ev);
        for (const UiCommand& cmd : flushed.commands) {
            if (cmd.kind == UiKind::Commit && !cmd.text.empty()) {
                shift_committed += cmd.text;
            }
        }
    }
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
                command.text = !shift_committed.empty()
                                   ? shift_committed
                                   : StripPreeditSpaces(ui.composition);
                commands.push_back(std::move(command));
            }
            ui.composition.clear();
            ui.composition_cursor = 0;
            ClearCandidates(ui);
            ui.clipboard_mode = false;
            ui.clipboard_standalone = false;
            ui.clipboard_search_open = false;
            ui.clipboard_preserve_sel = false;
            ui.clipboard_query.clear();
            ui.clipboard_filter = 0;
            ui.clipboard_first = 0;
            ui.clipboard_multi_mode = false;
            ui.clipboard_multi_order.clear();
            ui.clipboard_multi_anchor.clear();
        }
        ui.chinese = chinese;
        if (badge_caret) ui.caret = *badge_caret;
        if (CoreEngine::Instance().remember_app_mode()) {
            SaveAppMode(ToWide(ui.app), chinese);
        }
    }
    WriteLog(LogLevel::Info, "mode",
             "session=" + std::to_string(session) +
                 " chinese=" + std::to_string(chinese ? 1 : 0));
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

// Win32 WM_SYSKEYDOWN (Alt+Space, Alt+Enter, Alt+0..9, Alt+Numpad, Alt+OEM,
// Alt+Shift+0..9/OEM) bypasses TSF ITfKeyEventSink::OnTestKeyDown in standard
// message loops and gets hijacked by window system menus (SC_KEYMENU),
// Windows Alt+Shift input-language switching, or app shortcuts. Intercept:
// - while composing in Chinese mode: all Alt inline keys & Alt+Shift symbols;
// - while idle in Chinese mode: Alt+OEM & Alt+Shift+0..9/OEM English symbols;
// leaving OS global Alt+Tab, Alt+F4, and English-mode shortcuts untouched.
bool IsAltOemSymbolVk(uint32_t vk) {
    return (vk >= VK_OEM_1 && vk <= VK_OEM_3) ||
           (vk >= VK_OEM_4 && vk <= VK_OEM_7);
}

bool IsAltIdleSymbolKey(uint32_t vk, bool shifted) {
    if (IsAltOemSymbolVk(vk)) return true;
    if (shifted && vk >= '0' && vk <= '9') return true;
    return false;
}

bool IsAltInlineVk(uint32_t vk) {
    if (vk == VK_SPACE || vk == VK_RETURN) return true;
    if (vk >= '0' && vk <= '9') return true;
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return true;
    if (vk == VK_MULTIPLY || vk == VK_ADD || vk == VK_SUBTRACT ||
        vk == VK_DECIMAL || vk == VK_DIVIDE) {
        return true;
    }
    return IsAltOemSymbolVk(vk);
}

bool CanInterceptAltInlineKeyNow(uint32_t vk, bool shifted,
                                 SessionId* out_session) {
    if (!IsAltInlineVk(vk)) return false;
    const uint32_t norm_digit =
        (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) ? ('0' + (vk - VK_NUMPAD0)) : vk;
    if (!ClipboardModalOpen()) {
        SessionId active_clip = 0;
        if (ClipboardPanelActive(&active_clip) && active_clip) {
            if (!shifted && norm_digit >= '1' && norm_digit <= '9') {
                if (out_session) *out_session = active_clip;
                return true;
            }
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    const SessionId sid = g_shown ? g_shown : g_active_session;
    if (!sid) return false;
    const auto it = g_ui.find(sid);
    if (it == g_ui.end()) return false;
    const SessionUi& ui = it->second;
    if (IsSelfEngineApp(ui.app)) return false;
    if (!ui.url_mode && ui.clipboard_mode && ui.candidates_up) {
        if (!shifted && norm_digit >= '1' && norm_digit <= '9') {
            if (out_session) *out_session = sid;
            return true;
        }
        return false;
    }
    if (ui.chinese && !ui.url_mode) {
        if (!ui.composition.empty()) {
            if (out_session) *out_session = sid;
            return true;
        }
        if (ui.field_type != PIME_FIELD_PASSWORD &&
            IsAltIdleSymbolKey(vk, shifted)) {
            if (out_session) *out_session = sid;
            return true;
        }
    }
    return false;
}

void DispatchHookAltInlineKey(SessionId session, uint32_t vk, bool shifted) {
    if (!session || !IsAltInlineVk(vk)) return;
    bool in_clipboard = false;
    int32_t selected_for_chain = -1;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const auto it = g_ui.find(session);
        if (it == g_ui.end()) return;
        const SessionUi& ui = it->second;
        in_clipboard = !ui.url_mode && ui.clipboard_mode && ui.candidates_up;
        if (!in_clipboard) {
            if (!ui.chinese || ui.url_mode) return;
            if (ui.composition.empty()) {
                if (ui.field_type == PIME_FIELD_PASSWORD ||
                    !IsAltIdleSymbolKey(vk, shifted)) {
                    return;
                }
            } else {
                const bool v_mode = IsVMode(ui.composition);
                const bool list_up =
                    ui.candidates_up && !ui.items.empty() && !v_mode;
                if (list_up) {
                    selected_for_chain =
                        static_cast<int32_t>(ui.page_start + ui.selected);
                }
            }
        }
    }
    if (in_clipboard) {
        const uint32_t clip_vk = (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
                                     ? ('0' + (vk - VK_NUMPAD0))
                                     : vk;
        if (shifted || clip_vk < '1' || clip_vk > '9') return;
        std::vector<UiCommand> clip_host;
        HandleClipboardKey(session, clip_vk, 4, std::string(), &clip_host);
        if (!clip_host.empty()) PushHostCommands(session, clip_host);
        PushInputState(session);
        return;
    }
    KeyEvent ev;
    ev.keycode = vk;
    ev.modifiers = 4u | (shifted ? 1u : 0u);
    ev.action = PIME_KEY_DOWN;
    const KeyResult result = CoreEngine::Instance().Key(
        session, ev, std::string(), std::string(), false, selected_for_chain);
    ApplyLocal(session, result);
    PushInputState(session);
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
    void OnCandidateContext(int slot, POINT screen) override {
        if (!g_shown || slot < 0) return;
        const SessionId session = g_shown;
        std::wstring wide_word;
        std::string raw_code;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end()) return;
            const SessionUi& ui = it->second;
            if (static_cast<size_t>(slot) >= ui.items.size()) return;
            wide_word = ui.items[static_cast<size_t>(slot)].text;
            raw_code = ui.composition;
        }
        if (wide_word.empty()) return;

        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        constexpr UINT kCmdPin = 1;
        constexpr UINT kCmdDemote = 2;
        constexpr UINT kCmdDelete = 3;
        constexpr UINT kCmdCopy = 4;
        constexpr UINT kCmdOpenClip = 5;
        const bool has_code = !raw_code.empty();
        AppendMenuW(menu, has_code ? MF_STRING : (MF_STRING | MF_GRAYED),
                    kCmdPin, L"置顶该词");
        AppendMenuW(menu, has_code ? MF_STRING : (MF_STRING | MF_GRAYED),
                    kCmdDemote, L"降低该词权重");
        AppendMenuW(menu, has_code ? MF_STRING : (MF_STRING | MF_GRAYED),
                    kCmdDelete, L"从用户词典删除");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdCopy, L"复制候选词");
        AppendMenuW(menu, MF_STRING, kCmdOpenClip, L"打开剪贴板与百宝箱");

        HWND owner = g_window.hwnd();
        const UINT cmd = TrackPopupMenu(
            menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_NOANIMATION,
            screen.x, screen.y, 0, owner, nullptr);
        DestroyMenu(menu);
        if (owner) PostMessageW(owner, WM_NULL, 0, 0);
        if (cmd == 0) return;

        if (cmd == kCmdOpenClip) {
            PostUi([] { OpenClipboardList(); });
            return;
        }
        if (cmd == kCmdCopy) {
            if (OpenClipboard(owner)) {
                EmptyClipboard();
                const size_t bytes = (wide_word.size() + 1) * sizeof(wchar_t);
                if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                    if (void* dst = GlobalLock(mem)) {
                        std::memcpy(dst, wide_word.c_str(), bytes);
                        GlobalUnlock(mem);
                        if (!SetClipboardData(CF_UNICODETEXT, mem)) {
                            GlobalFree(mem);
                        }
                    } else {
                        GlobalFree(mem);
                    }
                }
                CloseClipboard();
            }
            return;
        }
        const char* act = (cmd == kCmdPin)      ? "pin"
                          : (cmd == kCmdDemote) ? "demote"
                          : (cmd == kCmdDelete) ? "delete"
                                                : "";
        if (!act[0]) return;
        ApplyLocal(session, CoreEngine::Instance().CandidateAction(
                                session, raw_code, ToUtf8(wide_word), act));
    }
    void OnPageRequested(int direction) override {
        if (!g_shown || direction == 0) return;
        const SessionId session = g_shown;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end()) return;
            SessionUi& ui = it->second;
            if (direction < 0) {
                if (ui.page == 0) return;
                --ui.page;
            } else {
                if (!ui.has_next &&
                    ui.all_items.size() <
                        CoreEngine::Instance().prefetch_budget()) {
                    return;
                }
                ++ui.page;
            }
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
    void OnClipboardQuickPaste(int index, bool plain) override {
        if (!g_shown) return;
        ClipMeta meta;
        if (!RowMeta(g_shown, index, &meta)) {
            CloseClipboardList(g_shown);
            return;
        }
        PasteClipboardEntry(g_shown, meta, plain);
    }
    void OnClipboardCopy(int index, bool plain) override {
        if (!g_shown) return;
        ClipMeta meta;
        if (!RowMeta(g_shown, index, &meta)) return;
        CopyClipboardEntry(g_shown, meta, plain);
    }
    void OnClipboardQuickAction(int index) override {
        if (!g_shown) return;
        RunClipboardQuickAction(g_shown, index);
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
        bool in_multi_mode = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it != g_ui.end()) in_multi_mode = it->second.clipboard_multi_mode;
        }
        if (ctrl || in_multi_mode) {
            if (!double_click) {
                ToggleMultiSelectItem(session, index, shift);
            }
            return;
        }
        const ClipboardPolicy policy = CurrentPolicy();
        bool paste = false;
        if (policy.click_behavior == "paste_single") {
            paste = true;
        } else if (policy.click_behavior == "copy_single_paste_double") {
            paste = double_click;
        } else if (policy.click_behavior == "copy_single") {
            if (double_click) return;
        } else if (policy.click_behavior == "copy_double") {
            if (!double_click) {
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    const auto it = g_ui.find(session);
                    if (it != g_ui.end()) {
                        it->second.selected = static_cast<uint32_t>(index);
                        it->second.clipboard_scroll_to_sel = false;
                    }
                }
                Render(session);
                return;
            }
        }
        if (paste) {
            PasteClipboardEntry(session, meta, shift);
        } else {
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(session);
                if (it != g_ui.end()) {
                    it->second.selected = static_cast<uint32_t>(index);
                    it->second.clipboard_scroll_to_sel = false;
                }
            }
            Render(session);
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
    void OnClipboardPreview(int index) override {
        if (!g_shown) return;
        ToggleClipboardPreview(g_shown, index);
    }
    void OnClipboardPreviewAction(int index, int action) override {
        if (!g_shown) return;
        RunClipboardPreviewAction(g_shown, index, action);
    }
    void OnClipboardFilter(int filter) override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        const ClipboardPolicy policy = CurrentPolicy();
        if (filter < 0 || filter >= kClipTabCount || !policy.tabs[filter]) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it != g_ui.end()) {
                it->second.clipboard_filter = static_cast<uint32_t>(filter);
                it->second.clipboard_search_open = false;
                if (filter != 7) it->second.clipboard_hub_cat = 0;
                it->second.selected = 0;
                it->second.clipboard_first = 0;
                it->second.clipboard_scroll_to_sel = true;
            }
        }
        ApplyLocal(session, CoreEngine::Instance().ClipboardAction(
                                session, PIME_CLIPBOARD_FILTER, 0, filter));
    }
    void OnClipboardHubCategory(int cat) override {
        if (!g_shown) return;
        SetClipboardHubCategory(g_shown, cat);
    }
    void OnClipboardScrolled(int rows) override {
        if (!g_shown || rows == 0) return;
        const SessionId session = g_shown;
        const int cur_first = g_window.clipboard_rendered_first();
        const int full_vis =
            std::max(1, g_window.clipboard_rendered_full_count());
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end() || !it->second.clipboard_mode) return;
            SessionUi& ui = it->second;
            const int total = static_cast<int>(ui.all_items.size());
            if (total == 0) return;
            const int max_first = std::max(0, total - full_vis);
            const int next_first =
                std::clamp(cur_first + rows, 0, max_first);
            if (next_first == cur_first && !ui.clipboard_scroll_to_sel) return;
            ui.clipboard_first = next_first;
            ui.clipboard_scroll_to_sel = false;
        }
        Render(session);
    }
    void OnClipboardScrollTo(int first) override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        const int cur_first = g_window.clipboard_rendered_first();
        const int full_vis =
            std::max(1, g_window.clipboard_rendered_full_count());
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end() || !it->second.clipboard_mode) return;
            SessionUi& ui = it->second;
            const int total = static_cast<int>(ui.all_items.size());
            if (total == 0) return;
            const int max_first = std::max(0, total - full_vis);
            const int next_first = std::clamp(first, 0, max_first);
            if (next_first == cur_first && !ui.clipboard_scroll_to_sel) return;
            ui.clipboard_first = next_first;
            ui.clipboard_scroll_to_sel = false;
        }
        Render(session);
    }
    void OnClipboardTogglePause() override {
        ToggleClipboardPause();
    }
    void OnClipboardClearUnpinned() override {
        if (!g_shown) return;
        ClearClipboardUnpinned(g_shown);
    }
    void OnClipboardOpenSettings() override {
        OpenClipboardSettingsWindow();
    }
    void OnClipboardSearchBoxClicked() override {
        if (!g_shown) return;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(g_shown);
            if (it != g_ui.end() && it->second.clipboard_mode) {
                it->second.clipboard_standalone = true;
                it->second.clipboard_search_open = true;
            }
        }
        Render(g_shown);
        g_window.FocusPopup();
        Render(g_shown);
    }
    void OnClipboardToggleSearch(bool open) override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        bool need_clear = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end() || !it->second.clipboard_mode) return;
            it->second.clipboard_search_open = open;
            if (!open && !it->second.clipboard_query.empty()) {
                it->second.clipboard_query.clear();
                it->second.selected = 0;
                it->second.clipboard_first = 0;
                it->second.clipboard_scroll_to_sel = true;
                it->second.page = 0;
                need_clear = true;
            }
        }
        if (need_clear) {
            ApplyLocal(session,
                       CoreEngine::Instance().Clipboard(
                           session, PIME_CLIPBOARD_SEARCH, std::string()));
        } else {
            Render(session);
        }
    }
    void OnClipboardToggleLayout() override {
        ToggleClipboardPanelLayout();
    }
    void OnClipboardTogglePasteQueue() override {
        if (!g_shown) return;
        ToggleLivePasteQueue(g_shown);
    }
    void OnClipboardQueueNext(bool plain) override {
        if (!g_shown) return;
        PasteNextFromQueue(g_shown, plain);
    }
    void OnClipboardQueueSkip() override {
        if (!g_shown) return;
        SkipPasteQueueHead(g_shown);
    }
    void OnClipboardQueueStop() override {
        if (!g_shown) return;
        StopPasteQueue(g_shown);
    }
    void OnClipboardMultiMergeCopy(bool show_menu, POINT screen) override {
        if (!g_shown) return;
        MergeCopySelectedEntries(g_shown, show_menu, screen);
    }
    void OnClipboardMultiEnqueue() override {
        if (!g_shown) return;
        EnqueuePasteQueueEntries(g_shown, SelectedEntries(g_shown, -1));
    }
    void OnClipboardMultiPin() override {
        if (!g_shown) return;
        const std::vector<ClipMeta> sel = SelectedEntries(g_shown, -1);
        if (sel.empty()) return;
        bool all_pinned = true;
        for (const ClipMeta& m : sel) {
            if (!m.pinned) all_pinned = false;
        }
        PinClipboardEntries(g_shown, sel, !all_pinned);
    }
    void OnClipboardMultiDelete() override {
        if (!g_shown) return;
        const std::vector<ClipMeta> sel = SelectedEntries(g_shown, -1);
        if (sel.empty()) return;
        DeleteClipboardEntries(g_shown, sel);
    }
    void OnClipboardMultiExit() override {
        if (!g_shown) return;
        ExitMultiSelectMode(g_shown);
    }
    void OnClipboardCreateNew() override {
        if (!g_shown) return;
        CreateNewClipboardEntry(g_shown);
    }
    void OnClipboardUndo() override {
        if (!g_shown) return;
        UndoClipboardAction(g_shown);
    }
    void OnClipboardPasteText(const std::wstring& text,
                              bool copy_only) override {
        if (!g_shown) return;
        PasteRawClipboardText(g_shown, text, copy_only);
    }
    void OnClipboardInspectorEdit(int index, bool note_only) override {
        if (!g_shown) return;
        ClipMeta meta;
        if (!RowMeta(g_shown, index, &meta)) return;
        EditClipboardEntry(g_shown, index, meta, note_only);
    }
    void OnClipboardInspectorMore(int index, POINT screen) override {
        if (!g_shown) return;
        ShowClipboardEntryMenu(g_shown, index, screen);
    }
    void OnClipboardStandaloneKey(UINT vkey, wchar_t ch, bool ctrl, bool shift,
                                  bool alt) override {
        if (!g_shown) return;
        const uint32_t modifiers =
            (shift ? 1u : 0u) | (ctrl ? 2u : 0u) | (alt ? 4u : 0u);
        const std::string text = ch ? ToUtf8(std::wstring(1, ch)) : std::string();
        HandleClipboardKey(g_shown, vkey, modifiers, text, nullptr);
    }
    void OnClipboardClearQuery() override {
        if (!g_shown) return;
        const SessionId session = g_shown;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            const auto it = g_ui.find(session);
            if (it == g_ui.end() || !it->second.clipboard_mode) return;
            it->second.clipboard_query.clear();
            it->second.selected = 0;
            it->second.clipboard_first = 0;
            it->second.clipboard_scroll_to_sel = true;
            it->second.page = 0;
        }
        ApplyLocal(session, CoreEngine::Instance().Clipboard(
                                session, PIME_CLIPBOARD_SEARCH, std::string()));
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

void SyncCopyHook() {
    // Always keep the low-level keyboard hook active: in addition to clipboard
    // hotkey fallback and double-Ctrl+C pin, it tracks physical Shift chords so
    // Shift+combo shortcuts never trigger a Chinese/English toggle on release.
    if (!g_copy_hook) {
        g_copy_hook = SetWindowsHookExW(WH_KEYBOARD_LL, CopyChordProc,
                                        GetModuleHandleW(nullptr), 0);
        if (g_copy_hook) {
            WriteLog(LogLevel::Info, "engine",
                     ClipboardHotkeyNeedsHookFallback()
                         ? "keyboard hook active (hotkey fallback + shift guard)"
                         : "keyboard hook active (shift guard)");
        } else {
            WriteLog(LogLevel::Warn, "engine",
                     "keyboard hook failed err=" +
                         std::to_string(GetLastError()));
        }
    }
}

void ReloadAllEngineSettings() {
    const Settings settings = LoadSettings();
    const std::string active_chain = ToUtf8(settings.chain);
    if (!active_chain.empty()) {
        CoreEngine::Instance().SwitchChain(active_chain);
    }
    CoreEngine::Instance().ReloadActiveChain();
    RefreshClipboardPolicy();
    std::vector<SessionId> reset_filter_sessions;
    {
        const ClipboardPolicy policy = CurrentPolicy();
        CollectClipAssets(policy.max_items, policy.retention_days);
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_settings = settings;
        const uint32_t page_size = CoreEngine::Instance().page_size();
        for (auto& entry : g_ui) {
            entry.second.page_size = page_size;
            entry.second.vertical = settings.candidate_vertical != 0;
            if (entry.second.clipboard_mode &&
                entry.second.clipboard_filter <
                    static_cast<uint32_t>(kClipTabCount) &&
                !policy.tabs[entry.second.clipboard_filter]) {
                entry.second.clipboard_filter = 0;
                entry.second.clipboard_hub_cat = 0;
                reset_filter_sessions.push_back(entry.first);
            }
            if (entry.second.candidates_up) SlicePage(entry.second);
        }
    }
    for (SessionId sid : reset_filter_sessions) {
        const KeyResult res = CoreEngine::Instance().ClipboardAction(
            sid, PIME_CLIPBOARD_FILTER, 0, 0);
        PushHostCommands(sid, ApplyCommands(sid, res.commands));
    }
    PostUi([vertical = settings.candidate_vertical != 0,
            font = settings.candidate_font] {
        ApplyClipboardHotkey();
        SyncCopyHook();
        g_window.SetDark(DarkFor(CurrentSettings().theme));
        g_window.SetStyle(vertical, font);
        g_window.SetClipboardStyle(PanelStyle());
        if (g_shown) Render(g_shown);
    });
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
    if (msg == ConfigChangedMessage() && msg != 0) {
        ReloadAllEngineSettings();
        return 0;
    }
    if (msg == WM_HOTKEY && static_cast<int>(wparam) == kClipboardHotkeyId) {
        OpenClipboardList();
        return 0;
    }
    if (msg == WM_TIMER) {
        if (wparam == kPasteQueueTimer) {
            PasteQueueStep();
            return 0;
        }
        if (wparam == kClipboardCaptureTimer) {
            OnClipboardCaptureTick();
            return 0;
        }
        if (wparam == kDeferredPasteTimer) {
            OnDeferredPasteTick();
            return 0;
        }
    }
    if (msg == WM_CLIPBOARDUPDATE) {
        OnClipboardUpdate();
        return 0;
    }
    if (msg == kEngineQuitMessage) {
        WriteLog(LogLevel::Info, "engine", "shutting down for update");
        KillTimer(hwnd, kPasteQueueTimer);
        KillTimer(hwnd, kClipboardCaptureTimer);
        KillTimer(hwnd, kDeferredPasteTimer);
        SyncClipboardMouseHook(false);
        if (g_copy_hook) {
            UnhookWindowsHookEx(g_copy_hook);
            g_copy_hook = nullptr;
        }
        if (g_clipboard_hotkey) {
            UnregisterHotKey(hwnd, kClipboardHotkeyId);
            g_clipboard_hotkey = false;
        }
        RemoveClipboardFormatListener(hwnd);
        StopClipboardWorker();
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
            const bool default_zh = CoreEngine::Instance().default_chinese();
            const bool chinese =
                CoreEngine::Instance().remember_app_mode()
                    ? LoadAppMode(ToWide(app), default_zh)
                    : default_zh;
            WriteLog(LogLevel::Info, "ipc",
                     "open session " + std::to_string(id) + " page=" +
                         std::to_string(page_size) + " chinese=" +
                         std::to_string(chinese ? 1 : 0));
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_session_owner[id] = client;
                SessionUi ui;
                ui.app = app;
                ui.field_type = field_type;
                ui.chinese = chinese;
                ui.page_size =
                    page_size ? page_size : CoreEngine::Instance().page_size();
                ui.vertical = g_settings.candidate_vertical != 0;
                g_ui[id] = std::move(ui);
                if (id && g_active_session == 0 && !IsSelfEngineApp(app)) {
                    g_active_session = id;
                }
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
            // Delegate clipboard-mode keys to the shared clipboard controller,
            // except while a modal PromptText / file dialog is open.
            const bool modal_open = ClipboardModalOpen();
            SessionId clip_target = 0;
            bool in_clipboard_mode =
                !modal_open && ClipboardPanelActive(&clip_target);
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    const SessionUi& ui = it->second;
                    if (!IsSelfEngineApp(ui.app) || modal_open) {
                        g_active_session = request.session;
                    }
                    if (!modal_open && !ui.url_mode && ui.clipboard_mode &&
                        ui.candidates_up) {
                        in_clipboard_mode = true;
                        clip_target = request.session;
                    }
                }
            }
            if (in_clipboard_mode && clip_target) {
                if (event.action != PIME_KEY_DOWN) {
                    SendKeyReply(client, request.session, request, true, {});
                    return;
                }
                std::vector<UiCommand> clip_host;
                const bool handled = HandleClipboardKey(
                    clip_target, event.keycode, event.modifiers, event.text,
                    &clip_host);
                SendKeyReply(client, request.session, request, handled,
                             clip_host);
                return;
            }

            // Left/right step the highlight through the visible page and roll
            // over to the neighbouring page at either edge. Up/down are just
            // the page keys. Space and a number pick the slot, which the
            // engine turns into an absolute index because the page is cut
            // here, not by the format plugin.
            bool handled_locally = false;
            bool pick = false;
            uint32_t pick_index = 0;
            int page_step = 0;       // page turn or edge rollover
            bool page_last = false;  // rolling back selects the previous tail
            bool roll_edge = false;  // rolling forward from the last slot
            uint32_t old_start = 0;
            uint32_t prev_selected = 0;
            int32_t selected_for_chain = -1;
            bool toggle_mode = false;
            bool toggle_target = false;
            bool literal = false;
            bool force_literal = false;
            const bool space_selects = CoreEngine::Instance().space_selects();
            const bool number_selects = CoreEngine::Instance().number_selects();
            const bool inline_digits = CoreEngine::Instance().inline_digits();
            const bool minus_equal =
                CoreEngine::Instance().minus_equal_paging();
            const int toggle_key = CoreEngine::Instance().mode_toggle_key();
            const int enter_action = CoreEngine::Instance().enter_action();
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    SessionUi& ui = it->second;
                    const bool composing = !ui.composition.empty();
                    const bool v_mode = composing && IsVMode(ui.composition);
                    const bool v_lead = composing && IsVLead(ui.composition);
                    const bool list_up = composing && ui.candidates_up &&
                                         !ui.items.empty() && !v_mode;
                    old_start = ui.page_start;
                    prev_selected = ui.selected;
                    if (list_up) {
                        selected_for_chain = static_cast<int32_t>(
                            ui.page_start + ui.selected);
                    }
                    int digit = 0;
                    bool check_right_edge_after_key = false;
                    const bool plain_mods = (event.modifiers & (1 | 2 | 4 | 8)) == 0;
                    const bool alt_only = event.modifiers == 4;
                    const bool is_numpad_digit =
                        plain_mods && event.keycode >= VK_NUMPAD1 &&
                        event.keycode <= VK_NUMPAD9;
                    const bool is_numpad_zero =
                        plain_mods && event.keycode == VK_NUMPAD0;
                    if (alt_only && event.keycode >= VK_NUMPAD0 &&
                        event.keycode <= VK_NUMPAD9) {
                        event.keycode =
                            '0' + (event.keycode - VK_NUMPAD0);
                        event.text.assign(1, static_cast<char>(event.keycode));
                    }
                    if (inline_digits) {
                        if (is_numpad_digit) {
                            digit = static_cast<int>(event.keycode - VK_NUMPAD1) + 1;
                        }
                    } else {
                        if (plain_mods && !is_numpad_digit && !is_numpad_zero &&
                            event.text.size() == 1 && event.text[0] >= '1' &&
                            event.text[0] <= '9') {
                            digit = event.text[0] - '0';
                        }
                    }

                    // Shift tap: the shell reports only the mechanical fact
                    // that another key was pressed while Shift was held; the
                    // gesture decision lives here.
                    if (event.keycode != VK_SHIFT &&
                        (event.modifiers & 1) != 0) {
                        NoteShiftedKey();
                    }
                    if (event.keycode == VK_SHIFT &&
                        event.action == PIME_KEY_UP) {
                        const bool plain = (event.modifiers & ~1u) == 0;
                        const bool right_shift =
                            (request.flags & kKeyFlagRightShift) != 0;
                        const bool key_allowed =
                            toggle_key == 0 ||
                            (toggle_key == 1 && !right_shift) ||
                            (toggle_key == 2 && right_shift);
                        const bool chord_used =
                            (request.flags & kKeyFlagShiftUsed) != 0 ||
                            ShiftTapUsedAsChord();
                        if (plain && !chord_used && key_allowed &&
                            !ui.url_mode) {
                            toggle_mode = true;
                            toggle_target = !ui.chinese;
                        }
                        handled_locally = true;
                    }

                    // Escape dismisses an idle prediction/calculator strip.
                    if (!handled_locally && !composing && !ui.url_mode &&
                        ui.candidates_up && event.keycode == VK_ESCAPE) {
                        ClearCandidates(ui);
                        handled_locally = true;
                    }

                    if (!handled_locally) {
                        const bool ctrl = (event.modifiers & 2) != 0;
                        const bool alt = (event.modifiers & 4) != 0;
                        const bool shifted = (event.modifiers & 1) != 0;
                        const bool two_row_mode = g_settings.arrow_mode == 0;
                        const bool digit_before_cursor =
                            composing && ui.composition_cursor > 0 &&
                            ui.composition_cursor <= ui.composition.size() &&
                            ui.composition[ui.composition_cursor - 1] >= '0' &&
                            ui.composition[ui.composition_cursor - 1] <= '9';
                        const bool is_minus_page =
                            minus_equal && !shifted && !v_lead &&
                            !digit_before_cursor &&
                            (event.keycode == VK_OEM_MINUS ||
                             event.keycode == VK_SUBTRACT ||
                             event.text == "-");
                        const bool is_equal_page =
                            minus_equal && !shifted && !v_lead &&
                            !digit_before_cursor &&
                            (event.keycode == VK_OEM_PLUS ||
                             event.keycode == VK_ADD ||
                             event.text == "=");
                        const bool is_explicit_page_prev =
                            (!shifted && event.keycode == VK_PRIOR) ||
                            is_minus_page;
                        const bool is_explicit_page_next =
                            (!shifted && event.keycode == VK_NEXT) ||
                            is_equal_page;

                        if (composing && !v_mode && !v_lead && !ui.url_mode &&
                            !alt &&
                            ((ctrl && (event.keycode == VK_LEFT ||
                                       event.keycode == VK_RIGHT)) ||
                             (!ctrl && (event.keycode == VK_TAB ||
                                        event.keycode == VK_HOME ||
                                        event.keycode == VK_END)))) {
                            // Syllable & boundary jumps always enter preedit caret focus.
                            ui.editing_preedit = true;
                            ui.preedit_edge_tick =
                                (event.keycode == VK_END) ? GetTickCount64() : 0;
                            ui.page = 0;
                            ui.selected = 0;
                        } else if (list_up && !ctrl && !alt &&
                                   (is_explicit_page_prev ||
                                    is_explicit_page_next)) {
                            const uint32_t pref_budget =
                                CoreEngine::Instance().prefetch_budget();
                            const bool single_page =
                                (ui.page == 0 && !ui.has_next &&
                                 ui.all_items.size() < pref_budget);
                            bool top_is_ascii = !ui.items.empty() &&
                                                !ui.items[0].text.empty();
                            if (top_is_ascii) {
                                for (wchar_t wc : ui.items[0].text) {
                                    if (wc >= 0x80) {
                                        top_is_ascii = false;
                                        break;
                                    }
                                }
                            }
                            if (is_explicit_page_prev) {
                                if (ui.page == 0) {
                                    if (single_page && top_is_ascii &&
                                        is_minus_page && event.text == "-") {
                                        force_literal = true;
                                        event.keycode = '-';
                                    } else {
                                        handled_locally = true;
                                    }
                                } else {
                                    page_step = -1;
                                    --ui.page;
                                }
                            } else if (!ui.has_next &&
                                       ui.all_items.size() < pref_budget) {
                                if (single_page && top_is_ascii &&
                                    is_equal_page && event.text == "=") {
                                    force_literal = true;
                                    event.keycode = '=';
                                } else {
                                    handled_locally = true;
                                }
                            } else {
                                page_step = 1;
                                ++ui.page;
                            }
                        } else if (two_row_mode && ui.editing_preedit &&
                                   composing && !v_mode && !v_lead &&
                                   !ui.url_mode && !ctrl && !alt &&
                                   (event.keycode == VK_LEFT ||
                                    event.keycode == VK_RIGHT ||
                                    event.keycode == VK_UP ||
                                    event.keycode == VK_DOWN)) {
                            // Row 1 (Preedit Caret Mode): Left/Right move Pinyin caret;
                            // right edge has a 220ms anti-overshoot stop before dropping
                            // back to Candidate Row; Down returns directly to Candidate Row.
                            if (event.keycode == VK_LEFT) {
                                ui.page = 0;
                                ui.selected = 0;
                                ui.preedit_edge_tick = 0;
                            } else if (event.keycode == VK_RIGHT) {
                                if (ui.composition_cursor <
                                    ui.composition.size()) {
                                    ui.page = 0;
                                    ui.selected = 0;
                                    check_right_edge_after_key = true;
                                } else {
                                    const uint64_t now_t = GetTickCount64();
                                    if (ui.preedit_edge_tick != 0 &&
                                        (now_t - ui.preedit_edge_tick) < 220) {
                                        handled_locally = true;
                                    } else {
                                        ui.editing_preedit = false;
                                        ui.preedit_edge_tick = 0;
                                        handled_locally = true;
                                    }
                                }
                            } else if (event.keycode == VK_DOWN) {
                                ui.editing_preedit = false;
                                ui.preedit_edge_tick = 0;
                                handled_locally = true;
                            } else {
                                // VK_UP while already in Preedit Row
                                handled_locally = true;
                            }
                        } else if (list_up && !ctrl && !alt &&
                                   (event.keycode == VK_LEFT ||
                                    event.keycode == VK_RIGHT ||
                                    event.keycode == VK_UP ||
                                    event.keycode == VK_DOWN)) {
                            if (two_row_mode) {
                                const uint32_t step_prev =
                                    ui.vertical ? VK_UP : VK_LEFT;
                                const uint32_t step_next =
                                    ui.vertical ? VK_DOWN : VK_RIGHT;
                                const uint32_t pg_prev =
                                    ui.vertical ? VK_LEFT : VK_UP;
                                const uint32_t pg_next =
                                    ui.vertical ? VK_RIGHT : VK_DOWN;
                                if (event.keycode == step_prev ||
                                    event.keycode == step_next) {
                                    const bool forward =
                                        event.keycode == step_next;
                                    if (forward &&
                                        ui.selected + 1 < ui.items.size()) {
                                        ++ui.selected;
                                        handled_locally = true;
                                    } else if (!forward && ui.selected > 0) {
                                        --ui.selected;
                                        handled_locally = true;
                                    } else if (!forward) {
                                        if (ui.page > 0) {
                                            page_step = -1;
                                            --ui.page;
                                            page_last = true;
                                        } else {
                                            // At Slot #1 on Page 1: seamlessly step up
                                            // into Preedit Caret Mode!
                                            ui.editing_preedit = true;
                                            ui.preedit_edge_tick = 0;
                                            if (ui.vertical) {
                                                handled_locally = true;
                                            }
                                            // Horizontal VK_LEFT falls through to move
                                            // the Pinyin caret left immediately!
                                        }
                                    } else if (!ui.has_next &&
                                               ui.all_items.size() <
                                                   CoreEngine::Instance()
                                                       .prefetch_budget()) {
                                        handled_locally = true;
                                    } else {
                                        page_step = 1;
                                        ++ui.page;
                                        roll_edge = true;
                                    }
                                } else if (event.keycode == pg_prev ||
                                           event.keycode == pg_next) {
                                    bool moved_in_grid = false;
                                    int grid_rows = ui.visual_rows;
                                    std::vector<CandidateWindow::VisualSlot>
                                        grid_slots;
                                    if (!ui.vertical && !ui.items.empty()) {
                                        std::wstring win_first;
                                        int win_rows = 1;
                                        g_window.CopyVisualGrid(
                                            &grid_slots, &win_rows, &win_first);
                                        if (grid_slots.size() ==
                                                ui.items.size() &&
                                            win_first == ui.items[0].text) {
                                            grid_rows = win_rows;
                                        } else {
                                            grid_slots.clear();
                                            grid_slots.reserve(ui.items.size());
                                            for (size_t gi = 0;
                                                 gi < ui.items.size(); ++gi) {
                                                const int r =
                                                    gi < ui.item_rows.size()
                                                        ? ui.item_rows[gi]
                                                        : 0;
                                                const float cx =
                                                    gi < ui.item_centers.size()
                                                        ? ui.item_centers[gi]
                                                        : 0.0f;
                                                grid_slots.push_back(
                                                    CandidateWindow::VisualSlot{
                                                        r, cx});
                                            }
                                        }
                                        if (grid_rows > 1 &&
                                            !grid_slots.empty()) {
                                            const size_t cur = std::min<size_t>(
                                                ui.selected,
                                                grid_slots.size() - 1);
                                            const int cur_row =
                                                grid_slots[cur].row;
                                            const float cur_cx =
                                                grid_slots[cur].center_x;
                                            const int target_row =
                                                event.keycode == pg_prev
                                                    ? (cur_row - 1)
                                                    : (cur_row + 1);
                                            if (target_row >= 0 &&
                                                target_row < grid_rows) {
                                                size_t best = cur;
                                                float best_dist = 1e9f;
                                                for (size_t gi = 0;
                                                     gi < grid_slots.size();
                                                     ++gi) {
                                                    if (grid_slots[gi].row !=
                                                        target_row) {
                                                        continue;
                                                    }
                                                    const float d = std::fabs(
                                                        grid_slots[gi]
                                                            .center_x -
                                                        cur_cx);
                                                    if (d < best_dist) {
                                                        best_dist = d;
                                                        best = gi;
                                                    }
                                                }
                                                ui.selected =
                                                    static_cast<uint32_t>(best);
                                                handled_locally = true;
                                                moved_in_grid = true;
                                            }
                                        }
                                    }
                                    if (!moved_in_grid) {
                                        if (event.keycode == pg_prev) {
                                            if (ui.page > 0) {
                                                page_step = -1;
                                                --ui.page;
                                                if (!ui.vertical &&
                                                    grid_rows > 1) {
                                                    page_last = true;
                                                }
                                            } else {
                                                ui.editing_preedit = true;
                                                ui.preedit_edge_tick = 0;
                                                if (!ui.vertical) {
                                                    handled_locally = true;
                                                }
                                            }
                                        } else {
                                            if (!ui.has_next &&
                                                ui.all_items.size() <
                                                    CoreEngine::Instance()
                                                        .prefetch_budget()) {
                                                handled_locally = true;
                                            } else {
                                                page_step = 1;
                                                ++ui.page;
                                            }
                                        }
                                    }
                                }
                            } else {
                                // arrow_mode == 1 (Edit-First): Up/Down step candidate
                                // slots, Left/Right always move Pinyin caret directly.
                                if (event.keycode == VK_UP ||
                                    event.keycode == VK_DOWN) {
                                    ui.editing_preedit = false;
                                    const bool forward =
                                        event.keycode == VK_DOWN;
                                    if (forward &&
                                        ui.selected + 1 < ui.items.size()) {
                                        ++ui.selected;
                                        handled_locally = true;
                                    } else if (!forward && ui.selected > 0) {
                                        --ui.selected;
                                        handled_locally = true;
                                    } else if (!forward) {
                                        if (ui.page > 0) {
                                            page_step = -1;
                                            --ui.page;
                                            page_last = true;
                                        } else {
                                            handled_locally = true;
                                        }
                                    } else if (!ui.has_next &&
                                               ui.all_items.size() <
                                                   CoreEngine::Instance()
                                                       .prefetch_budget()) {
                                        handled_locally = true;
                                    } else {
                                        page_step = 1;
                                        ++ui.page;
                                        roll_edge = true;
                                    }
                                } else {
                                    ui.editing_preedit = true;
                                    ui.page = 0;
                                    ui.selected = 0;
                                }
                            }
                        } else if (event.keycode == VK_RETURN && list_up &&
                                   enter_action == 1) {
                            pick = true;
                            pick_index = ui.page_start + ui.selected;
                        } else if (event.keycode == VK_SPACE && list_up &&
                                   space_selects) {
                            pick = true;
                            pick_index = ui.page_start + ui.selected;
                        } else if (composing && !v_mode && !v_lead &&
                                   !ui.url_mode && digit > 0 &&
                                   number_selects) {
                            const uint32_t slot = static_cast<uint32_t>(digit) - 1;
                            if (list_up && slot < ui.items.size()) {
                                pick = true;
                                pick_index = ui.page_start + slot;
                            } else if (!inline_digits && list_up) {
                                event.modifiers = 4;
                                event.keycode =
                                    static_cast<uint32_t>('0' + digit);
                                event.text.assign(
                                    1, static_cast<char>('0' + digit));
                            } else {
                                handled_locally = true;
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
                        } else if (composing && !v_mode && !v_lead && !ctrl &&
                                   !alt &&
                                   (event.keycode == VK_LEFT ||
                                    event.keycode == VK_RIGHT)) {
                            ui.editing_preedit = true;
                            ui.page = 0;
                            ui.selected = 0;
                        }
                    }
                    // Keys go to the chain as-is; plugins decide what they
                    // mean, and the core replays a Space first when a plugin
                    // asks to commit a preedit (precommit).
                    literal = force_literal;
                    if (check_right_edge_after_key) {
                        ui.preedit_edge_tick = 1;  // armed; stamped after ApplyCommands
                    }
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
            if (handled_locally) {
                SendKeyReply(client, request.session, request, true, {});
                PostUi([session = request.session] { Render(session); });
                return;
            }
            if (pick) {
                WriteLog(LogLevel::Debug, "candidate",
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
                             request.session, event, before, after, literal,
                             selected_for_chain);
            const std::vector<UiCommand> host = ApplyCommands(request.session, result.commands);
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    SessionUi& ui = it->second;
                    if (ui.preedit_edge_tick == 1) {
                        ui.preedit_edge_tick =
                            (ui.composition_cursor >= ui.composition.size())
                                ? GetTickCount64()
                                : 0;
                    }
                    if (page_step != 0 && ui.candidates_up && !ui.items.empty()) {
                        if (page_last ||
                            (roll_edge && ui.page_start == old_start)) {
                            ui.selected =
                                static_cast<uint32_t>(ui.items.size() - 1);
                        } else if (page_step > 0 && !roll_edge &&
                                   ui.page_start == old_start) {
                            ui.selected = std::min<uint32_t>(
                                prev_selected,
                                static_cast<uint32_t>(ui.items.size() - 1));
                        }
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
            if (ClipboardModalOpen()) {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end() && it->second.clipboard_mode) return;
            }
            HideStrip(request.session);
            return;
        }
        case MsgKind::Focus: {
            const bool focused = request.flags != 0;
            bool keep_modal_clip = false;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                const bool self_app =
                    it != g_ui.end() && IsSelfEngineApp(it->second.app);
                if (!focused && ClipboardModalOpen() && it != g_ui.end() &&
                    it->second.clipboard_mode) {
                    keep_modal_clip = true;
                } else if (focused) {
                    if (!self_app || ClipboardModalOpen()) {
                        g_active_session = request.session;
                    }
                } else if (g_active_session == request.session) {
                    g_active_session = 0;
                }
            }
            if (keep_modal_clip) {
                Message reply = Reply(MsgKind::FocusReply, request);
                reply.flags = 1;
                ByteWriter writer;
                EncodeCommands(writer, {});
                AppendInputState(writer, request.session);
                reply.payload = std::move(writer.data());
                SendTo(client, reply);
                return;
            }
            // Plugins see focus too; losing it flushes whatever they own (a
            // URL strip), and the reply carries those commits to the shell.
            const KeyResult focus_result =
                CoreEngine::Instance().Focus(request.session, focused);
            std::vector<UiCommand> commands =
                ApplyCommands(request.session, focus_result.commands);
            if (!focused) {
                // A global hotkey must not leave the list floating over an app
                // that no longer owns the input focus.
                OnTargetSessionFocusLost(request.session);
                CloseClipboardList(request.session);
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    const auto it = g_ui.find(request.session);
                    if (it != g_ui.end()) {
                        SessionUi& ui = it->second;
                        ui.url_mode = false;
                        ui.url_text.clear();
                        ui.composition.clear();
                        ui.composition_cursor = 0;
                        ClearCandidates(ui);
                        ui.clipboard_mode = false;
                        ui.clipboard_standalone = false;
                        ui.clipboard_search_open = false;
                        ui.clipboard_preserve_sel = false;
                        ui.clipboard_query.clear();
                        ui.clipboard_filter = 0;
                        ui.clipboard_first = 0;
                        ui.clipboard_multi_mode = false;
                        ui.clipboard_multi_order.clear();
                        ui.clipboard_multi_anchor.clear();
                    }
                }
                CoreEngine::Instance().Reset(request.session);
                PostUi([session = request.session] {
                    if (g_shown == session) {
                        g_window.CloseClipboardPreview();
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
            if (ClipboardModalOpen()) {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end() && it->second.clipboard_mode) return;
            }
            CoreEngine::Instance().Reset(request.session);
            // The chain dropped its buffer, so no preedit is left to select in.
            bool was_clip = false;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    was_clip = it->second.clipboard_mode;
                    it->second.composition.clear();
                    it->second.composition_cursor = 0;
                    it->second.url_mode = false;
                    it->second.url_text.clear();
                    ClearCandidates(it->second);
                    it->second.clipboard_mode = false;
                    it->second.clipboard_standalone = false;
                    it->second.clipboard_search_open = false;
                    it->second.clipboard_preserve_sel = false;
                    it->second.clipboard_query.clear();
                    it->second.clipboard_filter = 0;
                    it->second.clipboard_first = 0;
                    it->second.clipboard_multi_mode = false;
                    it->second.clipboard_multi_order.clear();
                    it->second.clipboard_multi_anchor.clear();
                }
            }
            if (was_clip) NotifyClipboardClosedByCommands(request.session);
            PushInputState(request.session);
            PostUi([session = request.session] {
                if (g_shown == session) {
                    g_window.CloseClipboardPreview();
                    g_window.Hide();
                    g_shown = 0;
                }
            });
            return;
        }
        case MsgKind::UpdateContext: {
            std::string app;
            uint32_t field_type = 0, host_caps = 0;
            if (!reader.Str(&app) || !reader.U32(&field_type) || !reader.U32(&host_caps)) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    it->second.app = app;
                    it->second.field_type = field_type;
                }
            }
            CoreEngine::Instance().UpdateContext(request.session, ToWide(app), field_type,
                                                 host_caps);
            PushInputState(request.session);
            return;
        }
        case MsgKind::Surrounding: {
            // The shell reports the text around the caret after an edit. It is
            // a push, not a request: whatever the predict plugins emit drives
            // the strip here.
            std::string before, after;
            if (!reader.Str(&before) || !reader.Str(&after)) return;
            bool blocked_ui = false;
            bool composing = false;
            {
                // An active preedit, URL strip, or clipboard panel owns the
                // candidate window; prediction must not overwrite it.
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end()) {
                    blocked_ui = it->second.url_mode || it->second.clipboard_mode;
                    composing = !it->second.composition.empty();
                }
            }
            if (blocked_ui) return;
            if (composing) {
                // Keep frame.context up to date for rank plugins without
                // running a predict pass that would clobber the active list.
                if (!before.empty() || !after.empty()) {
                    CoreEngine::Instance().SetSurroundingHint(
                        request.session, before, after);
                }
                return;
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
            std::vector<SessionId> reset_filter_sessions;
            {
                const ClipboardPolicy policy = CurrentPolicy();
                CollectClipAssets(policy.max_items, policy.retention_days);
                std::lock_guard<std::mutex> lock(g_state_mutex);
                for (auto& entry : g_ui) {
                    if (entry.second.clipboard_mode &&
                        entry.second.clipboard_filter <
                            static_cast<uint32_t>(kClipTabCount) &&
                        !policy.tabs[entry.second.clipboard_filter]) {
                        entry.second.clipboard_filter = 0;
                        entry.second.clipboard_hub_cat = 0;
                        reset_filter_sessions.push_back(entry.first);
                    }
                }
            }
            for (SessionId sid : reset_filter_sessions) {
                const KeyResult res = CoreEngine::Instance().ClipboardAction(
                    sid, PIME_CLIPBOARD_FILTER, 0, 0);
                PushHostCommands(sid, ApplyCommands(sid, res.commands));
            }
            PostUi([] {
                ApplyClipboardHotkey();
                SyncCopyHook();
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
                        PostUi([] {
                            g_window.InvalidateThumbnails();
                            if (g_shown && g_window.showing_clipboard()) {
                                RefreshClipboardPanel(g_shown);
                            }
                        });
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
                    PostUi([] {
                        g_window.InvalidateThumbnails();
                        if (g_shown && g_window.showing_clipboard()) {
                            RefreshClipboardPanel(g_shown);
                        }
                    });
                    message = L"已清空剪贴板历史与缓存";
                }
            } else if (op == ClipboardOp::Summon) {
                PostUi([] { OpenClipboardList(); });
                message = L"已呼出剪贴板与百宝箱工作台";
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
                if (g_active_session == it->first) g_active_session = 0;
                if (g_clipboard_session == it->first) g_clipboard_session = 0;
                g_ui.erase(it->first);
                gone.push_back(it->first);
                it = g_session_owner.erase(it);
            } else {
                ++it;
            }
        }
        g_clients.erase(client);
    }
    for (SessionId session : gone) {
        CoreEngine::Instance().CloseSession(session);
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
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)", SDDL_REVISION_1, &sd,
            nullptr)) {
        sa.lpSecurityDescriptor = sd;
    }
    for (;;) {
        HANDLE pipe = CreateNamedPipeW(
            name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
            1 << 20, 1 << 20, 0, sa.lpSecurityDescriptor ? &sa : nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            WriteLog(LogLevel::Error, "ipc", "CreateNamedPipe failed");
            if (sd) LocalFree(sd);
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

bool AttachInteractiveDesktop() {
    auto object_name = [](HANDLE obj) -> std::wstring {
        if (!obj) return {};
        wchar_t buf[128] = {};
        DWORD needed = 0;
        if (!GetUserObjectInformationW(obj, UOI_NAME, buf, sizeof(buf),
                                       &needed)) {
            return {};
        }
        return buf;
    };

    HWINSTA station = GetProcessWindowStation();
    if (_wcsicmp(object_name(station).c_str(), L"WinSta0") != 0) {
        HWINSTA winsta0 =
            OpenWindowStationW(L"WinSta0", FALSE, WINSTA_ALL_ACCESS);
        if (!winsta0 || !SetProcessWindowStation(winsta0)) {
            if (winsta0) CloseWindowStation(winsta0);
            return false;
        }
        station = winsta0;
    }

    HDESK current = GetThreadDesktop(GetCurrentThreadId());
    if (_wcsicmp(object_name(current).c_str(), L"Default") != 0) {
        constexpr ACCESS_MASK kDesktopAccess =
            DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_HOOKCONTROL |
            DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE |
            DESKTOP_SWITCHDESKTOP;
        HDESK def = OpenDesktopW(L"Default", 0, FALSE, kDesktopAccess);
        if (!def) return false;
        if (!SetThreadDesktop(def)) {
            CloseDesktop(def);
            return false;
        }
    }
    return true;
}

HANDLE g_singleton_mutex = nullptr;

std::wstring SingletonMutexName() {
    std::wstring name = EnginePipeName();
    const size_t slash = name.rfind(L'\\');
    if (slash != std::wstring::npos) name = name.substr(slash + 1);
    return L"Local\\" + name + L"-singleton";
}

bool AlreadyRunning() {
    const std::wstring name = SingletonMutexName();
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)", SDDL_REVISION_1, &sd,
            nullptr)) {
        sa.lpSecurityDescriptor = sd;
    }
    HANDLE mutex =
        CreateMutexW(sa.lpSecurityDescriptor ? &sa : nullptr, TRUE, name.c_str());
    const DWORD err = GetLastError();
    if (sd) LocalFree(sd);
    if (!mutex) return true;
    if (err == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return true;
    }
    g_singleton_mutex = mutex;
    return false;  // mutex stays alive for the process lifetime
}

DWORD ProcessRidById(DWORD pid) {
    if (!pid) return 0;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return GetLastError() == ERROR_ACCESS_DENIED
                   ? SECURITY_MANDATORY_HIGH_RID
                   : 0;
    }
    HANDLE tok = nullptr;
    DWORD rid = 0;
    if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
        DWORD len = 0;
        GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
        if (len > 0) {
            std::vector<uint8_t> buf(len);
            if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), len,
                                    &len)) {
                const auto* label =
                    reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
                if (label->Label.Sid) {
                    const UCHAR count =
                        *GetSidSubAuthorityCount(label->Label.Sid);
                    if (count > 0) {
                        rid = *GetSidSubAuthority(label->Label.Sid, count - 1);
                    }
                }
            }
        }
        CloseHandle(tok);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        rid = SECURITY_MANDATORY_HIGH_RID;
    }
    CloseHandle(proc);
    return rid;
}

DWORD SelfIntegrityRid() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        return SECURITY_MANDATORY_MEDIUM_RID;
    }
    DWORD len = 0;
    GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD rid = SECURITY_MANDATORY_MEDIUM_RID;
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), len,
                                &len)) {
            const auto* label =
                reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
            if (label->Label.Sid) {
                const UCHAR count =
                    *GetSidSubAuthorityCount(label->Label.Sid);
                if (count > 0) {
                    rid = *GetSidSubAuthority(label->Label.Sid, count - 1);
                }
            }
        }
    }
    CloseHandle(tok);
    return rid;
}

bool ShellRunsAtHighIntegrity() {
    const HWND shell = GetShellWindow();
    if (!shell) return false;
    DWORD shell_pid = 0;
    GetWindowThreadProcessId(shell, &shell_pid);
    return ProcessRidById(shell_pid) >= SECURITY_MANDATORY_HIGH_RID;
}

void RunServer(bool allow_elevate) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InitLog(DataDirectory());

    if (!AttachInteractiveDesktop()) {
        WriteLog(LogLevel::Error, "engine",
                 "refusing to start outside interactive WinSta0\\Default");
        ExitProcess(1);
    }

    const DWORD self_rid = SelfIntegrityRid();
    // On High-IL desktops (e.g. built-in Administrator or ConsentPromptBehaviorAdmin=0),
    // an older in-memory pime_tsf.dll host can spawn pime_engine.exe at Medium IL,
    // causing UIPI to silently block SendInput/SetForegroundWindow paste into High-IL
    // apps. Yield so High-IL hosts win the singleton race, attempt runas relaunch, and
    // allow any High-IL engine startup to supersede an existing Medium-IL instance.
    if (self_rid < SECURITY_MANDATORY_HIGH_RID && ShellRunsAtHighIntegrity()) {
        Sleep(150);
    }
    if (allow_elevate && self_rid < SECURITY_MANDATORY_HIGH_RID &&
        ShellRunsAtHighIntegrity()) {
        const std::wstring singleton_name = SingletonMutexName();
        if (HANDLE existing =
                OpenMutexW(SYNCHRONIZE, FALSE, singleton_name.c_str())) {
            CloseHandle(existing);
            ExitProcess(0);
        }
        const std::wstring elev_name = singleton_name + L"-elevate";
        HANDLE gate = CreateMutexW(nullptr, FALSE, elev_name.c_str());
        if (gate) WaitForSingleObject(gate, 3000);
        if (HANDLE existing =
                OpenMutexW(SYNCHRONIZE, FALSE, singleton_name.c_str())) {
            CloseHandle(existing);
            if (gate) {
                ReleaseMutex(gate);
                CloseHandle(gate);
            }
            ExitProcess(0);
        }
        const std::wstring self_exe = ModulePath(nullptr);
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"runas";
        sei.lpFile = self_exe.c_str();
        sei.lpParameters = L"--serve --no-elevate";
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei)) {
            WriteLog(LogLevel::Info, "engine",
                     "relaunching at High IL to match shell desktop");
            for (int i = 0; i < 80; ++i) {
                if (HANDLE ready =
                        OpenMutexW(SYNCHRONIZE, FALSE, singleton_name.c_str())) {
                    CloseHandle(ready);
                    break;
                }
                Sleep(25);
            }
            if (gate) {
                ReleaseMutex(gate);
                CloseHandle(gate);
            }
            ExitProcess(0);
        }
        if (gate) {
            ReleaseMutex(gate);
            CloseHandle(gate);
        }
    }

    if (AlreadyRunning()) {
        bool took_over = false;
        if (self_rid >= SECURITY_MANDATORY_HIGH_RID) {
            HWND old_wake = nullptr;
            for (int w = 0; w < 16 && !old_wake; ++w) {
                old_wake = FindWindowW(L"PimeEngineWake", nullptr);
                if (!old_wake) Sleep(50);
            }
            DWORD old_pid = 0;
            if (old_wake) GetWindowThreadProcessId(old_wake, &old_pid);
            if (old_pid && old_pid != GetCurrentProcessId()) {
                const DWORD old_rid = ProcessRidById(old_pid);
                if (old_rid > 0 && old_rid < self_rid) {
                    WriteLog(LogLevel::Info, "engine",
                             "superseding lower-IL engine pid=" +
                                 std::to_string(old_pid));
                    PostMessageW(old_wake, kEngineQuitMessage, 0, 0);
                    HANDLE old_proc = OpenProcess(
                        SYNCHRONIZE | PROCESS_TERMINATE, FALSE, old_pid);
                    if (old_proc) {
                        if (WaitForSingleObject(old_proc, 800) !=
                            WAIT_OBJECT_0) {
                            TerminateProcess(old_proc, 0);
                            WaitForSingleObject(old_proc, 500);
                        }
                        CloseHandle(old_proc);
                    }
                    for (int i = 0; i < 20 && !took_over; ++i) {
                        took_over = !AlreadyRunning();
                        if (!took_over) Sleep(25);
                    }
                }
            }
        }
        if (!took_over) {
            WriteLog(LogLevel::Info, "engine", "already running");
            ExitProcess(0);
        }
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
    // Hidden top-level toolwindow (not HWND_MESSAGE) so BroadcastSystemMessage
    // config notifications reach the engine even when no TSF host is focused.
    g_wake = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                             L"PimeEngineWake", L"", WS_POPUP, 0, 0, 0, 0,
                             nullptr,
                             nullptr, wc.hInstance, nullptr);

    // Clipboard: the engine owns the platform side (read text, watch changes,
    // Win+V); the chain's plugin keeps the history and builds the list. The
    // hidden session has no TSF owner; its only job is running UPDATE events.
    if (!AddClipboardFormatListener(g_wake)) {
        WriteLog(LogLevel::Warn, "engine",
                 "AddClipboardFormatListener failed err=" +
                     std::to_string(GetLastError()));
    }
    StartClipboardWorker();
    ApplyClipboardHotkey();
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

    // Install the low-level keyboard hook right before entering the message
    // loop so slow Direct2D window creation cannot trigger LowLevelHooksTimeout.
    SyncCopyHook();
    CloseHandle(CreateThread(nullptr, 0, ServeThread, nullptr, 0, nullptr));
    WriteLog(LogLevel::Info, "engine", "serving " + ToUtf8(EnginePipeName()));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_singleton_mutex) {
        ReleaseMutex(g_singleton_mutex);
        CloseHandle(g_singleton_mutex);
        g_singleton_mutex = nullptr;
    }
}
}  // namespace pimewin

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool serve = false;
    bool allow_elevate = true;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--serve") == 0) serve = true;
        if (wcscmp(argv[i], L"--no-elevate") == 0) allow_elevate = false;
    }
    if (argv) LocalFree(argv);
    if (!serve) return 0;
    pimewin::RunServer(allow_elevate);
    return 0;
}
