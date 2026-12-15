// Business actions for the PIME settings window: plugin chain editor,
// user dictionary CRUD, clipboard data ops, and scheme/plugin import.
#include "app/settings_internal.h"

#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <pime/core.h>

#include "app/resource.h"
#include "app/rime_dict.h"
#include "common/pdict_compiler.h"
#include "common/log.h"
#include "common/win_util.h"

namespace pimewin {

// ---- clipboard data page ---------------------------------------------------

std::wstring PickFolder(HWND owner, const wchar_t* title) {
    BROWSEINFOW browse{};
    browse.hwndOwner = owner;
    browse.lpszTitle = title;
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&browse);
    if (!id) return {};
    wchar_t path[MAX_PATH] = {};
    const bool ok = SHGetPathFromIDListW(id, path) != FALSE;
    CoTaskMemFree(id);
    return ok ? std::wstring(path) : std::wstring();
}

namespace {

void ScanCacheDir(const std::wstring& dir, uint32_t* files, uint64_t* bytes) {
    WIN32_FIND_DATAW entry{};
    HANDLE find = FindFirstFileW(PathJoin(dir, L"*").c_str(), &entry);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(entry.cFileName, L".") == 0 ||
            wcscmp(entry.cFileName, L"..") == 0) {
            continue;
        }
        const std::wstring full = PathJoin(dir, entry.cFileName);
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ScanCacheDir(full, files, bytes);
        } else {
            ++(*files);
            *bytes += (static_cast<uint64_t>(entry.nFileSizeHigh) << 32) |
                      entry.nFileSizeLow;
        }
    } while (FindNextFileW(find, &entry));
    FindClose(find);
}

}  // namespace

void RefreshClipboardCacheSummary(AppState& s) {
    uint32_t files = 0;
    uint64_t bytes = 0;
    ScanCacheDir(PathJoin(DataDirectory(), L"clipboard"), &files, &bytes);
    s.clip_cache_files = files;
    s.clip_cache_bytes = bytes;
}

void OpenClipboardCacheDir(AppState& s, HWND window) {
    const std::wstring dir = PathJoin(DataDirectory(), L"clipboard");
    EnsureDirectory(dir);
    RefreshClipboardCacheSummary(s);
    ShellExecuteW(window, L"open", dir.c_str(), nullptr, nullptr,
                  SW_SHOWNORMAL);
    Invalidate(s, window);
}

void RunClipboardOp(AppState& s, HWND window, ClipboardOp op) {
    if (!EnsureEngine(s)) {
        s.clip_status = L"无法连接输入法引擎";
        s.clip_status_ok = false;
        Invalidate(s, window);
        return;
    }
    std::wstring dir;
    if (op == ClipboardOp::Export) {
        dir = PickFolder(window, L"选择导出目录（写入 history.json 与 assets）");
        if (dir.empty()) return;
    } else if (op == ClipboardOp::Import) {
        dir = PickFolder(window, L"选择导入目录（包含 history.json 与 assets）");
        if (dir.empty()) return;
    }
    int status = 0;
    std::wstring message;
    if (!IpcClient::Instance().ClipboardDataOp(op, dir, &status, &message)) {
        s.clip_status = L"引擎没有响应";
        s.clip_status_ok = false;
        Invalidate(s, window);
        return;
    }
    RefreshClipboardCacheSummary(s);
    s.clip_status = message.empty() ? L"操作完成" : message;
    s.clip_status_ok = status == PIME_OK;
    Invalidate(s, window);
}


// ---- plugin chain editing --------------------------------------------------

void EnsureCatalog(AppState& s) {
    if (s.catalog_loaded) return;
    s.catalog =
        LoadPluginCatalogFromSchemes(ModuleDirectory(nullptr), DataDirectory());
    s.catalog_loaded = true;
}

bool ReadChainAt(const std::wstring& path, ChainDoc* doc) {
    if (path.empty()) return false;
    std::string error;
    return ReadChainFile(path, doc, &error);
}

// The chain the engine would activate for a scheme: a user edit wins.
bool ReadSchemeChain(const std::wstring& id, ChainDoc* doc) {
    return ReadChainAt(
        SchemeChainPath(ModuleDirectory(nullptr), DataDirectory(), ToUtf8(id)),
        doc);
}

// The package's own chain, used to merge in plugins an upgrade added.
bool ReadSchemeBaseChain(const std::wstring& id, ChainDoc* doc) {
    return ReadChainAt(SchemeBaseChainPath(ModuleDirectory(nullptr),
                                           DataDirectory(), ToUtf8(id)),
                       doc);
}

void AttachMeta(AppState& s) {
    for (EditPlugin& entry : s.edit_plugins) {
        entry.meta = -1;
        for (int i = 0; i < static_cast<int>(s.catalog.size()); ++i) {
            const PluginMeta& meta = s.catalog[i];
            if (meta.id != entry.plugin.id) continue;
            if (!entry.plugin.version.empty() &&
                meta.version != entry.plugin.version) {
                continue;
            }
            entry.meta = i;
            break;
        }
    }
}

// The structural plugins make the chain work at all: without a parse or a
// rank stage the engine rejects the build, so the UI does not let them be
// switched off. The first translate is the primary one (rank depends on it).
void MarkStructural(AppState& s) {
    int first_translate = -1;
    for (int i = 0; i < static_cast<int>(s.edit_plugins.size()); ++i) {
        const EditPlugin& entry = s.edit_plugins[i];
        const std::string role =
            entry.meta >= 0 ? s.catalog[entry.meta].role : entry.plugin.role;
        if (role == "translate" && first_translate < 0) first_translate = i;
    }
    for (int i = 0; i < static_cast<int>(s.edit_plugins.size()); ++i) {
        EditPlugin& entry = s.edit_plugins[i];
        const std::string role =
            entry.meta >= 0 ? s.catalog[entry.meta].role : entry.plugin.role;
        entry.structural =
            role == "preprocess" || role == "parse" || role == "rank" ||
            role == "format" || role == "recognize" || role.empty() ||
            i == first_translate;
    }
}

// Where a new entry goes, mirroring tools/scheme_plugins.py: after the last
// entry anchored to `after` (a disabled tombstone keeps its slot and can be
// anchored to), else after the entry with that id, else after the last enabled
// entry with the same role, else at the tail. An explicit empty `after` means
// the chain head.
int PluginInsertIndex(const std::vector<EditPlugin>& entries, bool after_set,
                      const std::string& after, const std::string& role) {
    if (after_set && after.empty()) return 0;
    if (!after.empty()) {
        for (int i = static_cast<int>(entries.size()) - 1; i >= 0; --i) {
            if (entries[i].plugin.after_set &&
                entries[i].plugin.after == after) {
                return i + 1;
            }
        }
        for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
            if (entries[i].plugin.id == after) return i + 1;
        }
    }
    for (int i = static_cast<int>(entries.size()) - 1; i >= 0; --i) {
        if (entries[i].enabled && entries[i].plugin.role == role) {
            return i + 1;
        }
    }
    return static_cast<int>(entries.size());
}

// The overlay may hold entries the base chain does not (imported plugins and
// their tombstones). They go back to the slot their `after` names; an anchor
// can be an entry inserted in this same pass, so insert the ones that resolve
// and repeat until nothing is left.
void MergeCustomEntries(AppState& s, const ChainDoc& doc) {
    auto has_anchor = [&](const std::string& after) {
        for (const EditPlugin& entry : s.edit_plugins) {
            if (entry.plugin.id == after) return true;
            if (entry.plugin.after_set && entry.plugin.after == after) {
                return true;
            }
        }
        return false;
    };

    struct Extra {
        const ChainPlugin* plugin;
        bool enabled;
    };
    std::vector<Extra> extra;
    auto push_if_missing = [&](const ChainPlugin& plugin, bool enabled) {
        for (const EditPlugin& entry : s.edit_plugins) {
            if (entry.plugin.id == plugin.id) return;
        }
        extra.push_back({&plugin, enabled});
    };
    for (const ChainPlugin& plugin : doc.plugins) push_if_missing(plugin, true);
    for (const ChainPlugin& plugin : doc.disabled) push_if_missing(plugin, false);

    auto insert = [&](const Extra& item) {
        EditPlugin entry;
        entry.plugin = *item.plugin;
        entry.enabled = item.enabled;
        const int index = PluginInsertIndex(s.edit_plugins,
                                            entry.plugin.after_set,
                                            entry.plugin.after,
                                            entry.plugin.role);
        s.edit_plugins.insert(s.edit_plugins.begin() + index, std::move(entry));
    };

    while (!extra.empty()) {
        std::vector<Extra> deferred;
        bool progress = false;
        for (const Extra& item : extra) {
            if (item.plugin->after_set && !item.plugin->after.empty() &&
                !has_anchor(item.plugin->after)) {
                deferred.push_back(item);
                continue;
            }
            insert(item);
            progress = true;
        }
        extra = std::move(deferred);
        if (!progress) {
            // Anchors form a cycle or name entries outside the chain: keep the
            // records and fall back to the role/tail slot.
            for (const Extra& item : extra) insert(item);
            extra.clear();
        }
    }
}

// Loads a scheme into the editor. When a user edit exists, the package's own
// chain is used as the base so plugins added by an upgrade still show up.
void LoadEditorFromScheme(AppState& s, const std::wstring& id) {
    EnsureCatalog(s);
    s.plugins_loaded = false;
    s.edit_plugins.clear();
    s.plugin_selected = -1;
    s.plugin_scroll = 0;
    s.plugin_dirty = false;
    s.plugin_status.clear();
    s.plugin_status_ok = true;
    s.plugin_chain = ToUtf8(id);
    s.plugin_choice = ToUtf8(id);
    s.plugin_custom = HasSchemeOverlay(id);

    ChainDoc doc;
    if (!ReadSchemeChain(id, &doc)) {
        s.plugins_loaded = true;
        s.plugin_status =
            L"无法读取方案包「" + SchemeName(s, id) + L"」，插件列表不可用。";
        s.plugin_status_ok = false;
        return;
    }

    ChainDoc base_doc;
    const bool merge = s.plugin_custom &&
                       ReadSchemeBaseChain(id, &base_doc) &&
                       !base_doc.plugins.empty();
    const std::vector<ChainPlugin>& source = merge ? base_doc.plugins
                                                   : doc.plugins;
    for (const ChainPlugin& plugin : source) {
        EditPlugin entry;
        entry.plugin = plugin;
        if (merge) {
            for (const ChainPlugin& override : doc.plugins) {
                if (override.id == plugin.id) {
                    entry.plugin.settings = override.settings;
                    break;
                }
            }
            entry.enabled =
                std::find_if(doc.disabled.begin(), doc.disabled.end(),
                             [&](const ChainPlugin& disabled) {
                                 return disabled.id == plugin.id;
                             }) == doc.disabled.end();
        }
        s.edit_plugins.push_back(std::move(entry));
    }
    if (merge) MergeCustomEntries(s, doc);
    AttachMeta(s);
    MarkStructural(s);
    s.plugins_loaded = true;
}

void LoadPluginsEditor(AppState& s) {
    LoadEditorFromScheme(s, ChainName(s.settings.chain));
}

void SelectPreset(AppState& s, HWND window, int index) {
    const std::vector<std::wstring> presets = PresetList(s);
    if (index < 0 || index >= static_cast<int>(presets.size())) return;
    const std::wstring id = presets[index];
    s.settings.chain = id + L".cbor";
    LoadEditorFromScheme(s, id);
    if (s.plugin_status_ok) {
        s.plugin_status = L"已选择「" + SchemeName(s, id) + L"」，保存后生效";
    }
    Invalidate(s, window);
}

void RestorePreset(AppState& s, HWND window) {
    const std::wstring id = s.plugin_chain.empty()
                                ? ChainName(s.settings.chain)
                                : ToWide(s.plugin_chain);
    DeleteFileW(SchemeOverlayPath(id).c_str());
    LoadEditorFromScheme(s, id);
    s.plugin_status = L"已还原为方案包默认";
    s.plugin_status_ok = true;
    Invalidate(s, window);
}

void SetPluginSetting(AppState& s, int plugin, int spec_index,
                      const ChainValue& value) {
    if (plugin < 0 || plugin >= static_cast<int>(s.edit_plugins.size())) return;
    EditPlugin& entry = s.edit_plugins[plugin];
    if (entry.meta < 0) return;
    const PluginMeta& meta = s.catalog[entry.meta];
    if (spec_index < 0 || spec_index >= static_cast<int>(meta.settings.size())) {
        return;
    }
    const PluginSettingSpec& spec = meta.settings[spec_index];
    for (ChainSetting& setting : entry.plugin.settings) {
        if (setting.key == spec.key) {
            setting.value = value;
            s.plugin_dirty = true;
            return;
        }
    }
    entry.plugin.settings.push_back(ChainSetting{spec.key, value});
    s.plugin_dirty = true;
}

// Applies a pointer position to an int control.
void DragPluginSetting(AppState& s, int id, float x) {
    if (id < kPlugSetting) return;
    const int plugin = (id - kPlugSetting) / 32;
    const int spec_index = (id - kPlugSetting) % 32;
    if (plugin < 0 || plugin >= static_cast<int>(s.edit_plugins.size())) return;
    const EditPlugin& entry = s.edit_plugins[plugin];
    if (entry.meta < 0) return;
    const PluginMeta& meta = s.catalog[entry.meta];
    if (spec_index >= static_cast<int>(meta.settings.size())) return;
    const PluginSettingSpec& spec = meta.settings[spec_index];
    if (spec.type != "int" || spec.max <= spec.min) return;

    // On the plugin card the track is the control box minus the trailing value
    // label; General and Clipboard pages lay rows out themselves in general_rows.
    Box track{s.width - kMargin - 270.f, 0.f, s.width - kMargin - 64.f, 0.f};
    if (s.page == Page::General || s.page == Page::Clipboard) {
        for (const GeneralRow& row : s.layout.general_rows) {
            if (row.id == id) {
                track = row.control;
                break;
            }
        }
    }
    const float t =
        std::clamp((x - track.l) / std::max(1.f, track.W()), 0.f, 1.f);
    ChainValue value;
    value.kind = ChainValue::Kind::Int;
    value.integer = spec.min + static_cast<int64_t>(
                                    std::lround(t * (spec.max - spec.min)));
    SetPluginSetting(s, plugin, spec_index, value);
}

// Keyboard/activation path: one step on an int, next value on an enum, a flip
// on a bool.
void StepPluginSetting(AppState& s, int id, int direction) {
    if (id < kPlugSetting) return;
    const int plugin = (id - kPlugSetting) / 32;
    const int spec_index = (id - kPlugSetting) % 32;
    if (plugin < 0 || plugin >= static_cast<int>(s.edit_plugins.size())) return;
    EditPlugin& entry = s.edit_plugins[plugin];
    if (entry.meta < 0) return;
    const PluginMeta& meta = s.catalog[entry.meta];
    if (spec_index >= static_cast<int>(meta.settings.size())) return;
    const PluginSettingSpec& spec = meta.settings[spec_index];
    const ChainValue current = CurrentValue(entry, spec);

    if (spec.type == "bool") {
        ChainValue value;
        value.kind = ChainValue::Kind::Bool;
        value.boolean = !current.boolean;
        SetPluginSetting(s, plugin, spec_index, value);
    } else if (spec.type == "enum" && !spec.values.empty()) {
        int index = 0;
        for (int i = 0; i < static_cast<int>(spec.values.size()); ++i) {
            if (spec.values[i] == current.text) index = i;
        }
        const int count = static_cast<int>(spec.values.size());
        index = ((index + direction) % count + count) % count;
        ChainValue value;
        value.kind = ChainValue::Kind::Text;
        value.text = spec.values[index];
        SetPluginSetting(s, plugin, spec_index, value);
    } else if (spec.type == "int" && spec.max > spec.min) {
        const int64_t step =
            std::max<int64_t>(1, (spec.max - spec.min) / 100);
        ChainValue value;
        value.kind = ChainValue::Kind::Int;
        value.integer =
            std::clamp<int64_t>(current.integer + direction * step, spec.min,
                                spec.max);
        SetPluginSetting(s, plugin, spec_index, value);
    }
}

struct TextValueDialog {
    std::wstring title;
    std::wstring hint;
    std::wstring value;
};

INT_PTR CALLBACK TextValueProc(HWND dialog, UINT message, WPARAM wparam,
                               LPARAM lparam) {
    auto* state = reinterpret_cast<TextValueDialog*>(
        GetWindowLongPtrW(dialog, GWLP_USERDATA));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<TextValueDialog*>(lparam);
        SetWindowLongPtrW(dialog, GWLP_USERDATA, lparam);
        if (!state->title.empty()) SetWindowTextW(dialog, state->title.c_str());
        SetDlgItemTextW(dialog, IDC_TEXT_HINT, state->hint.c_str());
        SetDlgItemTextW(dialog, IDC_TEXT_VALUE, state->value.c_str());
        SendDlgItemMessageW(dialog, IDC_TEXT_VALUE, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(dialog, IDC_TEXT_VALUE));
        return FALSE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wparam) != IDOK) return FALSE;
    const int length = GetWindowTextLengthW(GetDlgItem(dialog, IDC_TEXT_VALUE));
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    GetDlgItemTextW(dialog, IDC_TEXT_VALUE, text.data(), length + 1);
    text.resize(static_cast<size_t>(length));
    state->value = std::move(text);
    EndDialog(dialog, IDOK);
    return TRUE;
}

bool ShowTextValueDialog(HWND window, const std::wstring& title,
                         const std::wstring& hint, std::wstring* value) {
    TextValueDialog state;
    state.title = title;
    state.hint = hint;
    if (value) state.value = *value;
    const INT_PTR result =
        DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TEXT_VALUE),
                        window, TextValueProc, reinterpret_cast<LPARAM>(&state));
    if (result == IDOK && value) *value = state.value;
    return result == IDOK;
}

void EditPluginString(AppState& s, int plugin, int spec_index, HWND window) {
    if (plugin < 0 || plugin >= static_cast<int>(s.edit_plugins.size())) return;
    EditPlugin& entry = s.edit_plugins[plugin];
    if (entry.meta < 0) return;
    const PluginMeta& meta = s.catalog[entry.meta];
    if (spec_index < 0 || spec_index >= static_cast<int>(meta.settings.size())) {
        return;
    }
    const PluginSettingSpec& spec = meta.settings[spec_index];
    const ChainValue current = CurrentValue(entry, spec);
    std::wstring text = ToWide(current.text);
    const std::wstring title =
        spec.label.empty() ? L"编辑设置" : ToWide(spec.label);
    const std::wstring hint = spec.description.empty()
                                  ? L"每行一个值。"
                                  : ToWide(spec.description);
    if (!ShowTextValueDialog(window, title, hint, &text)) return;
    ChainValue value;
    value.kind = ChainValue::Kind::Text;
    value.text = ToUtf8(text);
    SetPluginSetting(s, plugin, spec_index, value);
    Invalidate(s, window);
}

void TogglePlugin(AppState& s, int plugin) {
    if (plugin < 0 || plugin >= static_cast<int>(s.edit_plugins.size())) return;
    EditPlugin& entry = s.edit_plugins[plugin];
    if (entry.structural) return;
    entry.enabled = !entry.enabled;
    s.plugin_dirty = true;
}

void ApplySettings(AppState& s, HWND window) {
    Settings out = s.settings;

    if (s.plugins_loaded) {
        const std::wstring id = s.plugin_chain.empty()
                                    ? ChainName(s.settings.chain)
                                    : ToWide(s.plugin_chain);
        if (s.plugin_dirty) {
            ChainDoc doc;
            doc.base = ToUtf8(id);
            for (const EditPlugin& entry : s.edit_plugins) {
                if (entry.enabled) {
                    doc.plugins.push_back(entry.plugin);
                } else {
                    doc.disabled.push_back(entry.plugin);
                }
            }
            const std::wstring dir =
                PathJoin(PathJoin(DataDirectory(), L"schemes"), id);
            std::string error;
            if (!EnsureDirectory(dir) ||
                !WriteChainFile(PathJoin(dir, L"custom.cbor"), doc, &error)) {
                s.status = L"保存方案包失败：" + ToWide(error);
                s.status_ok = false;
                Invalidate(s, window);
                return;
            }
            s.plugin_custom = true;
            s.plugin_dirty = false;
        }
        out.chain = id + L".cbor";
    }

    SaveSettings(out);
    s.settings = out;
    s.saved = out;
    NotifyConfigChanged();
    s.status = L"设置已保存并应用";
    s.status_ok = true;
    s.plugin_status = L"已保存并应用";
    s.plugin_status_ok = true;
    Invalidate(s, window);
}

// ---- user dictionary -------------------------------------------------------

std::wstring DictStatusText(int status) {
    switch (status) {
        case PIME_FULL:
            return L"词库已满，请先删除或清空部分词条";
        case PIME_DENIED:
            return L"无法访问词库存储（store key 不可用）";
        case PIME_NOT_FOUND:
            return L"词条不存在";
        case PIME_CLOSED:
            return L"无法连接输入法引擎";
        default:
            return L"输入法引擎返回错误 " + std::to_wstring(status);
    }
}

bool EnsureEngine(AppState& s) {
    IpcClient& ipc = IpcClient::Instance();
    if (ipc.ready()) return true;
    const std::wstring exe =
        PathJoin(ModuleDirectory(nullptr), L"pime_engine.exe");
    if (!ipc.Start(exe)) {
        s.dict_status = L"无法连接输入法引擎";
        s.dict_status_ok = false;
        return false;
    }
    return true;
}

// Fetches the whole dictionary. `note` prefixes the result line when this
// follows an edit; empty means this is a plain load.
void LoadDict(AppState& s, HWND window, const std::wstring& note) {
    s.dict_rows.clear();
    s.dict_selected = -1;
    s.dict_scroll = 0;
    s.dict_loaded = false;
    if (!EnsureEngine(s)) {
        Invalidate(s, window);
        return;
    }

    uint32_t offset = 0;
    for (;;) {
        UserDictReply page;
        if (!IpcClient::Instance().UserDictList(offset, 5000, &page)) {
            s.dict_status = L"无法连接输入法引擎";
            s.dict_status_ok = false;
            Invalidate(s, window);
            return;
        }
        if (page.status != PIME_OK) {
            s.dict_status = DictStatusText(page.status);
            s.dict_status_ok = false;
            Invalidate(s, window);
            return;
        }
        for (const UserWord& word : page.words) {
            DictRow row;
            row.word = ToWide(word.word);
            row.code = ToWide(DisplayUserCode(word.code));
            row.weight = word.weight;
            row.code_raw = word.code;
            row.word_raw = word.word;
            s.dict_rows.push_back(std::move(row));
        }
        offset += static_cast<uint32_t>(page.words.size());
        if (page.words.empty() || offset >= page.total) break;
    }

    s.dict_loaded = true;
    const std::wstring count =
        L"共 " + std::to_wstring(s.dict_rows.size()) + L" 条";
    s.dict_status = note.empty() ? count : note + L"（" + count + L"）";
    s.dict_status_ok = true;
    Invalidate(s, window);
}

struct DictEntry {
    std::wstring code;  // display form, syllables separated by spaces
    std::wstring word;
    uint32_t weight = 100;
    UserWord value;  // normalized result, valid when the dialog returns IDOK
};

INT_PTR CALLBACK DictEntryProc(HWND dialog, UINT message, WPARAM wparam,
                               LPARAM lparam) {
    auto* entry = reinterpret_cast<DictEntry*>(
        GetWindowLongPtrW(dialog, GWLP_USERDATA));
    if (message == WM_INITDIALOG) {
        entry = reinterpret_cast<DictEntry*>(lparam);
        SetWindowLongPtrW(dialog, GWLP_USERDATA, lparam);
        SetDlgItemTextW(dialog, IDC_DICT_CODE, entry->code.c_str());
        SetDlgItemTextW(dialog, IDC_DICT_WORD, entry->word.c_str());
        SetDlgItemTextW(dialog, IDC_DICT_WEIGHT,
                        std::to_wstring(entry->weight).c_str());
        SendDlgItemMessageW(dialog, IDC_DICT_CODE, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(dialog, IDC_DICT_CODE));
        return FALSE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wparam) != IDOK) return FALSE;

    wchar_t code[256] = {};
    wchar_t word[1024] = {};
    wchar_t weight[32] = {};
    GetDlgItemTextW(dialog, IDC_DICT_CODE, code, 256);
    GetDlgItemTextW(dialog, IDC_DICT_WORD, word, 1024);
    GetDlgItemTextW(dialog, IDC_DICT_WEIGHT, weight, 32);

    UserWord value;
    if (!NormalizeUserCode(ToUtf8(code), &value.code)) {
        MessageBoxW(dialog,
                    L"拼音码不能为空，只能包含字母和撇号（音节之间可加空格）。",
                    L"词条无效", MB_ICONWARNING);
        return TRUE;
    }
    value.word = ToUtf8(word);
    value.weight = static_cast<uint32_t>(std::wcstoull(weight, nullptr, 10));
    std::string error;
    if (!ValidateUserWord(value, &error)) {
        MessageBoxW(dialog, ToWide(error).c_str(), L"词条无效",
                    MB_ICONWARNING);
        return TRUE;
    }
    entry->value = std::move(value);
    EndDialog(dialog, IDOK);
    return TRUE;
}

bool ShowDictEntryDialog(HWND window, DictEntry* entry) {
    const INT_PTR result =
        DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_DICT_ENTRY),
                        window, DictEntryProc, reinterpret_cast<LPARAM>(entry));
    WriteLog(LogLevel::Info, "dict",
             "dialog result " + std::to_string(result) + " err " +
                 std::to_string(GetLastError()));
    return result == IDOK;
}

bool ApplyDictWord(AppState& s, const UserWord& word, std::wstring* message) {
    int status = PIME_OK;
    if (!IpcClient::Instance().UserDictSet({word}, &status)) {
        *message = L"无法连接输入法引擎";
        s.dict_status_ok = false;
        return false;
    }
    if (status != PIME_OK) {
        *message = DictStatusText(status);
        s.dict_status_ok = false;
        return false;
    }
    return true;
}

void AddDictEntry(AppState& s, HWND window) {
    DictEntry entry;
    if (!ShowDictEntryDialog(window, &entry)) return;
    std::wstring message = L"已添加「" + ToWide(entry.value.word) + L"」";
    ApplyDictWord(s, entry.value, &message);
    LoadDict(s, window, message);
}

void EditDictEntry(AppState& s, HWND window) {
    if (s.dict_selected < 0 ||
        s.dict_selected >= static_cast<int>(s.dict_rows.size())) {
        s.dict_status = L"请先在列表中选择一条词条";
        s.dict_status_ok = false;
        Invalidate(s, window);
        return;
    }
    const DictRow row = s.dict_rows[s.dict_selected];
    DictEntry entry;
    entry.code = row.code;
    entry.word = row.word;
    entry.weight = row.weight;
    if (!ShowDictEntryDialog(window, &entry)) return;

    std::wstring message = L"已保存词条";
    const bool applied = ApplyDictWord(s, entry.value, &message);
    // The key encodes code and word, so a changed pair is a new entry and the
    // old one has to go. Write first: a failed delete only leaves a duplicate.
    if (applied && (entry.value.code != row.code_raw ||
                    entry.value.word != row.word_raw)) {
        int removed = PIME_OK;
        if (!IpcClient::Instance().UserDictDelete(row.code_raw, row.word_raw,
                                                  &removed)) {
            message = L"无法连接输入法引擎";
        } else if (removed != PIME_OK && removed != PIME_NOT_FOUND) {
            message = DictStatusText(removed);
        }
    }
    LoadDict(s, window, message);
}

void DeleteDictEntry(AppState& s, HWND window) {
    if (s.dict_selected < 0 ||
        s.dict_selected >= static_cast<int>(s.dict_rows.size())) {
        s.dict_status = L"请先在列表中选择一条词条";
        s.dict_status_ok = false;
        Invalidate(s, window);
        return;
    }
    const DictRow row = s.dict_rows[s.dict_selected];
    const std::wstring question = L"删除词条「" + row.word + L"」？";
    if (MessageBoxW(window, question.c_str(), L"删除词条",
                    MB_ICONQUESTION | MB_YESNO) != IDYES) {
        return;
    }
    int status = PIME_OK;
    std::wstring message = L"已删除词条";
    if (!IpcClient::Instance().UserDictDelete(row.code_raw, row.word_raw,
                                              &status)) {
        message = L"无法连接输入法引擎";
    } else if (status != PIME_OK && status != PIME_NOT_FOUND) {
        message = DictStatusText(status);
    }
    LoadDict(s, window, message);
}

void ClearDict(AppState& s, HWND window) {
    if (MessageBoxW(window,
                    L"清空整个词库？这也会删除自动学习到的词，且无法撤销。",
                    L"清空词库", MB_ICONWARNING | MB_YESNO) != IDYES) {
        return;
    }
    int status = PIME_OK;
    std::wstring message = L"词库已清空";
    if (!IpcClient::Instance().UserDictClear(&status)) {
        message = L"无法连接输入法引擎";
    } else if (status != PIME_OK) {
        message = DictStatusText(status);
    }
    LoadDict(s, window, message);
}

void ImportDict(AppState& s, HWND window) {
    if (!EnsureEngine(s)) {
        Invalidate(s, window);
        return;
    }
    wchar_t path[1024] = {};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.lpstrFilter =
        L"词库文件 (*.yaml;*.txt;*.scel;*.bdict;*.pdict)\0*.yaml;*.txt;*.scel;*.bdict;*.pdict\0所有文件 (*.*)\0*.*\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = 1024;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"导入词库";
    if (!GetOpenFileNameW(&dialog)) return;

    std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    const bool force_pdict =
        (ext == L".scel" || ext == L".bdict" || ext == L".pdict");

    if (force_pdict) {
        const std::wstring dicts_dir = DataDirectory() + L"\\dicts";
        const PdictCompileResult compiled =
            CompileExternalDictToDir(path, dicts_dir);
        if (!compiled.ok) {
            s.dict_status = L"编译外置词库失败：" + ToWide(compiled.error);
            s.dict_status_ok = false;
            Invalidate(s, window);
            return;
        }
        ApplySettings(s, window);
        std::wstring msg =
            L"已编译外置词库 " +
            std::filesystem::path(compiled.output_path).filename().wstring() +
            L"（" + std::to_wstring(compiled.primary_count) + L" 条，简拼 " +
            std::to_wstring(compiled.initials_count) + L" 条）";
        if (compiled.skipped) {
            msg += L"，跳过 " + std::to_wstring(compiled.skipped) + L" 条";
        }
        s.dict_status = msg;
        s.dict_status_ok = true;
        Invalidate(s, window);
        return;
    }

    const RimeDictReadResult read = ReadRimeDict(path);
    if (!read.ok) {
        s.dict_status = L"导入失败：" + ToWide(read.error);
        s.dict_status_ok = false;
        Invalidate(s, window);
        return;
    }
    if (read.words.empty()) {
        s.dict_status = L"文件中没有可导入的词条";
        s.dict_status_ok = false;
        Invalidate(s, window);
        return;
    }

    // Large Rime/TSV dictionaries (> 500 entries) compile into a paged .pdict
    // under %LOCALAPPDATA%\PIME\dicts\ instead of bloating the usr/ KV store.
    if (read.words.size() > 500) {
        const std::wstring dicts_dir = DataDirectory() + L"\\dicts";
        const PdictCompileResult compiled =
            CompileExternalDictToDir(path, dicts_dir);
        if (!compiled.ok) {
            s.dict_status = L"编译外置词库失败：" + ToWide(compiled.error);
            s.dict_status_ok = false;
            Invalidate(s, window);
            return;
        }
        ApplySettings(s, window);
        std::wstring msg =
            L"已编译大词库 " +
            std::filesystem::path(compiled.output_path).filename().wstring() +
            L"（" + std::to_wstring(compiled.primary_count) + L" 条，简拼 " +
            std::to_wstring(compiled.initials_count) + L" 条）";
        s.dict_status = msg;
        s.dict_status_ok = true;
        Invalidate(s, window);
        return;
    }
    constexpr size_t kBatch = 256;
    uint32_t imported = 0;
    int status = PIME_OK;
    for (size_t start = 0; start < read.words.size(); start += kBatch) {
        const size_t end = std::min(read.words.size(), start + kBatch);
        const std::vector<UserWord> batch(read.words.begin() + start,
                                          read.words.begin() + end);
        if (!IpcClient::Instance().UserDictSet(batch, &status)) {
            status = PIME_CLOSED;
            break;
        }
        if (status != PIME_OK) break;
        imported += static_cast<uint32_t>(batch.size());
    }

    std::wstring message =
        L"已导入 " + std::to_wstring(imported) + L" 条";
    if (read.skipped) {
        message += L"，跳过 " + std::to_wstring(read.skipped) + L" 条";
    }
    if (status != PIME_OK) message += L"；" + DictStatusText(status);
    LoadDict(s, window, message);
}

void ExportDict(AppState& s, HWND window) {
    if (!s.dict_loaded) {
        s.dict_status = L"词库尚未载入，请先刷新";
        s.dict_status_ok = false;
        Invalidate(s, window);
        return;
    }
    wchar_t path[1024] = {};
    lstrcpynW(path, L"pime_user.dict.yaml", 1024);
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.lpstrFilter = L"Rime 词库 (*.dict.yaml)\0*.dict.yaml\0文本文件 (*.txt)\0*.txt\0";
    dialog.lpstrDefExt = L"yaml";
    dialog.lpstrFile = path;
    dialog.nMaxFile = 1024;
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"导出词库";
    if (!GetSaveFileNameW(&dialog)) return;

    std::wstring name = path;
    std::transform(name.begin(), name.end(), name.begin(), towlower);
    const bool plain =
        name.size() > 4 && name.substr(name.size() - 4) == L".txt";

    std::vector<UserWord> words;
    words.reserve(s.dict_rows.size());
    for (const DictRow& row : s.dict_rows) {
        words.push_back(UserWord{row.code_raw, row.word_raw, row.weight});
    }
    std::string error;
    if (!WriteRimeDict(path, words, plain, &error)) {
        s.dict_status = L"导出失败：" + ToWide(error);
        s.dict_status_ok = false;
        Invalidate(s, window);
        return;
    }
    s.dict_status = L"已导出 " + std::to_wstring(words.size()) + L" 条";
    s.dict_status_ok = true;
    Invalidate(s, window);
}

// Copies a scheme package the user picked into %LOCALAPPDATA%\PIME\schemes.
// The package directory must contain scheme.yaml; its own chain and plugins
// come along, so the import is one directory copy.
void ImportScheme(AppState& s, HWND window) {
    BROWSEINFOW browse{};
    browse.hwndOwner = window;
    browse.lpszTitle = L"选择方案包目录（含 scheme.yaml）";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&browse);
    if (!item) return;
    wchar_t path[MAX_PATH] = {};
    const bool picked = SHGetPathFromIDListW(item, path) != FALSE;
    CoTaskMemFree(item);
    if (!picked) return;

    SchemeInfo info;
    std::string error;
    if (!ReadSchemeFile(PathJoin(path, L"scheme.yaml"), &info, &error)) {
        s.plugin_status = L"导入失败：目录里没有有效的 scheme.yaml";
        s.plugin_status_ok = false;
        Invalidate(s, window);
        return;
    }

    const std::wstring id = ToWide(info.id);
    const std::wstring target =
        PathJoin(PathJoin(DataDirectory(), L"schemes"), id);
    if (DirectoryExists(target)) {
        const std::wstring question =
            L"方案包「" + SchemeName(s, id) + L"」已存在，覆盖？";
        if (MessageBoxW(window, question.c_str(), L"导入方案包",
                        MB_ICONQUESTION | MB_YESNO) != IDYES) {
            return;
        }
        DeleteDirectory(target);
    }
    if (!EnsureDirectory(target) || !CopyDirectory(path, target)) {
        s.plugin_status = L"导入失败：无法复制方案包";
        s.plugin_status_ok = false;
        Invalidate(s, window);
        return;
    }

    s.schemes = ListSchemes();
    s.settings.chain = id + L".cbor";
    s.plugin_dirty = false;
    LoadEditorFromScheme(s, id);
    s.plugin_status = L"已导入方案包「" + SchemeName(s, id) + L"」，保存后生效";
    s.plugin_status_ok = true;
    Invalidate(s, window);
}

// Adds one plugin package the user picked to the scheme currently shown in the
// editor. The package is copied into the scheme's user plugin directory and one
// chain entry is inserted after the predecessor named by the manifest's
// `after`, or after the last entry of the same role; no existing plugin or
// entry is edited.
void ImportPlugin(AppState& s, HWND window) {
    if (!s.plugins_loaded || s.plugin_chain.empty()) {
        s.plugin_status = L"请先在上方选择方案包";
        s.plugin_status_ok = false;
        Invalidate(s, window);
        return;
    }

    BROWSEINFOW browse{};
    browse.hwndOwner = window;
    browse.lpszTitle = L"选择插件包目录（含 manifest.yaml）";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&browse);
    if (!item) return;
    wchar_t path[MAX_PATH] = {};
    const bool picked = SHGetPathFromIDListW(item, path) != FALSE;
    CoTaskMemFree(item);
    if (!picked) return;

    PluginMeta meta;
    std::string error;
    if (!ReadPluginManifest(PathJoin(path, L"manifest.yaml"), &meta, &error)) {
        s.plugin_status = L"导入失败：" + ToWide(error);
        s.plugin_status_ok = false;
        Invalidate(s, window);
        return;
    }

    const std::string& plugin_id = meta.id;
    for (const EditPlugin& entry : s.edit_plugins) {
        if (entry.plugin.id != plugin_id) continue;
        s.plugin_status =
            L"插件「" + PluginName(plugin_id) + L"」已在流水线中";
        s.plugin_status_ok = false;
        Invalidate(s, window);
        return;
    }

    const std::wstring scheme_id = ToWide(s.plugin_chain);
    const std::wstring plugins_dir = PathJoin(
        PathJoin(PathJoin(DataDirectory(), L"schemes"), scheme_id), L"plugins");
    // The picked directory's own name becomes the package directory; manifest
    // strings never take part in path building.
    const std::wstring target = PathJoin(plugins_dir, PathFileName(path));
    if (DirectoryExists(target)) {
        const std::wstring question =
            L"插件包「" + PathFileName(path) + L"」已存在，覆盖？";
        if (MessageBoxW(window, question.c_str(), L"导入插件包",
                        MB_ICONQUESTION | MB_YESNO) != IDYES) {
            return;
        }
        DeleteDirectory(target);
    }
    if (!EnsureDirectory(plugins_dir) || !CopyDirectory(path, target)) {
        s.plugin_status = L"导入失败：无法复制插件包";
        s.plugin_status_ok = false;
        Invalidate(s, window);
        return;
    }

    // The package is on disk now, so the catalog has to see it before the new
    // row can be matched to its settings.
    s.catalog_loaded = false;
    EnsureCatalog(s);

    EditPlugin entry;
    entry.plugin.id = plugin_id;
    entry.plugin.version = meta.version;
    entry.plugin.role = meta.role;
    if (meta.after_set) {
        entry.plugin.after_set = true;
        entry.plugin.after = meta.after;
    }
    const int index = PluginInsertIndex(s.edit_plugins, entry.plugin.after_set,
                                        entry.plugin.after, entry.plugin.role);
    s.edit_plugins.insert(s.edit_plugins.begin() + index, std::move(entry));
    AttachMeta(s);
    MarkStructural(s);

    s.plugin_dirty = true;
    s.plugin_status =
        L"已导入插件「" + PluginName(plugin_id) + L"」，保存后生效";
    s.plugin_status_ok = true;
    Invalidate(s, window);
}

}  // namespace pimewin
