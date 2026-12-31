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
constexpr UINT kClipboardCaptureTimer = 0x5045;
constexpr UINT kDeferredPasteTimer = 0x5046;
constexpr UINT kPasteQueueStepMs = 320;
constexpr UINT kClipboardDebounceMs = 28;
constexpr UINT kDeferredPasteDelayMs = 30;
constexpr DWORD kDropEffectCopy = 1;
constexpr DWORD kDropEffectMove = 2;
constexpr char kClipboardAlias[] = "pime-clipboard";

struct SessionUi {
    std::string app;
    uint32_t field_type = 0;
    bool chinese = true;
    uint32_t page = 0;
    uint32_t page_size = 9;
    bool vertical = false;
    bool candidates_up = false;
    bool clipboard_mode = false;
    bool clipboard_standalone = false;
    bool clipboard_search_open = false;
    bool clipboard_preserve_sel = false;
    bool clipboard_scroll_to_sel = true;
    std::string clipboard_query;
    uint32_t clipboard_filter = 0;
    int clipboard_hub_cat = 0;
    int clipboard_undo_count = 0;
    int clipboard_first = 0;
    int clipboard_tab_counts[kClipTabCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
    uint32_t selected = 0;
    bool editing_preedit = false;
    uint64_t preedit_edge_tick = 0;
    std::string composition;
    uint32_t composition_cursor = 0;
    std::vector<CandidateItem> all_items;
    std::vector<CandidateItem> items;
    std::vector<int> item_rows;
    std::vector<float> item_centers;
    int visual_rows = 1;
    uint32_t page_start = 0;
    bool has_next = false;
    bool show_labels = true;
    bool url_mode = false;
    std::wstring url_text;
    RECT caret{};
    bool suppress_prediction = true;
    bool clipboard_multi_mode = false;
    std::vector<std::wstring> clipboard_multi_order;
    std::wstring clipboard_multi_anchor;
};

struct ClipboardPolicy {
    bool enabled = true;
    bool paused = false;
    bool split_layout = true;  // true: Standard Polymorphic Card View, false: Compact 1-Line View
    bool capture_text = true;
    bool capture_images = true;
    bool ocr_images = true;
    bool capture_files = true;
    bool source_app = true;
    bool move_to_top = true;
    bool fetch_url_titles = true;
    bool tabs[kClipTabCount] = {true, true, true, true, true, true, true, true};
    std::string secret_mode = "mask";
    std::string click_behavior = "paste_single";
    std::string double_copy = "none";
    std::string hotkey = "ctrl_alt_v";
    std::string excluded_apps;
    uint32_t max_items = 300;
    uint32_t retention_days = 30;
    uint32_t inline_chars = 4096;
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
bool IsUiThread();
void PostUi(std::function<void()> task);
void ClearCandidates(SessionUi& ui);
void PushHostCommands(SessionId session, const std::vector<UiCommand>& commands);
void PushInputState(SessionId session);
std::vector<UiCommand> ApplyCommands(SessionId session,
                                     const std::vector<UiCommand>& commands);
void Render(SessionId session, bool badge = false);
void ApplyLocal(SessionId session, const KeyResult& result);
bool IsAltInlineVk(uint32_t vk);
bool CanInterceptAltInlineKeyNow(uint32_t vk, bool shifted,
                                 SessionId* out_session);
void DispatchHookAltInlineKey(SessionId session, uint32_t vk, bool shifted);

// Clipboard controller (defined in engine_clipboard.cpp).
ClipboardPolicy CurrentPolicy();
SessionId ClipboardSession();
bool ClipboardPanelActive(SessionId* out_session = nullptr);
std::wstring CurrentLiveClipboardId();
void PopulateClipboardOverlayMarks(SessionUi* ui, bool* out_queue_active,
                                   int* out_queue_count,
                                   std::wstring* out_queue_preview);
void StartClipboardWorker();
void StopClipboardWorker();
void FlushSoftDeletedClipAssets();
void RefreshClipboardPolicy();
void RefreshClipboardPanel(SessionId session);
int ClipboardRowsForDensity(uint32_t density);
int ClipboardRows();
ClipboardStyle PanelStyle();
void ToggleClipboardPanelLayout();
bool RegisterClipboardHotkey();
void EnsureClipboardHotkey();
void ApplyClipboardHotkey();
bool ClipboardHotkeyNeedsHookFallback();
void SyncCopyHook();
bool IsClipboardSentinel(const std::string& text);
void ExecuteClipboardEntry(SessionId session, const ClipMeta& meta);
KeyResult SendClipboardCommand(SessionId session, const ClipFields& fields);
void RunClipboardCommand(SessionId session, const ClipFields& fields,
                         bool preserve_selection = true);
LRESULT CALLBACK CopyChordProc(int code, WPARAM wparam, LPARAM lparam);
void NoteShiftedKey();
bool ShiftTapUsedAsChord();
void OnClipboardUpdate();
void OnClipboardCaptureTick();
void OnDeferredPasteTick();
void OpenClipboardList();
void CloseClipboardList(SessionId session);
void OnTargetSessionFocusLost(SessionId lost_session);
void NotifyClipboardClosedByCommands(SessionId session);
void SyncClipboardMouseHook(bool want);
bool ClipboardModalOpen();

// Shared keyboard handler for both TSF clipboard mode and standalone focus mode.
bool HandleClipboardKey(SessionId session, uint32_t keycode, uint32_t modifiers,
                        const std::string& text,
                        std::vector<UiCommand>* out_host_commands);

bool RowMeta(SessionId session, int index, ClipMeta* meta);
std::vector<ClipMeta> SelectedEntries(SessionId session, int fallback);
void CopyClipboardEntry(SessionId session, const ClipMeta& meta, bool plain);
void PasteClipboardEntry(SessionId session, const ClipMeta& meta,
                         bool plain = false);
void PasteRawClipboardText(SessionId session, const std::wstring& text,
                           bool copy_only);
void ToggleClipboardPreview(SessionId session, int index);
void RunClipboardPreviewAction(SessionId session, int index, int action);
void RunClipboardQuickAction(SessionId session, int index);
void ExtractAndCopyImageOcr(SessionId session, const ClipMeta& meta);
void ToggleClipboardPause();
void OpenClipboardSettingsWindow();
void CreateNewClipboardEntry(SessionId session);
void UndoClipboardAction(SessionId session);
void SetClipboardHubCategory(SessionId session, int cat);
void DeleteClipboardEntries(SessionId session,
                            const std::vector<ClipMeta>& entries);
void PinClipboardEntries(SessionId session,
                         const std::vector<ClipMeta>& entries, bool pinned);
void ClearClipboardUnpinned(SessionId session);
void EditClipboardEntry(SessionId session, int index, const ClipMeta& meta,
                        bool note_only);
void ImportClipboardFiles(SessionId session);
void ToggleMultiSelectItem(SessionId session, int index, bool range_select);
void ExitMultiSelectMode(SessionId session);
void MergeCopySelectedEntries(SessionId session, bool show_menu, POINT screen);
void ToggleLivePasteQueue(SessionId session);
void EnqueuePasteQueueEntries(SessionId session,
                              const std::vector<ClipMeta>& entries);
void PasteNextFromQueue(SessionId session, bool plain);
void SkipPasteQueueHead(SessionId session);
void StopPasteQueue(SessionId session);
void PasteQueueStep();
void StartPasteQueue(SessionId session, std::vector<ClipMeta> entries);
void ShowClipboardEntryMenu(SessionId session, int index, POINT screen);
void ShowClipboardEmptyMenu(SessionId session, POINT screen);

}  // namespace pimewin
