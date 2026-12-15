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
#include "engine/engine_internal.h"

namespace pimewin {

struct Client {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::mutex write_mutex;
    std::thread reader;
};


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

bool IsAsciiLetter(const std::string& text) {
    if (text.size() != 1) return false;
    const unsigned char c = static_cast<unsigned char>(text[0]);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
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
    const uint32_t reference = ui.page_size ? ui.page_size : 5;
    const uint32_t min_cands = reference < 3u ? reference : 3u;
    const uint32_t row_cells =
        reference * 8u > 56u ? reference * 8u : 56u;
    const uint32_t cap = reference;
    uint32_t start = 0;
    uint32_t page = 0;
    for (;;) {
        uint32_t count = 0;
        uint32_t cells = 0;
        while (start + count < total && count < cap) {
            const uint32_t width =
                DisplayCells(ui.all_items[start + count].text);
            if (!ui.vertical && count >= min_cands &&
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
        if (ui.candidates_up) state.claim |= kKeyClassEscape;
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
    bool strip_set = false;
    std::string strip_text;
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
            case UiKind::Strip:
                // The plugin owns a text strip (URL mode); the engine draws it
                // and never forwards it to the shell.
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
        if (composition_changed) ui.composition = std::move(composition);
        if (strip_set) {
            ui.url_mode = !strip_text.empty();
            ui.url_text = ToWide(strip_text);
            // The strip owns the display; a candidate list must not cover it.
            if (ui.url_mode) ClearCandidates(ui);
        }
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
        g_window.SetClipboardStyle(PanelStyle());
        g_window.ShowClipboard(ui.all_items, ToWide(ui.clipboard_query),
                               ui.clipboard_filter,
                               static_cast<int>(ui.selected),
                               ui.clipboard_first, caret);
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
        if (CoreEngine::Instance().remember_app_mode()) {
            SaveAppMode(ToWide(ui.app), chinese);
        }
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
            ui.page = PageAfter(ui.page, direction < 0 ? VK_PRIOR : VK_NEXT,
                                true, false);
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
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(session);
                if (it != g_ui.end()) {
                    it->second.selected = static_cast<uint32_t>(index);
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
                it->second.clipboard_first = 0;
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
            const int vis = std::max(1, std::min(total, ClipboardRows()));
            const int selected = std::clamp(static_cast<int>(ui.selected) + rows,
                                            0, total - 1);
            if (selected == static_cast<int>(ui.selected)) return;
            ui.selected = static_cast<uint32_t>(selected);
            if (selected < ui.clipboard_first) ui.clipboard_first = selected;
            if (selected >= ui.clipboard_first + vis) {
                ui.clipboard_first = selected - vis + 1;
            }
            ui.clipboard_first =
                std::clamp(ui.clipboard_first, 0, std::max(0, total - vis));
        }
        Render(session);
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
    const ClipboardPolicy policy = CurrentPolicy();
    const bool want = policy.enabled && policy.double_copy == "pin";
    if (want && !g_copy_hook) {
        g_copy_hook = SetWindowsHookExW(WH_KEYBOARD_LL, CopyChordProc,
                                        GetModuleHandleW(nullptr), 0);
        if (!g_copy_hook) {
            WriteLog(LogLevel::Warn, "engine",
                     "double-copy hook failed err=" +
                         std::to_string(GetLastError()));
        }
    } else if (!want && g_copy_hook) {
        UnhookWindowsHookEx(g_copy_hook);
        g_copy_hook = nullptr;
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
    {
        const ClipboardPolicy policy = CurrentPolicy();
        CollectClipAssets(policy.max_items, policy.retention_days);
    }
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
            bool roll_edge = false;  // rolling forward from the last slot
            uint32_t old_start = 0;
            bool toggle_mode = false;
            bool toggle_target = false;
            bool literal = false;
            const bool space_selects = CoreEngine::Instance().space_selects();
            const bool number_selects = CoreEngine::Instance().number_selects();
            const bool minus_equal =
                CoreEngine::Instance().minus_equal_paging();
            const int toggle_key = CoreEngine::Instance().mode_toggle_key();
            const int enter_action = CoreEngine::Instance().enter_action();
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
                    if ((event.modifiers & 1) == 0 &&
                        event.text.size() == 1 && event.text[0] >= '1' &&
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
                        const bool right_shift =
                            (request.flags & kKeyFlagRightShift) != 0;
                        const bool key_allowed =
                            toggle_key == 0 ||
                            (toggle_key == 1 && !right_shift) ||
                            (toggle_key == 2 && right_shift);
                        if (plain && !(request.flags & kKeyFlagShiftUsed) &&
                            key_allowed &&
                            !ui.clipboard_mode && !ui.url_mode) {
                            toggle_mode = true;
                            toggle_target = !ui.chinese;
                        }
                        handled_locally = true;
                    }

                    // Escape dismisses an idle prediction/calculator strip.
                    if (!handled_locally && !composing && !ui.clipboard_mode &&
                        !ui.url_mode && ui.candidates_up &&
                        event.keycode == VK_ESCAPE) {
                        ClearCandidates(ui);
                        handled_locally = true;
                    }

                    // The clipboard list is type-to-filter: letters and
                    // punctuation edit the query, Backspace removes a scalar,
                    // Esc clears the query first and closes on the next press.
                    // Digits, space and Enter stay selection keys.
                    if (!ui.url_mode && ui.clipboard_mode && ui.candidates_up) {
                        const int total = static_cast<int>(ui.all_items.size());
                        const int rows =
                            std::max(1, std::min(total, ClipboardRows()));
                        auto sync_scroll = [&]() {
                            if (total <= 0) {
                                ui.selected = 0;
                                ui.clipboard_first = 0;
                                return;
                            }
                            if (static_cast<int>(ui.selected) >= total) {
                                ui.selected = static_cast<uint32_t>(total - 1);
                            }
                            if (static_cast<int>(ui.selected) <
                                ui.clipboard_first) {
                                ui.clipboard_first =
                                    static_cast<int>(ui.selected);
                            }
                            if (static_cast<int>(ui.selected) >=
                                ui.clipboard_first + rows) {
                                ui.clipboard_first =
                                    static_cast<int>(ui.selected) - rows + 1;
                            }
                            const int max_first = std::max(0, total - rows);
                            ui.clipboard_first =
                                std::clamp(ui.clipboard_first, 0, max_first);
                        };
                        sync_scroll();
                        if (event.keycode == VK_ESCAPE) {
                            if (!ui.clipboard_multi.empty()) {
                                ui.clipboard_multi.clear();
                            } else if (!ui.clipboard_query.empty()) {
                                ui.clipboard_query.clear();
                                ui.selected = 0;
                                ui.clipboard_first = 0;
                                ui.page = 0;
                                clipboard_search = true;
                            } else {
                                clipboard_close = true;
                            }
                            handled_locally = true;
                        } else if (event.keycode == VK_BACK) {
                            if (!ui.clipboard_query.empty()) {
                                PopUtf8(&ui.clipboard_query);
                                ui.selected = 0;
                                ui.clipboard_first = 0;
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
                            sync_scroll();
                            handled_locally = true;
                        } else if (event.keycode == VK_PRIOR ||
                                   event.keycode == VK_NEXT) {
                            if (total > 0) {
                                const int delta =
                                    event.keycode == VK_PRIOR ? -rows : rows;
                                ui.selected = static_cast<uint32_t>(std::clamp(
                                    static_cast<int>(ui.selected) + delta, 0,
                                    total - 1));
                                sync_scroll();
                            }
                            handled_locally = true;
                        } else if (event.keycode == VK_HOME ||
                                   event.keycode == VK_END) {
                            if (total > 0) {
                                ui.selected =
                                    event.keycode == VK_HOME
                                        ? 0
                                        : static_cast<uint32_t>(total - 1);
                                sync_scroll();
                            }
                            handled_locally = true;
                        } else if (event.keycode == VK_LEFT ||
                                   event.keycode == VK_RIGHT ||
                                   event.keycode == VK_TAB) {
                            const ClipboardPolicy policy = CurrentPolicy();
                            const int direction =
                                (event.keycode == VK_LEFT ||
                                 (event.keycode == VK_TAB &&
                                  (event.modifiers & 1)))
                                    ? -1
                                    : 1;
                            int next = static_cast<int>(ui.clipboard_filter);
                            for (int step = 0; step < 6; ++step) {
                                next = (next + direction + 6) % 6;
                                if (policy.tabs[next]) break;
                            }
                            ui.clipboard_filter = static_cast<uint32_t>(next);
                            ui.selected = 0;
                            ui.clipboard_first = 0;
                            clipboard_command = true;
                            clipboard_command_action = PIME_CLIPBOARD_FILTER;
                            clipboard_filter_value = ui.clipboard_filter;
                            handled_locally = true;
                        } else if (event.keycode == VK_RETURN ||
                                   event.keycode == VK_SPACE) {
                            if (ui.selected < ui.all_items.size() &&
                                ui.all_items[ui.selected].clip_entry) {
                                clipboard_pick = true;
                                clipboard_pick_index = ui.selected;
                            }
                            handled_locally = true;
                        } else if (digit > 0) {
                            const int slot = ui.clipboard_first + digit - 1;
                            if (slot >= 0 && slot < total &&
                                ui.all_items[slot].clip_entry) {
                                clipboard_pick = true;
                                clipboard_pick_index =
                                    static_cast<uint32_t>(slot);
                            }
                            handled_locally = true;
                        } else if (!event.text.empty()) {
                            ui.clipboard_query += event.text;
                            ui.selected = 0;
                            ui.clipboard_first = 0;
                            ui.page = 0;
                            clipboard_search = true;
                            handled_locally = true;
                        }
                        search_query = ui.clipboard_query;
                    }
                    if (!handled_locally) {
                        // Up/Down move candidate highlight in both horizontal
                        // and vertical layouts; Left/Right/Home/End edit the
                        // pinyin caret inside the parse plugin.
                        if (list_up && (event.keycode == VK_UP ||
                                        event.keycode == VK_DOWN)) {
                            const bool forward = event.keycode == VK_DOWN;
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
                                roll_edge = forward;
                            } else {
                                handled_locally = true;  // first slot, first page
                            }
                        } else if (event.keycode == VK_RETURN &&
                                   list_up &&
                                   (ui.clipboard_mode || enter_action == 1)) {
                            pick = true;
                            pick_index = ui.page_start + ui.selected;
                        } else if (event.keycode == VK_SPACE && list_up &&
                                   (ui.clipboard_mode || space_selects)) {
                            pick = true;
                            pick_index = ui.page_start + ui.selected;
                        } else if (list_up && digit > 0 &&
                                   (ui.clipboard_mode || number_selects)) {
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
                        } else if (!v_mode) {
                            ui.page = PageAfter(ui.page, event.keycode,
                                                minus_equal,
                                                (event.modifiers & 1) != 0);
                        }
                    }
                    // Keys go to the chain as-is; plugins decide what they
                    // mean, and the core replays a Space first when a plugin
                    // asks to commit a preedit (precommit).
                    literal = false;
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
                    const std::vector<ClipMeta> entries = SelectedEntries(
                        request.session,
                        static_cast<int>(clipboard_command_index));
                    if (!entries.empty()) {
                        if (clipboard_command_action == PIME_CLIPBOARD_PIN) {
                            bool all_pinned = true;
                            for (const ClipMeta& e : entries) {
                                if (!e.pinned) all_pinned = false;
                            }
                            PinClipboardEntries(request.session, entries,
                                                !all_pinned);
                        } else {
                            DeleteClipboardEntries(request.session, entries);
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
                    if (page_last || (roll_edge && ui.page_start == old_start)) {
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
            // Plugins see focus too; losing it flushes whatever they own (a
            // URL strip), and the reply carries those commits to the shell.
            const KeyResult focus_result =
                CoreEngine::Instance().Focus(request.session, focused);
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                if (focused) {
                    g_active_session = request.session;
                } else if (g_active_session == request.session) {
                    g_active_session = 0;
                }
            }
            std::vector<UiCommand> commands =
                ApplyCommands(request.session, focus_result.commands);
            if (!focused) {
                // A global hotkey must not leave the list floating over an app
                // that no longer owns the input focus.
                CloseClipboardList(request.session);
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    const auto it = g_ui.find(request.session);
                    if (it != g_ui.end()) {
                        SessionUi& ui = it->second;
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
                    it->second.composition.clear();
                    it->second.url_mode = false;
                    it->second.url_text.clear();
                    ClearCandidates(it->second);
                    it->second.clipboard_mode = false;
                    it->second.clipboard_query.clear();
                    it->second.clipboard_filter = 0;
                    it->second.clipboard_multi.clear();
                }
            }
            PushInputState(request.session);
            PostUi([session = request.session] {
                if (g_shown == session) {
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
                // An active preedit, URL strip, or clipboard panel owns the
                // candidate window; prediction must not overwrite it.
                std::lock_guard<std::mutex> lock(g_state_mutex);
                const auto it = g_ui.find(request.session);
                if (it != g_ui.end() &&
                    (it->second.url_mode || it->second.clipboard_mode ||
                     !it->second.composition.empty())) {
                    return;
                }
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

    if (!AttachInteractiveDesktop()) {
        WriteLog(LogLevel::Error, "engine",
                 "refusing to start outside interactive WinSta0\\Default");
        ExitProcess(1);
    }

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
    ApplyClipboardHotkey();
    SyncCopyHook();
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
