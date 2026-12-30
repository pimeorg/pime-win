// Host-side owner of pime-core.
//
// A TSF text service is created per UI thread, while pime-core is a
// process-wide singleton bound to the thread that created it. CoreEngine
// therefore owns one dedicated thread, creates core there and marshals every
// call to it. Sink commands are captured by the call that caused them, so a
// key handled on thread A never ends up in the candidate window of thread B.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "common/user_dict_format.h"

namespace pimewin {

// Posted to the session's notify window when asynchronous output is pending.
constexpr UINT kEngineWakeMessage = WM_APP + 0x51;

struct KeyEvent {
    uint32_t keycode = 0;
    uint32_t modifiers = 0;
    uint32_t action = 0;  // PIME_KEY_DOWN / PIME_KEY_UP / PIME_KEY_REPEAT
    std::string text;     // UTF-8, empty for non-printing keys
};

struct UiCandidate {
    std::string text;
    std::string comment;
    std::string label;
};

enum class UiKind {
    Composition,
    Commit,
    Candidates,
    HideCandidates,
    Beep,
    Notify,
    // A plugin-owned text strip drawn outside the document (URL mode); the
    // engine consumes it and never forwards it to the shell.
    Strip,
};

struct UiCommand {
    UiKind kind = UiKind::HideCandidates;
    std::string text;
    uint32_t cursor = 0;
    std::vector<UiCandidate> candidates;
    int code = 0;
};

struct KeyResult {
    bool handled = false;
    std::vector<UiCommand> commands;
};

struct EngineConfig {
    std::wstring resources_dir;  // contains schemes/ (bundled packages)
    std::wstring data_dir;       // writable per-user directory
    std::string chain = "pinyin.cbor";
    // Reference count of two-character words in one row; the engine cuts the
    // visible page by length, so the actual candidate count varies.
    uint32_t page_size = 5;
    // Candidate ceiling handed to the chain (frame.context max_candidates).
    // While composing we only build/ship `prefetch_budget` candidates, which
    // makes each keystroke cheap regardless of how many the dictionary could
    // produce. Once the user navigates (pages) we switch to the full
    // `candidate_budget` so every candidate stays reachable.
    uint32_t prefetch_budget = 128;
    uint32_t candidate_budget = 4096;
};

// Result of a user-dictionary operation. `status` is a pime_status value;
// `total` is the entry count for List.
struct UserDictReply {
    int status = 0;
    uint32_t total = 0;
    std::vector<UserWord> words;
};

using SessionId = uint64_t;

class CoreEngine {
public:
    static CoreEngine& Instance();

    CoreEngine(const CoreEngine&) = delete;
    CoreEngine& operator=(const CoreEngine&) = delete;

    // Starts the worker and loads plugins + chain. Idempotent. May block while
    // the WASM modules load; call it off the critical UI path when possible.
    bool Start(const EngineConfig& config);
    bool ready() const;
    std::wstring version() const;
    std::vector<std::wstring> chains() const;
    std::wstring active_chain() const;

    SessionId OpenSession(HWND notify, const std::wstring& app,
                          uint32_t field_type, uint32_t host_caps,
                          uint32_t page_size = 0);
    void CloseSession(SessionId session);
    KeyResult Key(SessionId session, const KeyEvent& event);
    // Same, with the caret's surrounding text as a hint. It lands in
    // frame.context without dispatching a surrounding event, so the
    // punctuation plugin can decide on this key without a prediction pass.
    // `literal` marks a key the host routed as raw input (a syllable
    // separator), so the plugin must not rewrite it as punctuation.
    KeyResult Key(SessionId session, const KeyEvent& event,
                  const std::string& before, const std::string& after,
                  bool literal = false, int32_t selected_index = -1);
    KeyResult Select(SessionId session, uint32_t index);
    // Candidate context-menu action ("pin", "demote", "delete"): updates the
    // user dictionary store, bumps usr_ver for live V5 reload, and refreshes
    // the active candidate list when composing.
    KeyResult CandidateAction(SessionId session, const std::string& raw_code,
                              const std::string& word,
                              const std::string& action);
    // Clipboard events: the host reads the platform clipboard and the chain's
    // plugins keep the history and build the list. UPDATE records `text`,
    // OPEN asks for the candidate list, CLOSE dismisses it.
    KeyResult Clipboard(SessionId session, uint32_t action,
                        const std::string& text);
    // Panel commands: PIN/DELETE act on the index in the plugin's current
    // filtered list; FILTER switches the tab (0 all, 1 text, 2 links,
    // 3 files, 4 pinned).
    KeyResult ClipboardAction(SessionId session, uint32_t action, uint32_t index,
                              uint32_t filter);
    // Text around the caret, UTF-8. Dispatches a `surrounding` event so the
    // predict plugins can suggest continuations; when no plugin proposes a
    // strip the returned commands hide the prediction-only one.
    KeyResult Surrounding(SessionId session, const std::string& before,
                          const std::string& after);
    // Updates frame.context surrounding text without dispatching a prediction
    // pass (used when surrounding arrives while a composition is already up).
    void SetSurroundingHint(SessionId session, const std::string& before,
                            const std::string& after);
    // Focus events reach the plugins too: losing focus can flush a URL the
    // chain owns, so the commands it emits are returned.
    KeyResult Focus(SessionId session, bool focused);
    void Reset(SessionId session);
    void UpdateContext(SessionId session, const std::wstring& app,
                       uint32_t field_type, uint32_t host_caps);
    bool TakeAsync(SessionId session, std::vector<UiCommand>* out);

    // Rebuilds and activates a generation from another chain file.
    bool SwitchChain(const std::string& chain);
    // Re-reads the active chain file and rebuilds when its bytes changed. The
    // settings app writes custom.cbor without changing the scheme id, so a
    // name comparison alone would miss plugin-setting edits.
    void ReloadActiveChain();

    // Effective values of the active generation, owned by the plugins.
    uint32_t page_size() const;
    uint32_t prefetch_budget() const;
    bool default_chinese() const;
    bool remember_app_mode() const;
    bool space_selects() const;
    bool number_selects() const;
    bool inline_digits() const;
    bool minus_equal_paging() const;
    int mode_toggle_key() const;  // 0 both Shift, 1 LShift, 2 RShift, 3 none
    int enter_action() const;     // 0 raw, 1 candidate, 2 clear

    // Reads one effective plugin setting from the active generation. The
    // clipboard host uses this for capture policy, retention and hotkeys.
    bool SettingUint(const std::string& owner, const std::string& key,
                     uint64_t* out, bool* found);
    bool SettingText(const std::string& owner, const std::string& key,
                     std::string* out, bool* found);

    // Direct access to the clipboard plugin's private KV namespace, used for
    // backup export/import. Blocks on the worker thread.
    bool StoreGet(const std::string& alias, const std::string& key,
                  std::string* out);
    bool StoreSet(const std::string& alias, const std::string& key,
                  const std::string& value);

    // Writes every dirty plugin store namespace now (learning otherwise
    // reaches disk a few times a second at most).
    void FlushStore();

    // User dictionary, backed by rank's `usr/` namespace. All of these block
    // on the worker thread, so call them from the IPC thread only.
    void UserDictList(uint32_t offset, uint32_t limit, UserDictReply* out);
    void UserDictSet(const std::vector<UserWord>& words, UserDictReply* out);
    void UserDictDelete(const std::string& code, const std::string& word,
                        UserDictReply* out);
    void UserDictClear(UserDictReply* out);

    struct Impl;

private:
    CoreEngine() = default;
    ~CoreEngine();

    Impl* impl_ = nullptr;
};

}  // namespace pimewin
