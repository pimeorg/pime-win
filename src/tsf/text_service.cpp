// TSF text service: owns the composition in the focused document and forwards
// keys to pime_engine. The candidate strip and the mode badge are drawn in the
// engine, so replacing that process updates the UI without restarting hosts.
#include "tsf/text_service.h"

#include <ctffunc.h>
#include <inputscope.h>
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
constexpr ULONG kSurroundingBefore = 192;
constexpr ULONG kSurroundingAfter = 96;
// TSF has no caret sink: clicks, arrow keys and app-side edits reach us
// through neither ITfThreadMgrEventSink nor the key sink, and ITfTextLayoutSink
// only fires when the text layout changes. A timer reads the text around the
// caret while the document is idle and reports it when it differs from the
// last report.
constexpr UINT_PTR kSurroundingTimer = 1;
constexpr UINT kSurroundingPollMs = 180;
// The engine is started off the UI thread; this timer polls until the pipe
// handshake completes so activation never blocks the host on engine startup.
constexpr UINT_PTR kEngineReadyTimer = 2;
constexpr UINT kEngineReadyPollMs = 50;
// Give up attaching this service if the engine has not come up in ~12 s.
constexpr int kEngineReadyMaxTicks = 240;

struct AltPreservedSpec {
    UINT vk;
    UINT mods;
};

constexpr AltPreservedSpec kAltPreservedSpecs[] = {
    {VK_SPACE, TF_MOD_ALT},      {VK_RETURN, TF_MOD_ALT},
    {'0', TF_MOD_ALT},           {'1', TF_MOD_ALT},
    {'2', TF_MOD_ALT},           {'3', TF_MOD_ALT},
    {'4', TF_MOD_ALT},           {'5', TF_MOD_ALT},
    {'6', TF_MOD_ALT},           {'7', TF_MOD_ALT},
    {'8', TF_MOD_ALT},           {'9', TF_MOD_ALT},
    {VK_NUMPAD0, TF_MOD_ALT},    {VK_NUMPAD1, TF_MOD_ALT},
    {VK_NUMPAD2, TF_MOD_ALT},    {VK_NUMPAD3, TF_MOD_ALT},
    {VK_NUMPAD4, TF_MOD_ALT},    {VK_NUMPAD5, TF_MOD_ALT},
    {VK_NUMPAD6, TF_MOD_ALT},    {VK_NUMPAD7, TF_MOD_ALT},
    {VK_NUMPAD8, TF_MOD_ALT},    {VK_NUMPAD9, TF_MOD_ALT},
    {VK_MULTIPLY, TF_MOD_ALT},   {VK_ADD, TF_MOD_ALT},
    {VK_SUBTRACT, TF_MOD_ALT},   {VK_DECIMAL, TF_MOD_ALT},
    {VK_DIVIDE, TF_MOD_ALT},     {VK_OEM_1, TF_MOD_ALT},
    {VK_OEM_PLUS, TF_MOD_ALT},   {VK_OEM_COMMA, TF_MOD_ALT},
    {VK_OEM_MINUS, TF_MOD_ALT},  {VK_OEM_PERIOD, TF_MOD_ALT},
    {VK_OEM_2, TF_MOD_ALT},      {VK_OEM_3, TF_MOD_ALT},
    {VK_OEM_4, TF_MOD_ALT},      {VK_OEM_5, TF_MOD_ALT},
    {VK_OEM_6, TF_MOD_ALT},      {VK_OEM_7, TF_MOD_ALT},
    {'0', TF_MOD_ALT | TF_MOD_SHIFT}, {'1', TF_MOD_ALT | TF_MOD_SHIFT},
    {'2', TF_MOD_ALT | TF_MOD_SHIFT}, {'3', TF_MOD_ALT | TF_MOD_SHIFT},
    {'4', TF_MOD_ALT | TF_MOD_SHIFT}, {'5', TF_MOD_ALT | TF_MOD_SHIFT},
    {'6', TF_MOD_ALT | TF_MOD_SHIFT}, {'7', TF_MOD_ALT | TF_MOD_SHIFT},
    {'8', TF_MOD_ALT | TF_MOD_SHIFT}, {'9', TF_MOD_ALT | TF_MOD_SHIFT},
    {VK_OEM_1, TF_MOD_ALT | TF_MOD_SHIFT}, {VK_OEM_PLUS, TF_MOD_ALT | TF_MOD_SHIFT},
    {VK_OEM_COMMA, TF_MOD_ALT | TF_MOD_SHIFT}, {VK_OEM_MINUS, TF_MOD_ALT | TF_MOD_SHIFT},
    {VK_OEM_PERIOD, TF_MOD_ALT | TF_MOD_SHIFT}, {VK_OEM_2, TF_MOD_ALT | TF_MOD_SHIFT},
    {VK_OEM_3, TF_MOD_ALT | TF_MOD_SHIFT}, {VK_OEM_4, TF_MOD_ALT | TF_MOD_SHIFT},
    {VK_OEM_5, TF_MOD_ALT | TF_MOD_SHIFT}, {VK_OEM_6, TF_MOD_ALT | TF_MOD_SHIFT},
    {VK_OEM_7, TF_MOD_ALT | TF_MOD_SHIFT},
};
constexpr uint32_t kAltComposingOnlyCount = 27;
constexpr uint32_t kAltPreservedCount =
    static_cast<uint32_t>(sizeof(kAltPreservedSpecs) / sizeof(kAltPreservedSpecs[0]));

constexpr GUID AltDigitPreservedGuid(uint32_t idx) {
    return GUID{0xA9E7D410u + idx,
                0x6C2Bu,
                0x4F83u,
                {0x9Au, 0x51u, 0x50u, 0x49u, 0x4Du, 0x45u, 0x30u,
                 static_cast<uint8_t>(idx)}};
}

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
        // The engine resolves the per-app mode; start Chinese until it does.
        chinese_ = true;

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
        LeaveDocument(true);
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
            SyncAltDigitPreservedKeys(false);
            SyncAltSymbolPreservedKeys(false);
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
        if (click == TF_LBI_CLK_LEFT) RequestMode(!chinese_);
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
        updating_open_close_ = true;
        open_close_->SetValue(client_id_, &value);
        updating_open_close_ = false;
    }

    STDMETHODIMP OnChange(REFGUID guid) override {
        // Ctrl+Space, the touch keyboard and IME-aware apps toggle the mode
        // through this compartment; follow them instead of keeping a private
        // idea of 中/英. SetValue must not be called from here.
        if (updating_open_close_ || !open_close_ ||
            !IsEqualGUID(guid, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) {
            return S_OK;
        }
        VARIANT value;
        VariantInit(&value);
        if (FAILED(open_close_->GetValue(&value))) return S_OK;
        const bool open = value.vt == VT_I4 && value.lVal != 0;
        VariantClear(&value);
        if (open != chinese_) RequestMode(open);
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
        if (!thread_focused_ || !session_ || !context_ || !chinese_) {
            return;
        }
        if (composition_) {
            RECT caret{};
            bool have_caret = false;
            if (SUCCEEDED(RequestEdit(
                    [&](TfEditCookie ec) { have_caret = CaretRect(ec, &caret); },
                    true)) &&
                have_caret && !EqualRect(&caret, &last_caret_)) {
                last_caret_ = caret;
                IpcClient::Instance().SendCaret(session_, caret);
            }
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
        if (have_caret && !EqualRect(&caret, &last_caret_)) {
            last_caret_ = caret;
            IpcClient::Instance().SendCaret(session_, caret);
        }
        // Update cached surrounding context only if the host actually supports
        // TSF text reads (non-empty read or previously observed non-empty text).
        // Hosts without a readable TSF document buffer (e.g. WindowsTerminal,
        // ConPTY, games) always return empty strings; overwriting context_before_
        // would wipe the commit history accumulated by CommitInContext.
        if (!before.empty() || !after.empty()) {
            host_has_surrounding_ = true;
            context_before_ = before;
            context_after_ = after;
        } else if (host_has_surrounding_) {
            context_before_.clear();
            context_after_.clear();
        } else {
            return;
        }
        // Focusing a field must not pop a strip on its own: the first read is
        // only the baseline the next ones compare against.
        const bool baseline = !reported_valid_;
        reported_valid_ = true;
        // Both left and right caret context drive neural Cursor FIM & predictions.
        if (context_before_ == reported_before_ &&
            context_after_ == reported_after_) {
            return;
        }
        reported_before_ = context_before_;
        reported_after_ = context_after_;
        if (baseline) return;
        const bool moved_to_empty =
            context_before_.empty() && context_after_.empty();
        IpcClient::Instance().Surrounding(
            session_, moved_to_empty ? "\n" : ToUtf8(context_before_),
            ToUtf8(context_after_));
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
    void SyncTopContext() {
        if (!document_) return;
        ComPtr<ITfContext> top;
        if (FAILED(document_->GetTop(&top)) || top == context_) return;
        if (composition_) CancelComposition();
        context_ = top;
        if (context_) StartSession();
    }
    STDMETHODIMP OnPushContext(ITfContext*) override {
        SyncTopContext();
        return S_OK;
    }
    STDMETHODIMP OnPopContext(ITfContext*) override {
        SyncTopContext();
        return S_OK;
    }

    // ---- ITfThreadFocusSink ---------------------------------------------
    STDMETHODIMP OnSetThreadFocus() override {
        shift_down_ = shift_used_ = shift_right_ = false;
        shift_down_tick_ = 0;
        thread_focused_ = true;
        // The engine may have finished starting while this service was idle.
        if (!engine_ready_ && IpcClient::Instance().ready()) OnEngineReady();
        if (!engine_ready_) return S_OK;
        if (!session_ && context_) StartSession();
        else if (session_) IpcClient::Instance().Focus(session_, true);
        RefreshAltSymbolPreservedKeys();
        return S_OK;
    }
    STDMETHODIMP OnKillThreadFocus() override {
        shift_down_ = shift_used_ = shift_right_ = false;
        shift_down_tick_ = 0;
        thread_focused_ = false;
        SyncAltSymbolPreservedKeys(false);
        if (composition_) CancelComposition();
        if (session_) {
            std::vector<UiCommand> commands;
            IpcClient::Instance().Focus(session_, false, &commands);
            ApplyCommands(commands);
        }
        return S_OK;
    }

    // ---- ITfKeyEventSink ------------------------------------------------
    STDMETHODIMP OnSetFocus(BOOL) override { return S_OK; }
    STDMETHODIMP OnTestKeyDown(ITfContext*, WPARAM vkey, LPARAM lparam,
                               BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        if (vkey == VK_SHIFT) {
            if (!shift_down_ && (lparam & 0x40000000) == 0) {
                shift_down_ = true;
                const UINT scan = static_cast<UINT>((lparam >> 16) & 0xFF);
                shift_right_ =
                    MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT;
                shift_used_ = OtherInputDown();
                shift_down_tick_ = GetTickCount64();
            }
            *eaten = FALSE;
            return S_OK;
        }
        if (shift_down_) shift_used_ = true;
        const bool claim = ShouldClaim(vkey, lparam);
        // Pure TSF (no hook): when idle in hosts without readable TSF document
        // buffers (e.g. Notepad4/Scintilla, WindowsTerminal), unclaimed Enter
        // or caret navigation invalidates the previous line's context. Notify
        // the engine with a "\n" boundary marker so neural rolling context resets.
        if (!claim && !composition_ && !host_has_surrounding_ &&
            (lparam & 0x80000000) == 0) {
            if (vkey == VK_RETURN || vkey == VK_ESCAPE ||
                vkey == VK_LEFT || vkey == VK_RIGHT ||
                vkey == VK_UP || vkey == VK_DOWN ||
                vkey == VK_HOME || vkey == VK_END) {
                if (!context_before_.empty() || !reported_before_.empty()) {
                    context_before_.clear();
                    reported_before_.clear();
                    reported_after_.clear();
                    if (session_) {
                        IpcClient::Instance().Surrounding(session_, "\n", "");
                    }
                }
            } else if (vkey == VK_BACK && !context_before_.empty()) {
                context_before_.pop_back();
                reported_before_ = context_before_;
                reported_after_ = context_after_;
                if (session_) {
                    IpcClient::Instance().Surrounding(
                        session_, ToUtf8(context_before_), "");
                }
            }
        }
        *eaten = claim ? TRUE : FALSE;
        return S_OK;
    }
    STDMETHODIMP OnTestKeyUp(ITfContext*, WPARAM vkey, LPARAM,
                             BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        if (vkey != VK_SHIFT) {
            if (shift_down_) shift_used_ = true;
            *eaten = FALSE;
            return S_OK;
        }
        if (!shift_down_) {
            *eaten = FALSE;
            return S_OK;
        }
        const bool held_long =
            shift_down_tick_ != 0 && GetTickCount64() - shift_down_tick_ > 500;
        if (shift_used_ || held_long || OtherInputDown() ||
            !engine_ready_ || !session_) {
            shift_down_ = shift_used_ = shift_right_ = false;
            shift_down_tick_ = 0;
            *eaten = FALSE;
            return S_OK;
        }
        *eaten = TRUE;
        return S_OK;
    }
    STDMETHODIMP OnKeyDown(ITfContext*, WPARAM vkey, LPARAM lparam,
                           BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        *eaten = FALSE;
        if (vkey == VK_SHIFT) return S_OK;
        if (shift_down_) shift_used_ = true;
        if (!ShouldClaim(vkey, lparam) || !session_) return S_OK;

        const std::string text = KeyText(vkey, lparam);
        // Smart punctuation and neural context reranking decide from the
        // caret's neighbourhood; a click or paste can move it between polls.
        // Refresh before the first symbol or letter of a new composition so
        // plugins see the real left/right context on keystroke #1.
        const bool is_ascii_letter =
            text.size() == 1 &&
            ((text[0] >= 'a' && text[0] <= 'z') ||
             (text[0] >= 'A' && text[0] <= 'Z'));
        if (!composition_ && (IsSymbolCharacter(text) || is_ascii_letter) &&
            context_) {
            std::wstring read_before;
            std::wstring read_after;
            if (SUCCEEDED(RequestEdit([&](TfEditCookie ec) {
                    ReadSurrounding(ec, &read_before, &read_after);
                }, true))) {
                if (!read_before.empty() || !read_after.empty()) {
                    host_has_surrounding_ = true;
                    context_before_ = std::move(read_before);
                    context_after_ = std::move(read_after);
                } else if (host_has_surrounding_) {
                    context_before_.clear();
                    context_after_.clear();
                }
            }
        }

        KeyEvent event;
        event.keycode = static_cast<uint32_t>(vkey);
        if (vkey == VK_PACKET) event.keycode = PacketKeycode(text);
        event.modifiers = 0;
        if (ModifierDown(VK_SHIFT)) event.modifiers |= 1;
        if (ModifierDown(VK_CONTROL)) event.modifiers |= 2;
        if (ModifierDown(VK_MENU)) event.modifiers |= 4;
        if (ModifierDown(VK_LWIN) || ModifierDown(VK_RWIN)) event.modifiers |= 8;
        event.action = PIME_KEY_DOWN;
        event.text = text;

        key_sent_before_ = context_before_;
        key_sent_after_ = context_after_;
        key_sent_valid_ = true;
        const KeyResult result = IpcClient::Instance().Key(
            session_, event, ToUtf8(context_before_), ToUtf8(context_after_));
        bool commit_command = false;
        for (const UiCommand& command : result.commands) {
            if (command.kind == UiKind::Commit) commit_command = true;
        }
        const bool applied = ApplyCommands(result.commands);
        if (!applied) {
            DropPreedit();
            return S_OK;
        }
        if (commit_command) {
            if (result.handled) {
                *eaten = TRUE;
                return S_OK;
            }
            // If a precommit flushed the preedit and the trailing printable key
            // was left half-width, insert it directly so hosts like Scintilla
            // do not drop a key that OnTestKeyDown claimed.
            if (text.size() == 1 &&
                static_cast<unsigned char>(text[0]) >= 0x20 &&
                static_cast<unsigned char>(text[0]) != 0x7F && context_) {
                const std::wstring wide_text = ToWide(text);
                if (SUCCEEDED(RequestWriteEdit(
                        [this, wide_text](TfEditCookie ec) {
                            CommitInContext(ec, wide_text);
                        }))) {
                    *eaten = TRUE;
                } else {
                    *eaten = FALSE;
                }
            } else {
                *eaten = FALSE;
            }
            return S_OK;
        }
        if (result.handled) {
            *eaten = TRUE;
            return S_OK;
        }
        // The chain did not consume the key: type the character it produced
        // ONLY when idle. While composing, never overwrite composition_range_
        // via CommitInContext and never leak a claimed key to the host.
        if (composition_) {
            *eaten = TRUE;
            return S_OK;
        }
        if (!text.empty() && context_) {
            const std::wstring wide_text = ToWide(text);
            if (SUCCEEDED(RequestWriteEdit([this, wide_text](TfEditCookie ec) {
                    CommitInContext(ec, wide_text);
                }))) {
                *eaten = TRUE;
            }
        }
        return S_OK;
    }
    STDMETHODIMP OnKeyUp(ITfContext*, WPARAM vkey, LPARAM, BOOL* eaten) override {
        if (!eaten) return E_INVALIDARG;
        *eaten = FALSE;
        if (vkey != VK_SHIFT) return S_OK;
        const bool held_long =
            shift_down_tick_ != 0 && GetTickCount64() - shift_down_tick_ > 500;
        const bool used = shift_used_ || held_long || OtherInputDown();
        const bool right_shift = shift_right_;
        shift_down_ = false;
        shift_used_ = false;
        shift_right_ = false;
        shift_down_tick_ = 0;
        if (used || !engine_ready_ || !session_) return S_OK;
        KeyEvent event;
        event.keycode = VK_SHIFT;
        event.modifiers = 0;
        event.action = PIME_KEY_UP;
        const uint32_t flags = right_shift ? kKeyFlagRightShift : 0;
        const KeyResult result = IpcClient::Instance().Key(
            session_, event, std::string(), std::string(), flags);
        ApplyCommands(result.commands);
        return S_OK;
    }
    STDMETHODIMP OnPreservedKey(ITfContext*, REFGUID rguid, BOOL* eaten) override {
        if (eaten) *eaten = FALSE;
        if (!chinese_ || !engine_ready_ || !session_) {
            return S_OK;
        }
        int matched = -1;
        for (uint32_t i = 0; i < kAltPreservedCount; ++i) {
            if (IsEqualGUID(rguid, AltDigitPreservedGuid(i))) {
                matched = static_cast<int>(i);
                break;
            }
        }
        if (matched < 0) return S_OK;
        if (static_cast<uint32_t>(matched) < kAltComposingOnlyCount) {
            if (!alt_digits_preserved_ || !composition_) return S_OK;
        } else {
            if (!alt_symbols_preserved_) return S_OK;
        }
        const AltPreservedSpec spec = kAltPreservedSpecs[matched];
        if ((spec.mods & TF_MOD_SHIFT) != 0 && shift_down_) {
            shift_used_ = true;
        }
        KeyEvent event{};
        event.keycode = spec.vk;
        event.modifiers = 4u | ((spec.mods & TF_MOD_SHIFT) ? 1u : 0u);
        event.action = PIME_KEY_DOWN;
        const KeyResult result = IpcClient::Instance().Key(
            session_, event, std::string(), std::string(), 0);
        if (result.handled && ApplyCommands(result.commands)) {
            if (eaten) *eaten = TRUE;
        }
        return S_OK;
    }

    // ---- ITfCompositionSink ---------------------------------------------
    STDMETHODIMP OnCompositionTerminated(TfEditCookie, ITfComposition*) override {
        if (ending_composition_) return S_OK;
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
        SyncAltDigitPreservedKeys(false);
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
    // Claim a key only when the engine's published state says it wants that
    // class of key. The shell computes the class from the key and the character
    // the layout produced; it applies no IME rule of its own.
    static bool OtherInputDown() {
        return ModifierDown(VK_CONTROL) || ModifierDown(VK_MENU) ||
               ModifierDown(VK_LWIN) || ModifierDown(VK_RWIN) ||
               (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
               (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
               (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    }

    bool ShouldClaim(WPARAM vkey, LPARAM lparam) {
        if (vkey == VK_SHIFT) return false;
        if (!engine_ready_ || !session_) return false;
        uint32_t modifiers = 0;
        if (ModifierDown(VK_SHIFT)) modifiers |= 1;
        if (ModifierDown(VK_CONTROL)) modifiers |= 2;
        if (ModifierDown(VK_MENU)) modifiers |= 4;
        if (ModifierDown(VK_LWIN) || ModifierDown(VK_RWIN)) modifiers |= 8;
        const InputState state = IpcClient::Instance().state(session_);
        for (const InputClaimKey& key : state.claim_keys) {
            if (vkey == key.keycode && modifiers == key.modifiers) {
                return true;
            }
        }
        if (modifiers & (2 | 4 | 8)) {
            // Modifier shortcuts stay with the app unless the engine listed
            // this exact combination in claim_keys above.
            return false;
        }
        // Shift+navigation selects text in the app; only plain arrows move the
        // candidate selection.
        if ((modifiers & 1) &&
            (vkey == VK_LEFT || vkey == VK_RIGHT || vkey == VK_UP ||
             vkey == VK_DOWN || vkey == VK_HOME || vkey == VK_END ||
             vkey == VK_PRIOR || vkey == VK_NEXT)) {
            return false;
        }
        const uint32_t cls = KeyClassOf(vkey, KeyText(vkey, lparam));
        const bool idle =
            (state.flags & (kInputComposing | kInputClipboard | kInputStrip)) ==
            0;
        if (idle) {
            // CapsLock ON while idle passes pure ASCII letters AND punctuation
            // straight to the app, matching standard Windows IME behavior.
            if ((cls == kKeyClassLetter || cls == kKeyClassPrintable) &&
                (GetKeyState(VK_CAPITAL) & 1) != 0) {
                return false;
            }
            // Numeric keypad keys (0-9, ., +, -, *, /) always type raw ASCII
            // numbers/math when idle instead of full-width Chinese punctuation.
            if (vkey >= VK_NUMPAD0 && vkey <= VK_DIVIDE) {
                return false;
            }
        }
        return (state.claim & cls) != 0;
    }

    // Mechanical classification of a key, shared with the engine's vocabulary.
    static uint32_t KeyClassOf(WPARAM vkey, const std::string& text) {
        if (vkey == VK_SPACE) return kKeyClassSpace;
        if (!text.empty()) {
            const unsigned char c = static_cast<unsigned char>(text[0]);
            if (text.size() == 1) {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                    return kKeyClassLetter;
                }
                if (c >= '0' && c <= '9') return kKeyClassDigit;
            }
            return kKeyClassPrintable;
        }
        switch (vkey) {
            case VK_RETURN: return kKeyClassEnter;
            case VK_ESCAPE: return kKeyClassEscape;
            case VK_BACK: return kKeyClassBackspace;
            case VK_DELETE: return kKeyClassDelete;
            case VK_LEFT:
            case VK_RIGHT:
            case VK_UP:
            case VK_DOWN: return kKeyClassArrow;
            case VK_PRIOR:
            case VK_NEXT:
            case VK_ADD:
            case VK_SUBTRACT: return kKeyClassPaging;
            case VK_HOME:
            case VK_END: return kKeyClassHomeEnd;
            case VK_TAB: return kKeyClassTab;
            default: break;
        }
        if (vkey >= VK_NUMPAD0 && vkey <= VK_NUMPAD9) return kKeyClassDigit;
        return 0;
    }

    // A single printable, non-alphanumeric character. Used only to decide
    // whether smart punctuation needs a fresh surrounding read.
    static bool IsSymbolCharacter(const std::string& text) {
        if (text.size() != 1) return false;
        const unsigned char c = static_cast<unsigned char>(text[0]);
        return c > 0x20 && c < 0x7F &&
               !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9'));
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

    HRESULT RequestEdit(const std::function<void(TfEditCookie)>& body,
                        bool read_only = false) {
        if (!context_) return E_FAIL;
        auto* session = new (std::nothrow) EditSession(body);
        if (!session) return E_OUTOFMEMORY;
        HRESULT session_result = S_OK;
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

    // Async-capable write edit session (`TF_ES_ASYNCDONTCARE | TF_ES_READWRITE`).
    // Hosts like Chromium/CEF/Firefox/WPF may refuse synchronous write locks
    // (`TF_E_SYNCHRONOUS`) and defer `DoEditSession` (`TF_S_ASYNC`) until the
    // current message unwinds. Pin `this` via `ComPtr` and require value-captured
    // state in `body` so deferred execution is completely memory-safe.
    HRESULT RequestWriteEdit(std::function<void(TfEditCookie)> body) {
        if (!context_) return E_FAIL;
        ComPtr<ITfTextInputProcessor> self_guard(
            static_cast<ITfTextInputProcessorEx*>(this));
        auto* session = new (std::nothrow) EditSession(
            [self_guard, fn = std::move(body)](TfEditCookie ec) { fn(ec); });
        if (!session) return E_OUTOFMEMORY;
        HRESULT session_result = S_OK;
        const HRESULT request = context_->RequestEditSession(
            client_id_, session, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE,
            &session_result);
        session->Release();
        if (FAILED(request)) {
            WriteLog(LogLevel::Warn, "tsf",
                     "RequestWriteEdit failed: " +
                         std::to_string(static_cast<long>(request)));
            return request;
        }
        if (request == S_OK && FAILED(session_result)) {
            WriteLog(LogLevel::Warn, "tsf",
                     "write edit session failed: " +
                         std::to_string(static_cast<long>(session_result)));
            return session_result;
        }
        return S_OK;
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
        // First try shifting directly from `anchor` so long documents read the
        // `count` chars immediately adjacent to the caret (not the document head).
        ComPtr<ITfRange> range;
        if (SUCCEEDED(anchor->Clone(&range)) && range &&
            SUCCEEDED(range->Collapse(
                ec, before ? TF_ANCHOR_START : TF_ANCHOR_END))) {
            LONG shifted = 0;
            const HRESULT moved =
                before ? range->ShiftStart(ec, -static_cast<LONG>(count),
                                           &shifted, nullptr)
                       : range->ShiftEnd(ec, static_cast<LONG>(count),
                                         &shifted, nullptr);
            if (SUCCEEDED(moved) && shifted != 0) {
                std::wstring text(count, L'\0');
                ULONG got = 0;
                if (SUCCEEDED(
                        range->GetText(ec, 0, text.data(), count, &got))) {
                    text.resize(got);
                    *out = std::move(text);
                    return;
                }
            }
        }

        // Fallback for RichEdit right after commit, where shifting the
        // selection range itself yields shifted == 0: anchor to the document
        // edge and read the tail (for `before`) or head (for `after`).
        ComPtr<ITfRange> edge;
        const HRESULT found =
            before ? context_->GetStart(ec, edge.GetAddressOf())
                   : context_->GetEnd(ec, edge.GetAddressOf());
        if (FAILED(found) || !edge) return;
        const HRESULT pinned =
            before ? edge->ShiftEndToRange(ec, anchor, TF_ANCHOR_START)
                   : edge->ShiftStartToRange(ec, anchor, TF_ANCHOR_END);
        if (FAILED(pinned)) return;
        if (!before) {
            std::wstring text(count, L'\0');
            ULONG got = 0;
            if (FAILED(edge->GetText(ec, 0, text.data(), count, &got))) return;
            text.resize(got);
            *out = std::move(text);
            return;
        }
        // `edge` spans [doc_start, anchor_start]. Try collapsing to its end and
        // shifting start back by `count`; if the host blocks that, scan forward
        // in bounded chunks keeping the last `count` code units.
        ComPtr<ITfRange> tail;
        if (SUCCEEDED(edge->Clone(&tail)) && tail &&
            SUCCEEDED(tail->Collapse(ec, TF_ANCHOR_END))) {
            LONG shifted = 0;
            if (SUCCEEDED(tail->ShiftStart(ec, -static_cast<LONG>(count),
                                           &shifted, nullptr)) &&
                shifted != 0) {
                std::wstring text(count, L'\0');
                ULONG got = 0;
                if (SUCCEEDED(tail->GetText(ec, 0, text.data(), count, &got))) {
                    text.resize(got);
                    *out = std::move(text);
                    return;
                }
            }
        }
        std::wstring rolling;
        wchar_t chunk[256];
        for (int iter = 0; iter < 128; ++iter) {
            ULONG got = 0;
            if (FAILED(edge->GetText(ec, TF_TF_MOVESTART, chunk, 256, &got)) ||
                got == 0) {
                break;
            }
            rolling.append(chunk, got);
            if (rolling.size() > count * 2) {
                rolling.erase(0, rolling.size() - count);
            }
        }
        if (rolling.size() > count) {
            rolling.erase(0, rolling.size() - count);
        }
        *out = std::move(rolling);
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
        SetOpenClose(chinese_);
        UpdateLangBar();
        WriteLog(LogLevel::Info, "tsf",
                 "settings from engine: chain=" + ToUtf8(settings_.chain));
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

    uint32_t DetectFieldType() {
        if (!context_) return PIME_FIELD_TEXT;
        uint32_t detected = PIME_FIELD_TEXT;
        RequestEdit(
            [&](TfEditCookie ec) {
                TF_SELECTION sel{};
                ULONG fetched = 0;
                if (context_->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel,
                                           &fetched) != S_OK ||
                    fetched == 0 || !sel.range) {
                    return;
                }
                ComPtr<ITfRange> range;
                range.Attach(sel.range);
                static constexpr GUID kGuidPropInputScope = {
                    0x1713dd5a, 0x68e7, 0x4a5b,
                    {0x9a, 0xf6, 0x59, 0x2a, 0x59, 0x5c, 0x77, 0x8d}};
                ComPtr<ITfReadOnlyProperty> prop;
                if (FAILED(context_->GetAppProperty(kGuidPropInputScope,
                                                    &prop)) ||
                    !prop) {
                    return;
                }
                VARIANT var;
                VariantInit(&var);
                if (SUCCEEDED(prop->GetValue(ec, range.Get(), &var)) &&
                    var.vt == VT_UNKNOWN && var.punkVal) {
                    ComPtr<ITfInputScope> scope;
                    if (SUCCEEDED(var.punkVal->QueryInterface(
                            IID_PPV_ARGS(&scope))) &&
                        scope) {
                        InputScope* scopes = nullptr;
                        UINT count = 0;
                        if (SUCCEEDED(
                                scope->GetInputScopes(&scopes, &count)) &&
                            scopes) {
                            for (UINT i = 0; i < count; ++i) {
                                switch (scopes[i]) {
                                    case IS_URL:
                                        detected = PIME_FIELD_URL;
                                        break;
                                    case IS_SEARCH:
                                    case IS_SEARCH_INCREMENTAL:
                                        detected = PIME_FIELD_SEARCH;
                                        break;
                                    case IS_EMAIL_SMTPEMAILADDRESS:
                                    case IS_EMAIL_USERNAME:
                                        detected = PIME_FIELD_EMAIL;
                                        break;
                                    case IS_PASSWORD:
                                    case IS_NUMERIC_PIN:
                                        detected = PIME_FIELD_PASSWORD;
                                        break;
                                    case IS_NUMBER:
                                    case IS_NUMBER_FULLWIDTH:
                                    case IS_CURRENCY_AMOUNT:
                                    case IS_CURRENCY_AMOUNTANDSYMBOL:
                                        detected = PIME_FIELD_NUMBER;
                                        break;
                                    case IS_TELEPHONE_FULLTELEPHONENUMBER:
                                    case IS_TELEPHONE_LOCALNUMBER:
                                        detected = PIME_FIELD_PHONE;
                                        break;
                                    default:
                                        break;
                                }
                                if (detected != PIME_FIELD_TEXT) break;
                            }
                            CoTaskMemFree(scopes);
                        }
                    }
                }
                VariantClear(&var);
            },
            true);
        return detected;
    }

    void StartSession() {
        if (!engine_ready_ || !context_) return;
        const uint32_t ft = DetectFieldType();
        if (!session_) {
            app_ = ProcessImageName();
            field_type_ = ft;
            bool chinese = chinese_;
            session_ = IpcClient::Instance().OpenSession(
                notify_hwnd_, app_, field_type_, kHostCaps, 0, &chinese);
            chinese_ = chinese;
            SetOpenClose(chinese_);
            UpdateLangBar();
            if (session_) {
                WriteLog(LogLevel::Info, "tsf",
                         "session " + std::to_string(session_) + " for " +
                             ToUtf8(app_));
            }
        } else if (ft != field_type_) {
            field_type_ = ft;
            IpcClient::Instance().UpdateContext(session_, app_, field_type_,
                                                kHostCaps);
        }
        if (session_) {
            IpcClient::Instance().Focus(session_, true);
            reported_before_.clear();
            reported_after_.clear();
            reported_valid_ = false;
            key_sent_before_.clear();
            key_sent_after_.clear();
            key_sent_valid_ = false;
            host_has_surrounding_ = false;
            last_caret_ = RECT{};
            if (notify_hwnd_) {
                SetTimer(notify_hwnd_, kSurroundingTimer, kSurroundingPollMs,
                         nullptr);
            }
        }
        RefreshAltSymbolPreservedKeys();
    }

    void LeaveDocument(bool close_session = false) {
        if (composition_) CancelComposition();
        if (notify_hwnd_) KillTimer(notify_hwnd_, kSurroundingTimer);
        if (session_) {
            std::vector<UiCommand> commands;
            IpcClient::Instance().Focus(session_, false, &commands);
            ApplyCommands(commands);
            if (close_session) {
                IpcClient::Instance().CloseSession(session_);
                session_ = 0;
            } else {
                IpcClient::Instance().Reset(session_);
            }
        }
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
        SyncAltDigitPreservedKeys(false);
        SyncAltSymbolPreservedKeys(false);
        context_before_.clear();
        context_after_.clear();
        reported_before_.clear();
        reported_after_.clear();
        reported_valid_ = false;
        key_sent_before_.clear();
        key_sent_after_.clear();
        key_sent_valid_ = false;
        host_has_surrounding_ = false;
        last_caret_ = RECT{};
        context_.Reset();
        document_.Reset();
    }

    // Dynamically registers/unregisters Alt keys with TSF ITfKeystrokeMgr as an
    // in-process UIPI fallback when the host runs elevated above pime_engine.exe:
    // - [0, kAltComposingOnlyCount): Alt+Space/Enter/0..9/Numpad (composing only)
    // - [kAltComposingOnlyCount, kAltPreservedCount): Alt+OEM & Alt+Shift+0..9/OEM
    //   English half-width symbols (active in Chinese mode both idle & composing).
    void SyncAltDigitPreservedKeys(bool want) {
        if (want == alt_digits_preserved_) return;
        if (!keys_ || client_id_ == TF_CLIENTID_NULL) {
            alt_digits_preserved_ = false;
            return;
        }
        for (uint32_t i = 0; i < kAltComposingOnlyCount; ++i) {
            const GUID guid = AltDigitPreservedGuid(i);
            TF_PRESERVEDKEY pk{};
            pk.uVKey = kAltPreservedSpecs[i].vk;
            pk.uModifiers = kAltPreservedSpecs[i].mods;
            if (want) {
                keys_->PreserveKey(client_id_, guid, &pk, nullptr, 0);
            } else {
                keys_->UnpreserveKey(guid, &pk);
            }
        }
        alt_digits_preserved_ = want;
    }

    void SyncAltSymbolPreservedKeys(bool want) {
        if (want == alt_symbols_preserved_) return;
        if (!keys_ || client_id_ == TF_CLIENTID_NULL) {
            alt_symbols_preserved_ = false;
            return;
        }
        for (uint32_t i = kAltComposingOnlyCount; i < kAltPreservedCount; ++i) {
            const GUID guid = AltDigitPreservedGuid(i);
            TF_PRESERVEDKEY pk{};
            pk.uVKey = kAltPreservedSpecs[i].vk;
            pk.uModifiers = kAltPreservedSpecs[i].mods;
            if (want) {
                keys_->PreserveKey(client_id_, guid, &pk, nullptr, 0);
            } else {
                keys_->UnpreserveKey(guid, &pk);
            }
        }
        alt_symbols_preserved_ = want;
    }

    void RefreshAltSymbolPreservedKeys() {
        SyncAltSymbolPreservedKeys(thread_focused_ && chinese_ &&
                                   context_ != nullptr && session_ != 0 &&
                                   field_type_ != PIME_FIELD_PASSWORD);
    }

    void CancelComposition() {
        if (!composition_) {
            composition_range_.Reset();
            SyncAltDigitPreservedKeys(false);
            return;
        }
        ComPtr<ITfComposition> comp = std::move(composition_);
        ComPtr<ITfRange> range = std::move(composition_range_);
        composition_text_.clear();
        SyncAltDigitPreservedKeys(false);
        RequestWriteEdit([this, comp, range](TfEditCookie ec) {
            if (range) range->SetText(ec, 0, L"", 0);
            ending_composition_ = true;
            comp->EndComposition(ec);
            ending_composition_ = false;
        });
    }

    // The host refused the edit: drop our copy of the preedit and the chain's
    // buffer, so the next key starts clean instead of composing on top of text
    // that never landed in the document.
    void DropPreedit() {
        composition_.Reset();
        composition_range_.Reset();
        composition_text_.clear();
        SyncAltDigitPreservedKeys(false);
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
        if (!composition_) {
            SyncAltDigitPreservedKeys(false);
            return;
        }
        if (!keep_text && composition_range_) {
            composition_range_->SetText(ec, 0, L"", 0);
        }
        ending_composition_ = true;
        composition_->EndComposition(ec);
        ending_composition_ = false;
        SyncAltDigitPreservedKeys(false);
    }

    void UpdateCompositionInContext(TfEditCookie ec, const std::wstring& text,
                                    uint32_t cursor) {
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
            SyncAltDigitPreservedKeys(true);
            // Read the text around the caret now, while the composition is
            // still empty. Preserve CommitInContext's accumulated prefix when
            // the host has no readable TSF document buffer (e.g. terminals).
            std::wstring read_before;
            std::wstring read_after;
            ReadSurrounding(ec, &read_before, &read_after);
            if (!read_before.empty() || !read_after.empty()) {
                host_has_surrounding_ = true;
                context_before_ = std::move(read_before);
                context_after_ = std::move(read_after);
            } else if (host_has_surrounding_) {
                context_before_.clear();
                context_after_.clear();
            }
            // Push it to the engine now, too: an idle poll skips while a
            // composition is up, so without this the pinyin rank plugins would
            // see a stale (or empty) prefix for the whole composition and the
            // context LM could not use the text before the caret.
            if (session_) {
                reported_before_ = context_before_;
                reported_after_ = context_after_;
                reported_valid_ = true;
                if (!key_sent_valid_ ||
                    context_before_ != key_sent_before_ ||
                    context_after_ != key_sent_after_) {
                    IpcClient::Instance().Surrounding(
                        session_, ToUtf8(context_before_),
                        ToUtf8(context_after_));
                }
            }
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
            // The insertion point sits at the engine's cursor, not always at
            // the end: left/right move it inside the pinyin so the user can
            // edit mid-string. RichEdit keeps the caret at the composition
            // start by default, so it has to be repositioned every update.
            ComPtr<ITfRange> caret;
            if (SUCCEEDED(composition_range_->Clone(&caret)) && caret &&
                SUCCEEDED(caret->Collapse(ec, TF_ANCHOR_START))) {
                // Extend the collapsed range to the cursor, then collapse it
                // onto its end so it is a caret rather than a selection.
                LONG shifted = 0;
                if (cursor > 0) {
                    caret->ShiftEnd(ec, static_cast<LONG>(cursor), &shifted,
                                    nullptr);
                    caret->Collapse(ec, TF_ANCHOR_END);
                }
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
            // caret here, so read surrounding text when the host supports it.
            std::wstring read_before;
            std::wstring read_after;
            ReadSurrounding(ec, &read_before, &read_after);
            if (!read_before.empty() || !read_after.empty()) {
                host_has_surrounding_ = true;
                context_before_ = std::move(read_before);
                context_after_ = std::move(read_after);
            } else if (host_has_surrounding_) {
                context_before_.clear();
                context_after_.clear();
            }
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
        SyncAltDigitPreservedKeys(false);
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
        if (rect.left == 0 && rect.top == 0 && rect.right == 0 &&
            rect.bottom == 0) {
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
        uint32_t composition_cursor = 0;
        bool update_composition = false;
        std::wstring commit_text;
        bool commit = false;
        bool show = false;

        for (const UiCommand& command : commands) {
            switch (command.kind) {
                case UiKind::Composition: {
                    composition_text = ToWide(command.text);
                    for (wchar_t& wc : composition_text) {
                        if (wc == L'\n') wc = L'\u21B5';
                        else if (wc == L'\t') wc = L'\u21E5';
                    }
                    // The engine's cursor is a UTF-8 byte offset; turn it into
                    // a UTF-16 code-unit offset so the caret lands between the
                    // same characters (equal for ASCII pinyin).
                    const size_t bytes =
                        command.cursor < command.text.size() ? command.cursor
                                                             : command.text.size();
                    composition_cursor = static_cast<uint32_t>(
                        ToWide(command.text.substr(0, bytes)).size());
                    update_composition = true;
                    break;
                }
                case UiKind::Commit:
                    commit_text = ToWide(command.text);
                    commit = true;
                    break;
                case UiKind::Candidates:
                    // The engine draws the strip itself and tells the shell
                    // which keys it owns; only the caret read is needed here.
                    show = true;
                    break;
                case UiKind::HideCandidates:
                    break;
                case UiKind::Beep:
                    MessageBeep(MB_OK);
                    break;
                case UiKind::Notify:
                    break;
                case UiKind::Strip:
                    // The engine draws a plugin-owned text strip itself; the
                    // shell never receives this command.
                    break;
            }
        }

        bool applied = true;
        if (commit || update_composition || show) {
            const HRESULT edit = RequestWriteEdit(
                [this, commit, commit_text, update_composition,
                 composition_text, composition_cursor](TfEditCookie ec) {
                    if (commit) {
                        CommitInContext(ec, commit_text);
                    } else if (update_composition) {
                        if (composition_text.empty()) {
                            EndCompositionInContext(ec, false);
                            composition_.Reset();
                            composition_range_.Reset();
                            composition_text_.clear();
                            SyncAltDigitPreservedKeys(false);
                        } else {
                            UpdateCompositionInContext(ec, composition_text,
                                                       composition_cursor);
                        }
                    }
                    RECT caret{};
                    if (CaretRect(ec, &caret) && session_) {
                        last_caret_ = caret;
                        IpcClient::Instance().SendCaret(session_, caret);
                    }
                    if (commit && session_ && chinese_ &&
                        !commit_text.empty()) {
                        reported_before_ = context_before_;
                        reported_after_ = context_after_;
                        reported_valid_ = true;
                        IpcClient::Instance().Surrounding(
                            session_, ToUtf8(reported_before_),
                            ToUtf8(context_after_));
                    }
                });
            // A page turn only refreshes the caret; only real text output has
            // to land before the key counts as eaten.
            if (commit || update_composition) applied = SUCCEEDED(edit);
        }
        return applied;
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

    // The compartment (Ctrl+Space, the touch keyboard, an IME-aware app) asks for
    // a mode; the shell only relays it with the caret, which the engine uses to
    // place the badge. Leaving Chinese, the commit of buffered text and the
    // per-app persistence are all the engine's.
    void RequestMode(bool chinese) {
        chinese_ = chinese;
        UpdateLangBar();
        RefreshAltSymbolPreservedKeys();
        if (!engine_ready_ || !session_) return;
        RECT caret{};
        bool have_caret = false;
        if (context_) {
            RequestEdit([&](TfEditCookie ec) {
                have_caret = CaretRect(ec, &caret);
                // Entering Chinese needs the text around the caret before the
                // first mark, not up to a poll interval later.
                if (chinese) {
                    ReadSurrounding(ec, &context_before_, &context_after_);
                }
            }, true);
        }
        if (!have_caret) {
            POINT point{};
            GetCursorPos(&point);
            caret = RECT{point.x, point.y, point.x, point.y};
        }
        std::vector<UiCommand> commands;
        IpcClient::Instance().SetMode(session_, caret, chinese, &commands);
        // Apply the mode change's commits while the composition is still ours;
        // TSF may end it as the input mode changes.
        ApplyCommands(commands);
    }

    void OnWake() {
        if (!session_) return;
        // The engine changed 中/英 (Shift, the strip chip, the compartment);
        // mirror its state into TSF and the language bar.
        bool chinese = false;
        if (IpcClient::Instance().TakeModeChange(session_, &chinese)) {
            chinese_ = chinese;
            SetOpenClose(chinese_);
            UpdateLangBar();
            RefreshAltSymbolPreservedKeys();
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
        const bool chain_changed = next.chain != settings_.chain;
        // Keep this app's 中/英: a theme change must not snap the session back
        // to the global default.
        settings_ = next;
        WriteLog(LogLevel::Info, "tsf",
                 "settings reloaded chain=" + ToUtf8(settings_.chain));
        if (engine_ready_ && chain_changed) {
            IpcClient::Instance().SwitchChain(ToUtf8(settings_.chain));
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
    std::wstring reported_after_;
    bool reported_valid_ = false;
    std::wstring key_sent_before_;
    std::wstring key_sent_after_;
    bool key_sent_valid_ = false;
    bool host_has_surrounding_ = false;
    RECT last_caret_{};
    bool thread_focused_ = false;
    TfGuidAtom attr_atom_ = 0;
    std::wstring composition_text_;
    bool ending_composition_ = false;
    bool alt_digits_preserved_ = false;
    bool alt_symbols_preserved_ = false;
    SessionId session_ = 0;
    bool engine_ready_ = false;
    int engine_ready_ticks_ = 0;
    std::wstring app_;
    uint32_t field_type_ = PIME_FIELD_TEXT;
    Settings settings_;
    bool chinese_ = true;
    bool updating_open_close_ = false;
    bool shift_down_ = false;
    bool shift_used_ = false;
    bool shift_right_ = false;
    ULONGLONG shift_down_tick_ = 0;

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
