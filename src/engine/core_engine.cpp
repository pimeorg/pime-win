#include "engine/core_engine.h"

#include <pime/pime.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "common/chain_file.h"
#include "common/log.h"
#include "common/store_key.h"
#include "common/win_util.h"

namespace pimewin {
namespace {

constexpr uint32_t kUserDictAliasLen = sizeof(kUserDictAlias) - 1;
constexpr uint32_t kUserDictPrefixLen = sizeof(kUserDictPrefix) - 1;
constexpr uint32_t kLearnDictAliasLen = sizeof(kLearnDictAlias) - 1;
constexpr char kNeuralDictAlias[] = "pime-neural-context";
constexpr uint32_t kNeuralDictAliasLen = sizeof(kNeuralDictAlias) - 1;

void CollectStoreEntry(void* ud, const char* key, uint32_t key_len,
                       const char* value, uint32_t value_len) {
    auto* out =
        static_cast<std::vector<std::pair<std::string, std::string>>*>(ud);
    out->emplace_back(std::string(key, key_len), std::string(value, value_len));
}

void ResolveUserDictAlias(pime_core* core, const char** out_alias,
                          uint32_t* out_len) {
    std::vector<std::pair<std::string, std::string>> probe;
    const pime_status st = pime_core_store_scan(
        core, kNeuralDictAlias, kNeuralDictAliasLen, kUserDictPrefix,
        kUserDictPrefixLen, 1, &CollectStoreEntry, &probe);
    if (st == PIME_OK) {
        *out_alias = kNeuralDictAlias;
        *out_len = kNeuralDictAliasLen;
        return;
    }
    *out_alias = kUserDictAlias;
    *out_len = kUserDictAliasLen;
}

void BumpNeuralUserDictVersion(pime_core* core, const char* alias,
                               uint32_t alias_len) {
    if (alias_len != kNeuralDictAliasLen ||
        std::memcmp(alias, kNeuralDictAlias, kNeuralDictAliasLen) != 0) {
        return;
    }
    static std::atomic<uint64_t> g_ver{1};
    const std::string ver = std::to_string(
        g_ver.fetch_add(1, std::memory_order_relaxed) + GetTickCount64());
    (void)pime_core_store_set(core, alias, alias_len, "usr_ver", 7,
                              ver.data(), static_cast<uint32_t>(ver.size()));
    (void)pime_core_store_flush(core, alias, alias_len);
}

// Deletes every entry under one (alias, prefix). A missing namespace is not an
// error: a chain need not include both learning plugins.
pime_status DeleteStorePrefix(pime_core* core, const char* alias,
                              uint32_t alias_len, const char* prefix,
                              uint32_t prefix_len) {
    std::vector<std::pair<std::string, std::string>> entries;
    const pime_status scanned = pime_core_store_scan(
        core, alias, alias_len, prefix, prefix_len, 0, &CollectStoreEntry,
        &entries);
    if (scanned == PIME_NOT_FOUND) return PIME_OK;
    if (scanned != PIME_OK) return scanned;

    pime_status status = PIME_OK;
    for (const auto& entry : entries) {
        int deleted = 0;
        const pime_status erased = pime_core_store_del(
            core, alias, alias_len, entry.first.data(),
            static_cast<uint32_t>(entry.first.size()), &deleted);
        if (erased != PIME_OK && erased != PIME_NOT_FOUND && status == PIME_OK) {
            status = erased;
        }
    }
    return status;
}

// Scans one (alias, prefix) and deletes every entry `accept` approves. Used to
// drop a single word's derived traces without touching other words' stats.
pime_status DeleteStoreWhere(
    pime_core* core, const char* alias, uint32_t alias_len, const char* prefix,
    uint32_t prefix_len,
    const std::function<bool(const std::string&, const std::string&)>& accept) {
    std::vector<std::pair<std::string, std::string>> entries;
    const pime_status scanned = pime_core_store_scan(
        core, alias, alias_len, prefix, prefix_len, 0, &CollectStoreEntry,
        &entries);
    if (scanned == PIME_NOT_FOUND) return PIME_OK;
    if (scanned != PIME_OK) return scanned;

    pime_status status = PIME_OK;
    for (const auto& entry : entries) {
        if (!accept(entry.first, entry.second)) continue;
        int deleted = 0;
        const pime_status erased = pime_core_store_del(
            core, alias, alias_len, entry.first.data(),
            static_cast<uint32_t>(entry.first.size()), &deleted);
        if (erased != PIME_OK && erased != PIME_NOT_FOUND && status == PIME_OK) {
            status = erased;
        }
    }
    return status;
    return status;
}

// Reclaims disk space from obsolete <data_dir>\plugins\<id>\<old-ver> caches
// that are no longer referenced by any bundled or user-customized scheme.
void PruneObsoleteInstalledPlugins(const std::wstring& resources_dir,
                                   const std::wstring& data_dir) {
    if (data_dir.empty()) return;
    const std::wstring installed_root = PathJoin(data_dir, L"plugins");
    if (!DirectoryExists(installed_root)) return;

    std::unordered_set<std::string> active;
    for (const SchemeInfo& scheme : ListSchemePackages(resources_dir, data_dir)) {
        for (const PluginMeta& meta :
             LoadPluginCatalog(PathJoin(scheme.dir, L"plugins"))) {
            if (!meta.id.empty() && !meta.version.empty()) {
                active.insert(meta.id + "\x1f" + meta.version);
            }
        }
        const std::wstring chain_path =
            SchemeChainPath(resources_dir, data_dir, scheme.id);
        ChainDoc doc;
        if (!chain_path.empty() && ReadChainFile(chain_path, &doc, nullptr)) {
            for (const auto& p : doc.plugins) {
                if (!p.id.empty() && !p.version.empty()) {
                    active.insert(p.id + "\x1f" + p.version);
                }
            }
            for (const auto& p : doc.disabled) {
                if (!p.id.empty() && !p.version.empty()) {
                    active.insert(p.id + "\x1f" + p.version);
                }
            }
        }
    }
    if (active.empty()) return;

    WIN32_FIND_DATAW id_fd{};
    HANDLE h_id = FindFirstFileW(PathJoin(installed_root, L"*").c_str(), &id_fd);
    if (h_id == INVALID_HANDLE_VALUE) return;
    int pruned = 0;
    do {
        if ((id_fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (id_fd.cFileName[0] == L'.') continue;
        const std::string plugin_id = ToUtf8(id_fd.cFileName);
        const std::wstring plugin_dir = PathJoin(installed_root, id_fd.cFileName);

        WIN32_FIND_DATAW ver_fd{};
        HANDLE h_ver = FindFirstFileW(PathJoin(plugin_dir, L"*").c_str(), &ver_fd);
        if (h_ver == INVALID_HANDLE_VALUE) continue;
        do {
            if (ver_fd.cFileName[0] == L'.') continue;
            const std::wstring entry_name(ver_fd.cFileName);
            const std::wstring full_entry = PathJoin(plugin_dir, entry_name);
            if ((ver_fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                const std::string key = plugin_id + "\x1f" + ToUtf8(entry_name);
                if (active.count(key) == 0) {
                    if (DeleteDirectory(full_entry)) ++pruned;
                    DeleteFileW((full_entry + L".codehash").c_str());
                }
            } else if (entry_name.size() > 9 &&
                       entry_name.compare(entry_name.size() - 9, 9,
                                          L".codehash") == 0) {
                const std::wstring ver_stem =
                    entry_name.substr(0, entry_name.size() - 9);
                const std::string key = plugin_id + "\x1f" + ToUtf8(ver_stem);
                if (active.count(key) == 0) {
                    DeleteFileW(full_entry.c_str());
                }
            }
        } while (FindNextFileW(h_ver, &ver_fd));
        FindClose(h_ver);
    } while (FindNextFileW(h_id, &id_fd));
    FindClose(h_id);
    if (pruned > 0) {
        WriteLog(LogLevel::Info, "plugins",
                 "pruned " + std::to_string(pruned) +
                     " obsolete cached plugin version(s)");
    }
}
// pime-core stores paths as narrow strings and hands them to
// std::filesystem, which interprets narrow strings in the ANSI code page.
// ASCII paths round-trip unchanged; anything else is passed as an 8.3 path.
std::string CorePath(const std::wstring& path) {
    bool ascii = true;
    for (wchar_t ch : path) {
        if (ch > 0x7F) {
            ascii = false;
            break;
        }
    }
    if (ascii) return ToUtf8(path);

    wchar_t short_path[MAX_PATH * 2] = {};
    if (GetShortPathNameW(path.c_str(), short_path,
                          static_cast<DWORD>(sizeof(short_path) /
                                             sizeof(short_path[0]))) != 0) {
        bool short_ascii = true;
        for (const wchar_t* p = short_path; *p; ++p) {
            if (*p > 0x7F) {
                short_ascii = false;
                break;
            }
        }
        if (short_ascii) return ToUtf8(short_path);
    }
    return ToUtf8(path);
}

// The settings store the active scheme as "<id>.cbor"; the chain itself lives
// inside the scheme package (or a user edit in the data directory).
std::string ChainStem(const std::string& chain) {
    std::string stem = chain;
    if (stem.size() > 5 && stem.compare(stem.size() - 5, 5, ".cbor") == 0) {
        stem.resize(stem.size() - 5);
    }
    return stem;
}

pime_status SinkComposition(void* ud, const pime_composition* value);
pime_status SinkCommit(void* ud, const pime_text* value);
pime_status SinkShowCandidates(void* ud, const pime_candidate_list* value);
pime_status SinkHideCandidates(void* ud);
pime_status SinkStrip(void* ud, const pime_text* value);
pime_status SinkAudioOut(void*, const pime_audio_frame*) { return PIME_OK; }
pime_status SinkBeep(void* ud);
pime_status SinkClearInk(void*) { return PIME_OK; }
pime_status SinkNotify(void* ud, pime_status code);
void SinkLog(void* ud, const pime_log_record* record);
void SinkWake(void* ud);

struct Session {
    SessionId id = 0;
    pime_session* session = nullptr;
    HWND notify = nullptr;
    bool focused = false;
    bool browsing = false;  // true once the user pages; drives the full budget
    std::wstring app;
    uint32_t field_type = PIME_FIELD_TEXT;
    uint32_t host_caps = 0;
    std::vector<UiCommand> pending;
};

}  // namespace

struct CoreEngine::Impl {
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::shared_ptr<std::function<void()>>> tasks;
    std::shared_ptr<std::function<void()>> current;
    std::thread worker;
    bool running = false;
    bool stopping = false;
    bool ready = false;

    std::mutex start_mutex;
    int start_state = 0;  // 0 idle, 1 starting, 2 finished

    EngineConfig config;
    pime_core* core = nullptr;
    uint64_t generation = 0;
    // Bytes of the active chain file, so a settings reload can tell a real
    // edit from a no-op without rebuilding the generation.
    std::vector<uint8_t> active_chain_bytes;
    // Effective values owned by the plugins (read from the active generation).
    uint32_t page_size = 5;
    bool default_chinese = true;
    bool remember_app_mode = true;
    bool space_selects = true;
    bool number_selects = true;
    bool inline_digits = false;
    bool minus_equal_paging = true;
    int mode_toggle_key = 0;
    int enter_action = 0;
    SessionId next_session = 1;
    std::unordered_map<SessionId, std::unique_ptr<Session>> sessions;
    Session* active = nullptr;

    std::vector<UiCommand> capture;
    bool capturing = false;
    uint64_t last_flush = 0;

    // ---- worker plumbing -------------------------------------------------
    bool Run(const std::function<void()>& fn) {
        auto task = std::make_shared<std::function<void()>>(fn);
        std::unique_lock<std::mutex> lock(mutex);
        if (!running) return false;
        tasks.push_back(task);
        cv.notify_all();
        cv.wait(lock, [&] { return *task == nullptr; });
        return true;
    }

    void MarkDone(const std::shared_ptr<std::function<void()>>& task) {
        std::lock_guard<std::mutex> lock(mutex);
        *task = nullptr;
        cv.notify_all();
    }

    void WorkerMain() {
        for (;;) {
            std::shared_ptr<std::function<void()>> task;
            bool idle = false;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (tasks.empty()) {
                    if (stopping) return;
                    cv.wait_for(lock, std::chrono::milliseconds(10));
                    if (tasks.empty()) idle = true;
                    else task = tasks.front();
                } else {
                    task = tasks.front();
                }
                if (task) tasks.pop_front();
            }
            if (task) {
                (*task)();
                MarkDone(task);
            }
            if (idle) {
                Pump();
                FlushStore(false);
            }
        }
    }

    // Learning lands in the plugin store; the engine lives for the whole
    // session, so it has to reach disk on its own rather than at shutdown.
    void FlushStore(bool force) {
        if (!core) return;
        const uint64_t now = GetTickCount64();
        if (!force && now - last_flush < 200) return;
        last_flush = now;
        pime_core_store_flush_all(core);
    }

    Session* Find(SessionId id) {
        const auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : it->second.get();
    }

    void Emit(UiCommand command) {
        if (capturing) {
            capture.push_back(std::move(command));
            return;
        }
        if (!active) return;
        active->pending.push_back(std::move(command));
        if (active->notify) {
            PostMessageW(active->notify, kEngineWakeMessage, 0, 0);
        }
    }

    // ---- core lifecycle --------------------------------------------------
    bool LoadPlugins(pime_core* instance, const std::wstring& package_root) {
        const std::wstring pattern = PathJoin(package_root, L"*");
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW(pattern.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            WriteLog(LogLevel::Error, "plugins",
                     "no plugin packages found in " + ToUtf8(package_root));
            return false;
        }
        int loaded = 0;
        int failed = 0;
        do {
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
            if (data.cFileName[0] == L'.') continue;
            const std::wstring package = PathJoin(package_root, data.cFileName);
            const std::string path = CorePath(package);
            const pime_status status = pime_plugin_load(
                instance, path.c_str(), static_cast<uint32_t>(path.size()));
            if (status == PIME_OK) {
                ++loaded;
            } else {
                ++failed;
                WriteLog(LogLevel::Warn, "plugins",
                         ToUtf8(data.cFileName) + ": " +
                             pime_status_string(status));
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
        WriteLog(LogLevel::Info, "plugins",
                 "loaded " + std::to_string(loaded) + ", skipped " +
                     std::to_string(failed));
        return loaded > 0;
    }

    // A scheme package carries the plugins its chain references. Loading is
    // idempotent in core (same id/version/code hash returns OK), so switching
    // schemes can load the new package without unloading the previous one.
    void LoadSchemePlugins(const std::string& chain) {
        for (const std::wstring& dir :
             SchemePluginDirs(config.resources_dir, config.data_dir,
                              ChainStem(chain))) {
            LoadPlugins(core, dir);
        }
    }

    bool ActivateChain(pime_core* instance, const std::string& chain,
                       uint64_t* out_generation) {
        LoadSchemePlugins(chain);
        std::vector<uint8_t> bytes;
        const std::string stem = ChainStem(chain);
        const std::wstring path =
            SchemeChainPath(config.resources_dir, config.data_dir, stem);
        const std::wstring shipped =
            SchemeChainPath(config.resources_dir, L"", stem);
        if (path.empty() || !ReadFileBytes(path, &bytes)) {
            WriteLog(LogLevel::Error, "chain",
                     "cannot read scheme " + stem);
            return false;
        }
        // Reconcile user custom.cbor overlay with upgraded bundled scheme plugin
        // versions while preserving user settings and enabled/disabled choices.
        if (!shipped.empty() && shipped != path) {
            ChainDoc user_doc, shipped_doc;
            if (ReadChainFile(path, &user_doc, nullptr) &&
                ReadChainFile(shipped, &shipped_doc, nullptr)) {
                auto parse_ver = [](const std::string& v) {
                    std::vector<long> out;
                    size_t s = 0;
                    while (s <= v.size()) {
                        size_t d = v.find('.', s);
                        if (d == std::string::npos) d = v.size();
                        out.push_back(std::strtol(v.substr(s, d - s).c_str(), nullptr, 10));
                        s = d + 1;
                    }
                    return out;
                };
                auto newer_ver = [&](const std::string& a, const std::string& b) {
                    if (a.empty() || a == b) return false;
                    if (b.empty()) return true;
                    const auto pa = parse_ver(a);
                    const auto pb = parse_ver(b);
                    return std::lexicographical_compare(pb.begin(), pb.end(),
                                                        pa.begin(), pa.end());
                };
                std::unordered_map<std::string, std::string> shipped_vers;
                std::unordered_map<std::string, const ChainPlugin*> shipped_map;
                for (const auto& sp : shipped_doc.plugins) {
                    shipped_vers[sp.id] = sp.version;
                    shipped_map[sp.id] = &sp;
                }
                bool has_shipped_neural = shipped_vers.count("pime-neural-context") != 0;
                bool user_has_neural = false;
                for (const auto& up : user_doc.plugins) {
                    if (up.id == "pime-neural-context") user_has_neural = true;
                }
                for (const auto& dp : user_doc.disabled) {
                    if (dp.id == "pime-neural-context") user_has_neural = true;
                }
                if (has_shipped_neural && !user_has_neural) {
                    // Major architecture migration (legacy V3 custom.cbor -> V4): archive stale overlay
                    const std::wstring archived = path + L".stale";
                    MoveFileExW(path.c_str(), archived.c_str(), MOVEFILE_REPLACE_EXISTING);
                    ReadFileBytes(shipped, &bytes);
                } else {
                    bool upgraded = false;
                    auto merge_new_settings = [&](ChainPlugin& target,
                                                  const ChainPlugin& src) {
                        for (const auto& ss : src.settings) {
                            bool exists = false;
                            for (const auto& us : target.settings) {
                                if (us.key == ss.key) {
                                    exists = true;
                                    break;
                                }
                            }
                            if (!exists) {
                                target.settings.push_back(ss);
                                upgraded = true;
                            }
                        }
                        if (src.after_set &&
                            (!target.after_set || target.after != src.after)) {
                            target.after_set = true;
                            target.after = src.after;
                            upgraded = true;
                        }
                    };
                    for (auto& up : user_doc.plugins) {
                        auto it = shipped_vers.find(up.id);
                        if (it != shipped_vers.end() && newer_ver(it->second, up.version)) {
                            if (up.id == "pime-keymap-default" &&
                                newer_ver("1.5.1", up.version)) {
                                for (auto& us : up.settings) {
                                    if (us.key == "inline_digits" &&
                                        us.value.kind == ChainValue::Kind::Bool &&
                                        us.value.boolean) {
                                        us.value.boolean = false;
                                    }
                                }
                            }
                            up.version = it->second;
                            upgraded = true;
                        }
                        auto sit = shipped_map.find(up.id);
                        if (sit != shipped_map.end()) {
                            merge_new_settings(up, *sit->second);
                        }
                    }
                    for (auto& dp : user_doc.disabled) {
                        auto it = shipped_vers.find(dp.id);
                        if (it != shipped_vers.end() && newer_ver(it->second, dp.version)) {
                            dp.version = it->second;
                            upgraded = true;
                        }
                        auto sit = shipped_map.find(dp.id);
                        if (sit != shipped_map.end()) {
                            merge_new_settings(dp, *sit->second);
                        }
                    }
                    int s_punct = -1, s_parse = -1;
                    for (size_t i = 0; i < shipped_doc.plugins.size(); ++i) {
                        if (shipped_doc.plugins[i].id == "pime-punctuation-zh")
                            s_punct = static_cast<int>(i);
                        if (shipped_doc.plugins[i].id == "pime-pinyin-parse")
                            s_parse = static_cast<int>(i);
                    }
                    if (s_punct >= 0 && s_parse >= 0 && s_punct < s_parse) {
                        int u_punct = -1, u_parse = -1;
                        for (size_t i = 0; i < user_doc.plugins.size(); ++i) {
                            if (user_doc.plugins[i].id == "pime-punctuation-zh")
                                u_punct = static_cast<int>(i);
                            if (user_doc.plugins[i].id == "pime-pinyin-parse")
                                u_parse = static_cast<int>(i);
                        }
                        if (u_punct >= 0 && u_parse >= 0 && u_parse < u_punct) {
                            ChainPlugin moved = std::move(user_doc.plugins[u_punct]);
                            user_doc.plugins.erase(user_doc.plugins.begin() + u_punct);
                            user_doc.plugins.insert(user_doc.plugins.begin() + u_parse,
                                                    std::move(moved));
                            upgraded = true;
                        }
                    }
                    if (upgraded && WriteChainFile(path, user_doc, nullptr)) {
                        ReadFileBytes(path, &bytes);
                        WriteLog(LogLevel::Info, "chain",
                                 "auto-upgraded pinned plugin versions in custom.cbor for " + stem);
                    }
                }
            }
        }
        uint64_t built = 0;
        pime_status status = pime_generation_build(
            instance, bytes.data(), static_cast<uint32_t>(bytes.size()), &built);
        if (status != PIME_OK) {
            const std::wstring shipped_fallback = SchemeChainPath(
                config.resources_dir, L"", ChainStem(chain));
            std::vector<uint8_t> fallback_bytes;
            if (!shipped_fallback.empty() && shipped_fallback != path &&
                ReadFileBytes(shipped_fallback, &fallback_bytes)) {
                // Non-destructive custom.cbor repair: preserve user plugin
                // settings and disabled choices onto the shipped topology
                // instead of wiping custom.cbor on transient version changes!
                ChainDoc user_doc, shipped_doc;
                bool repaired_in_place = false;
                if (ReadChainFile(path, &user_doc, nullptr) &&
                    ReadChainFile(shipped_fallback, &shipped_doc, nullptr)) {
                    CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE);
                    std::unordered_map<std::string, const ChainPlugin*> u_active;
                    std::unordered_map<std::string, const ChainPlugin*> u_disabled;
                    for (const auto& up : user_doc.plugins) u_active[up.id] = &up;
                    for (const auto& dp : user_doc.disabled) u_disabled[dp.id] = &dp;

                    ChainDoc merged;
                    merged.base = shipped_doc.base.empty() ? stem : shipped_doc.base;
                    for (ChainPlugin sp : shipped_doc.plugins) {
                        const ChainPlugin* src_u = nullptr;
                        bool was_disabled = false;
                        if (auto dit = u_disabled.find(sp.id); dit != u_disabled.end()) {
                            src_u = dit->second;
                            was_disabled = true;
                        } else if (auto ait = u_active.find(sp.id); ait != u_active.end()) {
                            src_u = ait->second;
                        }
                        if (src_u) {
                            for (const auto& us : src_u->settings) {
                                bool matched = false;
                                for (auto& ss : sp.settings) {
                                    if (ss.key == us.key) {
                                        ss.value = us.value;
                                        matched = true;
                                        break;
                                    }
                                }
                                if (!matched) sp.settings.push_back(us);
                            }
                        }
                        if (was_disabled) merged.disabled.push_back(std::move(sp));
                        else merged.plugins.push_back(std::move(sp));
                    }
                    std::vector<uint8_t> merged_bytes;
                    if (WriteChainFile(path, merged, nullptr) &&
                        ReadFileBytes(path, &merged_bytes)) {
                        built = 0;
                        status = pime_generation_build(
                            instance, merged_bytes.data(),
                            static_cast<uint32_t>(merged_bytes.size()), &built);
                        if (status == PIME_OK) {
                            bytes = std::move(merged_bytes);
                            repaired_in_place = true;
                            WriteLog(LogLevel::Info, "chain",
                                     "non-destructively repaired custom.cbor for " +
                                         chain);
                        }
                    }
                }
                if (!repaired_in_place) {
                    WriteLog(LogLevel::Warn, "chain",
                             "corrupt user chain for " + chain + " (" +
                                 pime_status_string(status) +
                                 "), falling back to shipped scheme");
                    CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE);
                    bytes = std::move(fallback_bytes);
                    built = 0;
                    status = pime_generation_build(
                        instance, bytes.data(),
                        static_cast<uint32_t>(bytes.size()), &built);
                }
            }
        }
        if (status != PIME_OK) {
            WriteLog(LogLevel::Error, "chain",
                     "build " + chain + ": " + pime_status_string(status));
            return false;
        }
        status = pime_generation_activate(instance, built);
        if (status != PIME_OK) {
            WriteLog(LogLevel::Error, "chain",
                     "activate " + chain + ": " + pime_status_string(status));
            pime_generation_retire(instance, built);
            return false;
        }
        *out_generation = built;
        active_chain_bytes = std::move(bytes);
        RefreshChainSettings();
        config.page_size = page_size;
        WriteLog(LogLevel::Info, "chain",
                 "active generation " + std::to_string(built) + " from " + chain);
        return true;
    }

    // page_size and default_mode are declared by the plugins, so the host asks
    // the active generation instead of keeping its own registry copies.
    void RefreshChainSettings() {
        auto read_bool = [&](const char* owner, const char* key, bool fallback) {
            pime_setting_value val{};
            val.size = sizeof(val);
            val.version = PIME_ABI_MAJOR;
            int has = 0;
            if (pime_core_setting_value_get(
                    core, owner, static_cast<uint32_t>(std::strlen(owner)),
                    key, static_cast<uint32_t>(std::strlen(key)), &val,
                    &has) == PIME_OK &&
                has && val.type == PIME_SETTING_BOOL) {
                return val.boolean != 0;
            }
            return fallback;
        };
        const char* format = "pime-candidates-format";
        const char* page_key = "page_size";
        uint64_t value = 0;
        int found = 0;
        if (pime_core_setting_uint(
                core, format, static_cast<uint32_t>(std::strlen(format)),
                page_key, static_cast<uint32_t>(std::strlen(page_key)), &value,
                &found) == PIME_OK &&
            found && value > 0) {
            page_size = static_cast<uint32_t>(value);
        } else {
            page_size = 5;
        }
        char text[32] = {};
        uint32_t len = 0;
        found = 0;
        enter_action = 0;
        if (pime_core_setting_text(
                core, format, static_cast<uint32_t>(std::strlen(format)),
                "enter_action", 12, text, sizeof(text), &len, &found) ==
                PIME_OK &&
            found) {
            const std::string v(text, len);
            if (v == "candidate") enter_action = 1;
            else if (v == "clear") enter_action = 2;
        }
        const char* mode = "pime-app-mode";
        const char* mode_key = "default_mode";
        found = 0;
        if (pime_core_setting_text(
                core, mode, static_cast<uint32_t>(std::strlen(mode)), mode_key,
                static_cast<uint32_t>(std::strlen(mode_key)), text,
                sizeof(text), &len, &found) == PIME_OK &&
            found) {
            default_chinese = !(len == 2 && text[0] == 'e' && text[1] == 'n');
        } else {
            default_chinese = true;
        }
        remember_app_mode = read_bool(mode, "remember", true);

        const char* keymap = "pime-keymap-default";
        space_selects = read_bool(keymap, "space_selects_candidate", true);
        number_selects = read_bool(keymap, "number_selects_candidate", true);
        inline_digits = read_bool(keymap, "inline_digits", false);
        minus_equal_paging = read_bool(keymap, "minus_equal_paging", true);
        mode_toggle_key = 0;
        found = 0;
        if (pime_core_setting_text(
                core, keymap, static_cast<uint32_t>(std::strlen(keymap)),
                "mode_toggle_key", 15, text, sizeof(text), &len, &found) ==
                PIME_OK &&
            found) {
            const std::string v(text, len);
            if (v == "left_shift") mode_toggle_key = 1;
            else if (v == "right_shift") mode_toggle_key = 2;
            else if (v == "none") mode_toggle_key = 3;
        }
    }

    bool Initialize() {
        if (!EnsureDirectory(config.data_dir)) {
            WriteLog(LogLevel::Error, "engine", "cannot create data directory");
            return false;
        }
        InitLog(config.data_dir);
        PruneStaleLogs(config.data_dir);
        PruneObsoleteInstalledPlugins(config.resources_dir, config.data_dir);
        WriteLog(LogLevel::Info, "engine",
                 "start resources=" + ToUtf8(config.resources_dir));

        // Out-of-proc IME engine is a background process relative to the host
        // window; opt out of Windows 11 EcoQoS E-core throttling so interactive
        // keystrokes always schedule onto full-speed cores.
        if (GetPriorityClass(GetCurrentProcess()) != HIGH_PRIORITY_CLASS) {
            SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        PROCESS_POWER_THROTTLING_STATE power_throttling{};
        power_throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        power_throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        power_throttling.StateMask = 0;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling,
                              &power_throttling, sizeof(power_throttling));
        THREAD_POWER_THROTTLING_STATE thread_throttling{};
        thread_throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
        thread_throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
        thread_throttling.StateMask = 0;
        SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling,
                             &thread_throttling, sizeof(thread_throttling));

        pime_core_config core_config{};
        core_config.size = sizeof(core_config);
        core_config.version = PIME_ABI_MAJOR;
        const std::string data_dir = CorePath(config.data_dir);
        const std::string plugin_dir = CorePath(PathJoin(config.data_dir, L"plugins"));
        const std::string backend_dir = CorePath(PathJoin(config.resources_dir, L"backends"));
        core_config.data_dir = data_dir.c_str();
        core_config.data_dir_len = static_cast<uint32_t>(data_dir.size());
        core_config.plugin_dir = plugin_dir.c_str();
        core_config.plugin_dir_len = static_cast<uint32_t>(plugin_dir.size());
        core_config.backend_dir = backend_dir.c_str();
        core_config.backend_dir_len = static_cast<uint32_t>(backend_dir.size());
        core_config.log_level = PIME_LOG_INFO;
        core_config.flags = PIME_FLAG_ALLOW_INSECURE;
        core_config.memory_budget_mb = 256;

        // Without a key every store call is denied: no learning, no user
        // dictionary. The vector only has to outlive pime_core_create, which
        // copies it into the core options.
        std::vector<uint8_t> store_key;
        if (LoadOrCreateStoreKey(config.data_dir, &store_key)) {
            core_config.store_key = store_key.data();
            core_config.store_key_len = static_cast<uint32_t>(store_key.size());
        }

        if (!EnsureDirectory(PathJoin(config.data_dir, L"plugins"))) {
            WriteLog(LogLevel::Error, "engine", "cannot create plugin directory");
            return false;
        }

        pime_host_sink sink{};
        sink.size = sizeof(sink);
        sink.version = PIME_ABI_MAJOR;
        sink.set_composition = &SinkComposition;
        sink.commit = &SinkCommit;
        sink.show_candidates = &SinkShowCandidates;
        sink.hide_candidates = &SinkHideCandidates;
        sink.set_strip = &SinkStrip;
        sink.audio_out = &SinkAudioOut;
        sink.beep = &SinkBeep;
        sink.clear_ink = &SinkClearInk;
        sink.notify = &SinkNotify;
        sink.on_log = &SinkLog;
        sink.wake = &SinkWake;

        core = pime_core_create(&core_config, &sink, this);
        if (!core) {
            WriteLog(LogLevel::Error, "engine", "pime_core_create failed");
            return false;
        }

        // Declared capabilities are not granted implicitly; the host decides.
        // Same set as the Android shell so the same plugin packages run.
        static const char* const kCapabilities[] = {
            "input.read",   "workspace",     "output.emit", "asset.read",
            "store.kv",     "time",          "context.read", "surrounding.read",
            "ml.infer",     "audio.capture", "audio.pcm",    "log",
            "thread",       "random",        "net.ws",       "net.wss",
            "compress.gzip", "crypto.*",
        };
        for (const char* capability : kCapabilities) {
            pime_core_permission(core, capability,
                                 static_cast<uint32_t>(std::strlen(capability)), 1);
        }

        if (!ActivateChain(core, config.chain, &generation)) {
            // A scheme the user installed may have been removed; pinyin is
            // always part of the default install, so fall back to it.
            if (config.chain == "pinyin.cbor" ||
                !ActivateChain(core, "pinyin.cbor", &generation)) {
                return false;
            }
            WriteLog(LogLevel::Warn, "chain",
                     "fell back to pinyin from " + config.chain);
            config.chain = "pinyin.cbor";
        }

        uint32_t major = 0, minor = 0, patch = 0;
        pime_core_version(&major, &minor, &patch);
        WriteLog(LogLevel::Info, "engine",
                 "core " + std::to_string(major) + "." + std::to_string(minor) +
                     "." + std::to_string(patch) + " chain " + config.chain);
        return true;
    }

    void Pump() {
        if (!core) return;
        capturing = false;
        pime_core_pump(core);
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            cv.notify_all();
        }
        if (worker.joinable()) worker.join();
        if (core) {
            pime_core_destroy(core);
            core = nullptr;
        }
    }
};

namespace {

UiCommand MakeComposition(const pime_composition* value) {
    UiCommand command;
    command.kind = UiKind::Composition;
    if (value->text && value->text_len) {
        command.text.assign(value->text, value->text_len);
    }
    command.cursor = value->cursor;
    return command;
}

pime_status SinkComposition(void* ud, const pime_composition* value) {
    if (!ud || !value) return PIME_INVALID;
    static_cast<CoreEngine::Impl*>(ud)->Emit(MakeComposition(value));
    return PIME_OK;
}

pime_status SinkCommit(void* ud, const pime_text* value) {
    if (!ud || !value) return PIME_INVALID;
    UiCommand command;
    command.kind = UiKind::Commit;
    if (value->text && value->text_len) {
        command.text.assign(value->text, value->text_len);
    }
    static_cast<CoreEngine::Impl*>(ud)->Emit(std::move(command));
    return PIME_OK;
}

pime_status SinkShowCandidates(void* ud, const pime_candidate_list* value) {
    if (!ud || !value) return PIME_INVALID;
    UiCommand command;
    command.kind = UiKind::Candidates;
    command.candidates.reserve(value->count);
    for (uint32_t i = 0; i < value->count; ++i) {
        const pime_candidate& item = value->items[i];
        UiCandidate candidate;
        if (item.text && item.text_len) candidate.text.assign(item.text, item.text_len);
        if (item.comment && item.comment_len) {
            candidate.comment.assign(item.comment, item.comment_len);
        }
        if (item.label && item.label_len) {
            candidate.label.assign(item.label, item.label_len);
        }
        command.candidates.push_back(std::move(candidate));
    }
    static_cast<CoreEngine::Impl*>(ud)->Emit(std::move(command));
    return PIME_OK;
}

pime_status SinkHideCandidates(void* ud) {
    if (!ud) return PIME_INVALID;
    UiCommand command;
    command.kind = UiKind::HideCandidates;
    static_cast<CoreEngine::Impl*>(ud)->Emit(std::move(command));
    return PIME_OK;
}

// A single key may produce several commits (the core replays Space before a
// mark); the shell applies one textual commit per edit, so fold them in order.
void CollapseCommits(std::vector<UiCommand>* commands) {
    size_t last_comp = static_cast<size_t>(-1);
    for (size_t i = 0; i < commands->size(); ++i) {
        if ((*commands)[i].kind == UiKind::Composition) last_comp = i;
    }
    std::vector<UiCommand> out;
    size_t at = static_cast<size_t>(-1);
    for (size_t i = 0; i < commands->size(); ++i) {
        UiCommand& command = (*commands)[i];
        if (command.kind == UiKind::Composition && i != last_comp) continue;
        if (command.kind == UiKind::Commit) {
            if (at == static_cast<size_t>(-1)) {
                at = out.size();
                out.push_back(std::move(command));
            } else {
                out[at].text += command.text;
            }
        } else {
            out.push_back(std::move(command));
        }
    }
    *commands = std::move(out);
}

pime_status SinkStrip(void* ud, const pime_text* value) {
    if (!ud || !value) return PIME_INVALID;
    UiCommand command;
    command.kind = UiKind::Strip;
    if (value->text && value->text_len) {
        command.text.assign(value->text, value->text_len);
    }
    static_cast<CoreEngine::Impl*>(ud)->Emit(std::move(command));
    return PIME_OK;
}

pime_status SinkBeep(void* ud) {
    if (!ud) return PIME_INVALID;
    UiCommand command;
    command.kind = UiKind::Beep;
    static_cast<CoreEngine::Impl*>(ud)->Emit(std::move(command));
    return PIME_OK;
}

pime_status SinkNotify(void* ud, pime_status code) {
    if (!ud) return PIME_INVALID;
    UiCommand command;
    command.kind = UiKind::Notify;
    command.code = static_cast<int>(code);
    static_cast<CoreEngine::Impl*>(ud)->Emit(std::move(command));
    return PIME_OK;
}

void SinkLog(void* ud, const pime_log_record* record) {
    (void)ud;
    if (!record) return;
    const std::string source =
        record->source ? std::string(record->source, record->source_len) : "core";
    const std::string message =
        record->msg ? std::string(record->msg, record->msg_len) : std::string();
    LogLevel level = LogLevel::Info;
    if (record->level == PIME_LOG_ERROR) level = LogLevel::Error;
    else if (record->level == PIME_LOG_WARN) level = LogLevel::Warn;
    else if (record->level >= PIME_LOG_DEBUG) level = LogLevel::Debug;
    WriteLog(level, source.c_str(), message);
}

void SinkWake(void* ud) {
    auto* self = static_cast<CoreEngine::Impl*>(ud);
    if (!self) return;
    std::lock_guard<std::mutex> lock(self->mutex);
    self->cv.notify_all();
}

}  // namespace

CoreEngine& CoreEngine::Instance() {
    static CoreEngine* engine = new CoreEngine();
    return *engine;
}

CoreEngine::~CoreEngine() = default;

bool CoreEngine::Start(const EngineConfig& config) {
    if (!impl_) {
        static std::mutex init_mutex;
        std::lock_guard<std::mutex> lock(init_mutex);
        if (!impl_) impl_ = new Impl();
    }
    std::lock_guard<std::mutex> start_lock(impl_->start_mutex);
    if (impl_->start_state == 2) return impl_->ready;
    if (impl_->start_state == 1) return false;

    impl_->start_state = 1;
    impl_->config = config;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->running = true;
    }
    impl_->worker = std::thread([this] { impl_->WorkerMain(); });
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    bool ok = false;
    impl_->Run([&] { ok = impl_->Initialize(); });
    impl_->ready = ok;
    impl_->start_state = 2;
    if (!ok) {
        WriteLog(LogLevel::Error, "engine", "startup failed");
    }
    return ok;
}

bool CoreEngine::ready() const {
    return impl_ && impl_->ready;
}

std::wstring CoreEngine::version() const {
    uint32_t major = 0, minor = 0, patch = 0;
    pime_core_version(&major, &minor, &patch);
    return std::to_wstring(major) + L"." + std::to_wstring(minor) + L"." +
           std::to_wstring(patch);
}

std::vector<std::wstring> CoreEngine::chains() const {
    std::vector<std::wstring> names;
    if (!impl_) return names;
    for (const SchemeInfo& scheme :
         ListSchemePackages(impl_->config.resources_dir,
                            impl_->config.data_dir)) {
        names.push_back(ToWide(scheme.id) + L".cbor");
    }
    return names;
}

std::wstring CoreEngine::active_chain() const {
    return impl_ ? ToWide(impl_->config.chain) : std::wstring();
}

SessionId CoreEngine::OpenSession(HWND notify, const std::wstring& app,
                                  uint32_t field_type, uint32_t host_caps,
                                  uint32_t page_size) {
    SessionId id = 0;
    if (!impl_ || !impl_->ready) return 0;
    impl_->Run([&] {
        pime_session_config config{};
        config.size = sizeof(config);
        config.version = PIME_ABI_MAJOR;
        pime_session* session = pime_session_create(impl_->core, &config);
        if (!session) {
            WriteLog(LogLevel::Error, "session", "pime_session_create failed");
            return;
        }

        auto storage = std::make_unique<Session>();
        storage->id = impl_->next_session++;
        storage->session = session;
        storage->notify = notify;
        storage->app = app;
        storage->field_type = field_type;
        storage->host_caps = host_caps;
        id = storage->id;

        const std::string app_utf8 = ToUtf8(app);
        const char locale[] = "zh-CN";
        pime_context context{};
        context.size = sizeof(context);
        context.version = PIME_ABI_MAJOR;
        context.app_id = app_utf8.c_str();
        context.app_id_len = static_cast<uint32_t>(app_utf8.size());
        context.field_type = field_type;
        context.input_type = PIME_INPUT_KEYBOARD;
        context.locale = locale;
        context.locale_len = static_cast<uint32_t>(std::strlen(locale));
        // The engine cuts the visible page by length, so ask the format plugin
        // for the whole batch (the chain still caps it at the per-key
        // candidate budget). The plugin's declared page size is read
        // separately and used as the row's two-character-word reference.
        context.page_size =
            page_size ? page_size : impl_->config.candidate_budget;
        context.host_caps = host_caps;
        context.max_candidates = 0;
        pime_core_context(session, &context);
        pime_core_candidate_budget(session, impl_->config.prefetch_budget);
        impl_->sessions.emplace(id, std::move(storage));
    });
    return id;
}

void CoreEngine::CloseSession(SessionId session) {
    if (!impl_ || !session) return;
    impl_->Run([&] {
        const auto it = impl_->sessions.find(session);
        if (it == impl_->sessions.end()) return;
        if (impl_->active == it->second.get()) impl_->active = nullptr;
        pime_session_destroy(it->second->session);
        impl_->sessions.erase(it);
    });
}

KeyResult CoreEngine::Key(SessionId id, const KeyEvent& event) {
    return Key(id, event, std::string(), std::string());
}

KeyResult CoreEngine::Key(SessionId id, const KeyEvent& event,
                          const std::string& before, const std::string& after,
                          bool literal, int32_t selected_index) {
    KeyResult result;
    if (!impl_ || !impl_->ready) return result;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        if (!before.empty() || !after.empty()) {
            pime_text hint_before{};
            hint_before.size = sizeof(hint_before);
            hint_before.version = PIME_ABI_MAJOR;
            hint_before.text = before.empty() ? nullptr : before.data();
            hint_before.text_len = static_cast<uint32_t>(before.size());
            pime_text hint_after{};
            hint_after.size = sizeof(hint_after);
            hint_after.version = PIME_ABI_MAJOR;
            hint_after.text = after.empty() ? nullptr : after.data();
            hint_after.text_len = static_cast<uint32_t>(after.size());
            pime_core_surrounding_hint(session->session, &hint_before,
                                       &hint_after);
        }
        if (event.keycode == VK_UP || event.keycode == VK_DOWN ||
            event.keycode == VK_PRIOR || event.keycode == VK_NEXT ||
            (event.modifiers == 0 &&
             (event.keycode == VK_OEM_MINUS || event.keycode == VK_OEM_PLUS ||
              event.keycode == VK_SUBTRACT || event.keycode == VK_ADD))) {
            session->browsing = true;
        } else if (event.keycode == VK_BACK ||
                   event.keycode == VK_DELETE ||
                   (event.text.size() == 1 &&
                    ((event.text[0] >= 'a' && event.text[0] <= 'z') ||
                     (event.text[0] >= 'A' && event.text[0] <= 'Z')))) {
            session->browsing = false;
        }
        pime_core_candidate_budget(
            session->session,
            session->browsing ? impl_->config.candidate_budget
                              : impl_->config.prefetch_budget);
        pime_key_event key{};
        key.size = sizeof(key);
        key.version = PIME_ABI_MAJOR;
        key.keycode = event.keycode;
        key.modifiers = event.modifiers;
        key.action = event.action;
        key.text = event.text.empty() ? nullptr : event.text.data();
        key.text_len = static_cast<uint32_t>(event.text.size());
        key.time_ms = GetTickCount64();
        if (literal) key.flags |= PIME_KEY_LITERAL;
        if (selected_index >= 0) {
            key.flags |= PIME_KEY_SELECTED_FLAGS(
                static_cast<uint32_t>(selected_index));
        }

        impl_->capture.clear();
        impl_->capturing = true;
        int handled = 0;
        const pime_status status = pime_core_key(session->session, &key, &handled);
        pime_core_pump(impl_->core);
        impl_->capturing = false;

        result.handled = handled != 0;
        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        CollapseCommits(&result.commands);
        if (status != PIME_OK) {
            WriteLog(LogLevel::Warn, "key",
                     std::string("pime_core_key: ") + pime_status_string(status) +
                         " session=" + std::to_string(id) +
                         " core_session=" +
                         std::to_string(pime_session_id(session->session)));
        }
    });
    return result;
}

KeyResult CoreEngine::Select(SessionId id, uint32_t index) {
    KeyResult result;
    if (!impl_ || !impl_->ready) return result;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        pime_core_candidate_budget(
            session->session,
            session->browsing ? impl_->config.candidate_budget
                              : impl_->config.prefetch_budget);
        pime_candidate_event event{};
        event.size = sizeof(event);
        event.version = PIME_ABI_MAJOR;
        event.index = index;

        impl_->capture.clear();
        impl_->capturing = true;
        const pime_status status = pime_core_candidate(session->session, &event);
        pime_core_pump(impl_->core);
        impl_->capturing = false;

        result.handled = status == PIME_OK;
        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        CollapseCommits(&result.commands);
    });
    return result;
}

KeyResult CoreEngine::CandidateAction(SessionId id,
                                      const std::string& raw_code,
                                      const std::string& word,
                                      const std::string& action) {
    KeyResult result;
    if (!impl_ || !impl_->ready || word.empty()) return result;

    std::string clean_code;
    clean_code.reserve(raw_code.size());
    for (unsigned char ch : raw_code) {
        if (ch >= 'A' && ch <= 'Z') {
            clean_code.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
            clean_code.push_back(static_cast<char>(ch));
        }
    }
    if (clean_code.empty()) return result;

    if (action == "delete") {
        UserDictReply del_reply;
        UserDictDelete(clean_code, word, &del_reply);
    }

    impl_->Run([&] {
        const char* alias = kNeuralDictAlias;
        uint32_t alias_len = kNeuralDictAliasLen;
        ResolveUserDictAlias(impl_->core, &alias, &alias_len);
        const std::string key = MakeUserDictKey(clean_code, word);

        if (action == "pin") {
            const char val[] = "50:pin";
            (void)pime_core_store_set(
                impl_->core, alias, alias_len, key.data(),
                static_cast<uint32_t>(key.size()), val, sizeof(val) - 1);
        } else if (action == "demote") {
            const char val[] = "-1:demote";
            (void)pime_core_store_set(
                impl_->core, alias, alias_len, key.data(),
                static_cast<uint32_t>(key.size()), val, sizeof(val) - 1);
        } else if (action == "delete") {
            int deleted = 0;
            (void)pime_core_store_del(
                impl_->core, alias, alias_len, key.data(),
                static_cast<uint32_t>(key.size()), &deleted);
        } else {
            return;
        }
        BumpNeuralUserDictVersion(impl_->core, alias, alias_len);

        Session* session = impl_->Find(id);
        if (!session) return;
        pime_core_candidate_budget(
            session->session,
            session->browsing ? impl_->config.candidate_budget
                              : impl_->config.prefetch_budget);
        pime_key_event refresh_key{};
        refresh_key.size = sizeof(refresh_key);
        refresh_key.version = PIME_ABI_MAJOR;
        refresh_key.keycode = PIME_KEY_UNKNOWN;
        refresh_key.action = PIME_KEY_DOWN;
        refresh_key.time_ms = GetTickCount64();

        impl_->capture.clear();
        impl_->capturing = true;
        int handled = 0;
        (void)pime_core_key(session->session, &refresh_key, &handled);
        pime_core_pump(impl_->core);
        impl_->capturing = false;

        result.handled = true;
        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        CollapseCommits(&result.commands);
    });
    return result;
}

KeyResult CoreEngine::Clipboard(SessionId id, uint32_t action,
                                const std::string& text) {
    KeyResult result;
    if (!impl_ || !impl_->ready) return result;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        pime_text content{};
        content.size = sizeof(content);
        content.version = PIME_ABI_MAJOR;
        content.text = text.empty() ? nullptr : text.data();
        content.text_len = static_cast<uint32_t>(text.size());

        impl_->capture.clear();
        impl_->capturing = true;
        const pime_status status =
            pime_core_clipboard(session->session, action, &content);
        pime_core_pump(impl_->core);
        impl_->capturing = false;

        result.handled = status == PIME_OK;
        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        if (status != PIME_OK) {
            WriteLog(LogLevel::Warn, "clipboard",
                     std::string("pime_core_clipboard: ") +
                         pime_status_string(status));
        }
    });
    return result;
}

KeyResult CoreEngine::ClipboardAction(SessionId id, uint32_t action,
                                      uint32_t index, uint32_t filter) {
    KeyResult result;
    if (!impl_ || !impl_->ready) return result;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        impl_->capture.clear();
        impl_->capturing = true;
        const pime_status status = pime_core_clipboard_action(
            session->session, action, index, filter);
        pime_core_pump(impl_->core);
        impl_->capturing = false;

        result.handled = status == PIME_OK;
        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        if (status != PIME_OK) {
            WriteLog(LogLevel::Warn, "clipboard",
                     std::string("pime_core_clipboard_action: ") +
                         pime_status_string(status));
        }
    });
    return result;
}

KeyResult CoreEngine::Surrounding(SessionId id, const std::string& before,
                                  const std::string& after) {
    KeyResult result;
    if (!impl_ || !impl_->ready) return result;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        pime_text before_text{};
        before_text.size = sizeof(before_text);
        before_text.version = PIME_ABI_MAJOR;
        before_text.text = before.empty() ? nullptr : before.data();
        before_text.text_len = static_cast<uint32_t>(before.size());
        pime_text after_text{};
        after_text.size = sizeof(after_text);
        after_text.version = PIME_ABI_MAJOR;
        after_text.text = after.empty() ? nullptr : after.data();
        after_text.text_len = static_cast<uint32_t>(after.size());

        impl_->capture.clear();
        impl_->capturing = true;
        const pime_status status =
            pime_core_surrounding(session->session, &before_text, &after_text);
        pime_core_pump(impl_->core);
        impl_->capturing = false;

        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        if (status != PIME_OK) {
            WriteLog(LogLevel::Warn, "surrounding",
                     std::string("pime_core_surrounding: ") + pime_status_string(status));
            return;
        }
        // A surrounding refresh only describes the caret's left context, so a
        // strip that survives it would be stale (the text it was predicted
        // from is gone). Predict plugins that have nothing to offer emit no
        // command at all, so drop the strip here instead.
        bool strip_command = false;
        for (const UiCommand& command : result.commands) {
            if (command.kind == UiKind::Candidates ||
                command.kind == UiKind::HideCandidates) {
                strip_command = true;
                break;
            }
        }
        if (!strip_command) {
            UiCommand hide;
            hide.kind = UiKind::HideCandidates;
            result.commands.push_back(std::move(hide));
        }
    });
    return result;
}

void CoreEngine::SetSurroundingHint(SessionId id, const std::string& before,
                                    const std::string& after) {
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        pime_text before_text{};
        before_text.size = sizeof(before_text);
        before_text.version = PIME_ABI_MAJOR;
        before_text.text = before.empty() ? nullptr : before.data();
        before_text.text_len = static_cast<uint32_t>(before.size());
        pime_text after_text{};
        after_text.size = sizeof(after_text);
        after_text.version = PIME_ABI_MAJOR;
        after_text.text = after.empty() ? nullptr : after.data();
        after_text.text_len = static_cast<uint32_t>(after.size());
        pime_core_surrounding_hint(session->session, &before_text, &after_text);
    });
}

KeyResult CoreEngine::Focus(SessionId id, bool focused) {
    KeyResult result;
    if (!impl_ || !impl_->ready) return result;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        session->focused = focused;
        if (focused) impl_->active = session;
        else if (impl_->active == session) impl_->active = nullptr;
        impl_->capture.clear();
        impl_->capturing = true;
        const pime_status status = pime_core_focus(session->session,
                                                   focused ? 1 : 0);
        impl_->capturing = false;
        result.handled = status == PIME_OK;
        result.commands = std::move(impl_->capture);
        impl_->capture.clear();
        CollapseCommits(&result.commands);
    });
    return result;
}

void CoreEngine::Reset(SessionId id) {
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        session->pending.clear();
        pime_core_reset(session->session);
    });
}

void CoreEngine::UpdateContext(SessionId id, const std::wstring& app,
                               uint32_t field_type, uint32_t host_caps) {
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        session->app = app;
        session->field_type = field_type;
        session->host_caps = host_caps;
        const std::string app_utf8 = ToUtf8(app);
        const char locale[] = "zh-CN";
        pime_context context{};
        context.size = sizeof(context);
        context.version = PIME_ABI_MAJOR;
        context.app_id = app_utf8.c_str();
        context.app_id_len = static_cast<uint32_t>(app_utf8.size());
        context.field_type = field_type;
        context.input_type = PIME_INPUT_KEYBOARD;
        context.locale = locale;
        context.locale_len = static_cast<uint32_t>(std::strlen(locale));
        // Same as OpenSession: the engine pages by length itself, so the
        // plugin must hand over the whole batch.
        context.page_size = impl_->config.candidate_budget;
        context.host_caps = host_caps;
        context.max_candidates = 0;
        pime_core_context(session->session, &context);
    });
}

bool CoreEngine::TakeAsync(SessionId id, std::vector<UiCommand>* out) {
    if (!impl_ || !impl_->ready) return false;
    bool any = false;
    impl_->Run([&] {
        Session* session = impl_->Find(id);
        if (!session) return;
        any = !session->pending.empty();
        if (any) {
            out->insert(out->end(),
                        std::make_move_iterator(session->pending.begin()),
                        std::make_move_iterator(session->pending.end()));
            session->pending.clear();
        }
    });
    return any;
}

bool CoreEngine::SwitchChain(const std::string& chain) {
    if (!impl_ || !impl_->ready) return false;
    bool ok = false;
    impl_->Run([&] {
        // Compare on the worker: every IPC client reloads settings at once, so
        // a check on the caller's thread would let them all queue a rebuild.
        if (chain == impl_->config.chain) {
            ok = true;
            return;
        }
        uint64_t next = 0;
        if (!impl_->ActivateChain(impl_->core, chain, &next)) return;
        const uint64_t previous = impl_->generation;
        impl_->generation = next;
        impl_->config.chain = chain;
        if (previous) pime_generation_retire(impl_->core, previous);
        ok = true;
    });
    return ok;
}

void CoreEngine::ReloadActiveChain() {
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        std::vector<uint8_t> bytes;
        const std::wstring path = SchemeChainPath(
            impl_->config.resources_dir, impl_->config.data_dir,
            ChainStem(impl_->config.chain));
        if (path.empty() || !ReadFileBytes(path, &bytes)) return;
        if (bytes == impl_->active_chain_bytes) return;
        uint64_t next = 0;
        if (!impl_->ActivateChain(impl_->core, impl_->config.chain, &next))
            return;
        const uint64_t previous = impl_->generation;
        impl_->generation = next;
        if (previous) pime_generation_retire(impl_->core, previous);
    });
}

uint32_t CoreEngine::page_size() const {
    return impl_ ? impl_->page_size : 5;
}

uint32_t CoreEngine::prefetch_budget() const {
    return impl_ ? impl_->config.prefetch_budget : 128;
}

bool CoreEngine::default_chinese() const {
    return impl_ ? impl_->default_chinese : true;
}

bool CoreEngine::remember_app_mode() const {
    return impl_ ? impl_->remember_app_mode : true;
}

bool CoreEngine::space_selects() const {
    return impl_ ? impl_->space_selects : true;
}

bool CoreEngine::number_selects() const {
    return impl_ ? impl_->number_selects : true;
}

bool CoreEngine::inline_digits() const {
    return impl_ ? impl_->inline_digits : false;
}

bool CoreEngine::minus_equal_paging() const {
    return impl_ ? impl_->minus_equal_paging : true;
}

int CoreEngine::mode_toggle_key() const {
    return impl_ ? impl_->mode_toggle_key : 0;
}

int CoreEngine::enter_action() const {
    return impl_ ? impl_->enter_action : 0;
}

bool CoreEngine::SettingUint(const std::string& owner, const std::string& key,
                             uint64_t* out, bool* found) {
    if (!impl_ || !impl_->ready) return false;
    bool ok = false;
    impl_->Run([&] {
        pime_setting_value value{};
        value.size = sizeof(value);
        value.version = PIME_ABI_MAJOR;
        int has = 0;
        const pime_status status = pime_core_setting_value_get(
            impl_->core, owner.data(), static_cast<uint32_t>(owner.size()),
            key.data(), static_cast<uint32_t>(key.size()), &value, &has);
        if (found) *found = status == PIME_OK && has != 0;
        if (status != PIME_OK || !has) return;
        if (value.type == PIME_SETTING_BOOL) {
            if (out) *out = value.boolean ? 1 : 0;
        } else if (value.type == PIME_SETTING_INT) {
            if (out) *out = static_cast<uint64_t>(value.integer);
        } else if (value.type == PIME_SETTING_ENUM && value.text) {
            if (out) *out = 0;  // enum text is handled by SettingText
        } else {
            return;
        }
        ok = true;
    });
    return ok;
}

bool CoreEngine::SettingText(const std::string& owner, const std::string& key,
                             std::string* out, bool* found) {
    if (!impl_ || !impl_->ready) return false;
    bool ok = false;
    impl_->Run([&] {
        pime_setting_value value{};
        value.size = sizeof(value);
        value.version = PIME_ABI_MAJOR;
        int has = 0;
        const pime_status status = pime_core_setting_value_get(
            impl_->core, owner.data(), static_cast<uint32_t>(owner.size()),
            key.data(), static_cast<uint32_t>(key.size()), &value, &has);
        if (found) *found = status == PIME_OK && has != 0;
        if (status != PIME_OK || !has) return;
        if ((value.type == PIME_SETTING_ENUM || value.type == PIME_SETTING_STRING ||
             value.type == PIME_SETTING_SECRET) && value.text) {
            if (out) out->assign(value.text, value.text_len);
            ok = true;
        }
    });
    return ok;
}

bool CoreEngine::StoreGet(const std::string& alias, const std::string& key,
                          std::string* out) {
    if (!impl_ || !impl_->ready) return false;
    bool ok = false;
    impl_->Run([&] {
        std::vector<std::pair<std::string, std::string>> entries;
        const pime_status status = pime_core_store_scan(
            impl_->core, alias.data(), static_cast<uint32_t>(alias.size()),
            key.data(), static_cast<uint32_t>(key.size()), 0,
            &CollectStoreEntry, &entries);
        if (status != PIME_OK) return;
        for (const auto& entry : entries) {
            if (entry.first != key) continue;
            if (out) *out = entry.second;
            ok = true;
            return;
        }
    });
    return ok;
}

bool CoreEngine::StoreSet(const std::string& alias, const std::string& key,
                          const std::string& value) {
    if (!impl_ || !impl_->ready) return false;
    bool ok = false;
    impl_->Run([&] {
        const pime_status status = pime_core_store_set(
            impl_->core, alias.data(), static_cast<uint32_t>(alias.size()),
            key.data(), static_cast<uint32_t>(key.size()), value.data(),
            static_cast<uint32_t>(value.size()));
        const pime_status flushed = pime_core_store_flush(
            impl_->core, alias.data(), static_cast<uint32_t>(alias.size()));
        ok = status == PIME_OK && flushed == PIME_OK;
    });
    return ok;
}

void CoreEngine::FlushStore() {
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] { impl_->FlushStore(true); });
}

void CoreEngine::UserDictList(uint32_t offset, uint32_t limit,
                              UserDictReply* out) {
    out->status = PIME_CLOSED;
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        const char* alias = kUserDictAlias;
        uint32_t alias_len = kUserDictAliasLen;
        ResolveUserDictAlias(impl_->core, &alias, &alias_len);
        std::vector<std::pair<std::string, std::string>> entries;
        out->status = pime_core_store_scan(
            impl_->core, alias, alias_len, kUserDictPrefix,
            kUserDictPrefixLen, 0, &CollectStoreEntry, &entries);
        out->words.clear();
        if (out->status != PIME_OK) return;

        std::vector<UserWord> words;
        words.reserve(entries.size());
        for (const auto& entry : entries) {
            UserWord word;
            if (!ParseUserDictKey(entry.first, &word.code, &word.word)) continue;
            word.weight = DecodeUserDictValue(entry.second);
            words.push_back(std::move(word));
        }
        out->total = static_cast<uint32_t>(words.size());

        std::sort(words.begin(), words.end(),
                  [](const UserWord& a, const UserWord& b) {
                      if (a.weight != b.weight) return a.weight > b.weight;
                      if (a.word != b.word) return a.word < b.word;
                      return a.code < b.code;
                  });
        if (offset >= words.size()) return;
        const size_t end =
            limit == 0 ? words.size()
                       : std::min(words.size(), static_cast<size_t>(offset) + limit);
        out->words.assign(std::make_move_iterator(words.begin() + offset),
                          std::make_move_iterator(words.begin() + end));
    });
}

void CoreEngine::UserDictSet(const std::vector<UserWord>& words,
                             UserDictReply* out) {
    out->status = PIME_CLOSED;
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        const char* alias = kUserDictAlias;
        uint32_t alias_len = kUserDictAliasLen;
        ResolveUserDictAlias(impl_->core, &alias, &alias_len);
        pime_status first = PIME_OK;
        for (const UserWord& word : words) {
            const std::string key = MakeUserDictKey(word.code, word.word);
            const std::string value = EncodeUserDictValue(word.weight);
            const pime_status status = pime_core_store_set(
                impl_->core, alias, alias_len, key.data(),
                static_cast<uint32_t>(key.size()), value.data(),
                static_cast<uint32_t>(value.size()));
            if (status != PIME_OK && first == PIME_OK) first = status;
            if (status == PIME_FULL) break;
        }
        BumpNeuralUserDictVersion(impl_->core, alias, alias_len);
        const pime_status flushed = pime_core_store_flush(
            impl_->core, alias, alias_len);
        out->status = first != PIME_OK ? first : flushed;
    });
}

void CoreEngine::UserDictDelete(const std::string& code,
                                const std::string& word,
                                UserDictReply* out) {
    out->status = PIME_CLOSED;
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        const char* alias = kUserDictAlias;
        uint32_t alias_len = kUserDictAliasLen;
        ResolveUserDictAlias(impl_->core, &alias, &alias_len);
        const std::string key = MakeUserDictKey(code, word);
        int deleted = 0;
        pime_status status = pime_core_store_del(
            impl_->core, alias, alias_len, key.data(),
            static_cast<uint32_t>(key.size()), &deleted);
        if (status != PIME_OK) {
            out->status = status;
            return;
        }
        if (!deleted) {
            out->status = PIME_NOT_FOUND;
            return;
        }
        // The usr/ entry is gone; drop the ranking state that would otherwise
        // keep boosting this word: its per-reading pick and recency stamp, and
        // the cross-word counts/bigrams of the learning plugin. A chain that
        // omits the learning plugin reports NOT_FOUND there, which is not a
        // failure of the usr/ delete, so only real errors propagate.
        pime_status err = PIME_OK;
        auto note = [&](pime_status step) {
            if (step != PIME_OK && step != PIME_NOT_FOUND && err == PIME_OK) {
                err = step;
            }
        };

        note(DeleteStoreWhere(
            impl_->core, alias, alias_len, kLearnedPickPrefix,
            sizeof(kLearnedPickPrefix) - 1,
            [&](const std::string&, const std::string& value) {
                return value == word;
            }));

        const std::string recency = std::string(kLearnedRecencyPrefix) + word;
        int removed = 0;
        note(pime_core_store_del(impl_->core, alias, alias_len,
                                 recency.data(),
                                 static_cast<uint32_t>(recency.size()),
                                 &removed));

        const std::string pair =
            std::string(kLearnPairPrefix) + code + kUserDictSep + word;
        note(pime_core_store_del(impl_->core, kLearnDictAlias,
                                 kLearnDictAliasLen, pair.data(),
                                 static_cast<uint32_t>(pair.size()), &removed));

        const std::string freq = std::string(kLearnWordPrefix) + word;
        note(pime_core_store_del(impl_->core, kLearnDictAlias,
                                 kLearnDictAliasLen, freq.data(),
                                 static_cast<uint32_t>(freq.size()), &removed));

        note(DeleteStoreWhere(
            impl_->core, kLearnDictAlias, kLearnDictAliasLen, kLearnNextPrefix,
            sizeof(kLearnNextPrefix) - 1,
            [&](const std::string& key, const std::string&) {
                const size_t split = key.find(kUserDictSep,
                                              sizeof(kLearnNextPrefix) - 1);
                if (split == std::string::npos) return false;
                const std::string_view first(
                    key.data() + sizeof(kLearnNextPrefix) - 1,
                    split - (sizeof(kLearnNextPrefix) - 1));
                const std::string_view second(key.data() + split + 1,
                                              key.size() - split - 1);
                return first == word || second == word;
            }));

        BumpNeuralUserDictVersion(impl_->core, alias, alias_len);
        note(pime_core_store_flush(impl_->core, alias, alias_len));
        note(pime_core_store_flush(impl_->core, kLearnDictAlias,
                                   kLearnDictAliasLen));
        out->status = err;
    });
}

void CoreEngine::UserDictClear(UserDictReply* out) {
    out->status = PIME_CLOSED;
    if (!impl_ || !impl_->ready) return;
    impl_->Run([&] {
        pime_status status = PIME_OK;
        auto wipe = [&](const char* alias, uint32_t alias_len, const char* prefix,
                        uint32_t prefix_len) {
            const pime_status erased = DeleteStorePrefix(
                impl_->core, alias, alias_len, prefix, prefix_len);
            if (erased != PIME_OK && status == PIME_OK) status = erased;
        };

        // Everything the neural & legacy learning plugins derive from user input.
        wipe(kNeuralDictAlias, kNeuralDictAliasLen, kUserDictPrefix,
             kUserDictPrefixLen);
        int prof_del = 0;
        (void)pime_core_store_del(impl_->core, kNeuralDictAlias, kNeuralDictAliasLen,
                                  "ime_profile_v1", 14, &prof_del);
        BumpNeuralUserDictVersion(impl_->core, kNeuralDictAlias, kNeuralDictAliasLen);

        wipe(kUserDictAlias, kUserDictAliasLen, kUserDictPrefix,
             kUserDictPrefixLen);
        wipe(kUserDictAlias, kUserDictAliasLen, kLearnedPickPrefix,
             sizeof(kLearnedPickPrefix) - 1);
        wipe(kUserDictAlias, kUserDictAliasLen, kLearnedRecencyPrefix,
             sizeof(kLearnedRecencyPrefix) - 1);
        wipe(kLearnDictAlias, kLearnDictAliasLen, kLearnWordPrefix,
             sizeof(kLearnWordPrefix) - 1);
        wipe(kLearnDictAlias, kLearnDictAliasLen, kLearnPairPrefix,
             sizeof(kLearnPairPrefix) - 1);
        wipe(kLearnDictAlias, kLearnDictAliasLen, kLearnNextPrefix,
             sizeof(kLearnNextPrefix) - 1);
        wipe(kLearnDictAlias, kLearnDictAliasLen, kLearnLogPrefix,
             sizeof(kLearnLogPrefix) - 1);

        const pime_status flushed_neural = pime_core_store_flush(
            impl_->core, kNeuralDictAlias, kNeuralDictAliasLen);
        const pime_status flushed_user = pime_core_store_flush(
            impl_->core, kUserDictAlias, kUserDictAliasLen);
        const pime_status flushed_learn = pime_core_store_flush(
            impl_->core, kLearnDictAlias, kLearnDictAliasLen);
        if (status == PIME_OK && flushed_neural != PIME_OK &&
            flushed_neural != PIME_NOT_FOUND) {
            status = flushed_neural;
        }
        if (status == PIME_OK && flushed_user != PIME_OK &&
            flushed_user != PIME_NOT_FOUND) {
            status = flushed_user;
        }
        if (status == PIME_OK && flushed_learn != PIME_OK &&
            flushed_learn != PIME_NOT_FOUND) {
            status = flushed_learn;
        }
        out->status = status;
    });
}

}  // namespace pimewin
