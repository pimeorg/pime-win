// Automated unit and end-to-end regression tests for pime-win.
//
// Usage: pime_win_tests.exe --res <dist_dir>
#include <windows.h>

#include <pime/core.h>
#include <pime/hal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "app/rime_dict.h"
#include "common/chain_file.h"
#include "common/store_key.h"
#include "common/user_dict_format.h"
#include "common/win_util.h"
#include "engine/core_engine.h"

namespace {

using namespace pimewin;

int g_failed = 0;
int g_passed = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "  FAIL (line %d): %s\n", line, expr);
        ++g_failed;
    }
}

#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

struct TempDir {
    std::wstring path;
    explicit TempDir(const wchar_t* tag) {
        wchar_t base[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, base);
        path = std::wstring(base) + L"pime_win_test_" + tag + L"_" +
               std::to_wstring(GetCurrentProcessId()) + L"_" +
               std::to_wstring(GetTickCount64());
        EnsureDirectory(path);
    }
    ~TempDir() { DeleteDirectory(path); }
};

void RunCase(const char* name, void (*fn)()) {
    const int before = g_failed;
    fn();
    if (g_failed == before) {
        std::printf("[PASS] %s\n", name);
        ++g_passed;
    } else {
        std::printf("[FAIL] %s\n", name);
    }
}

std::wstring g_res_dir;

void TestUserDictFormat() {
    std::string code;
    CHECK(NormalizeUserCode("Ni Hao", &code) && code == "nihao");
    CHECK(NormalizeUserCode("xi'an", &code) && code == "xi'an");
    CHECK(!NormalizeUserCode("", &code));
    CHECK(!NormalizeUserCode("ni123", &code));
    CHECK(!NormalizeUserCode(std::string(kMaxCodeBytes + 1, 'a'), &code));

    std::string err;
    CHECK(ValidateUserWord({"nihao", "\xE4\xBD\xA0\xE5\xA5\xBD", 10}, &err));
    CHECK(!ValidateUserWord({"", "\xE4\xBD\xA0\xE5\xA5\xBD", 10}, &err));
    CHECK(!ValidateUserWord({"nihao", "", 10}, &err));

    const std::string key = MakeUserDictKey("nihao", "\xE4\xBD\xA0\xE5\xA5\xBD");
    std::string parsed_code, parsed_word;
    CHECK(ParseUserDictKey(key, &parsed_code, &parsed_word));
    CHECK(parsed_code == "nihao");
    CHECK(parsed_word == "\xE4\xBD\xA0\xE5\xA5\xBD");
    CHECK(!ParseUserDictKey("pick/nihao", &parsed_code, &parsed_word));

    const std::string val = EncodeUserDictValue(42);
    CHECK(DecodeUserDictValue(val) == 42);
    CHECK(DecodeUserDictValue("123:99") == 123);
    CHECK(DecodeUserDictValue("bad") == 0);

    CHECK(DisplayUserCode("nihao") == "ni hao");
    CHECK(ClampUserWeight(0) == 0);
    CHECK(ClampUserWeight(1) == 1);
    CHECK(ClampUserWeight(kMaxWeight + 500) == kMaxWeight);
}

void TestWinUtilAndStoreKey() {
    const std::string utf8 = "Hello \xE4\xB8\x96\xE7\x95\x8C \xF0\x9F\x98\x80";
    CHECK(ToUtf8(ToWide(utf8)) == utf8);

    TempDir tmp(L"storekey");
    std::vector<uint8_t> k1, k2;
    CHECK(LoadOrCreateStoreKey(tmp.path, &k1));
    CHECK(k1.size() == 32);
    CHECK(LoadOrCreateStoreKey(tmp.path, &k2));
    CHECK(k1 == k2);
}

void TestChainFileAndManifest() {
    TempDir tmp(L"chain");
    ChainDoc doc;
    doc.base = "pinyin";
    ChainPlugin p1;
    p1.id = "pime-pinyin-parse";
    p1.version = "1.5.0";
    p1.alias = "parse";
    p1.role = "parse";
    p1.after_set = true;
    p1.after = "";
    p1.settings.push_back({"fuzzy", {ChainValue::Kind::Bool, true, 0, ""}});
    p1.settings.push_back({"max_syllables", {ChainValue::Kind::Int, false, 8, ""}});
    p1.settings.push_back({"mode", {ChainValue::Kind::Text, false, 0, "full"}});
    doc.plugins.push_back(p1);

    ChainPlugin d1;
    d1.id = "pime-emoji-suggest";
    d1.role = "predict";
    doc.disabled.push_back(d1);

    const std::wstring path = PathJoin(tmp.path, L"custom.cbor");
    std::string err;
    CHECK(WriteChainFile(path, doc, &err));

    ChainDoc read_back;
    CHECK(ReadChainFile(path, &read_back, &err));
    CHECK(read_back.base == "pinyin");
    CHECK(read_back.plugins.size() == 1);
    CHECK(read_back.plugins[0].id == "pime-pinyin-parse");
    CHECK(read_back.plugins[0].after_set && read_back.plugins[0].after.empty());
    CHECK(read_back.plugins[0].settings.size() == 3);
    CHECK(read_back.plugins[0].settings[0].value.kind == ChainValue::Kind::Bool &&
          read_back.plugins[0].settings[0].value.boolean == true);
    CHECK(read_back.plugins[0].settings[1].value.kind == ChainValue::Kind::Int &&
          read_back.plugins[0].settings[1].value.integer == 8);
    CHECK(read_back.plugins[0].settings[2].value.kind == ChainValue::Kind::Text &&
          read_back.plugins[0].settings[2].value.text == "full");
    CHECK(read_back.disabled.size() == 1);
    CHECK(read_back.disabled[0].id == "pime-emoji-suggest");

    if (!g_res_dir.empty()) {
        const std::wstring scheme_yaml =
            PathJoin(PathJoin(PathJoin(g_res_dir, L"schemes"), L"pinyin"),
                     L"scheme.yaml");
        SchemeInfo info;
        CHECK(ReadSchemeFile(scheme_yaml, &info, &err));
        CHECK(info.id == "pinyin");
        CHECK(!info.chain.empty());

        const std::wstring plugins_dir =
            PathJoin(PathJoin(PathJoin(g_res_dir, L"schemes"), L"pinyin"),
                     L"plugins");
        const auto catalog = LoadPluginCatalog(plugins_dir);
        CHECK(!catalog.empty());
    }
}

void TestRimeDictRoundTrip() {
    TempDir tmp(L"rimedict");
    const std::vector<UserWord> words = {
        {"nihao", "\xE4\xBD\xA0\xE5\xA5\xBD", 100},
        {"ceshi", "\xE6\xB5\x8B\xE8\xAF\x95", 25},
    };
    std::string err;
    const std::wstring yaml_path = PathJoin(tmp.path, L"out.dict.yaml");
    CHECK(WriteRimeDict(yaml_path, words, false, &err));
    const auto r1 = ReadRimeDict(yaml_path);
    CHECK(r1.ok);
    CHECK(r1.words.size() == 2);
    CHECK(r1.words[0].code == "nihao" && r1.words[0].weight == 100);
    CHECK(r1.words[1].code == "ceshi" && r1.words[1].weight == 25);

    const std::wstring tsv_path = PathJoin(tmp.path, L"out.txt");
    CHECK(WriteRimeDict(tsv_path, words, true, &err));
    const auto r2 = ReadRimeDict(tsv_path);
    CHECK(r2.ok);
    CHECK(r2.words.size() == 2);
    CHECK(r2.words[0].word == "\xE4\xBD\xA0\xE5\xA5\xBD");
}

std::string FindCommit(const KeyResult& r) {
    for (const auto& cmd : r.commands) {
        if (cmd.kind == UiKind::Commit) return cmd.text;
    }
    return {};
}

std::string FindComposition(const KeyResult& r) {
    std::string comp;
    for (const auto& cmd : r.commands) {
        if (cmd.kind == UiKind::Composition) comp = cmd.text;
    }
    return comp;
}

std::vector<UiCandidate> FindCandidates(const KeyResult& r) {
    for (auto it = r.commands.rbegin(); it != r.commands.rend(); ++it) {
        if (it->kind == UiKind::Candidates) return it->candidates;
    }
    return {};
}

KeyResult TypeAscii(CoreEngine& engine, SessionId session, const char* keys) {
    KeyResult last;
    for (const char* p = keys; *p; ++p) {
        KeyEvent ev;
        ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(*p));
        ev.action = PIME_KEY_DOWN;
        ev.text.assign(1, *p);
        last = engine.Key(session, ev);
    }
    return last;
}

KeyResult PressVKey(CoreEngine& engine, SessionId session, uint32_t vkey) {
    KeyEvent ev;
    ev.keycode = vkey;
    ev.action = PIME_KEY_DOWN;
    return engine.Key(session, ev);
}

void TestCoreEngineEndToEnd() {
    CHECK(!g_res_dir.empty());
    if (g_res_dir.empty()) return;

    TempDir data_dir(L"engine");
    CoreEngine& engine = CoreEngine::Instance();
    EngineConfig cfg;
    cfg.resources_dir = g_res_dir;
    cfg.data_dir = data_dir.path;
    cfg.chain = "pinyin.cbor";
    CHECK(engine.Start(cfg));
    CHECK(engine.ready());

    const SessionId session =
        engine.OpenSession(nullptr, L"pime_win_tests.exe", PIME_FIELD_TEXT, 0);
    CHECK(session != 0);

    // 1. Pinyin composition + Space commit
    KeyResult r = TypeAscii(engine, session, "nihao");
    CHECK(r.handled);
    CHECK(FindComposition(r) == "nihao");
    const auto cands = FindCandidates(r);
    CHECK(!cands.empty() && cands[0].text == "\xE4\xBD\xA0\xE5\xA5\xBD");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(r.handled);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD");

    // 2. Punctuation precommit (nihao + ',') -> "你好，"
    TypeAscii(engine, session, "nihao");
    r = TypeAscii(engine, session, ",");
    CHECK(r.handled);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C");

    // 2b. Period precommit (nihao + '.') -> "你好。" (must NOT enter URL mode)
    TypeAscii(engine, session, "nihao");
    r = TypeAscii(engine, session, ".");
    CHECK(r.handled);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82");

    // 2c. Shifted punctuation precommit (nihao + Shift+'?') -> "你好？"
    TypeAscii(engine, session, "nihao");
    {
        KeyEvent qev;
        qev.keycode = VK_OEM_2;
        qev.modifiers = 1;  // Shift
        qev.action = PIME_KEY_DOWN;
        qev.text = "?";
        r = engine.Key(session, qev);
        CHECK(r.handled);
        CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x9F");
    }

    // 2d. Nested quotes + comma preserve quote alternation state
    r = TypeAscii(engine, session, "\"");
    CHECK(FindCommit(r) == "\xE2\x80\x9C");
    r = TypeAscii(engine, session, "'");
    CHECK(FindCommit(r) == "\xE2\x80\x98");
    r = TypeAscii(engine, session, "'");
    CHECK(FindCommit(r) == "\xE2\x80\x99");
    r = TypeAscii(engine, session, "\"");
    CHECK(FindCommit(r) == "\xE2\x80\x9D");
    r = TypeAscii(engine, session, ",");
    CHECK(FindCommit(r) == "\xEF\xBC\x8C");
    r = TypeAscii(engine, session, "\"");
    CHECK(FindCommit(r) == "\xE2\x80\x9C");
    r = TypeAscii(engine, session, "\"");
    CHECK(FindCommit(r) == "\xE2\x80\x9D");

    // 2e. Capitalized & mixed-case input ("Zhang" -> "Zhang", "fanganA" -> "方案A")
    TypeAscii(engine, session, "Zhang");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "Zhang");
    TypeAscii(engine, session, "fanganA");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE6\x96\xB9\xE6\xA1\x88" "A");

    // 2f. Home/End caret editing inside pinyin composition
    TypeAscii(engine, session, "ihao");
    r = PressVKey(engine, session, VK_HOME);
    CHECK(r.handled);
    TypeAscii(engine, session, "n");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD");

    // 3. Enter raw commit (nihao + Enter) -> "nihao"
    TypeAscii(engine, session, "nihao");
    r = PressVKey(engine, session, VK_RETURN);
    CHECK(r.handled);
    CHECK(FindCommit(r) == "nihao");

    // 4. Backspace editing + Escape cancel
    TypeAscii(engine, session, "nihao");
    r = PressVKey(engine, session, VK_BACK);
    CHECK(r.handled);
    CHECK(FindComposition(r) == "niha");
    r = PressVKey(engine, session, VK_ESCAPE);
    CHECK(r.handled);
    CHECK(FindCommit(r).empty());

    // 4b. URL mode preserves '.', '-', '=', uppercase and commits intact on Space
    r = TypeAscii(engine, session, "https://github.com/MyRepo?a=1-2");
    CHECK(r.handled);
    bool strip_ok = false;
    for (const auto& cmd : r.commands) {
        if (cmd.kind == UiKind::Strip &&
            cmd.text == "https://github.com/MyRepo?a=1-2") {
            strip_ok = true;
        }
    }
    CHECK(strip_ok);
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "https://github.com/MyRepo?a=1-2");

    // 4b2. Explicit URL prefix www. still enters URL mode
    r = TypeAscii(engine, session, "www.example.com");
    CHECK(r.handled);
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "www.example.com");

    // 4c. Apostrophe syllable separation (xi'an -> 西安, not 先)
    r = TypeAscii(engine, session, "xi'an");
    CHECK(r.handled);
    const auto xian_cands = FindCandidates(r);
    CHECK(!xian_cands.empty() &&
          xian_cands[0].text == "\xE8\xA5\xBF\xE5\xAE\x89");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE8\xA5\xBF\xE5\xAE\x89");

    // 4d. Long sentence & v->ü spelling
    TypeAscii(engine, session, "jintiantianqizhenhao");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) ==
          "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xA4\xA9\xE6\xB0\x94\xE7\x9C\x9F\xE5\xA5\xBD");

    TypeAscii(engine, session, "lvse");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE7\xBB\xBF\xE8\x89\xB2");

    // 5. User dictionary CRUD
    UserDictReply reply;
    engine.UserDictSet({{"pimetest", "\xE6\xB5\x8B\xE8\xAF\x95\xE8\xAF\x8D", 500}},
                       &reply);
    CHECK(reply.status == 0);
    engine.UserDictList(0, 0, &reply);
    CHECK(reply.status == 0);
    bool found_word = false;
    for (const auto& w : reply.words) {
        if (w.code == "pimetest" && w.word == "\xE6\xB5\x8B\xE8\xAF\x95\xE8\xAF\x8D") {
            found_word = true;
        }
    }
    CHECK(found_word);
    engine.UserDictDelete("pimetest", "\xE6\xB5\x8B\xE8\xAF\x95\xE8\xAF\x8D", &reply);
    CHECK(reply.status == 0);
    engine.UserDictClear(&reply);
    CHECK(reply.status == 0);

    // 6. Clipboard Lua plugin round-trip
    engine.Clipboard(session, PIME_CLIPBOARD_UPDATE, "alpha-clip");
    engine.Clipboard(session, PIME_CLIPBOARD_UPDATE, "beta-clip");
    r = engine.Clipboard(session, PIME_CLIPBOARD_OPEN, "");
    CHECK(r.handled);
    CHECK(!FindCandidates(r).empty());
    r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "alpha");
    CHECK(r.handled);
    r = engine.Select(session, 0);
    CHECK(r.handled);
    CHECK(FindCommit(r) == "alpha-clip");

    // 7. Scheme switch to english.cbor and back
    CHECK(engine.SwitchChain("english.cbor"));
    r = TypeAscii(engine, session, "hello");
    CHECK(r.handled);
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(r.handled);
    CHECK(!FindCommit(r).empty());
    CHECK(engine.SwitchChain("pinyin.cbor"));

    engine.CloseSession(session);
    engine.FlushStore();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--res" && i + 1 < argc) {
            g_res_dir = argv[++i];
        }
    }
    if (g_res_dir.empty()) {
        g_res_dir = PathJoin(ModuleDirectory(nullptr), L"dist");
    }

    RunCase("UserDictFormat", TestUserDictFormat);
    RunCase("WinUtilAndStoreKey", TestWinUtilAndStoreKey);
    RunCase("ChainFileAndManifest", TestChainFileAndManifest);
    RunCase("RimeDictRoundTrip", TestRimeDictRoundTrip);
    RunCase("CoreEngineEndToEnd", TestCoreEngineEndToEnd);

    std::printf("\nTotal: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
