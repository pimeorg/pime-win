// TSF text service: owns the composition in the focused document and forwards
// keys to pime_engine. The candidate strip and the mode badge are drawn in the
// engine, so replacing that process updates the UI without restarting hosts.
#include "tsf/text_service.h"

#include <ctffunc.h>
#include <msctf.h>
#include <oleauto.h>
#include <olectl.h>
#include <shellapi.h>
#include <pime/hal.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "common/log.h"
#include "common/settings.h"
#include "common/win_util.h"
#include "tsf/ipc_client.h"
#include "tsf/display_attr.h"
#include "tsf/guids.h"
#include "tsf/resource.h"

using Microsoft::WRL::ComPtr;

namespace pimewin {
namespace {

// Bit 4 (HOST_CANDIDATES): the host renders the candidate strip itself.
constexpr uint32_t kHostCaps = 1u << 4;
constexpr wchar_t kNotifyClassName[] = L"PimeNotifyWindow";
constexpr DWORD kLangBarSinkCookie = 0x50494D45;  // 'PIME'
constexpr UINT kMenuSettings = 1;
// How much text on each side of the caret the predict plugins see.
constexpr ULONG kSurroundingBefore = 64;
constexpr ULONG kSurroundingAfter = 32;
// TSF has no caret sink: clicks, arrow keys and app-side edits reach us
// through neither ITfThreadMgrEventSink nor the key sink, and ITfTextLayoutSink
// only fires when the text layout changes. A timer reads the text around the
// caret while the document is idle and reports it when it differs from the
// last report.
constexpr UINT_PTR kSurroundingTimer = 1;
constexpr UINT kSurroundingPollMs = 500;
// The engine is started off the UI thread; this timer polls until the pipe
// handshake completes so activation never blocks the host on engine startup.
constexpr UINT_PTR kEngineReadyTimer = 2;
constexpr UINT kEngineReadyPollMs = 50;
// Give up attaching this service if the engine has not come up in ~12 s.
constexpr int kEngineReadyMaxTicks = 240;

class TextServiceImpl;

class EditSession final : public ITfEditSession {
public:
    explicit EditSession(std::function<void(TfEditCookie)> body)
        : body_(std::move(body)) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_ITfEditSession)) {
            *ppv = static_cast<ITfEditSession*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG value = InterlockedDecrement(&ref_);
        if (value == 0) delete this;
        return static_cast<ULONG>(value);
    }
    STDMETHODIMP DoEditSession(TfEditCookie ec) override {
        body_(ec);
        return S_OK;
    }

private:
    ~EditSession() = default;
    LONG ref_ = 1;
    std::function<void(TfEditCookie)> body_;
};

bool ModifierDown(int vkey) { return (GetKeyState(vkey) & 0x8000) != 0; }

class TextServiceImpl final : public ITfTextInputProcessorEx,
                              public ITfThreadMgrEventSink,
                              public ITfThreadFocusSink,
                              public ITfKeyEventSink,
                              public ITfCompositionSink,
                              public ITfDisplayAttributeProvider,
                              public ITfLangBarItemButton,
                              public ITfSource,
                              public ITfCompartmentEventSink {
public:
    TextServiceImpl() = default;

    // ---- IUnknown -------------------------------------------------------
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_INVALIDARG;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_ITfTextInputProcessor) ||
            IsEqualIID(riid, IID_ITfTextInputProcessorEx)) {
            *ppv = static_cast<ITfTextInputProcessorEx*>(this);
        } else if (IsEqualIID(riid, IID_ITfThreadMgrEventSink)) {
            *ppv = static_cast<ITfThreadMgrEventSink*>(this);
        } else if (IsEqualIID(riid, IID_ITfThreadFocusSink)) {
            *ppv = static_cast<ITfThreadFocusSink*>(this);
        } else if (IsEqualIID(riid, IID_ITfKeyEventSink)) {
            *ppv = static_cast<ITfKeyEventSink*>(this);
        } else if (IsEqualIID(riid, IID_ITfCompositionSink)) {
            *ppv = static_cast<ITfCompositionSink*>(this);
        } else if (IsEqualIID(riid, IID_ITfDisplayAttributeProvider)) {
            *ppv = static_cast<ITfDisplayAttributeProvider*>(this);
        } else if (IsEqualIID(riid, IID_ITfLangBarItem) ||
                   IsEqualIID(riid, IID_ITfLangBarItemButton)) {
            *ppv = static_cast<ITfLangBarItemButton*>(this);
        } else if (IsEqualIID(riid, IID_ITfSource)) {
            *ppv = static_cast<ITfSource*>(this);
        } else if (IsEqualIID(riid, IID_ITfCompartmentEventSink)) {
            *ppv = static_cast<ITfCompartmentEventSink*>(this);
        }
        if (!*ppv) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG value = InterlockedDecrement(&ref_);
        if (value == 0) delete this;
        return static_cast<ULONG>(value);
    }

    // ---- ITfTextInputProcessor -----------------------------------------
    STDMETHODIMP Activate(ITfThreadMgr* thread_mgr, TfClientId client_id) override {
        return ActivateEx(thread_mgr, client_id, 0);
    }
    STDMETHODIMP ActivateEx(ITfThreadMgr* thread_mgr, TfClientId client_id,
                            DWORD flags) override {
        (void)flags;
        if (!thread_mgr) return E_INVALIDARG;
        if (thread_mgr_) return S_OK;
        // The shell now runs in a host process of its own, so give it a log
        // file next to the engine's.
        InitLog(DataDirectory());
        thread_mgr_ = thread_mgr;
        client_id_ = client_id;
        BOOL thread_focused = FALSE;
        thread_focused_ =
            SUCCEEDED(thread_mgr_->IsThreadFocus(&thread_focused)) &&
            thread_focused;

        ComPtr<ITfSource> source;
        if (SUCCEEDED(thread_mgr_.As(&source))) {
            source->AdviseSink(IID_ITfThreadMgrEventSink,
                               static_cast<ITfThreadMgrEventSink*>(this),
                               &thread_event_cookie_);
            source->AdviseSink(IID_ITfThreadFocusSink,
                               static_cast<ITfThreadFocusSink*>(this),
                               &thread_focus_cookie_);
        }
        if (SUCCEEDED(thread_mgr_.As(&keys_)) && keys_) {
            keys_->AdviseKeyEventSink(client_id_,
                                      static_cast<ITfKeyEventSink*>(this), TRUE);
            key_advised_ = true;
        }

        settings_ = LoadSettings();
        chinese_ = settings_.chinese != 0;

        // Publish the mode through TSF's keyboard open/close compartment so
        // the input indicator, Ctrl+Space and IME-aware apps see the same
        // 中/英 state as the engine.
        ComPtr<ITfCompartmentMgr> compartments;
        if (SUCCEEDED(thread_mgr_.As(&compartments)) &&
            SUCCEEDED(compartments->GetCompartment(
                GUID_COMPARTMENT_KEYBOARD_OPENCLOSE,
                open_close_.ReleaseAndGetAddressOf()))) {
            ComPtr<ITfSource> open_close_source;
            if (SUCCEEDED(open_close_.As(&open_close_source))) {
                open_close_source->AdviseSink(
                    IID_ITfCompartmentEventSink,
                    static_cast<ITfCompartmentEventSink*>(this),
                    &open_close_cookie_);
            }
            SetOpenClose(chinese_);
        }

        // The notify window (which also drives the engine-ready poll timer)
        // must exist before the engine handshake is kicked off.
        CreateNotifyWindow();

        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&CreatePimeTextService),
                           &module);
        // Staging keeps pime_engine.exe next to pime_tsf.dll.
        const std::wstring engine_exe = PathJoin(ModuleDirectory(module), L"pime_engine.exe");
        // Start the engine without blocking the host's UI thread: loading the
        // plugin chain costs a few hundred ms, and Activate runs on the thread
        // that owns the focused document. Until the handshake lands we do not
        // claim keys (ShouldClaim gates on engine_ready_), so typed text passes
        // through to the app; a timer flips us over as soon as the engine
        // answers.
        if (IpcClient::Instance().ready()) {
            OnEngineReady();
        } else {
            engine_ready_ = false;
            std::thread([engine_exe] {
                if (!IpcClient::Instance().Start(engine_exe)) {
                    WriteLog(LogLevel::Error, "tsf",
                             "pime_engine failed to start from " +
                                 ToUtf8(engine_exe));
                }
            }).detach();
            engine_ready_ticks_ = 0;
            if (notify_hwnd_) {
                SetTimer(notify_hwnd_, kEngineReadyTimer, kEngineReadyPollMs,
                         nullptr);
            }
        }

        minimize_owner_ = this;
        if (!minimize_hook_) {
            minimize_hook_ = SetWinEventHook(
                EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART, nullptr,
                &TextServiceImpl::MinimizeEventProc, 0, GetCurrentThreadId(),
                WINEVENT_OUTOFCONTEXT);
        }

        // Windows 8+ shows the 中/英 mode of the focused text service in the
        // taskbar input indicator, but only for the item whose GUID is
        // GUID_LBI_INPUTMODE.
        ComPtr<ITfLangBarItemMgr> langbar;
        if (SUCCEEDED(thread_mgr_.As(&langbar)) &&
            SUCCEEDED(langbar->AddItem(static_cast<ITfLangBarItemButton*>(this)))) {
            langbar_mgr_ = langbar;
        } else {
            WriteLog(LogLevel::Warn, "tsf",
                     "language bar item unavailable");
        }

        ComPtr<ITfDocumentMgr> focused;
        if (SUCCEEDED(thread_mgr_->GetFocus(&focused)) && focused) {
            OnSetFocus(focused.Get(), nullptr);
        }
        WriteLog(LogLevel::Info, "tsf", "activated");
        return S_OK;
    }
    STDMETHODIMP Deactivate() override {
        if (!thread_mgr_) return S_OK;
        LeaveDocument();
        if (minimize_hook_) {
            UnhookWinEvent(minimize_hook_);
            minimize_hook_ = nullptr;
        }
        if (minimize_owner_ == this) minimize_owner_ = nullptr;
        if (notify_hwnd_) {
            KillTimer(notify_hwnd_, kEngineReadyTimer);
            DestroyWindow(notify_hwnd_);
            notify_hwnd_ = nullptr;
        }
        if (keys_) {
            if (key_advised_) keys_->UnadviseKeyEventSink(client_id_);
            keys_.Reset();
            key_advised_ = false;
        }
        ComPtr<ITfSource> source;
        if (SUCCEEDED(thread_mgr_.As(&source))) {
            if (thread_event_cookie_) {
                source->UnadviseSink(thread_event_cookie_);
                thread_event_cookie_ = 0;
            }
            if (thread_focus_cookie_) {
                source->UnadviseSink(thread_focus_cookie_);
                thread_focus_cookie_ = 0;
            }
        }
        if (langbar_mgr_) {
            langbar_mgr_->RemoveItem(static_cast<ITfLangBarItemButton*>(this));
            langbar_mgr_.Reset();
        }
        langbar_sink_.Reset();
        if (open_close_) {
            ComPtr<ITfSource> open_close_source;
            if (open_close_cookie_ &&
                SUCCEEDED(open_close_.As(&open_close_source))) {
                open_close_source->UnadviseSink(open_close_cookie_);
            }
            open_close_cookie_ = 0;
            open_close_.Reset();
        }
        thread_mgr_.Reset();
        client_id_ = TF_CLIENTID_NULL;
        shift_down_ = shift_used_ = false;
        WriteLog(LogLevel::Info, "tsf", "deactivated");
        return S_OK;
    }

    // ---- ITfLangBarItemButton -------------------------------------------
    // The language bar reaches the item through ITfSource: it advises an
    // ITfLangBarItemSink here and we push OnUpdate through it when the mode
    // changes. The taskbar input indicator displays whichever item reports
    // GUID_LBI_INPUTMODE, so on Windows 8+ this is also the 中/英 button next
    // to the tray.
    STDMETHODIMP GetInfo(TF_LANGBARITEMINFO* info) override {
        if (!info) return E_INVALIDARG;
        *info = TF_LANGBARITEMINFO{};
        info->clsidService = kClsidTextService;
        info->guidItem = GUID_LBI_INPUTMODE;
        info->dwStyle = TF_LBI_STYLE_BTN_BUTTON;
        info->ulSort = 0;
        lstrcpynW(info->szDescription, L"PIME 输入模式", TF_LBI_DESC_MAXLEN);
        return S_OK;
    }
    STDMETHODIMP GetStatus(DWORD* status) override {
        if (!status) return E_INVALIDARG;
        *status = 0;
        return S_OK;
    }
    STDMETHODIMP GetTooltipString(BSTR* text) override {
        if (!text) return E_INVALIDARG;
        *text = SysAllocString(chinese_ ? L"PIME 中文输入" : L"PIME 英文输入");
        return *text ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP Show(BOOL show) override {
        (void)show;
        return S_OK;
    }
    STDMETHODIMP GetText(BSTR* text) override {
        if (!text) return E_INVALIDARG;
        *text = SysAllocString(chinese_ ? L"中" : L"英");
        return *text ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP GetIcon(HICON* icon) override {
        if (!icon) return E_INVALIDARG;
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&CreatePimeTextService),
                           &module);
        // The language bar destroys the icon it receives, so this must be a
        // fresh load rather than LR_SHARED. Prefer the icon beside the DLL
        // (replaceable without touching this module) and fall back to the
        // embedded copy when an older install has none.
        const std::wstring path = PathJoin(
            ModuleDirectory(module), chinese_ ? L"mode_zh.ico" : L"mode_en.ico");
        *icon = static_cast<HICON>(LoadImageW(
            nullptr, path.c_str(), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE));
        if (!*icon) {
            *icon = static_cast<HICON>(LoadImageW(
                module, MAKEINTRESOURCEW(chinese_ ? IDI_MODE_ZH : IDI_MODE_EN),
                IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                GetSystemMetrics(SM_CYSMICON), 0));
        }
        return *icon ? S_OK : E_FAIL;
    }
    STDMETHODIMP OnClick(TfLBIClick click, POINT point,
                         const RECT* area) override {
        (void)area;
        if (click == TF_LBI_CLK_LEFT) ToggleChinese();
        else if (click == TF_LBI_CLK_RIGHT) ShowContextMenu(point);
        return S_OK;
    }
    STDMETHODIMP InitMenu(ITfMenu*) override { return E_NOTIMPL; }
    STDMETHODIMP OnMenuSelect(UINT) override { return E_NOTIMPL; }

    // ---- ITfSource (language bar sink connection) -----------------------
    STDMETHODIMP AdviseSink(REFIID riid, IUnknown* unknown,
                            DWORD* cookie) override {
        if (!cookie) return E_INVALIDARG;
        if (!IsEqualIID(riid, IID_ITfLangBarItemSink))
            return CONNECT_E_CANNOTCONNECT;
        if (langbar_sink_) return CONNECT_E_ADVISELIMIT;
        if (!unknown ||
            FAILED(unknown->QueryInterface(
                IID_ITfLangBarItemSink,
                reinterpret_cast<void**>(langbar_sink_.GetAddressOf())))) {
            return E_NOINTERFACE;
        }
        *cookie = kLangBarSinkCookie;
        return S_OK;
    }
    STDMETHODIMP UnadviseSink(DWORD cookie) override {
        if (cookie != kLangBarSinkCookie || !langbar_sink_)
            return CONNECT_E_NOCONNECTION;
        langbar_sink_.Reset();
        return S_OK;
    }

    void UpdateLangBar() {
        if (langbar_sink_) {
            langbar_sink_->OnUpdate(TF_LBI_ICON | TF_LBI_TEXT |
                                    TF_LBI_TOOLTIP);
        }
    }

    // ---- mode synchronization with TSF --------------------------------
    void SetOpenClose(bool open) {
        if (!open_close_) return;
        VARIANT value;
        VariantInit(&value);
        value.vt = VT_I4;
        value.lVal = open ? 1 : 0;
        open_close_->SetValue(client_id_, &value);
    }

    STDMETHODIMP OnChange(REFGUID guid) override {
        // Ctrl+Space, the touch keyboard and IME-aware apps toggle the mode
        // through this compartment; follow them instead of keeping a private
        // idea of 中/英. SetValue must not be called from here.
        if (!open_close_ ||
            !IsEqualGUID(guid, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) {
            return S_OK;
        }
        VARIANT value;
        VariantInit(&value);
        if (FAILED(open_close_->GetValue(&value))) return S_OK;
        const bool open = value.vt == VT_I4 && value.lVal != 0;
        VariantClear(&value);
        if (open != chinese_) ApplyMode(open);
        return S_OK;
    }

    // ---- host window minimize --------------------------------------------
    static void CALLBACK MinimizeEventProc(HWINEVENTHOOK, DWORD event, HWND,
                                           LONG, LONG, DWORD, DWORD) {
        if (event != EVENT_SYSTEM_MINIMIZESTART) return;
        // Minimizing does not move TSF focus, so no KillFocus arrives; without
        // this the topmost candidate strip keeps floating over other windows.
        if (minimize_owner_) minimize_owner_->OnHostMinimized();
    }

    void OnHostMinimized() {
        // Only hide the strip: cancelling the composition needs an edit
        // session the host can refuse while the window is being minimized.
        if (session_) IpcClient::Instance().HideCandidates(session_);
    }

    // The caret moved or the app changed the text without going through us.
    // Re-read the text around the caret and report it when it differs from the
    // last report, so the predict plugins key on what is actually in front of
    // the caret and redraw their strip there. Skips while a composition is up:
    // the preedit is not in the document yet and the commit path reports the
    // final text itself.
    void OnSurroundingTick() {
        if (!thread_focused_ || !session_ || !context_ || !chinese_ ||
            composition_) {
            return;
        }
        std::wstring before;
        std::wstring after;
        RECT caret{};
        bool have_caret = false;
        if (FAILED(RequestEdit(
                [&](TfEditCookie ec) {
                    ReadSurrounding(ec, &before, &after);
                    have_caret = CaretRect(ec, &caret);
                },
                true))) {
            return;
        }
        // The same read keeps smart punctuation current when the caret moved
        // or the app typed on its own without going through the IME.
        context_before_ = before;
        context_after_ = after;
        // Focusing a field must not pop a strip on its own: the first read is
        // only the baseline the next ones compare against.
        const bool baseline = !reported_valid_;
        reported_valid_ = true;
        // Only the text before the caret drives predictions; an edit after the
        // caret does not change what should follow it.
        if (before == reported_before_) return;
        reported_before_ = before;
        if (baseline) return;
        // The strip the engine may show is placed at the last caret it heard
        // about; a click can have moved it since.
        if (have_caret) IpcClient::Instance().SendCaret(session_, caret);
        IpcClient::Instance().Surrounding(session_, ToUtf8(before),
                                          ToUtf8(after));
    }

    // ---- ITfThreadMgrEventSink ------------------------------------------
    STDMETHODIMP OnInitDocumentMgr(ITfDocumentMgr*) override { return S_OK; }
    STDMETHODIMP OnUninitDocumentMgr(ITfDocumentMgr*) override { return S_OK; }
    STDMETHODIMP OnSetFocus(ITfDocumentMgr* focus,
                            ITfDocumentMgr* previous) override {
        (void)previous;
        if (focus == document_.Get()) return S_OK;
        LeaveDocument();
        if (focus) {
            document_ = focus;
            ComPtr<ITfContext> context;
            if (SUCCEEDED(document_->GetTop(&context)) && context) {
                context_ = context;
                StartSession();
            }
        }
        return S_OK;
    }
    STDMETHODIMP OnPushContext(ITfContext*) override { return S_OK; }
    STDMETHODIMP OnPopContext(ITfContext*) override { return S_OK; }

    // ---- ITfThreadFocusSink ---------------------------------------------
    STDMETHODIMP OnSetThreadFocus() override {
        shift_down_ = shift_used_ = false;
        thread_focused_ = true;
        // The engine may have finished starting while this service was idle.
        if (!engine_ready_ && IpcClient::Instance().ready()) OnEngineReady();
        if (!engine_ready_) return S_OK;
        if (!session_ && context_) StartSession();
        else if (session_) IpcClient::Instance().Focus(session_, true);
        return S_OK;
    }
    STDMETHODIMP OnKillThreadFocus() override {
        shift_down_ = shift_used_ = false;
        thread_focused_ = false;
        if (composition_) CancelComposition();
        if (session_) {
            IpcClient::Instance().HideCandidates(session_);
            IpcClient::Instance().Focus(session_, false);
        }
        return S_OK;
    }

    // ---- ITfKeyEventSink ------------------------------------------------
    STDMETHODIMP OnSetFocus(BOOL) override { return S_OK; }
    STDMETHODIMP OnTestKeyDown(ITfContext*, WPARAM vkey, LPARAM lparam,
                               BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        // Runs for every key, including ones we do not claim: Shift + letter
        // must type an uppercase letter, not toggle the input mode.
        if (vkey != VK_SHIFT && shift_down_) shift_used_ = true;
        *eaten = ShouldClaim(vkey, lparam) ? TRUE : FALSE;
        return S_OK;
    }
    STDMETHODIMP OnTestKeyUp(ITfContext*, WPARAM vkey, LPARAM,
                             BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        // Key-up events only reach OnKeyUp when claimed here; the Shift tap
        // toggle lives in OnKeyUp, so claim the Shift release we saw pressed.
        *eaten = (vkey == VK_SHIFT && shift_down_) ? TRUE : FALSE;
        return S_OK;
    }
    STDMETHODIMP OnKeyDown(ITfContext*, WPARAM vkey, LPARAM lparam,
                           BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        *eaten = FALSE;
        if (vkey == VK_SHIFT) {
            shift_down_ = true;
            shift_used_ = false;
            return S_OK;
        }
        if (shift_down_) shift_used_ = true;
        if (!ShouldClaim(vkey, lparam) || !session_) return S_OK;

        // Enter commits the pinyin as it was typed; Space is the key that
        // picks the first candidate. The chain maps both to the same commit,
        // so handle Enter here and keep it out of the engine.
        if (vkey == VK_RETURN && (composition_ || candidates_up_)) {
            const std::wstring text = composition_text_;
            bool committed = false;
            if (context_) {
                committed = SUCCEEDED(RequestEdit([&](TfEditCookie ec) {
                    CommitInContext(ec, text);
                }));
            }
            if (!committed) {
                DropPreedit();
            } else {
                candidates_up_ = false;
                IpcClient::Instance().HideCandidates(session_);
                IpcClient::Instance().Reset(session_);
            }
            if (committed) *eaten = TRUE;
            return S_OK;
        }

        // A mark typed while composing commits the selected candidate first,
        // then goes in as typed; while idle it is inserted directly. The
        // setting chooses full-width Chinese marks or ASCII. v-mode
        // expressions ("v1.5") keep their ASCII operators and single quotes
        // stay syllable separators ("xi'an").
        const std::string ascii = KeyText(vkey, lparam);
        // With Shift held a letter is typed as an uppercase character: it
        // goes into the document as is, instead of the pinyin buffer, which
        // lowercases it. An in-flight composition is finished as its raw
        // pinyin first so the typed letters are not lost.
        if (shift_down_ && IsLetter(ascii)) {
            std::wstring letter = ToWide(ascii);
            if (letter[0] >= L'a' && letter[0] <= L'z') {
                letter[0] = static_cast<wchar_t>(letter[0] - L'a' + L'A');
            }
            const std::wstring text = composition_text_ + letter;
            bool committed = false;
            if (context_) {
                committed = SUCCEEDED(RequestEdit([&](TfEditCookie ec) {
                    CommitInContext(ec, text);
                }));
            }
            if (!committed) {
                DropPreedit();
            } else {
                candidates_up_ = false;
                IpcClient::Instance().HideCandidates(session_);
                IpcClient::Instance().Reset(session_);
            }
            if (committed) *eaten = TRUE;
            return S_OK;
        }
        // Smart punctuation must key on what is in front of the caret now:
        // the idle poll can be up to a poll interval behind a click, paste or
        // caret move, and a mark typed in that window would use the previous
        // location's script.
        if (settings_.punctuation == 2 && !composition_ && !candidates_up_ &&
            context_ &&
            (FullWidthMark(ascii) || ascii == "\"" || ascii == "'")) {
            RequestEdit([&](TfEditCookie ec) {
                ReadSurrounding(ec, &context_before_, &context_after_);
            }, true);
        }
        const bool v_mode =
            !composition_text_.empty() &&
            (composition_text_[0] == L'v' || composition_text_[0] == L'V');
        // 0 = ASCII, 1 = full-width, 2 = smart. A mark inside a composition
        // follows the Chinese word that is about to land, and a v-mode
        // expression is ASCII. Otherwise the caret's neighbours decide, except
        // that a strict special format (URL, path, date, code...) is always
        // half-width.
        const bool ascii_format =
            settings_.punctuation == 2 && !v_mode && !composition_ &&
            !candidates_up_ && ContextIsAsciiFormat(ascii);
        const bool full_width =
            settings_.punctuation == 1 ||
            (settings_.punctuation == 2 && !v_mode && !ascii_format &&
             (composition_ || candidates_up_ ||
              ContextPrefersChinesePunctuation()));
        std::wstring punctuation;
        if (const wchar_t* mark = FullWidthMark(ascii)) {
            punctuation = full_width ? mark : ToWide(ascii);
        } else if (composition_text_.empty() && ascii == "'") {
            // Curly quotes alternate open/close, like every desktop IME. The
            // apostrophe is a syllable separator inside a preedit, so it only
            // becomes a quote while idle.
            punctuation = full_width ? (single_quote_open_ ? L"‘" : L"’") : L"'";
            if (full_width) single_quote_open_ = !single_quote_open_;
        } else if (ascii == "\"") {
            punctuation = full_width ? (double_quote_open_ ? L"“" : L"”") : L"\"";
            if (full_width) double_quote_open_ = !double_quote_open_;
        } else if (!composition_text_.empty() && IsPlainMark(ascii)) {
            // The chain has no use for this symbol in a pinyin buffer, so end
            // the preedit and type it; leaving it to the engine drops the key.
            punctuation = ToWide(ascii);
        }
        // While a composition is up '-' and '+' page the strip like
        // PageUp/PageDown (the chain maps them to pageup/pagedown), so they
        // must reach the engine instead of becoming full-width marks. If the
        // chain has nothing to page, they fall back to the mark below.
        const bool paging_mark =
            !punctuation.empty() && !(v_mode && IsVModeOperator(ascii)) &&
            (composition_ || candidates_up_) && IsPagingKey(vkey);
        auto commit_mark = [&]() -> bool {
            if (composition_ || candidates_up_) {
                KeyEvent space;
                space.keycode = VK_SPACE;
                space.action = PIME_KEY_DOWN;
                ApplyCommands(IpcClient::Instance().Key(session_, space).commands);
            }
            if (composition_ || candidates_up_) {
                // The space found nothing to commit; the mark still ends the
                // preedit, so drop the engine's copy of it.
                IpcClient::Instance().HideCandidates(session_);
                IpcClient::Instance().Reset(session_);
            }
            bool committed = false;
            if (context_) {
                committed = SUCCEEDED(RequestEdit([&](TfEditCookie ec) {
                    CommitInContext(ec, punctuation);
                }));
            }
            return committed;
        };
        if (!punctuation.empty() && !(v_mode && IsVModeOperator(ascii)) &&
            !paging_mark) {
            // A mark that could not be delivered must not vanish with the key:
            // let it reach the app as typed instead of swallowing it.
            if (commit_mark()) {
                *eaten = TRUE;
            } else {
                DropPreedit();
            }
            return S_OK;
        }

        KeyEvent event;
        event.keycode = static_cast<uint32_t>(vkey);
        // A packet carries the character rather than a key; give the chain the
        // key a physical keyboard would have sent so digit selection and the
        // keymap behave the same through a remote-control session.
        if (vkey == VK_PACKET) event.keycode = PacketKeycode(ascii);
        event.modifiers = 0;
        if (ModifierDown(VK_SHIFT)) event.modifiers |= 1;
        if (ModifierDown(VK_CONTROL)) event.modifiers |= 2;
        if (ModifierDown(VK_MENU)) event.modifiers |= 4;
        event.action = PIME_KEY_DOWN;
        event.text = KeyText(vkey, lparam);

        // The engine owns paging: it sees the same key and redraws its strip.
        const KeyResult result = IpcClient::Instance().Key(session_, event);
        // Only eat the key when its output actually reached the document; a
        // refused edit session must not leave the user with dead keys.
        const bool applied = ApplyCommands(result.commands);
        if (result.handled && applied) {
            *eaten = TRUE;
            return S_OK;
        }
        if (!applied) {
            DropPreedit();
            return S_OK;
        }
        // A paging key the chain could not use (no candidates to page) still
        // ends the preedit with its mark, as it did before paging existed.
        if (paging_mark) {
            if (commit_mark()) *eaten = TRUE;
            else DropPreedit();
        }
        return S_OK;
    }
    STDMETHODIMP OnKeyUp(ITfContext*, WPARAM vkey, LPARAM, BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        *eaten = FALSE;
        if (vkey != VK_SHIFT) return S_OK;
        const bool plain = !ModifierDown(VK_CONTROL) && !ModifierDown(VK_MENU) &&
                           !ModifierDown(VK_LWIN) && !ModifierDown(VK_RWIN);
        const bool tapped = shift_down_ && !shift_used_ && plain;
        shift_down_ = false;
        shift_used_ = false;
        if (tapped && engine_ready_) ToggleChinese();
        return S_OK;
    }
    STDMETHODIMP OnPreservedKey(ITfContext*, REFGUID, BOOL* eaten) override {
        if (eaten) *eaten = FALSE;
        return S_OK;
    }

    // ---- ITfCompositionSink ---------------------------------------------
    STDMETHODIMP OnCompositionTerminated(TfEditCookie, ITfComposition*) override {
        if (ending_composition_) return S_OK;
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
        if (session_) {
            IpcClient::Instance().HideCandidates(session_);
            IpcClient::Instance().Reset(session_);
        }
        return S_OK;
    }

    // ---- ITfDisplayAttributeProvider ------------------------------------
    STDMETHODIMP EnumDisplayAttributeInfo(
        IEnumTfDisplayAttributeInfo** out) override {
        return CreateDisplayAttributeEnumerator(out);
    }
    STDMETHODIMP GetDisplayAttributeInfo(
        REFGUID guid, ITfDisplayAttributeInfo** out) override {
        return CreateDisplayAttributeInfo(guid, out);
    }

private:
    ~TextServiceImpl() = default;

    static LRESULT CALLBACK NotifyWndProc(HWND hwnd, UINT message,
                                          WPARAM wparam, LPARAM lparam) {
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<TextServiceImpl*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        if (message == kEngineWakeMessage) {
            self->OnWake();
            return 0;
        }
        if (message == self->config_message_ && self->config_message_) {
            self->ReloadSettings();
            return 0;
        }
        if (message == WM_TIMER && wparam == kSurroundingTimer) {
            self->OnSurroundingTick();
            return 0;
        }
        if (message == WM_TIMER && wparam == kEngineReadyTimer) {
            self->OnEngineReadyTick();
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    void CreateNotifyWindow() {
        static std::once_flag once;
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&TextServiceImpl::NotifyWndProc),
                           &module);
        std::call_once(once, [module] {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &TextServiceImpl::NotifyWndProc;
            wc.hInstance = module;
            wc.lpszClassName = kNotifyClassName;
            RegisterClassExW(&wc);
        });
        notify_hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                       kNotifyClassName, L"", WS_POPUP, 0, 0, 0,
                                       0, nullptr, nullptr, module, this);
        config_message_ = ConfigChangedMessage();
    }

    // Claim a key only when OnKeyDown will really consume it. A TIP that says
    // "mine" here and then declines in OnKeyDown loses the key in hosts that
    // do not re-dispatch it (Scintilla, remote-control sessions), which is how
    // digits and "/" stop working in Chinese mode.
    bool ShouldClaim(WPARAM vkey, LPARAM lparam) {
        if (vkey == VK_SHIFT) return true;
        if (!engine_ready_ || !session_ || !chinese_) return false;
        if (ModifierDown(VK_CONTROL) || ModifierDown(VK_MENU) ||
            ModifierDown(VK_LWIN) || ModifierDown(VK_RWIN)) {
            return false;
        }
        // Shift+arrows select text in the app; only plain arrows move the
        // candidate selection.
        if ((vkey == VK_LEFT || vkey == VK_RIGHT) && ModifierDown(VK_SHIFT)) {
            return false;
        }
        const std::string text = KeyText(vkey, lparam);
        if (composition_ || candidates_up_) {
            // While a preedit is up the IME owns every key that can extend,
            // pick, commit or cancel it, including digits and space.
            return !text.empty() || IsEditingKey(vkey);
        }
        // Idle: letters start a preedit and Chinese marks are converted; a
        // digit, space or plain symbol would only be handed back unchanged, so
        // leave it to the app instead of claiming and dropping it.
        return IsLetter(text) || IsPunctuationKey(text);
    }

    static bool IsPunctuationKey(const std::string& text) {
        return FullWidthMark(text) != nullptr || text == "\"" || text == "'";
    }

    // Single ASCII letter. Everything the chain can put into a pinyin buffer.
    static bool IsLetter(const std::string& text) {
        if (text.size() != 1) return false;
        const unsigned char c = static_cast<unsigned char>(text[0]);
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }

    // A printable single-byte symbol that is not a letter, digit or space:
    // punctuation the chain cannot consume, so the preedit ends and it types.
    static bool IsPlainMark(const std::string& text) {
        if (text.size() != 1) return false;
        const unsigned char c = static_cast<unsigned char>(text[0]);
        if (c <= 0x20 || c >= 0x7F) return false;
        // The apostrophe is a syllable separator inside a preedit ("xi'an"),
        // not a mark that ends it.
        if (c == '\'') return false;
        if ((c >= '0' && c <= '9') || IsLetter(text)) return false;
        return true;
    }

    // Characters that belong to a v-mode expression ("v1/2+3"); the engine must
    // keep them in the buffer instead of committing on them.
    static bool IsVModeOperator(const std::string& text) {
        if (text.size() != 1) return false;
        switch (text[0]) {
            case '+': case '-': case '*': case '/': case '%': case '^':
            case '(': case ')': case '.': case '=':
                return true;
            default:
                return (text[0] >= '0' && text[0] <= '9');
        }
    }

    // Keys the chain treats as candidate paging (pageup/pagedown aliases).
    static bool IsPagingKey(WPARAM vkey) {
        switch (vkey) {
            case VK_OEM_MINUS:
            case VK_OEM_PLUS:
            case VK_ADD:
            case VK_SUBTRACT:
                return true;
            default:
                return false;
        }
    }

    static bool IsEditingKey(WPARAM vkey) {
        switch (vkey) {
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

    // Remote-control tools and on-screen keyboards inject keys as unicode
    // packets (VK_PACKET, the character rides in lparam) or as bare scan codes
    // with no virtual key. ToUnicodeEx needs a virtual key, so resolve one from
    // the scan code and take the packet character directly; otherwise those
    // keys look like "no text", are never claimed, and the pinyin never starts.
    static std::string KeyText(WPARAM vkey, LPARAM lparam) {
        const UINT scan = static_cast<UINT>((lparam >> 16) & 0xFF);
        if (vkey == VK_PACKET) {
            const wchar_t packet = static_cast<wchar_t>((lparam >> 16) & 0xFFFF);
            if (packet < 0x20 || packet == 0x7F) return {};
            return ToUtf8(std::wstring(1, packet));
        }
        if (!vkey) {
            vkey = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
            if (!vkey) return {};
        }
        BYTE state[256] = {};
        if (!GetKeyboardState(state)) return {};
        wchar_t buffer[8] = {};
        const int count = ToUnicodeEx(
            static_cast<UINT>(vkey), scan, state, buffer, 8, 4,
            GetKeyboardLayout(GetCurrentThreadId()));
        if (count <= 0) return {};
        std::wstring text(buffer, buffer + count);
        if (text.size() == 1 && (text[0] < 0x20 || text[0] == 0x7F)) return {};
        return ToUtf8(text);
    }

    // Virtual key for a character injected as a unicode packet, so digits still
    // select candidates and letters still go through the chain's keymap.
    static uint32_t PacketKeycode(const std::string& text) {
        if (text.size() != 1) return VK_PACKET;
        const unsigned char c = static_cast<unsigned char>(text[0]);
        if (c >= 'a' && c <= 'z') return 'A' + (c - 'a');
        if (c >= 'A' && c <= 'Z') return c;
        if (c >= '0' && c <= '9') return c;
        if (c == ' ') return VK_SPACE;
        return VK_PACKET;
    }

    // Full-width form of an ASCII mark, or null when the key is not
    // punctuation. Only single-byte ASCII input can match. Quotes are not
    // here: they alternate open/close and need state, handled by the caller.
    static const wchar_t* FullWidthMark(const std::string& text) {
        if (text.size() != 1) return nullptr;
        switch (text[0]) {
            case ',': return L"，";
            case '.': return L"。";
            case '?': return L"？";
            case '!': return L"！";
            case ';': return L"；";
            case ':': return L"：";
            case '\\': return L"、";
            case '<': return L"《";
            case '>': return L"》";
            case '(': return L"（";
            case ')': return L"）";
            case '[': return L"【";
            case ']': return L"】";
            case '{': return L"｛";
            case '}': return L"｝";
            case '~': return L"～";
            case '@': return L"＠";
            case '#': return L"＃";
            case '$': return L"￥";
            case '%': return L"％";
            case '^': return L"＾";
            case '&': return L"＆";
            case '*': return L"＊";
            case '-': return L"－";
            case '_': return L"＿";
            case '+': return L"＋";
            case '=': return L"＝";
            case '|': return L"｜";
            case '/': return L"／";
            case '`': return L"｀";
            default: return nullptr;
        }
    }

    // Which script a character votes for: 1 CJK, -1 non-CJK letter, 0 for
    // symbols, digits and spaces that both scripts use. CJK punctuation and
    // kana are covered by the wide ideograph range, so they vote CJK too.
    static int CharScript(wchar_t c) {
        if ((c >= 0x2E80 && c <= 0x9FFF) ||     // radicals, kana, ideographs
            (c >= 0xAC00 && c <= 0xD7AF) ||     // hangul syllables
            (c >= 0xD840 && c <= 0xD8BF) ||     // ext B-G surrogates
            (c >= 0xF900 && c <= 0xFAFF) ||     // compatibility ideographs
            (c >= 0xFE30 && c <= 0xFE4F) ||     // compatibility forms
            (c >= 0xFF00 && c <= 0xFFEF)) {     // full-width forms
            return 1;
        }
        if (c <= 0x20 || c == 0x7F || (c >= L'0' && c <= L'9') ||
            (c >= L'!' && c <= L'/') || (c >= L':' && c <= L'@') ||
            (c >= L'[' && c <= L'`') || (c >= L'{' && c <= L'~') ||
            (c >= 0x00A0 && c <= 0x00BF) ||     // Latin-1 punctuation
            (c >= 0x2000 && c <= 0x2BFF) ||     // general punctuation, symbols
            (c >= 0xD800 && c <= 0xD83F) ||     // emoji/symbol surrogates
            (c >= 0xD8C0 && c <= 0xDFFF) ||     // low surrogates, unused planes
            (c >= 0xFE10 && c <= 0xFE1F)) {     // vertical forms
            return 0;
        }
        return -1;
    }

    // Smart punctuation: predict the mark's script from the caret's
    // neighbourhood. The nearest script-bearing character before the caret
    // wins; at a word boundary the nearest one after it decides. Spaces,
    // digits and punctuation are skipped so "3.14," and "版本 2，" still key
    // on the letter/ideograph beside them. With no neighbour at all the mark
    // stays full-width, following the Chinese mode.
    bool ContextPrefersChinesePunctuation() const {
        int vote = 0;
        for (auto it = context_before_.rbegin();
             it != context_before_.rend(); ++it) {
            vote = CharScript(*it);
            if (vote != 0) break;
        }
        if (vote == 0) {
            for (wchar_t c : context_after_) {
                vote = CharScript(c);
                if (vote != 0) break;
            }
        }
        return vote >= 0;
    }

    // Strict special formats are unambiguously half-width, however Chinese
    // the surrounding prose is: URLs, emails/mentions, paths, IPs, times,
    // dates, versions, hex and code expressions. A mark is half-width when
    // it continues one of them or sits inside the ASCII run around the caret.
    // A bare number keeps the context vote ("100。" stays full-width), which
    // also means the first "." of a decimal/IP or ":" of a time typed after
    // bare digits still follows the context.
    bool ContextIsAsciiFormat(const std::string& ascii) const {
        if (ascii.size() != 1) return false;
        const char mark = ascii[0];

        // @ and # belong to emails/mentions, hashtags, C# and hex colours;
        // their full-width forms are almost never wanted.
        if (mark == '@' || mark == '#') return true;

        // A separator continuing a number or expression ("2026-11-29",
        // "100%", "1+2") is half-width. Sentence marks after a bare number
        // (".", ":", ",", "!", "?") stay with the context prediction.
        if (!context_before_.empty()) {
            const wchar_t prev = context_before_.back();
            if (prev >= L'0' && prev <= L'9') {
                switch (mark) {
                    case '-': case '/': case '+': case '*': case '=':
                    case '%': case '&': case '|': case '^': case '~':
                    case '_': case '$': case '<': case '>':
                        return true;
                    default:
                        break;
                }
            }
        }

        // A path may contain Chinese segments ("C:\工具\张"): while the word
        // before the caret already looks like a path its separators stay
        // ASCII, so a backslash after a Chinese folder is not "、".
        if (mark == '\\' || mark == '/') {
            size_t start = context_before_.size();
            while (start > 0 && context_before_[start - 1] > 0x20) --start;
            const std::wstring word = context_before_.substr(start);
            const bool drive = word.size() >= 2 && word[1] == L':' &&
                               ((word[0] >= L'a' && word[0] <= L'z') ||
                                (word[0] >= L'A' && word[0] <= L'Z'));
            if (drive || word.find(L":\\") != std::wstring::npos ||
                word.find(L":/") != std::wstring::npos ||
                word.find(L"\\\\") != std::wstring::npos ||
                word.find(L"/") != std::wstring::npos) {
                return true;
            }
        }

        // The printable-ASCII run touching the caret. CJK and spaces end it,
        // so this looks only at the token the mark belongs to.
        auto token_char = [](wchar_t c) { return c > 0x20 && c < 0x7F; };
        size_t left = context_before_.size();
        while (left > 0 && token_char(context_before_[left - 1])) --left;
        std::wstring token = context_before_.substr(left);
        size_t right = 0;
        while (right < context_after_.size() &&
               token_char(context_after_[right])) {
            ++right;
        }
        token.append(context_after_, 0, right);
        if (token.empty()) return false;

        bool digit = false, letter = false, colon = false, slash = false;
        bool at = false, hash = false, op = false;
        int dots = 0, dashes = 0;
        for (wchar_t c : token) {
            if (c >= L'0' && c <= L'9') {
                digit = true;
            } else if ((c >= L'a' && c <= L'z') ||
                       (c >= L'A' && c <= L'Z')) {
                letter = true;
            } else if (c == L'.') {
                ++dots;
            } else if (c == L'-') {
                ++dashes;
            } else if (c == L':') {
                colon = true;
            } else if (c == L'/' || c == L'\\') {
                slash = true;
            } else if (c == L'@') {
                at = true;
            } else if (c == L'#') {
                hash = true;
            } else if (c == L'=' || c == L'<' || c == L'>' || c == L'!' ||
                       c == L'&' || c == L'|' || c == L'^' || c == L'~' ||
                       c == L'+' || c == L'*' || c == L'$' || c == L'_' ||
                       c == L'(' || c == L')' || c == L'[' || c == L']' ||
                       c == L'{' || c == L'}') {
                op = true;
            }
        }
        if (!digit && !letter && !at && !hash) return false;
        if (token.find(L"://") != std::wstring::npos) return true;
        if (token.size() >= 4) {
            std::wstring head = token.substr(0, 4);
            for (wchar_t& c : head) {
                if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            }
            if (head == L"www.") return true;
        }
        if (at || hash || slash) return true;
        if (colon && digit) return true;                       // 12:30
        if ((dots >= 2 || dashes >= 2) && !letter) return true;  // IP / date
        if (dashes >= 1 && digit && !letter && token.size() >= 6) {
            return true;                                       // 2026-11
        }
        if (!token.empty() && (token[0] == L'v' || token[0] == L'V') &&
            digit && dots >= 1) {
            return true;                                       // v1.2.3
        }
        return op;                                             // x=1, a_b, C++
    }

    HRESULT RequestEdit(const std::function<void(TfEditCookie)>& body,
                        bool read_only = false) {
        if (!context_) return E_FAIL;
        auto* session = new (std::nothrow) EditSession(body);
        if (!session) return E_OUTOFMEMORY;
        HRESULT session_result = E_FAIL;
        const HRESULT request = context_->RequestEditSession(
            client_id_, session,
            TF_ES_SYNC | (read_only ? TF_ES_READ : TF_ES_READWRITE),
            &session_result);
        session->Release();
        // A refused read is routine for the idle poll (a busy host simply says
        // no); only a refused write is worth a log line.
        if (!read_only && FAILED(request)) {
            WriteLog(LogLevel::Warn, "tsf",
                     "RequestEditSession failed: " +
                         std::to_string(static_cast<long>(request)));
        } else if (!read_only && FAILED(session_result)) {
            WriteLog(LogLevel::Warn, "tsf",
                     "edit session failed: " +
                         std::to_string(static_cast<long>(session_result)));
        }
        return SUCCEEDED(request) ? session_result : request;
    }

    // Reads the text around `anchor` by starting at the document edge and
    // pinning the other end to the anchor. RichEdit's own selection range
    // cannot be shifted once one of our commits has ended, but a range from
    // the document edge still can.
    void ReadSurrounding(TfEditCookie ec, std::wstring* before,
                         std::wstring* after) {
        ComPtr<ITfRange> anchor;
        if (composition_range_) composition_range_->Clone(&anchor);
        if (!anchor) {
            TF_SELECTION selection{};
            ULONG fetched = 0;
            if (context_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &selection,
                                       &fetched) != S_OK ||
                fetched == 0) {
                return;
            }
            anchor.Attach(selection.range);
        }
        if (!anchor) return;
        ReadFromEdge(ec, anchor.Get(), true, kSurroundingBefore, before);
        ReadFromEdge(ec, anchor.Get(), false, kSurroundingAfter, after);
    }

    void ReadFromEdge(TfEditCookie ec, ITfRange* anchor, bool before,
                      ULONG count, std::wstring* out) {
        ComPtr<ITfRange> edge;
        const HRESULT found =
            before ? context_->GetStart(ec, edge.GetAddressOf())
                   : context_->GetEnd(ec, edge.GetAddressOf());
        if (FAILED(found) || !edge) return;
        const HRESULT pinned =
            before ? edge->ShiftEndToRange(ec, anchor, TF_ANCHOR_START)
                   : edge->ShiftStartToRange(ec, anchor, TF_ANCHOR_END);
        if (FAILED(pinned)) return;
        const LONG request =
            before ? -static_cast<LONG>(count) : static_cast<LONG>(count);
        LONG shifted = 0;
        const HRESULT moved =
            before ? edge->ShiftStart(ec, request, &shifted, nullptr)
                   : edge->ShiftEnd(ec, request, &shifted, nullptr);
        if (FAILED(moved)) return;
        std::wstring text(count, L'\0');
        ULONG got = 0;
        if (FAILED(edge->GetText(ec, 0, text.data(), count, &got))) return;
        text.resize(got);
        *out = std::move(text);
    }

    // The engine pipe is up: adopt its settings and, if a document already has
    // thread focus in front of us, open a session. Called either synchronously
    // (engine was already running) or from the ready-poll timer.
    void OnEngineReady() {
        if (engine_ready_) return;
        engine_ready_ = IpcClient::Instance().ready();
        if (!engine_ready_) return;
        // HKCU reads from a packaged host (Notepad and friends) see a
        // virtualized, empty copy, so the shell takes settings from the
        // engine.
        settings_ = IpcClient::Instance().settings();
        chinese_ = settings_.chinese != 0;
        SetOpenClose(chinese_);
        UpdateLangBar();
        WriteLog(LogLevel::Info, "tsf",
                 "mode from engine: chinese=" + std::to_string(settings_.chinese) +
                     " page=" + std::to_string(settings_.page_size));
        if (thread_focused_ && context_ && !session_) StartSession();
    }

    void OnEngineReadyTick() {
        if (!notify_hwnd_) return;
        if (engine_ready_ || IpcClient::Instance().ready()) {
            KillTimer(notify_hwnd_, kEngineReadyTimer);
            OnEngineReady();
            return;
        }
        if (++engine_ready_ticks_ > kEngineReadyMaxTicks) {
            KillTimer(notify_hwnd_, kEngineReadyTimer);
        }
    }

    void StartSession() {
        if (!engine_ready_ || !context_ || session_) return;
        app_ = ProcessImageName();
        // Modern IMEs remember the Chinese/English state per application. The
        // engine resolves it: a packaged host's own HKCU read is virtualized
        // and would always miss.
        bool chinese = chinese_;
        session_ = IpcClient::Instance().OpenSession(
            notify_hwnd_, app_, PIME_FIELD_TEXT, kHostCaps, settings_.page_size,
            &chinese);
        chinese_ = chinese;
        SetOpenClose(chinese_);
        UpdateLangBar();
        if (session_) {
            IpcClient::Instance().Focus(session_, true);
            WriteLog(LogLevel::Info, "tsf",
                     "session " + std::to_string(session_) + " for " +
                         ToUtf8(app_));
            reported_before_.clear();
            reported_valid_ = false;
            if (notify_hwnd_) {
                SetTimer(notify_hwnd_, kSurroundingTimer, kSurroundingPollMs,
                         nullptr);
            }
        }
    }

    void LeaveDocument() {
        if (composition_) CancelComposition();
        candidates_up_ = false;
        if (notify_hwnd_) KillTimer(notify_hwnd_, kSurroundingTimer);
        if (session_) {
            IpcClient::Instance().HideCandidates(session_);
            IpcClient::Instance().Focus(session_, false);
            IpcClient::Instance().CloseSession(session_);
            session_ = 0;
        }
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
        context_before_.clear();
        context_after_.clear();
        reported_before_.clear();
        reported_valid_ = false;
        context_.Reset();
        document_.Reset();
    }

    void CancelComposition() {
        if (!composition_) {
            composition_range_.Reset();
            return;
        }
        RequestEdit([this](TfEditCookie ec) { EndCompositionInContext(ec, false); });
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
    }

    // The host refused the edit: drop our copy of the preedit and the chain's
    // buffer, so the next key starts clean instead of composing on top of text
    // that never landed in the document.
    void DropPreedit() {
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
        candidates_up_ = false;
        if (session_) {
            // The engine draws the strip from its own copy of the composition
            // and candidates; the shell drops its copy because the text never
            // landed, so the engine must drop its copy as well. A bare Reset
            // leaves its strip up while the shell no longer claims the keys
            // that would close it.
            IpcClient::Instance().HideCandidates(session_);
            IpcClient::Instance().Reset(session_);
        }
    }

    void EndCompositionInContext(TfEditCookie ec, bool keep_text) {
        if (!composition_) return;
        if (!keep_text && composition_range_) {
            composition_range_->SetText(ec, 0, L"", 0);
        }
        ending_composition_ = true;
        composition_->EndComposition(ec);
        ending_composition_ = false;
    }

    void UpdateCompositionInContext(TfEditCookie ec, const std::wstring& text) {
        if (!context_) return;
        if (!composition_) {
            ComPtr<ITfContextComposition> owner;
            if (!SUCCEEDED(context_.As(&owner)) || !owner) return;
            // Pass the selection range explicitly: some hosts (RichEdit in
            // particular) reject a null range with E_INVALIDARG.
            TF_SELECTION selection{};
            ULONG fetched = 0;
            ITfRange* selection_range = nullptr;
            if (context_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &selection,
                                       &fetched) == S_OK &&
                fetched > 0) {
                selection_range = selection.range;
            }
            ComPtr<ITfComposition> created;
            const HRESULT started = owner->StartComposition(
                ec, selection_range, static_cast<ITfCompositionSink*>(this),
                &created);
            if (selection_range) selection_range->Release();
            if (FAILED(started) || !created) {
                WriteLog(LogLevel::Warn, "tsf",
                         "StartComposition failed: " +
                             std::to_string(static_cast<long>(started)));
                return;
            }
            composition_ = created;
            if (FAILED(composition_->GetRange(&composition_range_))) {
                ending_composition_ = true;
                composition_->EndComposition(ec);
                ending_composition_ = false;
                composition_.Reset();
                return;
            }
            // Read the text around the caret now, while the composition is
            // still empty. It is reported after the commit with the committed
            // word appended.
            ReadSurrounding(ec, &context_before_, &context_after_);
        }
        if (composition_range_) {
            const HRESULT set = composition_range_->SetText(
                ec, 0, text.c_str(), static_cast<LONG>(text.size()));
            if (FAILED(set)) {
                WriteLog(LogLevel::Warn, "tsf",
                         "composition SetText failed: " +
                             std::to_string(static_cast<long>(set)));
            }
            // Preview text is otherwise indistinguishable from committed text
            // in hosts that only draw the default caret. The property holds a
            // TfGuidAtom, not the attribute object itself.
            if (attr_atom_ == 0) {
                ComPtr<ITfCategoryMgr> categories;
                if (SUCCEEDED(CoCreateInstance(
                        CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(categories.GetAddressOf()))) &&
                    categories) {
                    categories->RegisterGUID(kGuidDisplayAttribute,
                                             &attr_atom_);
                }
            }
            ComPtr<ITfProperty> property;
            if (attr_atom_ != 0 &&
                SUCCEEDED(context_->GetProperty(
                    GUID_PROP_ATTRIBUTE, property.GetAddressOf())) &&
                property) {
                VARIANT value{};
                value.vt = VT_I4;
                value.lVal = static_cast<LONG>(attr_atom_);
                property->SetValue(ec, composition_range_.Get(), &value);
            }
            // RichEdit keeps its caret where the composition started, so the
            // insertion point would blink under the first letter of the
            // pinyin instead of after the last one.
            ComPtr<ITfRange> caret;
            if (SUCCEEDED(composition_range_->Clone(&caret)) && caret &&
                SUCCEEDED(caret->Collapse(ec, TF_ANCHOR_END))) {
                TF_SELECTION selection{};
                selection.range = caret.Get();
                selection.style.ase = TF_AE_NONE;
                selection.style.fInterimChar = FALSE;
                context_->SetSelection(ec, 1, &selection);
            }
        }
        composition_text_ = text;
    }

    void CommitInContext(TfEditCookie ec, const std::wstring& text) {
        // Keep the cached left context in step with the document so the next
        // smart-punctuation decision sees the word that just landed.
        auto remember = [&](const std::wstring& added) {
            context_before_ += added;
            if (context_before_.size() > kSurroundingBefore) {
                context_before_.erase(
                    0, context_before_.size() - kSurroundingBefore);
            }
        };
        if (composition_) {
            if (composition_range_) {
                composition_range_->SetText(
                    ec, 0, text.c_str(), static_cast<LONG>(text.size()));
            }
            // EndComposition leaves the caret at the composition start in
            // RichEdit hosts, so the next composition would land before the
            // text that was just committed. Remember the end and reselect it.
            ComPtr<ITfRange> caret;
            if (composition_range_ &&
                SUCCEEDED(composition_range_->Clone(&caret))) {
                caret->Collapse(ec, TF_ANCHOR_END);
            }
            ending_composition_ = true;
            composition_->EndComposition(ec);
            ending_composition_ = false;
            if (caret && context_) {
                TF_SELECTION selection{};
                selection.range = caret.Get();
                selection.style.ase = TF_AE_NONE;
                selection.style.fInterimChar = FALSE;
                context_->SetSelection(ec, 1, &selection);
            }
            remember(text);
        } else if (context_ && !text.empty()) {
            // No composition to anchor the read: the selection is the app's
            // caret here, so the surrounding text can be read directly.
            ReadSurrounding(ec, &context_before_, &context_after_);
            // RichEdit rejects a null output range even with TF_IAS_NOQUERY,
            // so ask for the range; it also leaves the selection where it was,
            // which would put the next character before this one.
            ComPtr<ITfInsertAtSelection> insert;
            ComPtr<ITfRange> inserted;
            if (SUCCEEDED(context_.As(&insert)) && insert &&
                SUCCEEDED(insert->InsertTextAtSelection(
                    ec, 0, text.c_str(), static_cast<LONG>(text.size()),
                    inserted.GetAddressOf())) &&
                inserted) {
                inserted->Collapse(ec, TF_ANCHOR_END);
                TF_SELECTION selection{};
                selection.range = inserted.Get();
                selection.style.ase = TF_AE_NONE;
                selection.style.fInterimChar = FALSE;
                context_->SetSelection(ec, 1, &selection);
                remember(text);
            }
        }
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
    }

    bool CaretRect(TfEditCookie ec, RECT* out) {
        if (!context_ || !out) return false;
        ComPtr<ITfContextView> view;
        if (FAILED(context_->GetActiveView(&view)) || !view) return false;
        ComPtr<ITfRange> range;
        if (composition_range_) composition_range_->Clone(&range);
        if (!range) {
            TF_SELECTION selection{};
            ULONG fetched = 0;
            if (context_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &selection,
                                       &fetched) != S_OK ||
                fetched == 0) {
                return false;
            }
            range.Attach(selection.range);
        }
        if (!range) return false;
        RECT rect{};
        BOOL clipped = FALSE;
        if (FAILED(view->GetTextExt(ec, range.Get(), &rect, &clipped))) {
            return false;
        }
        if (rect.bottom <= rect.top) rect.bottom = rect.top + 24;
        *out = rect;
        return true;
    }

    // Returns false when the engine asked for text output the host refused (no
    // focus context, or a failing edit session). Callers then let the key reach
    // the app instead of eating it: swallowing input that never lands is how a
    // Chinese-mode session ends up with every key dead.
    bool ApplyCommands(const std::vector<UiCommand>& commands) {
        std::wstring composition_text;
        bool update_composition = false;
        std::wstring commit_text;
        bool commit = false;
        bool show = false;
        bool have_items = false;

        for (const UiCommand& command : commands) {
            switch (command.kind) {
                case UiKind::Composition:
                    composition_text = ToWide(command.text);
                    update_composition = true;
                    break;
                case UiKind::Commit:
                    commit_text = ToWide(command.text);
                    commit = true;
                    break;
                case UiKind::Candidates:
                    // The engine draws the strip itself; the shell only tracks
                    // whether one is up, so it knows which keys to claim.
                    show = true;
                    have_items = !command.candidates.empty();
                    break;
                case UiKind::HideCandidates:
                    candidates_up_ = false;
                    break;
                case UiKind::Beep:
                    MessageBeep(MB_OK);
                    break;
                case UiKind::Notify:
                    break;
            }
        }

        RECT caret{};
        bool have_caret = false;
        bool applied = true;
        if (commit || update_composition || show) {
            const HRESULT edit = RequestEdit([&](TfEditCookie ec) {
                if (commit) {
                    CommitInContext(ec, commit_text);
                } else if (update_composition) {
                    if (composition_text.empty()) {
                        EndCompositionInContext(ec, false);
                        composition_.Reset();
                        composition_range_.Reset();
                        composition_text_.clear();
                    } else {
                        UpdateCompositionInContext(ec, composition_text);
                    }
                }
                have_caret = CaretRect(ec, &caret);
            });
            // A page turn only refreshes the caret; only real text output has
            // to land before the key counts as eaten.
            if (commit || update_composition) applied = SUCCEEDED(edit);
        }
        // The strip lives in the engine; tell it where the text is now.
        if (have_caret && session_) IpcClient::Instance().SendCaret(session_, caret);

        if (commit) {
            candidates_up_ = false;
            // A commit always ends the composition here, but the chain's
            // parser only drops its buffer on space/enter/candidate commits;
            // a digit pick leaves the raw pinyin behind and the next letter
            // would compose on top of it ("zhongguo" + "a"). Reset so the
            // engine state matches the editor.
            if (session_) IpcClient::Instance().Reset(session_);
            // The predict plugins want the text around the caret, including
            // the word that just landed. CommitInContext appended it to the
            // prefix that was read when the composition began.
            if (applied && session_ && chinese_ && !commit_text.empty()) {
                reported_before_ = context_before_;
                reported_valid_ = true;
                IpcClient::Instance().Surrounding(
                    session_, ToUtf8(reported_before_), ToUtf8(context_after_));
            }
            return applied;
        }
        if (show) candidates_up_ = have_items;
        return applied;
    }

    void ToggleChinese() {
        ApplyMode(!chinese_);
        SetOpenClose(chinese_);
    }

    // Right-click menu on the taskbar 中/英 button. TPM_RETURNCMD hands the
    // chosen item back here, so no WM_COMMAND handling is needed; the hidden
    // notify window only serves as the same-thread owner TrackPopupMenu wants.
    void ShowContextMenu(POINT point) {
        if (!notify_hwnd_) return;
        const HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, kMenuSettings, L"设置...");
        SetForegroundWindow(notify_hwnd_);
        const UINT cmd = TrackPopupMenu(
            menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, point.x,
            point.y, 0, notify_hwnd_, nullptr);
        DestroyMenu(menu);
        PostMessageW(notify_hwnd_, WM_NULL, 0, 0);
        if (cmd == kMenuSettings) OpenSettings();
    }

    // The 设置 item launches the settings app, which dist keeps beside
    // pime_tsf.dll.
    void OpenSettings() {
        if (HWND existing = FindWindowW(L"PimeSettingsWindow", nullptr)) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
            return;
        }
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&CreatePimeTextService),
                           &module);
        const std::wstring dir = ModuleDirectory(module);
        const std::wstring exe = PathJoin(dir, L"pime.exe");
        if (!FileExists(exe)) {
            WriteLog(LogLevel::Error, "tsf", "settings exe missing: " + ToUtf8(exe));
            return;
        }
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(
                nullptr, L"open", exe.c_str(), nullptr, dir.c_str(),
                SW_SHOWNORMAL)) <= 32) {
            WriteLog(LogLevel::Error, "tsf", "settings launch failed");
        }
    }

    // Applies a mode change from Shift, the language bar button or the
    // keyboard open/close compartment.
    void ApplyMode(bool chinese) {
        // Leaving Chinese with pinyin already typed commits it as-is, the way
        // a desktop IME does: tap Shift after "p" and the document gets "p",
        // not a dropped preedit.
        if (!chinese && composition_) {
            const std::wstring text = composition_text_;
            bool committed = false;
            if (context_) {
                committed = SUCCEEDED(RequestEdit([&](TfEditCookie ec) {
                    CommitInContext(ec, text);
                }));
            }
            if (!committed) DropPreedit();
        }
        chinese_ = chinese;
        settings_.chinese = chinese_ ? 1 : 0;
        if (composition_) CancelComposition();
        candidates_up_ = false;
        if (session_) IpcClient::Instance().Reset(session_);

        RECT caret{};
        bool have_caret = false;
        if (context_) {
            RequestEdit([&](TfEditCookie ec) {
                have_caret = CaretRect(ec, &caret);
                // Entering Chinese needs the text around the caret before the
                // first mark, not up to a poll interval later.
                if (chinese) ReadSurrounding(ec, &context_before_, &context_after_);
            });
        }
        if (!have_caret) {
            POINT point{};
            GetCursorPos(&point);
            caret = RECT{point.x, point.y, point.x, point.y};
        }
        // Persist only the per-app mode, and only through the engine: a
        // packaged host writes HKCU into a private, virtualized copy that no
        // other process and no later session ever sees. The engine also
        // flashes the badge at this caret.
        if (engine_ready_) {
            IpcClient::Instance().SaveAppMode(session_, app_, chinese_, caret);
        }
        UpdateLangBar();
    }

    void OnWake() {
        if (!session_) return;
        // The strip's 中/英 chip was clicked in the engine; it already
        // persisted the mode, so only mirror it here.
        bool chinese = false;
        if (IpcClient::Instance().TakeModeChange(session_, &chinese)) {
            chinese_ = chinese;
            settings_.chinese = chinese_ ? 1 : 0;
            candidates_up_ = false;
            if (composition_) CancelComposition();
            SetOpenClose(chinese_);
            UpdateLangBar();
        }
        std::vector<UiCommand> commands;
        if (IpcClient::Instance().TakeAsync(session_, &commands)) {
            ApplyCommands(commands);
        }
    }

    void ReloadSettings() {
        // Settings come from the engine, never from this process's HKCU: inside
        // a packaged host (Notepad, Settings, ...) the registry read is
        // virtualized and would never see a change made elsewhere.
        Settings next = LoadSettings();
        if (IpcClient::Instance().RefreshSettings()) {
            next = IpcClient::Instance().settings();
        }
        const bool page_changed = next.page_size != settings_.page_size;
        const bool chain_changed = next.chain != settings_.chain;
        // Keep this app's 中/英: a page-size or theme change must not snap the
        // session back to the global default.
        next.chinese = chinese_ ? 1 : 0;
        settings_ = next;
        WriteLog(LogLevel::Info, "tsf",
                 "settings reloaded page=" + std::to_string(settings_.page_size) +
                     " chain=" + ToUtf8(settings_.chain));
        if (engine_ready_ && chain_changed) {
            IpcClient::Instance().SwitchChain(ToUtf8(settings_.chain));
        }
        if (page_changed) {
            if (composition_) CancelComposition();
            candidates_up_ = false;
            if (session_) {
                IpcClient::Instance().CloseSession(session_);
                session_ = 0;
                StartSession();
            }
        }
        UpdateLangBar();
    }

    LONG ref_ = 1;
    ComPtr<ITfThreadMgr> thread_mgr_;
    ComPtr<ITfKeystrokeMgr> keys_;
    ComPtr<ITfLangBarItemMgr> langbar_mgr_;
    ComPtr<ITfLangBarItemSink> langbar_sink_;
    ComPtr<ITfCompartment> open_close_;
    DWORD open_close_cookie_ = 0;
    TfClientId client_id_ = TF_CLIENTID_NULL;
    DWORD thread_event_cookie_ = 0;
    DWORD thread_focus_cookie_ = 0;
    bool key_advised_ = false;

    ComPtr<ITfDocumentMgr> document_;
    ComPtr<ITfContext> context_;
    ComPtr<ITfComposition> composition_;
    ComPtr<ITfRange> composition_range_;
    // Text around the caret, read when the composition begins. Reported after
    // the commit so the predict plugins see the word that just landed.
    std::wstring context_before_;
    std::wstring context_after_;
    // The last text before the caret reported to the engine, so the idle poll
    // only speaks when it actually changed. `reported_valid_` is false until
    // the first read after a session starts: that read is only the baseline.
    std::wstring reported_before_;
    bool reported_valid_ = false;
    bool thread_focused_ = false;
    TfGuidAtom attr_atom_ = 0;
    std::wstring composition_text_;
    bool ending_composition_ = false;

    // The engine draws the strip; this only remembers whether one is up so
    // ShouldClaim can claim editing keys while candidates are showing.
    bool candidates_up_ = false;

    SessionId session_ = 0;
    bool engine_ready_ = false;
    int engine_ready_ticks_ = 0;
    std::wstring app_;
    Settings settings_;
    bool chinese_ = true;
    bool shift_down_ = false;
    bool shift_used_ = false;
    // Alternating curly quotes (“ ” / ‘ ’), flipped as each one is typed.
    bool double_quote_open_ = true;
    bool single_quote_open_ = true;

    HWND notify_hwnd_ = nullptr;
    UINT config_message_ = 0;
    HWINEVENTHOOK minimize_hook_ = nullptr;
    static thread_local TextServiceImpl* minimize_owner_;
};

thread_local TextServiceImpl* TextServiceImpl::minimize_owner_ = nullptr;

}  // namespace

HRESULT CreatePimeTextService(REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    auto* service = new (std::nothrow) TextServiceImpl();
    if (!service) return E_OUTOFMEMORY;
    const HRESULT hr = service->QueryInterface(riid, ppv);
    service->Release();
    return hr;
}

}  // namespace pimewin
