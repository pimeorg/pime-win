// Comprehensive Windows performance benchmark suite for PIME.
//
// Measures end-to-end and subsystem performance across:
//   1. Cold first-install startup (21 plugins + 89.8 MB pdict package scan/install)
//   2. Warm engine startup (21 plugins + generation build/activate)
//   3. First-keystroke cold dictionary & LM initialization
//   4. Short-word & mixed-input typing latency (avg / p95 / throughput)
//   5. Typo & soft-correction typing latency
//   6. Medium (22-key) & Long (51-key) continuous sentence typing latency
//   7. Full-budget (4096-candidate) browsing latency
//   8. Clipboard Lua plugin (80 items add + open + filter + search)
//   9. Named Pipe TSF <-> Engine IPC framing round-trip latency
//  10. Direct2D + DirectWrite + Layered Window (CandidateWindow) frame time
//  11. Native pdict_compiler (50,000 TSV entries -> PDI1 binary dictionary)
//
// Usage: pime_win_bench.exe --res <dist_dir>
#include <windows.h>
#include <dwmapi.h>

#include <pime/pime.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include "common/chain_file.h"
#include "common/ipc.h"
#include "common/pdict_compiler.h"
#include "common/store_key.h"
#include "common/win_util.h"
#include "engine/clipboard_io.h"
#include "ui/candidate_window.h"

namespace {

using namespace pimewin;
using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

double UsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = std::min<size_t>(
        v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())));
    return v[idx];
}

struct TempDir {
    std::wstring path;
    explicit TempDir(const wchar_t* tag) {
        wchar_t base[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, base);
        path = std::wstring(base) + L"pime_bench_" + tag + L"_" +
               std::to_wstring(GetCurrentProcessId()) + L"_" +
               std::to_wstring(GetTickCount64());
        EnsureDirectory(path);
    }
    ~TempDir() { DeleteDirectory(path); }
};

struct BenchSink {
    uint32_t candidate_batches = 0;
    uint32_t last_candidate_count = 0;
    std::string first_candidate;
    std::string last_commit;

    void Reset() {
        candidate_batches = 0;
        last_candidate_count = 0;
        first_candidate.clear();
        last_commit.clear();
    }
};

pime_status OnComp(void*, const pime_composition*) { return PIME_OK; }
pime_status OnCommit(void* ud, const pime_text* v) {
    auto* s = static_cast<BenchSink*>(ud);
    if (s && v && v->text && v->text_len) s->last_commit.assign(v->text, v->text_len);
    return PIME_OK;
}
pime_status OnCands(void* ud, const pime_candidate_list* v) {
    auto* s = static_cast<BenchSink*>(ud);
    if (s && v) {
        ++s->candidate_batches;
        s->last_candidate_count = v->count;
        if (v->count > 0 && v->items[0].text && v->items[0].text_len) {
            s->first_candidate.assign(v->items[0].text, v->items[0].text_len);
        }
    }
    return PIME_OK;
}
pime_status OnHide(void*) { return PIME_OK; }
pime_status OnStrip(void*, const pime_text*) { return PIME_OK; }
pime_status OnAudio(void*, const pime_audio_frame*) { return PIME_OK; }
pime_status OnBeep(void*) { return PIME_OK; }
pime_status OnInk(void*) { return PIME_OK; }
pime_status OnNotify(void*, pime_status) { return PIME_OK; }
void OnLog(void*, const pime_log_record*) {}
void OnWake(void*) {}

pime_core* CreateAndActivateCore(const std::wstring& res_dir,
                                 const std::wstring& data_dir,
                                 BenchSink* sink) {
    EnsureDirectory(data_dir);
    EnsureDirectory(PathJoin(data_dir, L"plugins"));
    std::vector<uint8_t> store_key;
    LoadOrCreateStoreKey(data_dir, &store_key);

    const std::string data_utf8 = ToUtf8(data_dir);
    const std::string plugin_utf8 = ToUtf8(PathJoin(data_dir, L"plugins"));

    pime_core_config cfg{};
    cfg.size = sizeof(cfg);
    cfg.version = PIME_ABI_MAJOR;
    cfg.data_dir = data_utf8.c_str();
    cfg.data_dir_len = static_cast<uint32_t>(data_utf8.size());
    cfg.plugin_dir = plugin_utf8.c_str();
    cfg.plugin_dir_len = static_cast<uint32_t>(plugin_utf8.size());
    cfg.store_key = store_key.data();
    cfg.store_key_len = static_cast<uint32_t>(store_key.size());
    cfg.log_level = PIME_LOG_WARN;
    cfg.flags = PIME_FLAG_ALLOW_INSECURE;
    cfg.memory_budget_mb = 256;

    pime_host_sink hs{};
    hs.size = sizeof(hs);
    hs.version = PIME_ABI_MAJOR;
    hs.set_composition = &OnComp;
    hs.commit = &OnCommit;
    hs.show_candidates = &OnCands;
    hs.hide_candidates = &OnHide;
    hs.set_strip = &OnStrip;
    hs.audio_out = &OnAudio;
    hs.beep = &OnBeep;
    hs.clear_ink = &OnInk;
    hs.notify = &OnNotify;
    hs.on_log = &OnLog;
    hs.wake = &OnWake;

    pime_core* core = pime_core_create(&cfg, &hs, sink);
    if (!core) return nullptr;

    static const char* const kCaps[] = {
        "input.read",   "workspace",     "output.emit", "asset.read",
        "store.kv",     "time",          "context.read", "surrounding.read",
        "audio.capture", "audio.pcm",    "log",         "thread",
        "random",       "net.ws",        "net.wss",     "compress.gzip",
        "crypto.*",
    };
    for (const char* cap : kCaps) {
        pime_core_permission(core, cap, static_cast<uint32_t>(std::strlen(cap)), 1);
    }

    for (const std::wstring& dir : SchemePluginDirs(res_dir, data_dir, "pinyin")) {
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE) continue;
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
            if (fd.cFileName[0] == L'.') continue;
            const std::string pkg = ToUtf8(PathJoin(dir, fd.cFileName));
            pime_status lst = pime_plugin_load(core, pkg.c_str(), static_cast<uint32_t>(pkg.size()));
            if (lst != PIME_OK) {
                std::fprintf(stderr, "plugin_load(%s) -> %d (%s)\n", pkg.c_str(), lst, pime_status_string(lst));
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }

    std::vector<uint8_t> chain_bytes;
    const std::wstring chain_path = SchemeChainPath(res_dir, data_dir, "pinyin");
    if (!ReadFileBytes(chain_path, &chain_bytes)) {
        std::fprintf(stderr, "ReadFileBytes failed: %s\n", ToUtf8(chain_path).c_str());
        pime_core_destroy(core);
        return nullptr;
    }
    uint64_t gen = 0;
    pime_status bst = pime_generation_build(core, chain_bytes.data(),
                              static_cast<uint32_t>(chain_bytes.size()), &gen);
    if (bst != PIME_OK || pime_generation_activate(core, gen) != PIME_OK) {
        std::fprintf(stderr, "generation_build -> %d (%s)\n", bst, pime_status_string(bst));
        pime_core_destroy(core);
        return nullptr;
    }
    return core;
}

pime_session* OpenBenchSession(pime_core* core, uint32_t budget = 64) {
    pime_session_config sc{};
    sc.size = sizeof(sc);
    sc.version = PIME_ABI_MAJOR;
    pime_session* s = pime_session_create(core, &sc);
    if (!s) return nullptr;
    pime_context ctx{};
    ctx.size = sizeof(ctx);
    ctx.version = PIME_ABI_MAJOR;
    ctx.app_id = "notepad.exe";
    ctx.app_id_len = 11;
    ctx.field_type = PIME_FIELD_TEXT;
    ctx.input_type = PIME_INPUT_KEYBOARD;
    ctx.locale = "zh-CN";
    ctx.locale_len = 5;
    ctx.page_size = 64;
    ctx.host_caps = 1u << 4;
    pime_core_context(s, &ctx);
    pime_core_candidate_budget(s, budget);
    return s;
}

void SendCharKey(pime_core* core, pime_session* s, char ch) {
    pime_key_event ev{};
    ev.size = sizeof(ev);
    ev.version = PIME_ABI_MAJOR;
    ev.keycode = (ch == ' ') ? VK_SPACE : static_cast<uint32_t>(static_cast<unsigned char>(ch));
    ev.action = PIME_KEY_DOWN;
    ev.text = &ch;
    ev.text_len = 1;
    ev.time_ms = GetTickCount64();
    int handled = 0;
    pime_core_key(s, &ev, &handled);
    pime_core_pump(core);
}

void BenchIpc() {
    const std::wstring pipe_name =
        L"\\\\.\\pipe\\pime-bench-" + std::to_wstring(GetCurrentProcessId());
    constexpr int kIterations = 2000;

    std::thread server([&] {
        HANDLE pipe = CreateNamedPipeW(
            pipe_name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0,
            nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return;
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ConnectNamedPipe(pipe, &ov) && GetLastError() == ERROR_IO_PENDING) {
            WaitForSingleObject(ov.hEvent, 5000);
        }
        CloseHandle(ov.hEvent);

        std::vector<UiCommand> sample_cmds(2);
        sample_cmds[0].kind = UiKind::Composition;
        sample_cmds[0].text = "nihao";
        sample_cmds[0].cursor = 5;
        sample_cmds[1].kind = UiKind::Candidates;
        for (int i = 0; i < 9; ++i) {
            sample_cmds[1].candidates.push_back(
                {"\xE4\xBD\xA0\xE5\xA5\xBD", "", std::to_string(i + 1)});
        }
        InputState st;
        st.flags = kInputChinese | kInputComposing | kInputCandidates;
        st.claim = 0xFFF;

        Message req;
        while (ReadMessage(pipe, &req)) {
            Message rep;
            rep.kind = MsgKind::KeyReply;
            rep.seq = req.seq;
            rep.session = req.session;
            rep.flags = 1;
            ByteWriter w;
            EncodeCommands(w, sample_cmds);
            EncodeInputState(w, st);
            rep.payload = std::move(w.data());
            if (!WriteMessage(pipe, rep)) break;
        }
        CloseHandle(pipe);
    });

    WaitNamedPipeW(pipe_name.c_str(), 3000);
    HANDLE client = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 50 && client == INVALID_HANDLE_VALUE; ++tries) {
        client = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                             nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (client == INVALID_HANDLE_VALUE) Sleep(10);
    }

    if (client != INVALID_HANDLE_VALUE) {
        ByteWriter req_w;
        req_w.U32('A');
        req_w.U32(0);
        req_w.U32(PIME_KEY_DOWN);
        req_w.Str("a");
        req_w.Str("");
        req_w.Str("");
        const std::string payload = req_w.data();

        // Warmup
        for (int i = 0; i < 50; ++i) {
            Message m{MsgKind::Key, static_cast<uint32_t>(i + 1), 1, 0, payload};
            Message r;
            WriteMessage(client, m);
            ReadMessage(client, &r);
        }

        std::vector<double> rtts;
        rtts.reserve(kIterations);
        const auto t0 = Clock::now();
        for (int i = 0; i < kIterations; ++i) {
            const auto kt0 = Clock::now();
            Message m{MsgKind::Key, static_cast<uint32_t>(i + 100), 1, 0, payload};
            Message r;
            WriteMessage(client, m);
            ReadMessage(client, &r);
            std::vector<UiCommand> cmds;
            InputState st;
            ByteReader br(r.payload.data(), r.payload.size());
            DecodeCommands(br, &cmds);
            DecodeInputState(br, &st);
            rtts.push_back(UsSince(kt0));
        }
        const double total_ms = MsSince(t0);
        std::printf("[BENCH] ipc_named_pipe_2000_rtt    : %8.2f ms total | avg=%6.2f us/rtt | p95=%6.2f us\n",
                    total_ms, (total_ms * 1000.0) / kIterations, Percentile(rtts, 0.95));
        CloseHandle(client);
    }
    server.join();
}

struct DummyUiDelegate final : CandidateWindow::Delegate {
    void OnCandidatePicked(int) override {}
    void OnPageRequested(int) override {}
    void OnModeToggled() override {}
};

void BenchUi() {
    DummyUiDelegate delegate;
    CandidateWindow win;
    if (!win.Create(&delegate)) {
        std::printf("[BENCH] ui_candidate_window        : FAILED to create\n");
        return;
    }
    // Cloak the layered window so DWM never flashes anything on the user's desktop
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(win.hwnd(), DWMWA_CLOAK, &cloak, sizeof(cloak));

    std::vector<CandidateItem> cands(9);
    const wchar_t* sample_words[9] = {
        L"你好", L"拟好", L"霓虹", L"年号", L"你", L"泥", L"逆", L"腻", L"妮"};
    for (int i = 0; i < 9; ++i) {
        cands[i].label = std::to_wstring(i + 1);
        cands[i].text = sample_words[i];
        if (i == 0) cands[i].comment = L"常用";
    }
    RECT caret{200, 200, 202, 224};

    // Warmup
    for (int i = 0; i < 10; ++i) {
        win.ShowCandidates(cands, 0, false, true, caret, i % 9);
    }

    constexpr int kCandFrames = 300;
    const auto t_cand = Clock::now();
    for (int i = 0; i < kCandFrames; ++i) {
        win.SetStyle((i & 1) != 0, 15);
        win.ShowCandidates(cands, 0, i > 150, true, caret, i % 9);
    }
    const double cand_ms = MsSince(t_cand);
    std::printf("[BENCH] ui_d2d_candidates_300f     : %8.2f ms total | avg=%6.2f us/frame\n",
                cand_ms, (cand_ms * 1000.0) / kCandFrames);

    // Clipboard panel frames
    std::vector<CandidateItem> clips(24);
    for (int i = 0; i < 24; ++i) {
        clips[i].text = L"这是一段用于测试剪贴板面板 Direct2D 渲染帧率的示例文本 #" + std::to_wstring(i + 1);
        clips[i].comment = (i % 3 == 0) ? L"代码" : ((i % 3 == 1) ? L"链接" : L"");
        clips[i].clip_entry = true;
        clips[i].clip.id = L"id-" + std::to_wstring(i);
        clips[i].clip.kind = L"text";
        clips[i].clip.app = L"Code.exe";
        clips[i].clip.bytes = 128 + i * 17;
        clips[i].clip.time_ms = 1760000000000ull;
        clips[i].clip.pinned = (i < 2);
    }
    const int tab_counts[kClipTabCount] = {24, 12, 4, 0, 6, 0, 2, 68};
    constexpr int kClipFrames = 150;
    const auto t_clip = Clock::now();
    for (int i = 0; i < kClipFrames; ++i) {
        win.ShowClipboard(clips, tab_counts, (i & 1) ? L"Direct2D" : L"",
                          static_cast<uint32_t>(i % kClipTabCount), i % 6,
                          i % 4, caret, false, false, i % 5, 2);
    }
    const double clip_ms = MsSince(t_clip);
    std::printf("[BENCH] ui_d2d_clipboard_150f      : %8.2f ms total | avg=%6.2f us/frame\n",
                clip_ms, (clip_ms * 1000.0) / kClipFrames);

    win.Hide();
    win.Destroy();
}

void BenchPdictCompiler() {
    TempDir tmp(L"pdict");
    const std::wstring tsv_path = PathJoin(tmp.path, L"bench_50k.dict.yaml");
    const std::wstring out_path = PathJoin(tmp.path, L"bench_50k.pdict");

    static const char* const kSyls[16] = {
        "zhong", "guo", "ren", "gong", "zhi", "neng", "shu", "ru",
        "fa", "xing", "ji", "lian", "meng", "kai", "yuan", "kuai"};
    std::string body = "---\nname: bench_50k\nversion: \"1.0\"\n...\n";
    body.reserve(50000 * 36);
    for (int i = 0; i < 50000; ++i) {
        const char* s1 = kSyls[i & 15];
        const char* s2 = kSyls[(i >> 4) & 15];
        const char* s3 = kSyls[(i >> 8) & 15];
        char line[128];
        const int n = std::snprintf(
            line, sizeof(line), "词条%d\t%s %s %s\t%d\n",
            i, s1, s2, s3, 100 + (i % 10000));
        body.append(line, static_cast<size_t>(n));
    }
    WriteFileBytes(tsv_path, std::vector<uint8_t>(body.begin(), body.end()));

    const auto t0 = Clock::now();
    std::vector<PdictEntry> parsed;
    uint32_t skipped = 0;
    std::string err;
    ParseExternalDictFile(tsv_path, &parsed, &skipped, false, &err);
    const double parse_ms = MsSince(t0);

    const auto t1 = Clock::now();
    PdictCompileOptions opts;
    const auto res = WritePdictFile(parsed, out_path, opts);
    const double write_ms = MsSince(t1);
    std::printf("[BENCH] pdict_compile_50k          : %8.2f ms total (parse=%.2f ms, pack=%.2f ms, entries=%u)\n",
                parse_ms + write_ms, parse_ms, write_ms, res.primary_count);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::wstring res_dir;
    bool skip_51 = false;
    bool only_51 = false;
    bool pdict_only = false;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--res") == 0 && i + 1 < argc) {
            res_dir = argv[++i];
        } else if (wcscmp(argv[i], L"--skip-51") == 0) {
            skip_51 = true;
        } else if (wcscmp(argv[i], L"--only-51") == 0) {
            only_51 = true;
        } else if (wcscmp(argv[i], L"--pdict-only") == 0) {
            pdict_only = true;
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (pdict_only) {
        BenchPdictCompiler();
        return 0;
    }
    if (res_dir.empty()) {
        res_dir = PathJoin(ModuleDirectory(nullptr), L"dist");
    }
    std::printf("=== PIME Windows Whole-Project Performance Benchmark ===\n");
    std::printf("Resources: %s\n\n", ToUtf8(res_dir).c_str());

    TempDir data_dir(L"data");
    BenchSink sink;

    if (only_51) {
        pime_core* core = CreateAndActivateCore(res_dir, data_dir.path, &sink);
        if (!core) return 1;
        pime_session* session = OpenBenchSession(core, 64);
        SendCharKey(core, session, 'n');
        pime_core_reset(session);
        const char* kSent51 = "jianyuechimeiwangliangzhiwenzhequdianziniangqiuciju";
        std::vector<double> sent51_ms;
        const auto t_s51 = Clock::now();
        for (const char* p = kSent51; *p; ++p) {
            const auto kt = Clock::now();
            SendCharKey(core, session, *p);
            sent51_ms.push_back(MsSince(kt));
        }
        const double s51_total = MsSince(t_s51);
        std::printf("[BENCH] sentence_51_keys           : %8.2f ms total | avg=%6.2f ms/key | max=%6.2f ms (top='%s')\n",
                    s51_total, s51_total / static_cast<double>(sent51_ms.size()),
                    Percentile(sent51_ms, 1.0), sink.first_candidate.c_str());
        pime_session_destroy(session);
        pime_core_destroy(core);
        return 0;
    }

    // 1. Cold first-install startup
    const auto t_cold = Clock::now();
    pime_core* cold_core = CreateAndActivateCore(res_dir, data_dir.path, &sink);
    const double cold_ms = MsSince(t_cold);
    if (!cold_core) {
        std::fprintf(stderr, "FATAL: CreateAndActivateCore failed\n");
        return 1;
    }
    std::printf("[BENCH] startup_cold_install       : %8.2f ms\n", cold_ms);
    pime_core_destroy(cold_core);

    // 2. Warm engine startup
    const auto t_warm = Clock::now();
    pime_core* core = CreateAndActivateCore(res_dir, data_dir.path, &sink);
    const double warm_ms = MsSince(t_warm);
    std::printf("[BENCH] startup_warm_engine        : %8.2f ms\n", warm_ms);

    pime_session* session = OpenBenchSession(core, 64);

    // 3. First keystroke (triggers dictionary & LM loads)
    sink.Reset();
    const auto t_first = Clock::now();
    SendCharKey(core, session, 'n');
    const double first_key_ms = MsSince(t_first);
    std::printf("[BENCH] first_key_cold_dict        : %8.2f ms (cands=%u, top='%s')\n",
                first_key_ms, sink.last_candidate_count, sink.first_candidate.c_str());
    pime_core_reset(session);

    // 4. Short-word & mixed-input typing latency
    static const char* const kShortWords[] = {
        "nihao", "zhongguo", "shurufa", "xian", "wsm", "rengongzhineng", "Hello"};
    std::vector<double> short_key_ms;
    const auto t_short = Clock::now();
    for (int round = 0; round < 3; ++round) {
        for (const char* word : kShortWords) {
            for (const char* p = word; *p; ++p) {
                const auto kt = Clock::now();
                SendCharKey(core, session, *p);
                short_key_ms.push_back(MsSince(kt));
            }
            const auto kt = Clock::now();
            SendCharKey(core, session, ' ');
            short_key_ms.push_back(MsSince(kt));
        }
    }
    const double short_total_ms = MsSince(t_short);
    std::printf("[BENCH] typing_short_words (%3zu k) : %8.2f ms total | avg=%6.2f ms/key | p95=%6.2f ms/key\n",
                short_key_ms.size(), short_total_ms,
                short_total_ms / static_cast<double>(short_key_ms.size()),
                Percentile(short_key_ms, 0.95));
    pime_core_reset(session);

    // 5. Typo & soft-correction words
    static const char* const kTypoWords[] = {
        "wishi", "zhogn", "nihhao", "zhonggou", "pengyuo", "dianao"};
    std::vector<double> typo_key_ms;
    const auto t_typo = Clock::now();
    for (int round = 0; round < 2; ++round) {
        for (const char* word : kTypoWords) {
            for (const char* p = word; *p; ++p) {
                const auto kt = Clock::now();
                SendCharKey(core, session, *p);
                typo_key_ms.push_back(MsSince(kt));
            }
            pime_core_reset(session);
        }
    }
    const double typo_total_ms = MsSince(t_typo);
    std::printf("[BENCH] typing_typo_corr   (%3zu k) : %8.2f ms total | avg=%6.2f ms/key | p95=%6.2f ms/key\n",
                typo_key_ms.size(), typo_total_ms,
                typo_total_ms / static_cast<double>(typo_key_ms.size()),
                Percentile(typo_key_ms, 0.95));

    // 6. Medium continuous sentence (22 keys)
    const char* kSent22 = "jianyuechimeiwangliang";
    std::vector<double> sent22_ms;
    const auto t_s22 = Clock::now();
    for (const char* p = kSent22; *p; ++p) {
        const auto kt = Clock::now();
        SendCharKey(core, session, *p);
        sent22_ms.push_back(MsSince(kt));
    }
    const double s22_total = MsSince(t_s22);
    std::printf("[BENCH] sentence_22_keys           : %8.2f ms total | avg=%6.2f ms/key | max=%6.2f ms (top='%s')\n",
                s22_total, s22_total / static_cast<double>(sent22_ms.size()),
                Percentile(sent22_ms, 1.0), sink.first_candidate.c_str());
    pime_core_reset(session);

    // 7. Long continuous sentence (51 keys)
    if (!skip_51) {
        const char* kSent51 = "jianyuechimeiwangliangzhiwenzhequdianziniangqiuciju";
        std::vector<double> sent51_ms;
        const auto t_s51 = Clock::now();
        for (const char* p = kSent51; *p; ++p) {
            const auto kt = Clock::now();
            SendCharKey(core, session, *p);
            sent51_ms.push_back(MsSince(kt));
        }
        const double s51_total = MsSince(t_s51);
        std::printf("[BENCH] sentence_51_keys           : %8.2f ms total | avg=%6.2f ms/key | max=%6.2f ms (top='%s')\n",
                    s51_total, s51_total / static_cast<double>(sent51_ms.size()),
                    Percentile(sent51_ms, 1.0), sink.first_candidate.c_str());
        pime_core_reset(session);
    }

    // 8. Full-budget browsing (4096 candidates)
    pime_core_candidate_budget(session, 4096);
    static const char* const kBrowse[] = {"s", "shi", "yi", "xian"};
    const auto t_browse = Clock::now();
    for (const char* w : kBrowse) {
        for (const char* p = w; *p; ++p) SendCharKey(core, session, *p);
        pime_core_reset(session);
    }
    const double browse_ms = MsSince(t_browse);
    std::printf("[BENCH] full_budget_4096_browse    : %8.2f ms total | avg=%6.2f ms/word\n",
                browse_ms, browse_ms / 4.0);
    pime_core_candidate_budget(session, 64);

    // 9. Clipboard Lua plugin benchmark (80 entries + open + filter + search)
    const auto t_clip_lua = Clock::now();
    for (int i = 0; i < 80; ++i) {
        std::string rec =
            "\x1ePIMECLIP1&op=add&id=rec-" + std::to_string(i) +
            "&kind=text&sub=plain&preview=你好世界_clipboard_item_" +
            std::to_string(i) + "&text=你好世界_clipboard_item_" +
            std::to_string(i) + "&app=Code.exe&time=" +
            std::to_string(1760000000000ull + i) + "&use=1";
        pime_text pt{sizeof(pt), PIME_ABI_MAJOR, rec.data(),
                     static_cast<uint32_t>(rec.size())};
        pime_core_clipboard(session, PIME_CLIPBOARD_UPDATE, &pt);
    }
    pime_text empty_pt{sizeof(empty_pt), PIME_ABI_MAJOR, nullptr, 0};
    pime_core_clipboard(session, PIME_CLIPBOARD_OPEN, &empty_pt);
    for (uint32_t f = 0; f < 5; ++f) {
        pime_core_clipboard_action(session, PIME_CLIPBOARD_FILTER, 0, f);
    }
    pime_core_clipboard_action(session, PIME_CLIPBOARD_FILTER, 0, 0);
    const char* searches[] = {"item_4", "nhsj", "Code"};
    for (const char* q : searches) {
        pime_text qt{sizeof(qt), PIME_ABI_MAJOR, q,
                     static_cast<uint32_t>(std::strlen(q))};
        pime_core_clipboard(session, PIME_CLIPBOARD_SEARCH, &qt);
    }
    pime_core_clipboard(session, PIME_CLIPBOARD_CLOSE, &empty_pt);
    const double clip_lua_ms = MsSince(t_clip_lua);
    std::printf("[BENCH] clipboard_lua_90_ops       : %8.2f ms total\n", clip_lua_ms);

    pime_session_destroy(session);
    pime_core_destroy(core);

    // 10. Named Pipe IPC round-trip benchmark
    BenchIpc();

    // 11. Direct2D + DirectWrite + Layered Window UI rendering benchmark
    BenchUi();

    // 12. Native pdict_compiler 50k entries benchmark
    BenchPdictCompiler();

    std::fflush(stdout);
    return 0;
}
