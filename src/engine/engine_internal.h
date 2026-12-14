// Shared internal state and helpers between engine_main.cpp and
// engine_clipboard.cpp (both live inside pime_engine.exe).
#pragma once

#include <windows.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "common/settings.h"
#include "engine/clipboard_io.h"
#include "engine/core_engine.h"
#include "ui/candidate_window.h"

namespace pimewin {

constexpr UINT kEngineUiMessage = WM_APP + 0x52;
constexpr UINT kEngineQuitMessage = WM_APP + 0x53;
constexpr int kClipboardHotkeyId = 0x5043;
constexpr UINT kPasteQueueTimer = 0x5044;
constexpr UINT kPasteQueueStepMs = 320;
constexpr DWORD kDropEffectCopy = 1;
constexpr DWORD kDropEffectMove = 2;
constexpr char kClipboardAlias[] = "pime-clipboard";

struct SessionUi {
    std::string app;
    bool chinese = true;
    uint32_t page = 0;
    uint32_t page_size = 9;
    bool vertical = false;
    bool candidates_up = false;
    bool clipboard_mode = false;
    std::string clipboard_query;
    uint32_t clipboard_filter = 0;
    int clipboard_first = 0;
    uint32_t selected = 0;
    std::string composition;
    std::vector<CandidateItem> all_items;
    std::vector<CandidateItem> items;
    uint32_t page_start = 0;
    bool has_next = false;
    bool show_labels = true;
    bool url_mode = false;
    std::wstring url_text;
    RECT caret{};
    bool suppress_prediction = false;
    std::set<std::wstring> clipboard_multi;
};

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

// Shared engine globals (defined in engine_main.cpp).
extern std::mutex g_state_mutex;
extern std::map<SessionId, SessionUi> g_ui;
extern Settings g_settings;
extern HWND g_wake;
extern CandidateWindow g_window;
extern SessionId g_shown;
extern SessionId g_active_session;
extern SessionId g_clipboard_session;

// Clipboard globals (defined in engine_clipboard.cpp).
extern ClipboardPolicy g_policy;
extern bool g_policy_ready;
extern HHOOK g_copy_hook;
extern bool g_clipboard_hotkey;

// Engine UI & command helpers (defined in engine_main.cpp).
void PostUi(std::function<void()> task);
void ClearCandidates(SessionUi& ui);
void PushHostCommands(SessionId session, const std::vector<UiCommand>& commands);
void PushInputState(SessionId session);
std::vector<UiCommand> ApplyCommands(SessionId session,
                                     const std::vector<UiCommand>& commands);
void Render(SessionId session, bool badge = false);
void ApplyLocal(SessionId session, const KeyResult& result);

// Clipboard controller (defined in engine_clipboard.cpp).
ClipboardPolicy CurrentPolicy();
SessionId ClipboardSession();
void RefreshClipboardPolicy();
void RefreshClipboardPanel(SessionId session);
int ClipboardRows();
ClipboardStyle PanelStyle();
bool RegisterClipboardHotkey();
void EnsureClipboardHotkey();
void ApplyClipboardHotkey();
bool IsClipboardSentinel(const std::string& text);
void ExecuteClipboardEntry(SessionId session, const ClipMeta& meta);
KeyResult SendClipboardCommand(SessionId session, const ClipFields& fields);
void RunClipboardCommand(SessionId session, const ClipFields& fields);
LRESULT CALLBACK CopyChordProc(int code, WPARAM wparam, LPARAM lparam);
void OnClipboardUpdate();
void OpenClipboardList();
void CloseClipboardList(SessionId session);
bool RowMeta(SessionId session, int index, ClipMeta* meta);
std::vector<ClipMeta> SelectedEntries(SessionId session, int fallback);
void CopyClipboardEntry(SessionId session, const ClipMeta& meta, bool plain);
void PasteClipboardEntry(SessionId session, const ClipMeta& meta);
void DeleteClipboardEntries(SessionId session,
                            const std::vector<ClipMeta>& entries);
void PinClipboardEntries(SessionId session,
                         const std::vector<ClipMeta>& entries, bool pinned);
void ClearClipboardUnpinned(SessionId session);
void EditClipboardEntry(SessionId session, int index, const ClipMeta& meta,
                        bool note_only);
void ImportClipboardFiles(SessionId session);
void PasteQueueStep();
void StartPasteQueue(SessionId session, std::vector<ClipMeta> entries);
void ShowClipboardEntryMenu(SessionId session, int index, POINT screen);
void ShowClipboardEmptyMenu(SessionId session, POINT screen);

}  // namespace pimewin
