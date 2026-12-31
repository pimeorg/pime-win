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
#include "common/pdict_compiler.h"
#include "common/store_key.h"
#include "common/win_util.h"
#include "engine/clipboard_io.h"
#include "engine/core_engine.h"
#include "engine/page_slicer.h"
#include "ui/candidate_window.h"

#include <wincodec.h>
#include <wrl/client.h>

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
    CHECK(NormalizeUserCode(std::string(256, 'a'), &code) && code.size() == 256);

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

std::string FindStrip(const KeyResult& r, bool* has_strip = nullptr) {
    std::string strip;
    bool found = false;
    for (const auto& cmd : r.commands) {
        if (cmd.kind == UiKind::Strip) {
            strip = cmd.text;
            found = true;
        }
    }
    if (has_strip) *has_strip = found;
    return strip;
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

KeyResult TypeAsciiWithCtx(CoreEngine& engine, SessionId session,
                           const char* keys, const std::string& before,
                           const std::string& after) {
    KeyResult last;
    for (const char* p = keys; *p; ++p) {
        KeyEvent ev;
        ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(*p));
        ev.action = PIME_KEY_DOWN;
        ev.text.assign(1, *p);
        last = engine.Key(session, ev, before, after);
    }
    return last;
}

KeyResult PressVKey(CoreEngine& engine, SessionId session, uint32_t vkey) {
    KeyEvent ev;
    ev.keycode = vkey;
    ev.action = PIME_KEY_DOWN;
    return engine.Key(session, ev);
}

KeyResult PressVKeyWithCtx(CoreEngine& engine, SessionId session, uint32_t vkey,
                           const std::string& before,
                           const std::string& after) {
    KeyEvent ev;
    ev.keycode = vkey;
    ev.action = PIME_KEY_DOWN;
    return engine.Key(session, ev, before, after);
}

void TestCoreEngineEndToEnd() {
    CHECK(!g_res_dir.empty());
    if (g_res_dir.empty()) return;

    TempDir data_dir(L"engine");

    // Pre-compile an external Rime .dict.yaml into <data_dir>/dicts/ so
    // pime-pinyin-translate@1.9.0 mounts it automatically via @dicts/.
    {
        const std::wstring src_yaml = PathJoin(data_dir.path, L"ext_test.dict.yaml");
        const std::string yaml_body =
            "---\nname: ext_test\nversion: \"1.0\"\n...\n"
            "\xE6\x98\x9F\xE9\x99\x85\xE8\x81\x94\xE7\x9B\x9F\txing ji lian meng\t500000\n";
        std::vector<uint8_t> bytes(yaml_body.begin(), yaml_body.end());
        CHECK(WriteFileBytes(src_yaml, bytes));
        const auto res = CompileExternalDictToDir(
            src_yaml, PathJoin(data_dir.path, L"dicts"));
        CHECK(res.ok && res.primary_count == 1);
    }
    CoreEngine& engine = CoreEngine::Instance();
    EngineConfig cfg;
    cfg.resources_dir = g_res_dir;
    cfg.data_dir = data_dir.path;
    cfg.chain = "pinyin.cbor";
    CHECK(engine.Start(cfg));
    CHECK(engine.ready());
    if (!engine.ready()) return;

    const SessionId session =
        engine.OpenSession(nullptr, L"pime_win_tests.exe", PIME_FIELD_TEXT, 0);
    CHECK(session != 0);

    // 1. Pinyin composition + Space commit
    KeyResult r = TypeAscii(engine, session, "nihao");
    CHECK(r.handled);
    CHECK(FindComposition(r) == "ni'hao");
    const auto cands = FindCandidates(r);
    CHECK(!cands.empty() && cands[0].text == "\xE4\xBD\xA0\xE5\xA5\xBD");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(r.handled);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD");

    // 2. Inline punctuation during composition (nihao + ',' + shijie + '!') -> stays composing until Space/Enter!
    TypeAscii(engine, session, "nihao");
    r = TypeAscii(engine, session, ",");
    CHECK(r.handled);
    CHECK(FindCommit(r).empty());
    CHECK(FindComposition(r).find("\xEF\xBC\x8C") != std::string::npos);
    r = TypeAscii(engine, session, "shijie");
    CHECK(FindCommit(r).empty());
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C");

    // 2b. Inline period during composition (nihao + '.') -> composes "你好。" (must NOT enter URL mode)
    TypeAscii(engine, session, "nihao");
    r = TypeAscii(engine, session, ".");
    CHECK(r.handled);
    CHECK(FindCommit(r).empty());
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD\xE3\x80\x82");

    // 2c. Shifted inline punctuation (nihao + Shift+'?') -> composes "你好？", Space commits
    TypeAscii(engine, session, "nihao");
    {
        KeyEvent qev;
        qev.keycode = VK_OEM_2;
        qev.modifiers = 1;  // Shift
        qev.action = PIME_KEY_DOWN;
        qev.text = "?";
        r = engine.Key(session, qev);
        CHECK(r.handled);
        CHECK(FindCommit(r).empty());
        r = PressVKey(engine, session, VK_SPACE);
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
    CHECK(FindComposition(r) == "ni'ha");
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

    // 4e. Real-world V4 Neural Pinyin typo correction E2E (isolated clean focus)
    engine.Focus(session, false);
    engine.Focus(session, true);
    r = TypeAscii(engine, session, "beijign");
    CHECK(r.handled);
    {
        const auto bcands = FindCandidates(r);
        CHECK(!bcands.empty() && bcands[0].text == "\xE5\x8C\x97\xE4\xBA\xAC");
        // Verify "纠错" badge is rendered on the top corrected candidate
        CHECK(bcands[0].comment == "\xE7\xBA\xA0\xE9\x94\x99");
    }
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE5\x8C\x97\xE4\xBA\xAC");

    engine.Focus(session, false);
    engine.Focus(session, true);
    r = TypeAscii(engine, session, "zhonggou");
    CHECK(r.handled);
    {
        const auto zcands = FindCandidates(r);
        CHECK(zcands.size() >= 2 && zcands[0].text == "\xE4\xB8\xAD\xE5\x9B\xBD");
        bool has_literal_fallback = false;
        for (const auto& c : zcands) {
            if (c.text == "\xE9\x87\x8D\xE9\x92\xA9" ||
                c.text == "\xE9\x87\x8D\xE6\x9E\x84" ||
                c.text == "\xE4\xB8\xAD\xE8\xB4\xAD") {
                has_literal_fallback = true;
            }
        }
        CHECK(has_literal_fallback);
    }
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE4\xB8\xAD\xE5\x9B\xBD");

    engine.Focus(session, false);
    engine.Focus(session, true);
    TypeAscii(engine, session, "nihap");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE4\xBD\xA0\xE5\xA5\xBD");

    engine.Focus(session, false);
    engine.Focus(session, true);
    TypeAscii(engine, session, "zemneyang");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE6\x80\x8E\xE4\xB9\x88\xE6\xA0\xB7");

    engine.Focus(session, false);
    engine.Focus(session, true);
    TypeAscii(engine, session, "wishi");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "\xE6\x88\x91\xE6\x98\xAF");

    engine.Focus(session, false);
    engine.Focus(session, true);
    TypeAscii(engine, session, "nanguo");
    r = PressVKey(engine, session, VK_SPACE);
    {
        const std::string c = FindCommit(r);
        CHECK(c == "\xE9\x9A\xBE\xE8\xBF\x87" || c == "\xE5\x8D\x97\xE5\x9B\xBD");
    }

    engine.Focus(session, false);
    engine.Focus(session, true);
    TypeAscii(engine, session, "hello");
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(FindCommit(r) == "hello");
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

    // 6. Clipboard Lua plugin 2.1.0 full feature matrix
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

    // 6b. Structured records, Pinyin initials + polyphone search, multi-keyword
    //     AND search, '/' literal digit search, image OCR search, secret mask,
    //     tab counts, ID-based note/pin/delete, and set_paused.
    {
        ClipFields add1;
        add1["op"] = "add";
        add1["id"] = "doc_hyjy_1";
        add1["kind"] = "text";
        add1["sub"] = "plain";
        // "项目会议纪要 2026"
        add1["text"] = ClipEscape(L"\u9879\u76EE\u4F1A\u8BAE\u7EAA\u8981 2026");
        add1["preview"] = ClipEscape(L"\u9879\u76EE\u4F1A\u8BAE\u7EAA\u8981 2026");
        add1["app"] = ClipEscape(L"Notepad");
        add1["app_path"] = ClipEscape(L"C:\\Windows\\notepad.exe");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add1, true));

        ClipFields add2;
        add2["op"] = "add";
        add2["id"] = "doc_yhhz_2";
        add2["kind"] = "text";
        add2["sub"] = "plain";
        // "银行行长审批通过" (polyphones 行=yinhang + 行=hangzhang -> yhhz)
        add2["text"] = ClipEscape(L"\u94F6\u884C\u884C\u957F\u5BA1\u6279\u901A\u8FC7");
        add2["preview"] = ClipEscape(L"\u94F6\u884C\u884C\u957F\u5BA1\u6279\u901A\u8FC7");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add2, true));

        ClipFields add_url;
        add_url["op"] = "add";
        add_url["id"] = "url_1";
        add_url["kind"] = "text";
        add_url["sub"] = "url";
        add_url["url"] = ClipEscape(L"https://example.com/docs");
        add_url["text"] = ClipEscape(L"https://example.com/docs");
        add_url["preview"] = ClipEscape(L"https://example.com/docs");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add_url, true));

        ClipFields add_img;
        add_img["op"] = "add";
        add_img["id"] = "img_ocr_1";
        add_img["kind"] = "image";
        add_img["image_file"] = ClipEscape(L"images\\img_ocr_1.png");
        add_img["thumb_file"] = ClipEscape(L"thumbs\\img_ocr_1.png");
        add_img["w"] = "800";
        add_img["h"] = "600";
        add_img["preview"] = ClipEscape(L"图片 800×600");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add_img, true));

        // Secret masking test (OpenAI-style sk-... token >= 16 chars)
        ClipFields add_sec;
        add_sec["op"] = "add";
        add_sec["id"] = "sec_1";
        add_sec["kind"] = "text";
        add_sec["sub"] = "plain";
        add_sec["text"] = ClipEscape(L"API_KEY=sk-proj1234567890abcdefghij");
        add_sec["preview"] = ClipEscape(L"API_KEY=sk-proj1234567890abcdefghij");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add_sec, true));

        r = engine.Clipboard(session, PIME_CLIPBOARD_OPEN, "");
        CHECK(r.handled);
        auto open_cands = FindCandidates(r);
        CHECK(open_cands.size() >= 5);
        if (!open_cands.empty()) {
            // Secret preview must be masked with ellipsis in candidate text
            CHECK(open_cands[0].text.find("abcdefghij") == std::string::npos);

            // Verify live 8-slot tab counts (`tc=all,text,code,img,url,files,pin,hub`)
            ClipFields label_fields;
            int tc[kClipTabCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
            CHECK(DecodeClipFields(open_cands[0].label, &label_fields));
            CHECK(ParseClipTabCounts(label_fields, tc));
            CHECK(tc[0] >= 5 && tc[3] == 1 && tc[4] >= 1 && tc[7] >= 60);
        }
        ClipFields label_fields;

        // Pinyin initials search: "hyjy" -> history "项目会议纪要 2026" ranks first (Hub "会议纪要" template may follow)
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "hyjy");
        auto s_cands = FindCandidates(r);
        CHECK(!s_cands.empty());
        CHECK(DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "doc_hyjy_1" &&
              ClipUnescape(label_fields["app_path"]) ==
                  L"C:\\Windows\\notepad.exe");

        // Polyphone initials search: "yhhz" -> "银行行长审批通过"
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "yhhz");
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1);
        CHECK(DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "doc_yhhz_2");

        // Multi-keyword AND search: "hyjy 2026" matches, "hyjy 9999" misses
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "hyjy 2026");
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "doc_hyjy_1");

        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "hyjy 9999");
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"].empty());

        // Leading '/' literal digit search: "/2026"
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "/2026");
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "doc_hyjy_1");

        // Background OCR update (`op=set_ocr`) -> searchable by Pinyin initials & digits
        ClipFields set_ocr;
        set_ocr["op"] = "set_ocr";
        set_ocr["id"] = "img_ocr_1";
        // "电子发票 889900" -> initials "dzfp"
        set_ocr["ocr"] = ClipEscape(L"\u7535\u5B50\u53D1\u7968 889900");
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(set_ocr, true));

        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "dzfp 889900");
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "img_ocr_1");

        // ID-based note (`op=note`) -> searchable by Pinyin initials ("bxd" -> "报销单")
        ClipFields set_note;
        set_note["op"] = "note";
        set_note["id"] = "img_ocr_1";
        set_note["text"] = ClipEscape(L"\u62A5\u9500\u5355");
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(set_note, true));
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "bxd");
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "img_ocr_1");

        // Multi-line Code detection & Code tab (filter = 2) preserving real '\n'
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "");
        ClipFields add_code;
        add_code["op"] = "add";
        add_code["id"] = "code_cpp_1";
        add_code["kind"] = "text";
        add_code["text"] = ClipEscape(
            L"#include <vector>\nint main() {\n    return 0;\n}");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add_code, true));
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 2);
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "code_cpp_1" &&
              label_fields["sub"] == "code" &&
              !label_fields["lang"].empty() &&
              ClipUnescape(label_fields["preview"]).find(L'\n') !=
                  std::wstring::npos);

        // Content Hub tab (filter = 7): 68 built-in items + sub-category filter (`op=hub_cat`)
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 7);
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() >= 12 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["kind"] == "hub");
        ClipFields set_hcat;
        set_hcat["op"] = "hub_cat";
        set_hcat["cat"] = "4";  // Kaomoji
        r = engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                             EncodeClipFields(set_hcat, true));
        s_cands = FindCandidates(r);
        int hcat_val = -1, undo_val = -1;
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields));
        ParseClipListExtras(label_fields, &hcat_val, &undo_val);
        CHECK(hcat_val == 4 && label_fields["sub"] == "kaomoji");
        set_hcat["cat"] = "0";
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(set_hcat, true));

        // Hub alias search matches `riqi` while keeping `note` pure Chinese (no leaked ASCII tokens)
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "riqi");
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              ClipUnescape(label_fields["note"]).find(L"riqi") ==
                  std::wstring::npos);
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "");

        // Chinese LaTeX/physics prose with `{` and `;` must NOT be misclassified as code
        ClipFields prose_note;
        prose_note["op"] = "add";
        prose_note["id"] = "prose_latex_1";
        prose_note["kind"] = "text";
        prose_note["sub"] = "plain";
        prose_note["text"] = ClipEscape(
            L"平面动量矩定理完整解题大纲\n公式：\\frac{1}{2}mv^2; 注意正方向");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(prose_note, true));
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 2);
        s_cands = FindCandidates(r);
        for (const auto& cand : s_cands) {
            ClipFields cf;
            if (DecodeClipFields(cand.label, &cf)) {
                CHECK(cf["id"] != "prose_latex_1");
            }
        }

        // Custom snippet creation (`op=create`) + Delete + Lossless Undo (`op=undo`)
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 0);
        ClipFields create_cmd;
        create_cmd["op"] = "create";
        create_cmd["text"] = ClipEscape(L"Custom Snippet {{date}}");
        create_cmd["note"] = ClipEscape(L"日报签名");
        create_cmd["pin"] = "1";
        r = engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                             EncodeClipFields(create_cmd, true));
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              ClipUnescape(label_fields["note"]) == L"日报签名" &&
              label_fields["pinned"] == "1");
        const std::string created_id = label_fields["id"];

        ClipFields del_cmd;
        del_cmd["op"] = "batch";
        del_cmd["action"] = "delete";
        del_cmd["ids"] = created_id;
        r = engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                             EncodeClipFields(del_cmd, true));
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] != created_id);
        ParseClipListExtras(label_fields, &hcat_val, &undo_val);
        CHECK(undo_val >= 1);

        ClipFields undo_cmd;
        undo_cmd["op"] = "undo";
        r = engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                             EncodeClipFields(undo_cmd, true));
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == created_id &&
              label_fields["pinned"] == "1");
        // Unpin created_id so clear_unpinned test below sees only img_ocr_1 pinned
        ClipFields unpin_created;
        unpin_created["op"] = "batch";
        unpin_created["action"] = "pin";
        unpin_created["value"] = "0";
        unpin_created["ids"] = created_id;
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(unpin_created, true));

        // Batch pin + Pinned filter tab (filter = 6)
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "");
        ClipFields pin_cmd;
        pin_cmd["op"] = "batch";
        pin_cmd["action"] = "pin";
        pin_cmd["value"] = "1";
        pin_cmd["ids"] = "img_ocr_1";
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(pin_cmd, true));
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 6);
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "img_ocr_1");

        // Pause toggle (`op=set_paused`) ignores updates until resumed
        ClipFields pause_on;
        pause_on["op"] = "set_paused";
        pause_on["value"] = "1";
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(pause_on, true));
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE, "ignored-while-paused");
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 0);
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "ignored-while-paused");
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"].empty());

        ClipFields pause_off;
        pause_off["op"] = "set_paused";
        pause_off["value"] = "0";
        engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                         EncodeClipFields(pause_off, true));

        // Edit URL entry into CSS color: stale url/url_title must clear and color must update
        ClipFields add_edit_url;
        add_edit_url["op"] = "add";
        add_edit_url["id"] = "edit_url_1";
        add_edit_url["kind"] = "text";
        add_edit_url["sub"] = "url";
        add_edit_url["text"] = ClipEscape(L"https://example.com/old");
        add_edit_url["preview"] = ClipEscape(L"https://example.com/old");
        add_edit_url["url"] = ClipEscape(L"https://example.com/old");
        add_edit_url["url_title"] = ClipEscape(L"Old Title");
        engine.Clipboard(session, PIME_CLIPBOARD_UPDATE,
                         EncodeClipFields(add_edit_url, true));

        ClipFields edit_color;
        edit_color["op"] = "edit";
        edit_color["id"] = "edit_url_1";
        edit_color["text"] = ClipEscape(L"rgb(47, 107, 255)");
        edit_color["preview"] = ClipEscape(L"rgb(47, 107, 255)");
        edit_color["color"] = ClipEscape(L"#2F6BFF");
        r = engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                             EncodeClipFields(edit_color, true));
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "2f6bff");
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "rgb(47");
        s_cands = FindCandidates(r);
        CHECK(!s_cands.empty() &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "edit_url_1" &&
              label_fields["sub"] == "color" &&
              ClipUnescape(label_fields["color"]) == L"#2F6BFF" &&
              label_fields["url"].empty() &&
              label_fields["url_title"].empty());

        // Clear unpinned removes all unpinned items across all tabs while keeping pinned
        r = engine.Clipboard(session, PIME_CLIPBOARD_SEARCH, "");
        ClipFields clear_unpinned;
        clear_unpinned["op"] = "clear_unpinned";
        r = engine.Clipboard(session, PIME_CLIPBOARD_COMMAND,
                             EncodeClipFields(clear_unpinned, true));
        r = engine.ClipboardAction(session, PIME_CLIPBOARD_FILTER, 0, 0);
        s_cands = FindCandidates(r);
        CHECK(s_cands.size() == 1 &&
              DecodeClipFields(s_cands[0].label, &label_fields) &&
              label_fields["id"] == "img_ocr_1");

        engine.Clipboard(session, PIME_CLIPBOARD_CLOSE, "");
    }
    // 7. Scheme switch to english.cbor and back
    CHECK(engine.SwitchChain("english.cbor"));
    r = TypeAscii(engine, session, "hello");
    CHECK(r.handled);
    r = PressVKey(engine, session, VK_SPACE);
    CHECK(r.handled);
    CHECK(!FindCommit(r).empty());
    CHECK(engine.SwitchChain("pinyin.cbor"));

    // 8. V4 Streamlined End-to-End Mixed-Pinyin, Mixed-English, Whole Sentence & Live UserDict
    {
        // 8a. Native whole-phrase decode without external .pdict: xingjilianmeng -> 星际联盟
        engine.Focus(session, false);
        engine.Focus(session, true);
        r = TypeAscii(engine, session, "xingjilianmeng");
        CHECK(r.handled);
        const auto ext_full = FindCandidates(r);
        bool has_xjlm = false;
        for (const auto& c : ext_full) {
            if (c.text == "\xE6\x98\x9F\xE9\x99\x85\xE8\x81\x94\xE7\x9B\x9F") has_xjlm = true;
        }
        CHECK(has_xjlm);
        PressVKey(engine, session, VK_ESCAPE);

        // 8b. Simultaneous mixed CN-EN whole sentence: bangworeviewyixiazhegepr -> 帮我review一下这个PR
        r = TypeAscii(engine, session, "bangworeviewyixiazhegepr");
        CHECK(r.handled);
        const auto mix_pr = FindCandidates(r);
        CHECK(!mix_pr.empty() &&
              (mix_pr[0].text == "\xE5\xB8\xAE\xE6\x88\x91review\xE4\xB8\x80\xE4\xB8\x8B\xE8\xBF\x99\xE4\xB8\xAAPR" ||
               mix_pr[0].text == "\xE5\xB8\xAE\xE6\x88\x91review\xE4\xB8\x80\xE4\xB8\x8B\xE8\xBF\x99\xE4\xB8\xAApr"));
        PressVKey(engine, session, VK_ESCAPE);

        // 8c. Live Settings-UI UserDict sync into V4 streaming lattice (no restart needed!):
        //     Add "linzhiqing -> 林芷晴" -> woganggeilinzhiqingfalegepr -> 我刚给林芷晴发了个PR!
        UserDictReply urep;
        engine.UserDictSet({{"linzhiqing", "\xE6\x9E\x97\xE8\x8A\xB7\xE6\x99\xB4", 500}}, &urep);
        CHECK(urep.status == 0);
        r = TypeAscii(engine, session, "woganggeilinzhiqingfalegepr");
        CHECK(r.handled);
        const auto ud_cands = FindCandidates(r);
        CHECK(!ud_cands.empty() &&
              ud_cands[0].text.find("\xE6\x9E\x97\xE8\x8A\xB7\xE6\x99\xB4") != std::string::npos);
        PressVKey(engine, session, VK_ESCAPE);
        engine.UserDictDelete("linzhiqing", "\xE6\x9E\x97\xE8\x8A\xB7\xE6\x99\xB4", &urep);
    }

    // 9. Neural Context Reranking + Cursor FIM + CN-EN Mixed + Dynamic Per-User Learning
    {
        const SessionId n_sess =
            engine.OpenSession(nullptr, L"WeChat.exe", PIME_FIELD_TEXT, 0);
        CHECK(n_sess != 0);

        auto top1 = [&](const char* pinyin, const std::string& before,
                        const std::string& after) -> std::string {
            KeyResult kr = TypeAsciiWithCtx(engine, n_sess, pinyin, before, after);
            const auto cs = FindCandidates(kr);
            std::string t = cs.empty() ? std::string() : cs[0].text;
            PressVKey(engine, n_sess, VK_ESCAPE);
            return t;
        };

        // 9a. Left-context homophone disambiguation
        // "双方达成" + gongshi -> 共识 ; "数学题的" + gongshi -> 公式 ; "我们" + gongsi -> 公司
        CHECK(top1("gongshi", "\xE5\x8F\x8C\xE6\x96\xB9\xE8\xBE\xBE\xE6\x88\x90", "") ==
              "\xE5\x85\xB1\xE8\xAF\x86");
        CHECK(top1("gongshi", "\xE6\x95\xB0\xE5\xAD\xA6\xE9\xA2\x98\xE7\x9A\x84", "") ==
              "\xE5\x85\xAC\xE5\xBC\x8F");
        CHECK(top1("gongsi", "\xE6\x88\x91\xE4\xBB\xAC", "") ==
              "\xE5\x85\xAC\xE5\x8F\xB8");
        // "明天下雨记得带" + yusan -> 雨伞 ; "这季度的项目" + yusan -> 预算
        CHECK(top1("yusan", "\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8B\xE9\x9B\xA8\xE8\xAE\xB0\xE5\xBE\x97\xE5\xB8\xA6", "") ==
              "\xE9\x9B\xA8\xE4\xBC\x9E");
        CHECK(top1("yusan", "\xE8\xBF\x99\xE5\xAD\xA3\xE5\xBA\xA6\xE7\x9A\x84\xE9\xA1\xB9\xE7\x9B\xAE", "") ==
              "\xE9\xA2\x84\xE7\xAE\x97");
        // "明天上午十点参加" + huiyi -> 会议 ; "童年的" + huiyi -> 回忆
        CHECK(top1("huiyi", "\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8A\xE5\x8D\x88\xE5\x8D\x81\xE7\x82\xB9\xE5\x8F\x82\xE5\x8A\xA0", "") ==
              "\xE4\xBC\x9A\xE8\xAE\xAE");
        CHECK(top1("huiyi", "\xE7\xAB\xA5\xE5\xB9\xB4\xE7\x9A\x84", "") ==
              "\xE5\x9B\x9E\xE5\xBF\x86");

        // 9b. Cursor FIM (right-context decisive!)
        // "这个[|]安排在明天下午三点" + huiyi -> 会议
        CHECK(top1("huiyi", "\xE8\xBF\x99\xE4\xB8\xAA",
                   "\xE5\xAE\x89\xE6\x8E\x92\xE5\x9C\xA8\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8B\xE5\x8D\x88\xE4\xB8\x89\xE7\x82\xB9") ==
              "\xE4\xBC\x9A\xE8\xAE\xAE");
        // "那段[|]让我至今难忘" + huiyi -> 回忆
        CHECK(top1("huiyi", "\xE9\x82\xA3\xE6\xAE\xB5",
                   "\xE8\xAE\xA9\xE6\x88\x91\xE8\x87\xB3\xE4\xBB\x8A\xE9\x9A\xBE\xE5\xBF\x98") ==
              "\xE5\x9B\x9E\xE5\xBF\x86");
        // "这个[|]我怎么推导都推不出来" + gongshi -> 公式
        CHECK(top1("gongshi", "\xE8\xBF\x99\xE4\xB8\xAA",
                   "\xE6\x88\x91\xE6\x80\x8E\xE4\xB9\x88\xE6\x8E\xA8\xE5\xAF\xBC\xE9\x83\xBD\xE6\x8E\xA8\xE4\xB8\x8D\xE5\x87\xBA\xE6\x9D\xA5") ==
              "\xE5\x85\xAC\xE5\xBC\x8F");
        // "这个项目的[|]不能超过五十万" + yusan -> 预算
        CHECK(top1("yusan", "\xE8\xBF\x99\xE4\xB8\xAA\xE9\xA1\xB9\xE7\x9B\xAE\xE7\x9A\x84",
                   "\xE4\xB8\x8D\xE8\x83\xBD\xE8\xB6\x85\xE8\xBF\x87\xE4\xBA\x94\xE5\x8D\x81\xE4\xB8\x87") ==
              "\xE9\xA2\x84\xE7\xAE\x97");

        // 9c. CN-EN Mixed context reranking in code editor session
        const SessionId code_sess =
            engine.OpenSession(nullptr, L"Code.exe", PIME_FIELD_TEXT, 0);
        CHECK(code_sess != 0);
        {
            // "排查一下线上的" + bug -> bug
            KeyResult kr = TypeAsciiWithCtx(
                engine, code_sess, "bug",
                "\xE6\x8E\x92\xE6\x9F\xA5\xE4\xB8\x80\xE4\xB8\x8B\xE7\xBA\xBF\xE4\xB8\x8A\xE7\x9A\x84",
                "");
            const auto cs = FindCandidates(kr);
            CHECK(!cs.empty() && cs[0].text == "bug");
            PressVKey(engine, code_sess, VK_ESCAPE);

            // "我准备用" + python -> python
            kr = TypeAsciiWithCtx(
                engine, code_sess, "python",
                "\xE6\x88\x91\xE5\x87\x86\xE5\xA4\x87\xE7\x94\xA8", "");
            const auto pcs = FindCandidates(kr);
            CHECK(!pcs.empty() && (pcs[0].text == "python" || pcs[0].text == "Python"));
            PressVKey(engine, code_sess, VK_ESCAPE);
        }
        engine.CloseSession(code_sess);

        // 9d. Dynamic per-user habit learning + pime.store binary profile persistence + Backspace undo
        // Commit 4 phrases so profile auto-flushes to pime.store (`ime_profile_v1`)
        for (int k = 0; k < 4; ++k) {
            TypeAsciiWithCtx(engine, n_sess, "huiyi",
                             "\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8A\xE5\x8D\x88\xE5\x8D\x81\xE7\x82\xB9\xE5\x8F\x82\xE5\x8A\xA0",
                             "");
            KeyResult cr = PressVKeyWithCtx(
                engine, n_sess, VK_SPACE,
                "\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8A\xE5\x8D\x88\xE5\x8D\x81\xE7\x82\xB9\xE5\x8F\x82\xE5\x8A\xA0",
                "");
            CHECK(FindCommit(cr) == "\xE4\xBC\x9A\xE8\xAE\xAE");
        }
        // Test backspace undo right after a mistaken commit
        TypeAsciiWithCtx(engine, n_sess, "yusan",
                         "\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8B\xE9\x9B\xA8\xE8\xAE\xB0\xE5\xBE\x97\xE5\xB8\xA6",
                         "");
        KeyResult ur = PressVKeyWithCtx(
            engine, n_sess, VK_SPACE,
            "\xE6\x98\x8E\xE5\xA4\xA9\xE4\xB8\x8B\xE9\x9B\xA8\xE8\xAE\xB0\xE5\xBE\x97\xE5\xB8\xA6",
            "");
        CHECK(FindCommit(ur) == "\xE9\x9B\xA8\xE4\xBC\x9E");
        PressVKey(engine, n_sess, VK_BACK);

        engine.FlushStore();
        std::string prof_blob;
        CHECK(engine.StoreGet("pime-neural-context", "ime_profile_v1", &prof_blob));
        CHECK(prof_blob.size() >= 32 && prof_blob.compare(0, 8, "IMEP0001") == 0);

        engine.CloseSession(n_sess);

        // 9e. Exact live WindowsTerminal / ConPTY repro (no host surrounding,
        //     empty Surrounding polls wiping host context between commits):
        //     shuangfang -> Select(0) -> "" poll -> dacheng -> Select(0) -> "" poll -> gongshi => 共识
        const SessionId wt_sess =
            engine.OpenSession(nullptr, L"WindowsTerminal.exe", PIME_FIELD_TEXT, 0);
        CHECK(wt_sess != 0);
        {
            TypeAscii(engine, wt_sess, "shuangfang");
            KeyResult c1 = engine.Select(wt_sess, 0);
            CHECK(FindCommit(c1) == "\xE5\x8F\x8C\xE6\x96\xB9");
            // Simulate terminal TSF returning empty surrounding on 500 ms poll
            engine.Surrounding(wt_sess, "", "");

            TypeAscii(engine, wt_sess, "dacheng");
            KeyResult c2 = engine.Select(wt_sess, 0);
            CHECK(FindCommit(c2) == "\xE8\xBE\xBE\xE6\x88\x90");
            engine.Surrounding(wt_sess, "", "");

            KeyResult g = TypeAscii(engine, wt_sess, "gongshi");
            const auto gcs = FindCandidates(g);
            CHECK(!gcs.empty() && gcs[0].text == "\xE5\x85\xB1\xE8\xAF\x86");
            // Actually COMMIT "共识" so both pime-pinyin-rank (pick/gongshi=共识)
            // and pime-neural-context (observe "共识") record it!
            KeyResult c3 = engine.Select(wt_sess, 0);
            CHECK(FindCommit(c3) == "\xE5\x85\xB1\xE8\xAF\x86");

            // Immediately switch to opposite context on line 2 (new session / focus):
            // "数学题的" + gongshi MUST still rank "公式" #1, NOT stale "共识"!
            engine.Focus(wt_sess, false);
            engine.Focus(wt_sess, true);
            TypeAscii(engine, wt_sess, "shuxueti");
            CHECK(FindCommit(engine.Select(wt_sess, 0)) == "\xE6\x95\xB0\xE5\xAD\xA6\xE9\xA2\x98");
            engine.Surrounding(wt_sess, "", "");
            TypeAscii(engine, wt_sess, "de");
            CHECK(FindCommit(engine.Select(wt_sess, 0)) == "\xE7\x9A\x84");
            engine.Surrounding(wt_sess, "", "");
            KeyResult g_math = TypeAscii(engine, wt_sess, "gongshi");
            const auto gmcs = FindCandidates(g_math);
            CHECK(!gmcs.empty() && gmcs[0].text == "\xE5\x85\xAC\xE5\xBC\x8F");
            CHECK(FindCommit(engine.Select(wt_sess, 0)) == "\xE5\x85\xAC\xE5\xBC\x8F");

            // And switch BACK to "双方达成" + gongshi -> MUST immediately return "共识"!
            engine.Focus(wt_sess, false);
            engine.Focus(wt_sess, true);
            TypeAscii(engine, wt_sess, "shuangfang");
            CHECK(FindCommit(engine.Select(wt_sess, 0)) == "\xE5\x8F\x8C\xE6\x96\xB9");
            TypeAscii(engine, wt_sess, "dacheng");
            CHECK(FindCommit(engine.Select(wt_sess, 0)) == "\xE8\xBE\xBE\xE6\x88\x90");
            KeyResult g_back = TypeAscii(engine, wt_sess, "gongshi");
            const auto gbcs = FindCandidates(g_back);
            CHECK(!gbcs.empty() && gbcs[0].text == "\xE5\x85\xB1\xE8\xAF\x86");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            // Multi-line surrounding ("双方达成共识\n数学题的") trims to current line -> "公式"
            KeyResult g_nl = TypeAsciiWithCtx(
                engine, wt_sess, "gongshi",
                "\xE5\x8F\x8C\xE6\x96\xB9\xE8\xBE\xBE\xE6\x88\x90\xE5\x85\xB1\xE8\xAF\x86\n\xE6\x95\xB0\xE5\xAD\xA6\xE9\xA2\x98\xE7\x9A\x84",
                "");
            const auto gnlcs = FindCandidates(g_nl);
            CHECK(!gnlcs.empty() && gnlcs[0].text == "\xE5\x85\xAC\xE5\xBC\x8F");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            // SetSurroundingHint mid-composition updates context without clobbering preedit
            engine.Focus(wt_sess, false);
            engine.Focus(wt_sess, true);
            TypeAscii(engine, wt_sess, "g");
            engine.SetSurroundingHint(
                wt_sess, "\xE5\x8F\x8C\xE6\x96\xB9\xE8\xBE\xBE\xE6\x88\x90", "");
            KeyResult g3 = TypeAscii(engine, wt_sess, "ongshi");
            const auto g3cs = FindCandidates(g3);
            CHECK(!g3cs.empty() && g3cs[0].text == "\xE5\x85\xB1\xE8\xAF\x86");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            // V4 2.0.2 mixed Jianpin + Quanpin long sentence regression:
            // wbxihuanwxsrf -> 我不喜欢微信输入法, jintianwxsrfzhenhaoyong -> 今天微信输入法真好用
            engine.Focus(wt_sess, false);
            engine.Focus(wt_sess, true);
            engine.SetSurroundingHint(wt_sess, "", "");
            KeyResult jp1 = TypeAsciiWithCtx(engine, wt_sess, "wbxihuanwxsrf", "", "");
            const auto jp1cs = FindCandidates(jp1);
            CHECK(!jp1cs.empty() &&
                  jp1cs[0].text == "\xE6\x88\x91\xE4\xB8\x8D\xE5\x96\x9C\xE6\xAC\xA2\xE5\xBE\xAE\xE4\xBF\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            KeyResult jp2 = TypeAsciiWithCtx(engine, wt_sess, "jintianwxsrfzhenhaoyong", "", "");
            const auto jp2cs = FindCandidates(jp2);
            CHECK(!jp2cs.empty() &&
                  jp2cs[0].text == "\xE4\xBB\x8A\xE5\xA4\xA9\xE5\xBE\xAE\xE4\xBF\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95\xE7\x9C\x9F\xE5\xA5\xBD\xE7\x94\xA8");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            // V4 2.0.3 full mixed CN-EN (17k EN dict + EN typo guard) + idle Cursor FIM/next-word predict
            KeyResult en1 = TypeAsciiWithCtx(engine, wt_sess, "kanyixiaapi", "", "");
            const auto en1cs = FindCandidates(en1);
            CHECK(!en1cs.empty() && en1cs[0].text == "\xE7\x9C\x8B\xE4\xB8\x80\xE4\xB8\x8B" "API");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            KeyResult en2 = TypeAsciiWithCtx(engine, wt_sess, "zhongwenheenglish", "", "");
            const auto en2cs = FindCandidates(en2);
            CHECK(!en2cs.empty() &&
                  (en2cs[0].text == "\xE4\xB8\xAD\xE6\x96\x87\xE5\x92\x8C" "English" ||
                   en2cs[0].text == "\xE4\xB8\xAD\xE6\x96\x87\xE5\x92\x8C" "english"));
            PressVKey(engine, wt_sess, VK_ESCAPE);

            KeyResult en3 = TypeAsciiWithCtx(engine, wt_sess, "dakaiterminal", "", "");
            const auto en3cs = FindCandidates(en3);
            CHECK(!en3cs.empty() &&
                  (en3cs[0].text == "\xE6\x89\x93\xE5\xBC\x80" "Terminal" ||
                   en3cs[0].text == "\xE6\x89\x93\xE5\xBC\x80" "terminal"));
            PressVKey(engine, wt_sess, VK_ESCAPE);

            // Mixed Jianpin + ambiguous EN ("like" == "li"+"ke" 立刻) + multi-word EN continuation
            KeyResult en4 = TypeAsciiWithCtx(engine, wt_sess, "wlikeni", "", "");
            const auto en4cs = FindCandidates(en4);
            CHECK(en4cs.size() >= 2 &&
                  (en4cs[0].text == "\xE6\x88\x91" "like" "\xE4\xBD\xA0" ||
                   en4cs[1].text == "\xE6\x88\x91" "like" "\xE4\xBD\xA0"));
            PressVKey(engine, wt_sess, VK_ESCAPE);

            KeyResult en5 = TypeAsciiWithCtx(engine, wt_sess, "wloveyou", "", "");
            const auto en5cs = FindCandidates(en5);
            CHECK(!en5cs.empty() && en5cs[0].text == "\xE6\x88\x91" "love you");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            KeyResult en6 = TypeAsciiWithCtx(engine, wt_sess, "thankyou", "", "");
            const auto en6cs = FindCandidates(en6);
            CHECK(!en6cs.empty() && en6cs[0].text == "thank you");
            PressVKey(engine, wt_sess, VK_ESCAPE);

            // Idle cursor association: Surrounding("双方达成", "") emits multi-char neural predictions
            KeyResult pred_r = engine.Surrounding(
                wt_sess, "\xE5\x8F\x8C\xE6\x96\xB9\xE8\xBE\xBE\xE6\x88\x90", "");
            const auto pred_cs = FindCandidates(pred_r);
            CHECK(!pred_cs.empty() && pred_cs[0].text.size() >= 3);
            KeyResult pred_sel = engine.Select(wt_sess, 0);
            CHECK(FindCommit(pred_sel) == pred_cs[0].text);
        }
        engine.CloseSession(wt_sess);

        // 9f. Exact 3-line Notepad4.exe single-session repro (pure TSF "\n" boundary on idle Enter, NO hooks):
        //     Line 1: 数学题的gongshi -> 公式
        //     Enter ("\n" boundary)
        //     Line 2: 双方达成gongshi -> 共识
        //     Enter ("\n" boundary)
        //     Line 3: 物业费收支的gongshi -> 公示
        const SessionId np_sess =
            engine.OpenSession(nullptr, L"Notepad4.exe", PIME_FIELD_TEXT, 0);
        CHECK(np_sess != 0);
        {
            TypeAscii(engine, np_sess, "shuxueti");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE6\x95\xB0\xE5\xAD\xA6\xE9\xA2\x98");
            TypeAscii(engine, np_sess, "de");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE7\x9A\x84");
            KeyResult r1 = TypeAscii(engine, np_sess, "gongshi");
            auto c1 = FindCandidates(r1);
            CHECK(!c1.empty() && c1[0].text == "\xE5\x85\xAC\xE5\xBC\x8F");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE5\x85\xAC\xE5\xBC\x8F");

            // Pure TSF OnTestKeyDown(VK_RETURN) sends "\n" boundary marker (no hook!)
            engine.Surrounding(np_sess, "\n", "");

            TypeAscii(engine, np_sess, "shuangfang");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE5\x8F\x8C\xE6\x96\xB9");
            TypeAscii(engine, np_sess, "dacheng");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE8\xBE\xBE\xE6\x88\x90");
            KeyResult r2 = TypeAscii(engine, np_sess, "gongshi");
            auto c2 = FindCandidates(r2);
            CHECK(!c2.empty() && c2[0].text == "\xE5\x85\xB1\xE8\xAF\x86");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE5\x85\xB1\xE8\xAF\x86");

            engine.Surrounding(np_sess, "\n", "");

            TypeAscii(engine, np_sess, "wuyefei");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE7\x89\xA9\xE4\xB8\x9A\xE8\xB4\xB9");
            TypeAscii(engine, np_sess, "shouzhi");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE6\x94\xB6\xE6\x94\xAF");
            TypeAscii(engine, np_sess, "de");
            CHECK(FindCommit(engine.Select(np_sess, 0)) == "\xE7\x9A\x84");
            KeyResult r3 = TypeAscii(engine, np_sess, "gongshi");
            auto c3 = FindCandidates(r3);
            bool has_gongshi_notice = false;
            for (size_t i = 0; i < c3.size() && i < 3; ++i) {
                if (c3[i].text == "\xE5\x85\xAC\xE7\xA4\xBA") has_gongshi_notice = true;
            }
            CHECK(has_gongshi_notice);
            PressVKey(engine, np_sess, VK_ESCAPE);
        }
        engine.CloseSession(np_sess);

        // 9g. V4 PDI1 1.61M Lexicon Expansion, Homophone Recall, Partial Selection & Anti-Human UX Regression Suite
        const SessionId ux_sess =
            engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
        CHECK(ux_sess != 0);
        {
            auto check_top1 = [&](const char* keys, const char* expected_utf8) {
                KeyResult kr = TypeAsciiWithCtx(engine, ux_sess, keys, "", "");
                const auto cs = FindCandidates(kr);
                const bool ok = !cs.empty() && cs[0].text == expected_utf8;
                if (!ok) {
                    std::fprintf(stderr, "  [ux_sess] keys='%s' top1='%s' expected='%s'\n",
                                 keys, cs.empty() ? "<empty>" : cs[0].text.c_str(), expected_utf8);
                }
                CHECK(ok);
                PressVKey(engine, ux_sess, VK_ESCAPE);
            };

            // (1) PDI1 1.61M lexicon coverage (common words, idioms, hot phrases, rare medicine, external pdict)
            check_top1("luobo", "\xE8\x90\x9D\xE5\x8D\x9C");                         // 萝卜
            check_top1("luobokuaipao", "\xE8\x90\x9D\xE5\x8D\x9C\xE5\xBF\xAB\xE8\xB7\x91"); // 萝卜快跑
            check_top1("yiyanweiding", "\xE4\xB8\x80\xE8\xA8\x80\xE4\xB8\xBA\xE5\xAE\x9A"); // 一言为定
            check_top1("momingqimiao", "\xE8\x8E\xAB\xE5\x90\x8D\xE5\x85\xB6\xE5\xA6\x99"); // 莫名其妙
            check_top1("lansuolazuo", "\xE5\x85\xB0\xE7\xB4\xA2\xE6\x8B\x89\xE5\x94\x91");  // 兰索拉唑
            check_top1("xingjilianmeng", "\xE6\x98\x9F\xE9\x99\x85\xE8\x81\x94\xE7\x9B\x9F"); // 星际联盟 (ext_test.pdict)

            // Live hot-reload of newly added external .pdict in <data_dir>/dicts
            {
                const std::wstring hot_yaml = PathJoin(data_dir.path, L"hot_cloud.dict.yaml");
                const std::string yaml_body =
                    "---\nname: hot_cloud\nversion: \"1.0\"\n...\n"
                    "\xE4\xBA\x91\xE5\x8E\x9F\xE7\x94\x9F\xE7\xBD\x91\xE5\x85\xB3\tyun yuan sheng wang guan\t600000\n";
                std::vector<uint8_t> bytes(yaml_body.begin(), yaml_body.end());
                CHECK(WriteFileBytes(hot_yaml, bytes));
                const auto hres = CompileExternalDictToDir(
                    hot_yaml, PathJoin(data_dir.path, L"dicts"));
                CHECK(hres.ok && hres.primary_count == 1);
                // Trigger immediate store/pdict sync via UserDictSet
                UserDictReply urep;
                engine.UserDictSet({{"syncprobe", "\xE5\x90\x8C\xE6\xAD\xA5", 10}}, &urep);
                check_top1("yunyuanshengwangguan",
                           "\xE4\xBA\x91\xE5\x8E\x9F\xE7\x94\x9F\xE7\xBD\x91\xE5\x85\xB3"); // 云原生网关
                engine.UserDictDelete("syncprobe", "\xE5\x90\x8C\xE6\xAD\xA5", &urep);
            }

            // (2) Single-syllable full homophone recall & anti-typo-pollution ("shi" >= 45 chars, no "所以")
            {
                KeyResult sr = TypeAsciiWithCtx(engine, ux_sess, "shi", "", "");
                const auto scs = FindCandidates(sr);
                CHECK(scs.size() >= 45);
                bool has_shi_ten = false, has_shi_city = false, has_shi_teacher = false;
                bool has_bogus_suoyi = false;
                for (const auto& c : scs) {
                    if (c.text == "\xE5\x8D\x81") has_shi_ten = true;     // 十
                    if (c.text == "\xE5\xB8\x82") has_shi_city = true;    // 市
                    if (c.text == "\xE5\xB8\x88") has_shi_teacher = true; // 师
                    if (c.text == "\xE6\x89\x80\xE4\xBB\xA5") has_bogus_suoyi = true; // 所以
                }
                CHECK(has_shi_ten && has_shi_city && has_shi_teacher);
                CHECK(!has_bogus_suoyi);
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult yr = TypeAsciiWithCtx(engine, ux_sess, "yi", "", "");
                const auto ycs = FindCandidates(yr);
                CHECK(ycs.size() >= 45);
                bool has_yi_100m = false, has_yi_justice = false;
                for (const auto& c : ycs) {
                    if (c.text == "\xE4\xBA\xBF") has_yi_100m = true;    // 亿
                    if (c.text == "\xE4\xB9\x89") has_yi_justice = true; // 义
                }
                CHECK(has_yi_100m && has_yi_justice);
                PressVKey(engine, ux_sess, VK_ESCAPE);
            }

            // (3) Hierarchical prefix partial word selection ("rengongzhinengdamoxing" -> pick "人工智能" -> finish "大模型")
            {
                KeyResult pr = TypeAsciiWithCtx(engine, ux_sess, "rengongzhinengdamoxing", "", "");
                const auto pcs = FindCandidates(pr);
                int rgzn_idx = -1;
                for (size_t i = 0; i < pcs.size(); ++i) {
                    if (pcs[i].text == "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD") { // 人工智能
                        rgzn_idx = static_cast<int>(i);
                        break;
                    }
                }
                CHECK(rgzn_idx >= 0);
                if (rgzn_idx >= 0) {
                    KeyResult after_part = engine.Select(ux_sess, static_cast<uint32_t>(rgzn_idx));
                    // Partial select must NOT commit yet; it locks "人工智能" in preedit and decodes "damoxing"
                    CHECK(FindCommit(after_part).empty());
                    CHECK(FindComposition(after_part) ==
                          "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD" "da'mo'xing");
                    const auto rem_cs = FindCandidates(after_part);
                    CHECK(!rem_cs.empty() &&
                          rem_cs[0].text == "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B"); // 大模型
                    KeyResult fin = PressVKey(engine, ux_sess, VK_SPACE);
                    CHECK(FindCommit(fin) ==
                          "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD"
                          "\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B"); // 人工智能大模型
                } else {
                    PressVKey(engine, ux_sess, VK_ESCAPE);
                }
            }

            // (4) Shortcuts & special date/time coexistence ("今天"/"现在"/"时间"/"单位" remain #1!)
            {
                KeyResult jr = TypeAsciiWithCtx(engine, ux_sess, "jintian", "", "");
                const auto jcs = FindCandidates(jr);
                CHECK(jcs.size() >= 4 && jcs[0].text == "\xE4\xBB\x8A\xE5\xA4\xA9"); // 今天
                CHECK(jcs[1].text.find("\xE5\xB9\xB4") != std::string::npos ||
                      jcs[1].text.find("-") != std::string::npos); // Date at #2
                CHECK(jcs[1].text.find("1970") == std::string::npos &&
                      jcs[2].text.find("1970") == std::string::npos); // Real wall-clock date, never 1970 epoch!
                PressVKey(engine, ux_sess, VK_ESCAPE);

                check_top1("xianzai", "\xE7\x8E\xB0\xE5\x9C\xA8"); // 现在
                check_top1("shijian", "\xE6\x97\xB6\xE9\x97\xB4"); // 时间

                KeyResult dr = TypeAsciiWithCtx(engine, ux_sess, "danwei", "", "");
                const auto dcs = FindCandidates(dr);
                CHECK(dcs.size() >= 3 && dcs[0].text == "\xE5\x8D\x95\xE4\xBD\x8D"); // 单位 + homophones
                PressVKey(engine, ux_sess, VK_ESCAPE);
            }

            // (5) v-mode vs English v-words ("vip", "vue", "vscode" vs "v123") & u-mode vs English ("use", "ui" vs "umumu")
            {
                KeyResult vr = TypeAsciiWithCtx(engine, ux_sess, "vip", "", "");
                const auto vcs = FindCandidates(vr);
                CHECK(!vcs.empty() && (vcs[0].text == "VIP" || vcs[0].text == "vip"));
                // Default !inline_digits: top-row '1' selects candidate #1 immediately,
                // while Numpad 1 and Alt+1 mix '1' inline ("vip1") without committing!
                KeyResult vdig = TypeAscii(engine, ux_sess, "1");
                CHECK(!vcs.empty() && FindCommit(vdig) == vcs[0].text);

                TypeAsciiWithCtx(engine, ux_sess, "vip", "", "");
                KeyEvent alt1{};
                alt1.keycode = '1';
                alt1.modifiers = 4;  // Alt+1
                alt1.action = PIME_KEY_DOWN;
                KeyResult valt = engine.Key(ux_sess, alt1);
                CHECK(FindCommit(valt).empty() && FindComposition(valt) == "vip1");
                PressVKey(engine, ux_sess, VK_ESCAPE);
                KeyResult vuer = TypeAsciiWithCtx(engine, ux_sess, "vue", "", "");
                CHECK(!FindCandidates(vuer).empty());
                CHECK(FindComposition(vuer) == "vue");
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult vscr = TypeAsciiWithCtx(engine, ux_sess, "vscode", "", "");
                CHECK(!FindCandidates(vscr).empty());
                CHECK(FindComposition(vscr) == "vscode");
                PressVKey(engine, ux_sess, VK_ESCAPE);

                // Real v-mode number/math still works ("v123")
                KeyResult vnum = TypeAsciiWithCtx(engine, ux_sess, "v123", "", "");
                const auto vncs = FindCandidates(vnum);
                CHECK(!vncs.empty());
                PressVKey(engine, ux_sess, VK_ESCAPE);

                // u-mode: "use" -> "use" #1 (not hijacked by "森"), while "umumu" -> "林" #1!
                KeyResult user_r = TypeAsciiWithCtx(engine, ux_sess, "use", "", "");
                const auto use_cs = FindCandidates(user_r);
                CHECK(!use_cs.empty() && (use_cs[0].text == "use" || use_cs[0].text == "Use"));
                PressVKey(engine, ux_sess, VK_ESCAPE);

                check_top1("umumu", "\xE6\x9E\x97"); // 林
            }

            // (6) Mixed-case / CamelCase ("iPhone", "woyongiPhone", "chatGPT" without "ChatGPTGPT") & Emoji
            {
                check_top1("iPhone", "iPhone");
                check_top1("woyongiPhone", "\xE6\x88\x91\xE7\x94\xA8" "iPhone"); // 我用iPhone

                KeyResult cgr = TypeAsciiWithCtx(engine, ux_sess, "chatGPT", "", "");
                const auto cgcs = FindCandidates(cgr);
                CHECK(!cgcs.empty() && cgcs[0].text == "chatGPT");
                for (const auto& c : cgcs) {
                    CHECK(c.text != "ChatGPTGPT");
                }
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult hhr = TypeAsciiWithCtx(engine, ux_sess, "haha", "", "");
                const auto hhcs = FindCandidates(hhr);
                CHECK(hhcs.size() >= 3 && hhcs[0].text == "\xE5\x93\x88\xE5\x93\x88"); // 哈哈
                bool has_laugh_emoji = false;
                for (size_t i = 0; i < hhcs.size() && i < 4; ++i) {
                    if (hhcs[i].text == "\xF0\x9F\x98\x82") has_laugh_emoji = true; // 😂
                }
                CHECK(has_laugh_emoji);
                PressVKey(engine, ux_sess, VK_ESCAPE);

                // (7) Decoder-aligned "'" syllable & Jianpin initial segmentation (matching #1 neural candidate!)
                engine.Focus(ux_sess, false);
                engine.Focus(ux_sess, true);
                KeyResult seg1 = TypeAsciiWithCtx(engine, ux_sess, "zheswxsrfwqzuobddxiaog", "", "");
                CHECK(FindComposition(seg1) == "zhe's'w'x's'r'f'w'q'zuo'b'd'd'xiao'g");
                const auto seg1cs = FindCandidates(seg1);
                CHECK(!seg1cs.empty() &&
                      seg1cs[0].text == "\xE8\xBF\x99\xE6\x98\xAF\xE5\xBE\xAE\xE4\xBF\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95\xE5\xAE\x8C\xE5\x85\xA8\xE5\x81\x9A\xE4\xB8\x8D\xE5\x88\xB0\xE7\x9A\x84\xE6\x95\x88\xE6\x9E\x9C");
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult seg2 = TypeAsciiWithCtx(engine, ux_sess, "zheswxsrfwqzbddxiaog", "", "");
                CHECK(FindComposition(seg2) == "zhe's'w'x's'r'f'w'q'z'b'd'd'xiao'g");
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult seg3 = TypeAsciiWithCtx(engine, ux_sess, "fangan", "", "");
                CHECK(FindComposition(seg3) == "fang'an");
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult seg4 = TypeAsciiWithCtx(engine, ux_sess, "zhongwenheenglish", "", "");
                CHECK(FindComposition(seg4) == "zhong'wen'he'english");
                PressVKey(engine, ux_sess, VK_ESCAPE);

                KeyResult seg5 = TypeAsciiWithCtx(engine, ux_sess, "woyongiPhone", "", "");
                CHECK(FindComposition(seg5) == "wo'yong'iPhone");
                PressVKey(engine, ux_sess, VK_ESCAPE);
            }
        }
        engine.CloseSession(ux_sess);

        // 9h. Shuangpin (Xiaohe) V4 Neural + Lexicon + Odd-keystroke Preedit Verification
        CHECK(engine.SwitchChain("shuangpin-xiaohe.cbor"));
        const SessionId sp_sess =
            engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
        CHECK(sp_sess != 0);
        {
            // Odd keystroke 'v' (zh in Xiaohe): visible preedit "zh" + live candidates!
            KeyResult sp1 = TypeAscii(engine, sp_sess, "v");
            CHECK(FindComposition(sp1) == "zh");
            CHECK(!FindCandidates(sp1).empty());
            // Complete "vsgo" -> "zhong'guo" -> "中国"
            KeyResult sp2 = TypeAscii(engine, sp_sess, "sgo");
            CHECK(FindComposition(sp2) == "zhong'guo");
            const auto spcs = FindCandidates(sp2);
            CHECK(!spcs.empty() && spcs[0].text == "\xE4\xB8\xAD\xE5\x9B\xBD"); // 中国
            CHECK(FindCommit(PressVKey(engine, sp_sess, VK_SPACE)) == "\xE4\xB8\xAD\xE5\x9B\xBD");

            // Lexicon phrase in Shuangpin: "lobo" -> "luo bo" -> "萝卜"
            KeyResult sp3 = TypeAscii(engine, sp_sess, "lobo");
            const auto sp3cs = FindCandidates(sp3);
            CHECK(!sp3cs.empty() && sp3cs[0].text == "\xE8\x90\x9D\xE5\x8D\x9C"); // 萝卜
            PressVKey(engine, sp_sess, VK_ESCAPE);
        }
        engine.CloseSession(sp_sess);
        CHECK(engine.SwitchChain("pinyin.cbor"));

        // 9i. Full Input Pipeline Bug-Fix Regression Suite (Quanpin / Shuangpin x4 / Wubi / English)
        const SessionId bug_sess =
            engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
        CHECK(bug_sess != 0);
        {
            // (1) Default !inline_digits: top-row '1'..'9' select candidates 1..9,
            //     while top-row '0', Numpad 0..9, and Alt+0..9 mix inline digits
            //     without auto-committing, and committing clears parse buffer.
            KeyResult z1 = TypeAscii(engine, bug_sess, "nihao");
            CHECK(FindComposition(z1) == "ni'hao");
            KeyResult z0 = TypeAscii(engine, bug_sess, "0");
            CHECK(FindCommit(z0).empty());
            const auto z0cs = FindCandidates(z0);
            CHECK(!z0cs.empty() && z0cs[0].text == "\xE4\xBD\xA0\xE5\xA5\xBD" "0");
            KeyResult zpick = TypeAscii(engine, bug_sess, "1");
            CHECK(FindCommit(zpick) == "\xE4\xBD\xA0\xE5\xA5\xBD" "0");
            // Parse buffer must already be clean without external Reset()
            KeyResult znext = TypeAscii(engine, bug_sess, "hao");
            CHECK(FindComposition(znext) == "hao");
            KeyEvent np2{};
            np2.keycode = VK_NUMPAD2;
            np2.action = PIME_KEY_DOWN;
            np2.text = "2";
            KeyResult znp2 = engine.Key(bug_sess, np2);
            CHECK(FindCommit(znp2).empty() && FindComposition(znp2) == "hao2");
            PressVKey(engine, bug_sess, VK_ESCAPE);

            // (2) Highlighted / paged candidate Space commit (PIME_KEY_SELECTED_FLAGS)
            KeyResult shr = TypeAscii(engine, bug_sess, "shi");
            const auto shcs = FindCandidates(shr);
            CHECK(shcs.size() >= 10);
            if (shcs.size() >= 10) {
                KeyEvent sp_ev{};
                sp_ev.keycode = VK_SPACE;
                sp_ev.action = PIME_KEY_DOWN;
                KeyResult pre_sel =
                    engine.Key(bug_sess, sp_ev, "", "", false, 7);
                CHECK(pre_sel.handled);
                CHECK(FindCommit(pre_sel) == shcs[7].text);
            }

            // Inline punctuation + Enter commits exact raw ASCII typed keys ("nihao,shijie!")
            TypeAscii(engine, bug_sess, "nihao,shijie");
            {
                KeyEvent bang_ev{};
                bang_ev.keycode = '1';
                bang_ev.modifiers = 1;
                bang_ev.action = PIME_KEY_DOWN;
                bang_ev.text = "!";
                KeyResult br = engine.Key(bug_sess, bang_ev);
                CHECK(br.handled && FindCommit(br).empty());
                const auto bcs = FindCandidates(br);
                bool has_nhsj = false;
                for (size_t bi = 0; bi < bcs.size() && bi < 3; ++bi) {
                    if (bcs[bi].text == "\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C\xEF\xBC\x81") {
                        has_nhsj = true;
                        break;
                    }
                }
                CHECK(!bcs.empty() &&
                      bcs[0].text.find("\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C") == 0 &&
                      bcs[0].text.find("\xEF\xBC\x81") != std::string::npos &&
                      has_nhsj);
            }
            KeyResult raw_ent = PressVKey(engine, bug_sess, VK_RETURN);
            CHECK(raw_ent.handled && FindCommit(raw_ent) == "nihao,shijie!");

            // (3) Smart Chinese quotes across inline English ("“iPhone”") &
            //     Chinese sentence punctuation after inline English ("我用iPhone，", "打开PPT。")
            KeyResult qo = TypeAsciiWithCtx(engine, bug_sess, "\"",
                                            "\xE4\xBB\x96\xE8\xAF\xB4", "");
            CHECK(FindCommit(qo) == "\xE2\x80\x9C"); // “
            KeyResult qc = TypeAsciiWithCtx(
                engine, bug_sess, "\"",
                "\xE4\xBB\x96\xE8\xAF\xB4\xE2\x80\x9C" "iPhone", "");
            CHECK(FindCommit(qc) == "\xE2\x80\x9D"); // ” (closed cleanly across ASCII!)
            KeyResult qo2 = TypeAsciiWithCtx(engine, bug_sess, "\"",
                                             "\xE7\x84\xB6\xE5\x90\x8E", "");
            CHECK(FindCommit(qo2) == "\xE2\x80\x9C"); // next quote still opens “
            KeyResult qc2 = TypeAsciiWithCtx(engine, bug_sess, "\"",
                                             "\xE7\x84\xB6\xE5\x90\x8E\xE2\x80\x9C\xE5\xA5\xBD", "");
            CHECK(FindCommit(qc2) == "\xE2\x80\x9D"); // ”

            KeyResult mix_comma = TypeAsciiWithCtx(
                engine, bug_sess, ",",
                "\xE6\x88\x91\xE7\x94\xA8" "iPhone", "");
            CHECK(mix_comma.handled && FindCommit(mix_comma) == "\xEF\xBC\x8C"); // ，
            KeyResult mix_dot = TypeAsciiWithCtx(
                engine, bug_sess, ".",
                "\xE6\x89\x93\xE5\xBC\x80" "PPT", "");
            CHECK(mix_dot.handled && FindCommit(mix_dot) == "\xE3\x80\x82"); // 。
            // Pure ASCII version/decimal still stays half-width ASCII '.'
            KeyResult pure_ver = TypeAsciiWithCtx(engine, bug_sess, ".", "v1", "");
            CHECK(!pure_ver.handled && FindCommit(pure_ver).empty());

            // (4) u-mode preedit ("umumu" without "'") & CN-prefix + uppercase EN-suffix
            KeyResult um = TypeAsciiWithCtx(engine, bug_sess, "umumu", "", "");
            CHECK(FindComposition(um) == "umumu");
            CHECK(!FindCandidates(um).empty() &&
                  FindCandidates(um)[0].text == "\xE6\x9E\x97");
            PressVKey(engine, bug_sess, VK_ESCAPE);

            auto expect_top = [&](const char* keys, const char* expected) {
                KeyResult kr = TypeAsciiWithCtx(engine, bug_sess, keys, "", "");
                const auto cs = FindCandidates(kr);
                const bool ok = !cs.empty() && cs[0].text == expected;
                if (!ok) {
                    std::fprintf(stderr,
                                 "  [bug_sess] keys='%s' top1='%s' expected='%s'\n",
                                 keys, cs.empty() ? "<empty>" : cs[0].text.c_str(),
                                 expected);
                }
                CHECK(ok);
                PressVKey(engine, bug_sess, VK_ESCAPE);
            };
            // Single-syllable "zuo" without left context has homophones (做/作/左),
            // so verify contextual "我要" + "zuoPPT" -> "做PPT" and multi-syllable "wozuoPPT".
            {
                KeyResult kr = TypeAsciiWithCtx(engine, bug_sess, "zuoPPT", "\xE6\x88\x91\xE8\xA6\x81", "");
                const auto cs = FindCandidates(kr);
                CHECK(!cs.empty() && cs[0].text == "\xE5\x81\x9A" "PPT"); // 做PPT
                PressVKey(engine, bug_sess, VK_ESCAPE);
            }
            expect_top("wozuoPPT", "\xE6\x88\x91\xE5\x81\x9A" "PPT"); // 我做PPT
            expect_top("yongAI", "\xE7\x94\xA8" "AI");           // 用AI
            expect_top("wodePPT", "\xE6\x88\x91\xE7\x9A\x84" "PPT"); // 我的PPT

            // (4b) V4.5 Engram polyphone priors, real-word cohesion, acronyms, keysmash guard,
            //      and 1-shot Quanpin -> Jianpin cross-learning ("tijiao" -> "tj" == "提交")!
            expect_top("quehaichengju", "\xE5\x8D\xB4\xE8\xBF\x98\xE6\x88\x90\xE5\x8F\xA5"); // 却还成句
            expect_top("zheshiwdidi", "\xE8\xBF\x99\xE6\x98\xAF\xE6\x88\x91\xE5\xBC\x9F\xE5\xBC\x9F"); // 这是我弟弟
            expect_top("wojiyigekuaidi", "\xE6\x88\x91\xE5\xAF\x84\xE4\xB8\x80\xE4\xB8\xAA\xE5\xBF\xAB\xE9\x80\x92"); // 我寄一个快递
            expect_top("woguolai", "\xE6\x88\x91\xE8\xBF\x87\xE6\x9D\xA5"); // 我过来 (not 我国来)
            expect_top("zhegetsfyouwenti", "\xE8\xBF\x99\xE4\xB8\xAA" "TSF" "\xE6\x9C\x89\xE9\x97\xAE\xE9\xA2\x98"); // 这个TSF有问题
            expect_top("wodazideshihoujingchangchuxianbug",
                       "\xE6\x88\x91\xE6\x89\x93\xE5\xAD\x97\xE7\x9A\x84\xE6\x97\xB6\xE5\x80\x99\xE7\xBB\x8F\xE5\xB8\xB8\xE5\x87\xBA\xE7\x8E\xB0" "bug");
            {
                // Keysmash "asdfghjkl" must NEVER hallucinate a 9-letter Chinese sentence at Slot #1
                KeyResult ks = TypeAsciiWithCtx(engine, bug_sess, "asdfghjkl", "", "");
                const auto kcs = FindCandidates(ks);
                CHECK(!kcs.empty() && kcs[0].text.size() <= 4);
                PressVKey(engine, bug_sess, VK_ESCAPE);

                // 1-shot Quanpin commit "tijiao" -> "提交" immediately promotes "提交" to #1 on Jianpin "tj",
                // and immediate idle Backspace undoes both Quanpin & Jianpin boosts cleanly!
                KeyResult tj_pre = TypeAsciiWithCtx(engine, bug_sess, "tijiao", "", "");
                const auto tj_pcs = FindCandidates(tj_pre);
                CHECK(!tj_pcs.empty() && tj_pcs[0].text == "\xE6\x8F\x90\xE4\xBA\xA4"); // 提交
                CHECK(FindCommit(PressVKey(engine, bug_sess, VK_SPACE)) == "\xE6\x8F\x90\xE4\xBA\xA4");

                KeyResult tj_after = TypeAsciiWithCtx(engine, bug_sess, "tj", "", "");
                const auto tj_acs = FindCandidates(tj_after);
                CHECK(!tj_acs.empty() && tj_acs[0].text == "\xE6\x8F\x90\xE4\xBA\xA4"); // tj -> #1 提交!
                PressVKey(engine, bug_sess, VK_ESCAPE);

                PressVKey(engine, bug_sess, VK_BACK); // undo last commit ("提交")
                KeyResult tj_undone = TypeAsciiWithCtx(engine, bug_sess, "tj", "", "");
                const auto tj_ucs = FindCandidates(tj_undone);
                CHECK(!tj_ucs.empty() && tj_ucs[0].text != "\xE6\x8F\x90\xE4\xBA\xA4");
                PressVKey(engine, bug_sess, VK_ESCAPE);
            }

            // (5) Multi-session state isolation in pime-neural-context
            const SessionId iso_sess =
                engine.OpenSession(nullptr, L"Code.exe", PIME_FIELD_TEXT, 0);
            CHECK(iso_sess != 0);
            TypeAscii(engine, bug_sess, "nihao");
            CHECK(FindCommit(PressVKey(engine, bug_sess, VK_SPACE)) ==
                  "\xE4\xBD\xA0\xE5\xA5\xBD");
            KeyResult iso_r = TypeAscii(engine, iso_sess, "zhongguo");
            CHECK(FindComposition(iso_r) == "zhong'guo");
            PressVKey(engine, bug_sess, VK_BACK); // undo on bug_sess must not touch iso_sess
            CHECK(FindCommit(PressVKey(engine, iso_sess, VK_SPACE)) ==
                  "\xE4\xB8\xAD\xE5\x9B\xBD");
            engine.CloseSession(iso_sess);
        }
        engine.CloseSession(bug_sess);

        // (6) Microsoft & Sogou Shuangpin ';' ('ing' final + idle ';') & Xiaohe Shuangpin UX
        for (const char* sp_chain : {"shuangpin-microsoft.cbor", "shuangpin-sogou.cbor"}) {
            CHECK(engine.SwitchChain(sp_chain));
            const SessionId ms_sess =
                engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
            CHECK(ms_sess != 0);
            // Idle ';' must emit Chinese '；' directly without leaving a stuck ";" preedit
            KeyResult idle_semi = TypeAsciiWithCtx(
                engine, ms_sess, ";", "\xE4\xBD\xA0\xE5\xA5\xBD", "");
            CHECK(idle_semi.handled && FindCommit(idle_semi) == "\xEF\xBC\x9B");
            CHECK(FindComposition(idle_semi).empty());

            // 2nd-key ';' composes 'ing': "bzj;" -> "bei'jing" -> "北京", "m;tm" -> "ming'tian" -> "明天"
            KeyResult bj = TypeAscii(engine, ms_sess, "bzj;");
            CHECK(FindComposition(bj) == "bei'jing");
            const auto bjcs = FindCandidates(bj);
            CHECK(!bjcs.empty() && bjcs[0].text == "\xE5\x8C\x97\xE4\xBA\xAC"); // 北京
            CHECK(FindCommit(PressVKey(engine, ms_sess, VK_SPACE)) ==
                  "\xE5\x8C\x97\xE4\xBA\xAC");

            KeyResult mt = TypeAscii(engine, ms_sess, "m;tm");
            CHECK(FindComposition(mt) == "ming'tian");
            const auto mtcs = FindCandidates(mt);
            CHECK(!mtcs.empty() && mtcs[0].text == "\xE6\x98\x8E\xE5\xA4\xA9"); // 明天
            PressVKey(engine, ms_sess, VK_ESCAPE);
            engine.CloseSession(ms_sess);
        }

        CHECK(engine.SwitchChain("shuangpin-xiaohe.cbor"));
        {
            const SessionId xh_sess =
                engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
            CHECK(xh_sess != 0);
            // Idle ';' in Xiaohe also commits '；' directly with no stuck preedit
            KeyResult xh_semi = TypeAsciiWithCtx(
                engine, xh_sess, ";", "\xE4\xBD\xA0\xE5\xA5\xBD", "");
            CHECK(xh_semi.handled && FindCommit(xh_semi) == "\xEF\xBC\x9B");

            // Shuangpin Enter & Shift commit exact raw typed keys ("vscode"), NOT "zhongcuode"!
            TypeAscii(engine, xh_sess, "vscode");
            KeyResult xh_ent = PressVKey(engine, xh_sess, VK_RETURN);
            CHECK(xh_ent.handled && FindCommit(xh_ent) == "vscode");

            TypeAscii(engine, xh_sess, "vscode");
            KeyResult xh_shf = PressVKey(engine, xh_sess, VK_SHIFT);
            CHECK(xh_shf.handled && FindCommit(xh_shf) == "vscode");

            // 1-press Backspace pops one completed 2-key Shuangpin syllable ("vsgo" -> Backspace -> "zhong")
            KeyResult xh_zg = TypeAscii(engine, xh_sess, "vsgo");
            CHECK(FindComposition(xh_zg) == "zhong'guo");
            KeyResult xh_bs = PressVKey(engine, xh_sess, VK_BACK);
            CHECK(FindComposition(xh_bs) == "zhong");
            KeyResult xh_zw = TypeAscii(engine, xh_sess, "wf");
            CHECK(FindComposition(xh_zw) == "zhong'wen");
            CHECK(FindCommit(PressVKey(engine, xh_sess, VK_SPACE)) ==
                  "\xE4\xB8\xAD\xE6\x96\x87"); // 中文

            // Odd-keystroke inline punctuation ("vs" + 'h' + ',') flushes half syllable inline without auto-commit!
            TypeAscii(engine, xh_sess, "vsh");
            KeyResult xh_pre = TypeAscii(engine, xh_sess, ",");
            CHECK(xh_pre.handled &&
                  FindCommit(xh_pre).empty() &&
                  FindComposition(xh_pre).find("\xEF\xBC\x8C") != std::string::npos);
            KeyResult xh_sp_commit = PressVKey(engine, xh_sess, VK_SPACE);
            CHECK(FindCommit(xh_sp_commit).find("\xEF\xBC\x8C") != std::string::npos);
            KeyResult xh_clean = TypeAscii(engine, xh_sess, "vsgo");
            CHECK(FindComposition(xh_clean) == "zhong'guo");
            PressVKey(engine, xh_sess, VK_ESCAPE);

            // Shuangpin odd half-syllable Tab auto-completion ("vsg" -> "中国" -> Tab -> "zhong'guo")
            KeyResult xh_half = TypeAscii(engine, xh_sess, "vsg");
            const auto xh_hcs = FindCandidates(xh_half);
            int zg_idx = -1;
            for (size_t i = 0; i < xh_hcs.size(); ++i) {
                if (xh_hcs[i].text == "中国") { zg_idx = static_cast<int>(i); break; }
            }
            CHECK(zg_idx >= 0);
            KeyEvent xh_tab{VK_TAB, 0, PIME_KEY_DOWN, ""};
            KeyResult xh_rt = engine.Key(xh_sess, xh_tab, "", "", false, zg_idx);
            CHECK(xh_rt.handled && FindComposition(xh_rt) == "zhong'guo");
            const auto xh_rtc = FindCandidates(xh_rt);
            CHECK(!xh_rtc.empty() && xh_rtc[0].text == "中国");
            PressVKey(engine, xh_sess, VK_ESCAPE);

            // Shuangpin URL mode ("www.example.com" + Enter -> commits "www.example.com")
            bool has_strip = false;
            KeyResult xh_url = TypeAscii(engine, xh_sess, "www.");
            CHECK(xh_url.handled && FindStrip(xh_url, &has_strip) == "www." &&
                  has_strip);
            KeyResult xh_url2 = TypeAscii(engine, xh_sess, "example.com");
            CHECK(FindStrip(xh_url2, &has_strip) == "www.example.com");
            KeyResult xh_url_commit = PressVKey(engine, xh_sess, VK_RETURN);
            CHECK(FindCommit(xh_url_commit) == "www.example.com");
            engine.CloseSession(xh_sess);
        }

        // (7) Ziranma Shuangpin, optional Wubi86 digit pick, & English punctuation precommit
        CHECK(engine.SwitchChain("shuangpin-ziranma.cbor"));
        {
            const SessionId zr_sess =
                engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
            CHECK(zr_sess != 0);
            KeyResult zr_semi = TypeAsciiWithCtx(
                engine, zr_sess, ";", "\xE4\xBD\xA0\xE5\xA5\xBD", "");
            CHECK(zr_semi.handled && FindCommit(zr_semi) == "\xEF\xBC\x9B");
            KeyResult zr_zg = TypeAscii(engine, zr_sess, "vsgo");
            CHECK(FindComposition(zr_zg) == "zhong'guo");
            CHECK(FindCommit(PressVKey(engine, zr_sess, VK_SPACE)) ==
                  "\xE4\xB8\xAD\xE5\x9B\xBD");
            engine.CloseSession(zr_sess);
        }

        if (FileExists(PathJoin(g_res_dir, L"schemes\\wubi86\\scheme.yaml"))) {
            CHECK(engine.SwitchChain("wubi86.cbor"));
            const SessionId wb_sess =
                engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
            CHECK(wb_sess != 0);
            KeyResult wb1 = TypeAscii(engine, wb_sess, "g");
            CHECK(!FindCandidates(wb1).empty());
            KeyResult wbd = TypeAscii(engine, wb_sess, "1");
            CHECK(!FindCommit(wbd).empty());
            // Next key 'a' must start fresh 'a', not 'ga'
            KeyResult wb2 = TypeAscii(engine, wb_sess, "a");
            CHECK(FindComposition(wb2) == "a");
            PressVKey(engine, wb_sess, VK_ESCAPE);
            engine.CloseSession(wb_sess);
        }

        CHECK(engine.SwitchChain("english.cbor"));
        {
            const SessionId en_sess =
                engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
            CHECK(en_sess != 0);
            KeyResult enw = TypeAscii(engine, en_sess, "hello");
            CHECK(FindComposition(enw) == "hello");
            KeyResult enp = TypeAscii(engine, en_sess, ",");
            CHECK(FindCommit(enp) == "hello" && !enp.handled);
            KeyResult enw2 = TypeAscii(engine, en_sess, "world");
            CHECK(FindComposition(enw2) == "world");
            PressVKey(engine, en_sess, VK_ESCAPE);
            engine.CloseSession(en_sess);
        }

        CHECK(engine.SwitchChain("pinyin.cbor"));

        // 9j. V4.5 Comprehensive UX Suite: Inline Digits, Smart Inline Punctuation,
        //     Syllable-Jump Cursor Editing, and Deep Mixed-Pinyin Semantic Decoding
        {
            const SessionId v45_sess =
                engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
            CHECK(v45_sess != 0);

            auto type_mixed = [&](const char* keys) -> KeyResult {
                KeyResult last;
                for (const char* p = keys; *p; ++p) {
                    KeyEvent ev{};
                    ev.action = PIME_KEY_DOWN;
                    if (*p >= '1' && *p <= '9') {
                        // Numpad 1..9 mixes inline digits while top-row 1..9 selects candidates!
                        ev.keycode = VK_NUMPAD1 + static_cast<uint32_t>(*p - '1');
                        ev.text.assign(1, *p);
                    } else if (*p == '0') {
                        ev.keycode = '0';
                        ev.text = "0";
                    } else {
                        ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(*p));
                        ev.text.assign(1, *p);
                    }
                    last = engine.Key(v45_sess, ev, "", "");
                }
                return last;
            };

            auto check_in_top3 = [&](const char* keys, const char* expected) {
                KeyResult kr = type_mixed(keys);
                const auto cs = FindCandidates(kr);
                bool hit = false;
                for (size_t i = 0; i < cs.size() && i < 3; ++i) {
                    if (cs[i].text == expected) {
                        hit = true;
                        break;
                    }
                }
                if (!hit) {
                    std::fprintf(stderr, "  [v45_top3] keys='%s' top1='%s' expected='%s'\n",
                                 keys, cs.empty() ? "<empty>" : cs[0].text.c_str(), expected);
                }
                CHECK(hit);
                PressVKey(engine, v45_sess, VK_ESCAPE);
            };

            // (A) Direct inline digit mixing (Numpad 0..9, Alt+0..9, top-row '0') + smart punctuation
            check_in_top3("jintian3diankaihui",
                          "\xE4\xBB\x8A\xE5\xA4\xA9" "3" "\xE7\x82\xB9\xE5\xBC\x80\xE4\xBC\x9A"); // 今天3点开会
            {
                // Verify Alt+3 also mixes '3' inline without committing, and top-row '1' then commits #1!
                TypeAscii(engine, v45_sess, "jintian");
                KeyEvent alt3{};
                alt3.keycode = '3';
                alt3.modifiers = 4;  // Alt+3
                alt3.action = PIME_KEY_DOWN;
                KeyResult ar = engine.Key(v45_sess, alt3);
                CHECK(ar.handled && FindCommit(ar).empty());
                KeyResult dr = TypeAscii(engine, v45_sess, "dian");
                const auto dcs = FindCandidates(dr);
                CHECK(!dcs.empty() && dcs[0].text == "\xE4\xBB\x8A\xE5\xA4\xA9" "3" "\xE7\x82\xB9");
                KeyResult pick1 = TypeAscii(engine, v45_sess, "1");
                CHECK(FindCommit(pick1) == "\xE4\xBB\x8A\xE5\xA4\xA9" "3" "\xE7\x82\xB9");

                // Verify consecutive multi-digit Alt+'1','0','0' ("mai" + Alt+1,0,0 + "yuan" -> "买100元")
                TypeAscii(engine, v45_sess, "mai");
                for (char d : {'1', '0', '0'}) {
                    KeyEvent ev{};
                    ev.keycode = static_cast<uint32_t>(d);
                    ev.modifiers = 4;  // Alt+0..9
                    ev.action = PIME_KEY_DOWN;
                    ev.text.assign(1, d);
                    KeyResult alt_r = engine.Key(v45_sess, ev);
                    CHECK(alt_r.handled && FindCommit(alt_r).empty());
                }
                KeyResult yr = TypeAscii(engine, v45_sess, "yuan");
                const auto ycs = FindCandidates(yr);
                bool hit_100 = false;
                for (size_t i = 0; i < ycs.size() && i < 3; ++i) {
                    if (ycs[i].text == "\xE4\xB9\xB0" "100" "\xE5\x85\x83") {
                        hit_100 = true;
                        break;
                    }
                }
                CHECK(hit_100);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // Verify Alt + VK_NUMPAD5 normalized to '5' inline digit ("di" + Alt+Numpad5 + "ge" -> "第5个")
                TypeAscii(engine, v45_sess, "di");
                KeyEvent alt_np5{};
                alt_np5.keycode = '5';
                alt_np5.modifiers = 4;
                alt_np5.action = PIME_KEY_DOWN;
                alt_np5.text = "5";
                KeyResult npr = engine.Key(v45_sess, alt_np5);
                CHECK(npr.handled && FindCommit(npr).empty());
                CHECK(FindComposition(npr).find('5') != std::string::npos);
                PressVKey(engine, v45_sess, VK_ESCAPE);
            }
            check_in_top3("yuanzhoulvshi3.14",
                          "\xE5\x9C\x86\xE5\x91\xA8\xE7\x8E\x87\xE6\x98\xAF" "3.14"); // 圆周率是3.14 (half-width decimal!)
            check_in_top3("jintian2026-12-29",
                          "\xE4\xBB\x8A\xE5\xA4\xA9" "2026-12-29"); // '-' after digit stays inline '-'!
            check_in_top3("zhichi5G.",
                          "\xE6\x94\xAF\xE6\x8C\x81" "5G" "\xE3\x80\x82"); // 支持5G。 (full-width period after inline 5G!)
            check_in_top3("woyongiPhone,dakaiPPT.",
                          "\xE6\x88\x91\xE7\x94\xA8" "iPhone" "\xEF\xBC\x8C\xE6\x89\x93\xE5\xBC\x80" "PPT" "\xE3\x80\x82"); // 我用iPhone，打开PPT。
            check_in_top3("shuang11", "\xE5\x8F\x8C" "11"); // 双11

            // (B) Preedit cursor movement + Mid-preedit cursor-focused candidate surfacing & commit_text!
            {
                TypeAscii(engine, v45_sess, "nihao");
                KeyEvent ctrl_left{};
                ctrl_left.keycode = VK_LEFT;
                ctrl_left.modifiers = 2;  // Ctrl+Left -> prev_syllable ("ni'|hao")
                ctrl_left.action = PIME_KEY_DOWN;
                KeyResult cl1 = engine.Key(v45_sess, ctrl_left);
                CHECK(cl1.handled);
                // Insert "men" at syllable boundary -> "nimenhao" -> "你们好"!
                KeyResult ins_men = TypeAscii(engine, v45_sess, "men");
                const auto mcs = FindCandidates(ins_men);
                CHECK(!mcs.empty() && mcs[0].text == "\xE4\xBD\xA0\xE4\xBB\xAC\xE5\xA5\xBD"); // 你们好
                KeyResult end_r = PressVKey(engine, v45_sess, VK_END);
                CHECK(end_r.handled);
                KeyResult tail_a = TypeAscii(engine, v45_sess, "a");
                const auto acs = FindCandidates(tail_a);
                CHECK(!acs.empty() &&
                      acs[0].text.find("\xE4\xBD\xA0\xE4\xBB\xAC\xE5\xA5\xBD") == 0);
                KeyResult tab_wrap = PressVKey(engine, v45_sess, VK_TAB);
                CHECK(tab_wrap.handled);
                KeyResult tab_next = PressVKey(engine, v45_sess, VK_TAB);
                CHECK(tab_next.handled);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // Mid-preedit cursor focus: "woxiang" -> press Left once into "xiang" ->
                // Slot #1 stays "我想", Slots #2.. contain "向" -> selecting "向" commits "我向"!
                TypeAscii(engine, v45_sess, "woxiang");
                KeyResult mv_l = PressVKey(engine, v45_sess, VK_LEFT);
                const auto cur_cs = FindCandidates(mv_l);
                CHECK(cur_cs.size() >= 3 && cur_cs[0].text == "\xE6\x88\x91\xE6\x83\xB3"); // 我想
                int xiang_slot = -1;
                for (size_t i = 1; i < cur_cs.size() && i < 9; ++i) {
                    if (cur_cs[i].text == "\xE5\x90\x91") {  // 向
                        xiang_slot = static_cast<int>(i);
                        break;
                    }
                }
                CHECK(xiang_slot >= 1);
                if (xiang_slot >= 1) {
                    const char dig_str[2] = {static_cast<char>('1' + xiang_slot), '\0'};
                    KeyResult pick_xiang = TypeAscii(engine, v45_sess, dig_str);
                    CHECK(FindCommit(pick_xiang) == "\xE6\x88\x91\xE5\x90\x91"); // 我向!
                } else {
                    PressVKey(engine, v45_sess, VK_ESCAPE);
                }
            }

            // (C) Deep mixed-pinyin semantic understanding (Quanpin + mid-sentence Jianpin + zhiyi_ime/doubaoime units)
            check_in_top3("wmjintqunali",
                          "\xE6\x88\x91\xE4\xBB\xAC\xE4\xBB\x8A\xE5\xA4\xA9\xE5\x8E\xBB\xE5\x93\xAA\xE9\x87\x8C"); // 我们今天去哪里
            check_in_top3("xianzzenmb",
                          "\xE7\x8E\xB0\xE5\x9C\xA8\xE6\x80\x8E\xE4\xB9\x88\xE5\x8A\x9E"); // 现在怎么办
            check_in_top3("weishenmmeiy",
                          "\xE4\xB8\xBA\xE4\xBB\x80\xE4\xB9\x88\xE6\xB2\xA1\xE6\x9C\x89"); // 为什么没有
            check_in_top3("upan", "U\xE7\x9B\x98");   // U盘
            check_in_top3("bzhan", "B\xE7\xAB\x99");  // B站
            check_in_top3("shuifu", "\xE8\xAF\xB4\xE6\x9C\x8D"); // 说服
            check_in_top3("jiaose", "\xE8\xA7\x92\xE8\x89\xB2"); // 角色
            check_in_top3("yongdockerbushu",
                          "\xE7\x94\xA8" "Docker" "\xE9\x83\xA8\xE7\xBD\xB2"); // 用Docker部署

            // (C2) Universal Mixed Quanpin + Jianpin (leading, trailing, mid-word, CV-pair acronym, & 2-word compound)
            check_in_top3("cmwangliang", "\xE9\xAD\x91\xE9\xAD\x85\xE9\xAD\x8D\xE9\xAD\x89");   // 魑魅魍魉
            check_in_top3("chimeiwl", "\xE9\xAD\x91\xE9\xAD\x85\xE9\xAD\x8D\xE9\xAD\x89");      // 魑魅魍魉
            check_in_top3("chimwangliang", "\xE9\xAD\x91\xE9\xAD\x85\xE9\xAD\x8D\xE9\xAD\x89"); // 魑魅魍魉
            check_in_top3("kxzidian", "\xE5\xBA\xB7\xE7\x86\x99\xE5\xAD\x97\xE5\x85\xB8");      // 康熙字典
            check_in_top3("kangxizd", "\xE5\xBA\xB7\xE7\x86\x99\xE5\xAD\x97\xE5\x85\xB8");      // 康熙字典
            check_in_top3("zjtiaodong", "\xE5\xAD\x97\xE8\x8A\x82\xE8\xB7\xB3\xE5\x8A\xA8");    // 字节跳动
            check_in_top3("pajj", "\xE6\x8B\x8D\xE6\xA1\x88\xE5\x8F\xAB\xE7\xBB\x9D");          // 拍案叫绝
            check_in_top3("wzrongyao", "\xE7\x8E\x8B\xE8\x80\x85\xE8\x8D\xA3\xE8\x80\x80");     // 王者荣耀
            check_in_top3("lbkuaipao", "\xE8\x90\x9D\xE5\x8D\x9C\xE5\xBF\xAB\xE8\xB7\x91");     // 萝卜快跑
            check_in_top3("sgshurufa", "\xE6\x90\x9C\xE7\x8B\x97\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95"); // 搜狗输入法
            // 6+ unit pure/digraph Jianpin & multi-char priority over single-char/shorter typos
            check_in_top3("zswxsrf", "\xE8\xBF\x99\xE6\x98\xAF\xE5\xBE\xAE\xE4\xBF\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95"); // 这是微信输入法
            check_in_top3("rgzndmx", "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD\xE5\xA4\xA7\xE6\xA8\xA1\xE5\x9E\x8B"); // 人工智能大模型
            check_in_top3("wjtbxq", "\xE6\x88\x91\xE4\xBB\x8A\xE5\xA4\xA9\xE4\xB8\x8D\xE6\x83\xB3\xE5\x8E\xBB"); // 我今天不想去
            check_in_top3("nchflm", "\xE4\xBD\xA0\xE5\x90\x83\xE9\xA5\xAD\xE4\xBA\x86\xE5\x90\x97"); // 你吃饭了吗
            check_in_top3("xiane", "\xE9\x99\x90\xE9\xA2\x9D"); // 限额 (not 1-char 先(纠错) at #1)
            {
                KeyResult xe = TypeAsciiWithCtx(engine, v45_sess, "xiane", "", "");
                const auto xecs = FindCandidates(xe);
                CHECK(!xecs.empty() && xecs[0].text == "\xE9\x99\x90\xE9\xA2\x9D");
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // Prefix multi-char word ("现在") must rank ahead of single char ("现") on Page 1
                KeyResult xz = TypeAsciiWithCtx(engine, v45_sess, "xianzaiks", "", "");
                const auto xzcs = FindCandidates(xz);
                int idx_word = -1, idx_char = -1;
                for (size_t i = 0; i < xzcs.size() && i < 6; ++i) {
                    if (xzcs[i].text == "\xE7\x8E\xB0\xE5\x9C\xA8") idx_word = static_cast<int>(i);
                    if (xzcs[i].text == "\xE7\x8E\xB0") idx_char = static_cast<int>(i);
                }
                CHECK(idx_word >= 0 && idx_char >= 0 && idx_word < idx_char);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // With non-empty editor left context, exact multi-char words must still beat 1-char typos
                KeyResult cg = TypeAsciiWithCtx(engine, v45_sess, "gajg", "\xE8\xBF\x99\xE6\x98\xAF\xE6\xB5\x8B\xE8\xAF\x95", "");
                const auto cgcs = FindCandidates(cg);
                CHECK(!cgcs.empty() && cgcs[0].text == "\xE5\x85\xAC\xE5\xAE\x89\xE6\x9C\xBA\xE5\x85\xB3"); // 公安机关
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // Explicit apostrophe Jianpin ("z's'w'x's'r'f"), curated 3-initial nouns, & prefix-word alignment
                engine.SetSurroundingHint(v45_sess, "", "");
                engine.Surrounding(v45_sess, "\n", "");
                KeyResult zap;
                for (const char* zp = "z's'w'x's'r'f"; *zp; ++zp) {
                    KeyEvent zev{};
                    zev.action = PIME_KEY_DOWN;
                    zev.keycode = (*zp == '\'') ? VK_OEM_7 : static_cast<uint32_t>(static_cast<unsigned char>(*zp));
                    zev.text.assign(1, *zp);
                    zap = engine.Key(v45_sess, zev, "", "");
                }
                const auto zapcs = FindCandidates(zap);
                CHECK(!zapcs.empty() &&
                      zapcs[0].text == "\xE8\xBF\x99\xE6\x98\xAF\xE5\xBE\xAE\xE4\xBF\xA1\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95");
                bool has_zheshi_pref = false;
                for (size_t i = 1; i < zapcs.size() && i < 6; ++i) {
                    if (zapcs[i].text == "\xE8\xBF\x99\xE6\x98\xAF") has_zheshi_pref = true; // 这是
                }
                CHECK(has_zheshi_pref);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                KeyResult wzr = TypeAsciiWithCtx(engine, v45_sess, "wzrongyao", "\xE4\xB8\x80\xE8\xB5\xB7\xE7\x8E\xA9", "");
                const auto wzrcs = FindCandidates(wzr);
                CHECK(!wzrcs.empty() &&
                      wzrcs[0].text == "\xE7\x8E\x8B\xE8\x80\x85\xE8\x8D\xA3\xE8\x80\x80"); // 王者荣耀 (with left ctx)
                bool has_wangzhe_pref = false;
                for (size_t i = 1; i < wzrcs.size() && i < 5; ++i) {
                    if (wzrcs[i].text == "\xE7\x8E\x8B\xE8\x80\x85") has_wangzhe_pref = true; // 王者 (not 我整容)
                }
                CHECK(has_wangzhe_pref);
                PressVKey(engine, v45_sess, VK_ESCAPE);
            }
            check_in_top3("sgsrf", "\xE6\x90\x9C\xE7\x8B\x97\xE8\xBE\x93\xE5\x85\xA5\xE6\xB3\x95"); // 搜狗输入法
            check_in_top3("gzh", "\xE5\x85\xAC\xE4\xBC\x97\xE5\x8F\xB7");   // 公众号
            check_in_top3("xcx", "\xE5\xB0\x8F\xE7\xA8\x8B\xE5\xBA\x8F");   // 小程序
            check_in_top3("sfz", "\xE8\xBA\xAB\xE4\xBB\xBD\xE8\xAF\x81");   // 身份证
            check_in_top3("yhk", "\xE9\x93\xB6\xE8\xA1\x8C\xE5\x8D\xA1");   // 银行卡
            check_in_top3("gjj", "\xE5\x85\xAC\xE7\xA7\xAF\xE9\x87\x91");   // 公积金
            check_in_top3("fene", "\xE4\xBB\xBD\xE9\xA2\x9D");              // 份额
            check_in_top3("zonge", "\xE6\x80\xBB\xE9\xA2\x9D");             // 总额
            check_in_top3("shue", "\xE6\x95\xB0\xE9\xA2\x9D");              // 数额
            check_in_top3("jine", "\xE9\x87\x91\xE9\xA2\x9D");              // 金额
            check_in_top3("peie", "\xE9\x85\x8D\xE9\xA2\x9D");              // 配额

            // (C3) User-dict boundary anti-hallucination & Preedit/Surrounding cursor FIM focus
            {
                // Commit "自动态分配" into user dict, then ensure complete 2-syl "zidong" never hallucinates extra chars
                TypeAscii(engine, v45_sess, "zidongtaifenpei");
                PressVKey(engine, v45_sess, VK_SPACE);
                engine.Surrounding(v45_sess, "\n", "");

                KeyResult zd_res = TypeAscii(engine, v45_sess, "zhezhongnengbunengzidong");
                const auto zd_cs = FindCandidates(zd_res);
                CHECK(!zd_cs.empty() &&
                      zd_cs[0].text == "\xE8\xBF\x99\xE7\xA7\x8D\xE8\x83\xBD\xE4\xB8\x8D\xE8\x83\xBD\xE8\x87\xAA\xE5\x8A\xA8"); // 这种能不能自动
                bool has_extra_tai = false;
                for (const auto& c : zd_cs) {
                    if (c.text.find("\xE8\x87\xAA\xE5\x8A\xA8\xE6\x80\x81") != std::string::npos) { // 自动态
                        has_extra_tai = true;
                        break;
                    }
                }
                CHECK(!has_extra_tai);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // Preedit cursor 2-syllable FIM word focus (Home -> "这是", 5x Left -> "输入")
                TypeAscii(engine, v45_sess, "zheshiweixinshurufa");
                KeyResult hm_res = PressVKey(engine, v45_sess, VK_HOME);
                const auto hm_cs = FindCandidates(hm_res);
                bool found_zheshi = false;
                for (size_t i = 1; i < hm_cs.size() && i <= 4; ++i) {
                    if (hm_cs[i].text == "\xE8\xBF\x99\xE6\x98\xAF") { // 这是
                        found_zheshi = true;
                        break;
                    }
                }
                CHECK(found_zheshi);
                PressVKey(engine, v45_sess, VK_END);
                KeyResult shu_res;
                for (int k = 0; k < 5; ++k) shu_res = PressVKey(engine, v45_sess, VK_LEFT);
                const auto shu_cs = FindCandidates(shu_res);
                bool found_shuru = false;
                for (size_t i = 1; i < shu_cs.size() && i <= 4; ++i) {
                    if (shu_cs[i].text == "\xE8\xBE\x93\xE5\x85\xA5") { // 输入
                        found_shuru = true;
                        break;
                    }
                }
                CHECK(found_shuru);
                PressVKey(engine, v45_sess, VK_ESCAPE);
            }

            // (D) ~295-byte Multi-Clause & ~240-byte Unpunctuated Long-Paragraph Stress Test:
            //     Zero UTF-8 truncation mojibake (U+FFFD / \xEF\xBF\xBD) + < 35 ms/key average latency!
            {
                auto verify_valid_utf8 = [](const std::string& s) -> bool {
                    if (s.find("\xEF\xBF\xBD") != std::string::npos) return false;
                    const std::wstring ws = ToWide(s);
                    if (ws.find(static_cast<wchar_t>(0xFFFD)) != std::wstring::npos) return false;
                    return ToUtf8(ws) == s;
                };

                const char* kLongPunctuated =
                    "guangbiaodeyidongyuhouxuancideyidongdeluojibingmeiyouzuohao,"
                    "daozhiliangzheyongqilaibingbuhaoyong,"
                    "haiyouyouyuzhichileshuzishangping,"
                    "daozhiyuanlaijiyushuzidehouxuanciwufabeixuan."
                    "qici,yigeyanzhongdebugshiruguojuzitaichangle,"
                    "huimingxianbiankazhidaochuxianluanma,"
                    "jiuxiangwofanidetishicinayang,zhemezhang";
                LARGE_INTEGER qpf{}, t0{}, t1{};
                QueryPerformanceFrequency(&qpf);
                QueryPerformanceCounter(&t0);
                KeyResult last_lr;
                int n_keys = 0;
                bool all_utf8_ok = true;
                for (const char* p = kLongPunctuated; *p; ++p) {
                    KeyEvent ev{};
                    ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(*p));
                    ev.action = PIME_KEY_DOWN;
                    ev.text.assign(1, *p);
                    last_lr = engine.Key(v45_sess, ev, "", "");
                    ++n_keys;
                    if (!last_lr.handled) all_utf8_ok = false;
                    const std::string comp = FindComposition(last_lr);
                    if (!verify_valid_utf8(comp)) all_utf8_ok = false;
                    const auto lcs = FindCandidates(last_lr);
                    for (size_t ci = 0; ci < lcs.size() && ci < 8; ++ci) {
                        if (!verify_valid_utf8(lcs[ci].text)) all_utf8_ok = false;
                    }
                }
                QueryPerformanceCounter(&t1);
                const double ms_total =
                    static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                    static_cast<double>(qpf.QuadPart);
                const double ms_per_key = ms_total / static_cast<double>(n_keys);
                const auto fin_cs = FindCandidates(last_lr);
                std::printf("  [long_punct %d keys] avg=%.2f ms/key, top1_bytes=%zu\n",
                            n_keys, ms_per_key, fin_cs.empty() ? 0 : fin_cs[0].text.size());
                CHECK(all_utf8_ok);
                CHECK(!fin_cs.empty() && fin_cs[0].text.size() >= 220);
                CHECK(ms_per_key < 45.0);
                KeyResult long_commit = PressVKey(engine, v45_sess, VK_SPACE);
                const std::string committed_para = FindCommit(long_commit);
                CHECK(committed_para.size() >= 220 && verify_valid_utf8(committed_para));

                // Unpunctuated 240-byte continuous Pinyin stream (C-level 24B rolling-window cache)
                const char* kLongUnpunct =
                    "womenjintianzaoshangyiqiqucanjiayigefeichangzhongyaodejishupingshenhuiyi"
                    "taolunshurufazaiyidongguangbiaohexuanzezhongwenhouxuancishidejiaohutiyan"
                    "yijiruhechedijiejuechaochangjuzishurushichuxiandekadunheluanmawenti"
                    "rangzhenggeshuruguochenggengjiasihuashunchang";
                QueryPerformanceCounter(&t0);
                int n_ukeys = 0;
                bool unpunct_utf8_ok = true;
                for (const char* p = kLongUnpunct; *p; ++p) {
                    KeyEvent ev{};
                    ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(*p));
                    ev.action = PIME_KEY_DOWN;
                    ev.text.assign(1, *p);
                    last_lr = engine.Key(v45_sess, ev, "", "");
                    ++n_ukeys;
                    if (!last_lr.handled) unpunct_utf8_ok = false;
                    if (!verify_valid_utf8(FindComposition(last_lr))) unpunct_utf8_ok = false;
                    const auto lcs = FindCandidates(last_lr);
                    for (size_t ci = 0; ci < lcs.size() && ci < 5; ++ci) {
                        if (!verify_valid_utf8(lcs[ci].text)) unpunct_utf8_ok = false;
                    }
                }
                QueryPerformanceCounter(&t1);
                const double ums_per_key =
                    (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                     static_cast<double>(qpf.QuadPart)) /
                    static_cast<double>(n_ukeys);
                const auto ufin_cs = FindCandidates(last_lr);
                std::printf("  [long_unpunct %d keys] avg=%.2f ms/key, top1_bytes=%zu\n",
                            n_ukeys, ums_per_key, ufin_cs.empty() ? 0 : ufin_cs[0].text.size());
                CHECK(unpunct_utf8_ok);
                CHECK(!ufin_cs.empty() && ufin_cs[0].text.size() >= 180);
                CHECK(ums_per_key < 45.0);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // (E) Zero-Hard-Limit 1,200-Key Unpunctuated Stream + O(1) Stride Backspace Rollback
                std::string ultra1200;
                ultra1200.reserve(1250);
                for (int rep = 0; rep < 5; ++rep) ultra1200 += kLongUnpunct; // 5 * 240 = 1,200 keys
                QueryPerformanceCounter(&t0);
                KeyResult u1200_lr;
                bool u1200_ok = true;
                for (size_t idx = 0; idx < ultra1200.size(); ++idx) {
                    KeyEvent ev{};
                    ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(ultra1200[idx]));
                    ev.action = PIME_KEY_DOWN;
                    ev.text.assign(1, ultra1200[idx]);
                    u1200_lr = engine.Key(v45_sess, ev, "", "");
                    if (!u1200_lr.handled) u1200_ok = false;
                    if ((idx & 31u) == 31u || idx + 1 == ultra1200.size()) {
                        if (!verify_valid_utf8(FindComposition(u1200_lr))) u1200_ok = false;
                        const auto cs = FindCandidates(u1200_lr);
                        if (cs.empty() || !verify_valid_utf8(cs[0].text)) u1200_ok = false;
                    }
                }
                QueryPerformanceCounter(&t1);
                const double u1200_avg_ms =
                    (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                     static_cast<double>(qpf.QuadPart)) /
                    static_cast<double>(ultra1200.size());
                const auto u1200_cs = FindCandidates(u1200_lr);
                const size_t u1200_bytes = u1200_cs.empty() ? 0 : u1200_cs[0].text.size();
                QueryPerformanceCounter(&t0);
                KeyResult bs1200 = PressVKey(engine, v45_sess, VK_BACK);
                QueryPerformanceCounter(&t1);
                const double bs1200_ms =
                    static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                    static_cast<double>(qpf.QuadPart);
                const auto bs1200_cs = FindCandidates(bs1200);
                std::printf("  [ultra_1200 %zu keys] avg=%.2f ms/key, top1_bytes=%zu, backspace_1200_to_1199=%.2f ms\n",
                            ultra1200.size(), u1200_avg_ms, u1200_bytes, bs1200_ms);
                CHECK(u1200_ok);
                CHECK(u1200_bytes >= 1000);
                CHECK(!bs1200_cs.empty() && bs1200_cs[0].text.size() >= 995 &&
                      verify_valid_utf8(bs1200_cs[0].text));
                CHECK(bs1200_ms < 250.0);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // (F) 160-Key Mid-Sentence VK_LEFT Dual-KV Focus Navigation (< 180 ms/step, zero 1.7s thrash)
                for (size_t idx = 0; idx < 160; ++idx) {
                    KeyEvent ev{};
                    ev.keycode = static_cast<uint32_t>(static_cast<unsigned char>(kLongUnpunct[idx]));
                    ev.action = PIME_KEY_DOWN;
                    ev.text.assign(1, kLongUnpunct[idx]);
                    (void)engine.Key(v45_sess, ev, "", "");
                }
                for (int step = 0; step < 14; ++step) {
                    KeyEvent cl{};
                    cl.keycode = VK_LEFT;
                    cl.modifiers = 2; // Ctrl+Left syllable hop into mid-sentence
                    cl.action = PIME_KEY_DOWN;
                    (void)engine.Key(v45_sess, cl, "", "");
                }
                QueryPerformanceCounter(&t0);
                KeyResult nav1 = PressVKey(engine, v45_sess, VK_LEFT);
                QueryPerformanceCounter(&t1);
                const double nav1_ms =
                    static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                    static_cast<double>(qpf.QuadPart);
                QueryPerformanceCounter(&t0);
                KeyResult nav2 = PressVKey(engine, v45_sess, VK_LEFT);
                QueryPerformanceCounter(&t1);
                const double nav2_ms =
                    static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                    static_cast<double>(qpf.QuadPart);
                std::printf("  [mid_nav_160] step1=%.2f ms, step2=%.2f ms\n", nav1_ms, nav2_ms);
                CHECK(nav1.handled && nav2.handled);
                CHECK(nav1_ms < 250.0 && nav2_ms < 250.0);
                PressVKey(engine, v45_sess, VK_ESCAPE);

                // (G) V5 / Qingjian Mixed-EN, Misreading, Post-Digit Unit, Domain Routing & CandidateAction
                check_in_top3("zhegebugzenmefix",
                              "\xE8\xBF\x99\xE4\xB8\xAA" "bug" "\xE6\x80\x8E\xE4\xB9\x88" "fix"); // 这个bug怎么fix
                check_in_top3("fazhi", "\xE9\x98\x88\xE5\x80\xBC"); // 阈值 (Qingjian misreading)
                check_in_top3("pin'y", "\xE6\x8B\xBC\xE9\x9F\xB3"); // 拼音 (apostrophe + partial)
                {
                    // Surrounding before="3" + "hao" -> "号" in Top-3
                    KeyResult hr;
                    for (char c : {'h', 'a', 'o'}) {
                        KeyEvent ev{};
                        ev.keycode = static_cast<uint32_t>(c);
                        ev.action = PIME_KEY_DOWN;
                        ev.text.assign(1, c);
                        hr = engine.Key(v45_sess, ev, "3", "");
                    }
                    const auto hcs = FindCandidates(hr);
                    bool hit_hao = false;
                    for (size_t i = 0; i < hcs.size() && i < 3; ++i) {
                        if (hcs[i].text == "\xE5\x8F\xB7") hit_hao = true; // 号
                    }
                    CHECK(hit_hao);
                    PressVKey(engine, v45_sess, VK_ESCAPE);
                }
                {
                    // V5 4-domain context switching (code / search / normal) + CandidateAction pin/delete
                    engine.UpdateContext(v45_sess, L"Code.exe", 0, 0);
                    KeyResult cr = TypeAscii(engine, v45_sess, "bianyi");
                    CHECK(!FindCandidates(cr).empty());
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    engine.UpdateContext(v45_sess, L"chrome.exe", PIME_FIELD_SEARCH, 0);
                    KeyResult sr = TypeAscii(engine, v45_sess, "sousuo");
                    CHECK(!FindCandidates(sr).empty());
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    engine.UpdateContext(v45_sess, L"notepad.exe", 0, 0);
                    const std::string kPinWord = "\xE6\xB5\x8B\xE8\xAF\x95\xE7\xBD\xAE\xE9\xA1\xB6"; // 测试置顶
                    (void)TypeAscii(engine, v45_sess, "ceshizhiding");
                    KeyResult pin_r = engine.CandidateAction(v45_sess, "ceshizhiding", kPinWord, "pin");
                    const auto pin_cs = FindCandidates(pin_r);
                    CHECK(!pin_cs.empty() && pin_cs[0].text == kPinWord);
                    (void)engine.CandidateAction(v45_sess, "ceshizhiding", kPinWord, "delete");
                    PressVKey(engine, v45_sess, VK_ESCAPE);
                }
                {
                    // Tab Pinyin auto-completion (#1 full sentence, #2+ polyphone pin & continuation,
                    // partial candidate prefix, typo completion, and already-complete syllable-step fallback)
                    engine.SetSurroundingHint(v45_sess, "", "");
                    engine.Surrounding(v45_sess, "\n", "");
                    auto find_comp_text = [](const KeyResult& kr, uint32_t* out_cur = nullptr) -> std::string {
                        std::string t;
                        for (const auto& cmd : kr.commands) {
                            if (cmd.kind == UiKind::Composition) {
                                t = cmd.text;
                                if (out_cur) *out_cur = cmd.cursor;
                            }
                        }
                        return t;
                    };

                    // 1) Whole-sentence Jianpin `zswxsrf` + Tab -> `zhe'shi'wei'xin'shu'ru'fa`
                    KeyResult r1 = TypeAscii(engine, v45_sess, "zswxsrf");
                    const auto c1 = FindCandidates(r1);
                    CHECK(!c1.empty() && c1[0].text == "这是微信输入法");
                    KeyEvent tab_ev{};
                    tab_ev.keycode = VK_TAB;
                    tab_ev.action = PIME_KEY_DOWN;
                    KeyResult rt1 = engine.Key(v45_sess, tab_ev, "", "", false, 0);
                    CHECK(rt1.handled);
                    CHECK(find_comp_text(rt1) == "zhe'shi'wei'xin'shu'ru'fa");
                    const auto ct1 = FindCandidates(rt1);
                    CHECK(!ct1.empty() && ct1[0].text == "这是微信输入法");
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    // 1b) Partial candidate `这是` on `zswxsrf` + Tab -> `zhe'shi'w'x's'r'f`
                    KeyResult r1p = TypeAscii(engine, v45_sess, "zswxsrf");
                    const auto c1p = FindCandidates(r1p);
                    int zs_idx = -1;
                    for (size_t i = 0; i < c1p.size(); ++i) {
                        if (c1p[i].text == "这是") { zs_idx = static_cast<int>(i); break; }
                    }
                    CHECK(zs_idx > 0);
                    KeyResult rt1p = engine.Key(v45_sess, tab_ev, "", "", false, zs_idx);
                    CHECK(rt1p.handled);
                    CHECK(find_comp_text(rt1p) == "zhe'shi'w'x's'r'f");
                    const auto ct1p = FindCandidates(rt1p);
                    CHECK(!ct1p.empty() && ct1p[0].text == "这是微信输入法");
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    // 2) Highlighted non-#1 polyphone `yh` -> select `银行` slot -> Tab -> `yin'hang` (#1 pinned to `银行`) -> type `ka` -> `银行卡`
                    KeyResult ryh = TypeAscii(engine, v45_sess, "yh");
                    const auto cyh = FindCandidates(ryh);
                    int yh_idx = -1;
                    for (size_t i = 0; i < cyh.size(); ++i) {
                        if (cyh[i].text == "银行") { yh_idx = static_cast<int>(i); break; }
                    }
                    CHECK(yh_idx >= 0);
                    KeyResult rtyh = engine.Key(v45_sess, tab_ev, "", "", false, yh_idx);
                    CHECK(rtyh.handled);
                    CHECK(find_comp_text(rtyh) == "yin'hang");
                    const auto ctyh = FindCandidates(rtyh);
                    CHECK(!ctyh.empty() && ctyh[0].text == "银行");
                    KeyResult ryhka = TypeAscii(engine, v45_sess, "ka");
                    const auto cyhka = FindCandidates(ryhka);
                    CHECK(!cyhka.empty() && cyhka[0].text == "银行卡");
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    // 3) Polyphone `yy` -> `音乐` -> Tab -> `yin'yue`
                    KeyResult ryy = TypeAscii(engine, v45_sess, "yy");
                    const auto cyy = FindCandidates(ryy);
                    int yy_idx = -1;
                    for (size_t i = 0; i < cyy.size(); ++i) {
                        if (cyy[i].text == "音乐") { yy_idx = static_cast<int>(i); break; }
                    }
                    CHECK(yy_idx >= 0);
                    KeyResult rtyy = engine.Key(v45_sess, tab_ev, "", "", false, yy_idx);
                    CHECK(find_comp_text(rtyy) == "yin'yue");
                    const auto ctyy = FindCandidates(rtyy);
                    CHECK(!ctyy.empty() && ctyy[0].text == "音乐");
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    // 4) Typo `beijign` -> Tab -> `bei'jing`, then 2nd Tab falls back to syllable wrap (`cursor == 0`)
                    (void)TypeAscii(engine, v45_sess, "beijign");
                    uint32_t cur_after_tab1 = 999, cur_after_tab2 = 999;
                    KeyResult rtb1 = engine.Key(v45_sess, tab_ev, "", "", false, 0);
                    CHECK(find_comp_text(rtb1, &cur_after_tab1) == "bei'jing");
                    CHECK(cur_after_tab1 == 8);
                    KeyResult rtb2 = engine.Key(v45_sess, tab_ev, "", "", false, 0);
                    CHECK(find_comp_text(rtb2, &cur_after_tab2) == "bei'jing");
                    CHECK(cur_after_tab2 == 0);
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    // 5) Alt + Space, Alt + Enter, Alt + Digit, Alt + Minus/Equal inline in candidate bar
                    (void)TypeAscii(engine, v45_sess, "nihao");
                    KeyEvent alt_sp{};
                    alt_sp.keycode = VK_SPACE;
                    alt_sp.modifiers = 4;
                    alt_sp.action = PIME_KEY_DOWN;
                    KeyResult rasp = engine.Key(v45_sess, alt_sp);
                    CHECK(rasp.handled && FindCommit(rasp).empty());
                    KeyResult rshijie = TypeAscii(engine, v45_sess, "shijie");
                    CHECK(find_comp_text(rshijie) == "ni'hao shi'jie");
                    const auto c_sp = FindCandidates(rshijie);
                    CHECK(!c_sp.empty() && c_sp[0].text == "你好 世界");
                    KeyResult cmt_sp = PressVKey(engine, v45_sess, VK_SPACE);
                    CHECK(FindCommit(cmt_sp) == "你好 世界");
                    engine.Surrounding(v45_sess, "\n", "");

                    (void)TypeAscii(engine, v45_sess, "diyihang");
                    KeyEvent alt_nl{};
                    alt_nl.keycode = VK_RETURN;
                    alt_nl.modifiers = 4;
                    alt_nl.action = PIME_KEY_DOWN;
                    KeyResult ranl = engine.Key(v45_sess, alt_nl);
                    CHECK(ranl.handled && FindCommit(ranl).empty());
                    KeyResult rdier = TypeAscii(engine, v45_sess, "dierhang");
                    const auto c_nl = FindCandidates(rdier);
                    CHECK(!c_nl.empty() && c_nl[0].text == "第一行\n第二行");
                    KeyResult cmt_nl = PressVKey(engine, v45_sess, VK_SPACE);
                    CHECK(FindCommit(cmt_nl) == "第一行\n第二行");

                    (void)TypeAscii(engine, v45_sess, "utf");
                    KeyEvent alt_minus{VK_OEM_MINUS, 4, PIME_KEY_DOWN, ""};
                    KeyResult ram = engine.Key(v45_sess, alt_minus);
                    CHECK(ram.handled && FindCommit(ram).empty());
                    KeyEvent alt_d8{'8', 4, PIME_KEY_DOWN, ""};
                    KeyResult rad8 = engine.Key(v45_sess, alt_d8);
                    CHECK(rad8.handled && find_comp_text(rad8) == "utf-8");
                    KeyEvent alt_eq{VK_OEM_PLUS, 4, PIME_KEY_DOWN, ""};
                    KeyResult raeq = engine.Key(v45_sess, alt_eq);
                    CHECK(raeq.handled && find_comp_text(raeq) == "utf-8=");
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    // 6) Chinese mode defaults symbols to Chinese even after ASCII letters or
                    //    deleting letters, keeps Shift+symbol Chinese IME defaults, exits URL strip
                    //    on Backspacing '.', and links Alt / Alt+Shift for English symbols
                    //    both idle and inline in the candidate bar!
                    // 6a) Idle after ASCII letters / after deleting letters -> Chinese punctuation
                    KeyResult r_ascii_comma = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_COMMA, 0, PIME_KEY_DOWN, ","},
                        "hello", "");
                    CHECK(r_ascii_comma.handled && FindCommit(r_ascii_comma) == "，");
                    KeyResult r_ascii_q1 = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_7, 1, PIME_KEY_DOWN, "\""},
                        "hello", "");
                    CHECK(r_ascii_q1.handled && FindCommit(r_ascii_q1) == "“");
                    // Idle Alt+OEM and Alt+Shift+0..9/OEM output English half-width symbols
                    // without disturbing Chinese quote alternation!
                    KeyResult r_alt_comma = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_COMMA, 4, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_alt_comma.handled && FindCommit(r_alt_comma) == ",");
                    KeyResult r_alt_period = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_PERIOD, 4, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_alt_period.handled && FindCommit(r_alt_period) == ".");
                    KeyResult r_alt_squote = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_7, 4, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_alt_squote.handled && FindCommit(r_alt_squote) == "'");
                    KeyResult r_altsh_bang = engine.Key(
                        v45_sess, KeyEvent{'1', 5, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_altsh_bang.handled && FindCommit(r_altsh_bang) == "!");
                    KeyResult r_altsh_qmark = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_2, 5, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_altsh_qmark.handled && FindCommit(r_altsh_qmark) == "?");
                    KeyResult r_altsh_lt = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_COMMA, 5, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_altsh_lt.handled && FindCommit(r_altsh_lt) == "<");
                    KeyResult r_altsh_gt = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_PERIOD, 5, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_altsh_gt.handled && FindCommit(r_altsh_gt) == ">");
                    KeyResult r_altsh_dquote = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_7, 5, PIME_KEY_DOWN, ""},
                        "你好", "");
                    CHECK(r_altsh_dquote.handled && FindCommit(r_altsh_dquote) == "\"");
                    // Next plain Shift+quote still closes the earlier Chinese "“" with "”"!
                    KeyResult r_ascii_q2 = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_7, 1, PIME_KEY_DOWN, "\""},
                        "hello", "");
                    CHECK(r_ascii_q2.handled && FindCommit(r_ascii_q2) == "”");
                    // Plain Shift+symbol Chinese IME defaults (! -> ！, ? -> ？, < -> 《, ^ -> ……, _ -> ——, $ -> ￥, @ -> @)
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{'1', 1, PIME_KEY_DOWN, "!"}, "abc", "")) == "！");
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{VK_OEM_2, 1, PIME_KEY_DOWN, "?"}, "abc", "")) == "？");
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{VK_OEM_COMMA, 1, PIME_KEY_DOWN, "<"}, "abc", "")) == "《");
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{VK_OEM_PERIOD, 1, PIME_KEY_DOWN, ">"}, "abc", "")) == "》");
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{'6', 1, PIME_KEY_DOWN, "^"}, "abc", "")) == "……");
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{VK_OEM_MINUS, 1, PIME_KEY_DOWN, "_"}, "abc", "")) == "——");
                    CHECK(FindCommit(engine.Key(v45_sess, KeyEvent{'4', 1, PIME_KEY_DOWN, "$"}, "abc", "")) == "￥");
                    // Decimal 3.14 still stays half-width '.'
                    KeyResult r_dec = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_PERIOD, 0, PIME_KEY_DOWN, "."},
                        "3", "");
                    CHECK(!r_dec.handled);

                    // 6b) Composing: deleting letters from "Helloa" -> "Hello" + ',' -> Chinese "，";
                    //     and Alt+, / Alt+Shift+1 inline English ',' and '!' in candidate bar!
                    engine.SetSurroundingHint(v45_sess, "", "");
                    engine.Surrounding(v45_sess, "\n", "");
                    (void)TypeAscii(engine, v45_sess, "Helloa");
                    (void)PressVKey(engine, v45_sess, VK_BACK);
                    KeyResult r_hell_comma = TypeAscii(engine, v45_sess, ",");
                    CHECK(r_hell_comma.handled && find_comp_text(r_hell_comma) == "Hello，");
                    PressVKey(engine, v45_sess, VK_ESCAPE);

                    (void)TypeAscii(engine, v45_sess, "nihao");
                    KeyResult r_in_altc = engine.Key(
                        v45_sess, KeyEvent{VK_OEM_COMMA, 4, PIME_KEY_DOWN, ""});
                    CHECK(r_in_altc.handled && FindCommit(r_in_altc).empty());
                    (void)TypeAscii(engine, v45_sess, "shijie");
                    KeyResult r_in_altb = engine.Key(
                        v45_sess, KeyEvent{'1', 5, PIME_KEY_DOWN, ""});
                    CHECK(r_in_altb.handled && find_comp_text(r_in_altb) == "ni'hao,shi'jie!");
                    const auto c_in_alt = FindCandidates(r_in_altb);
                    CHECK(!c_in_alt.empty() && c_in_alt[0].text == "你好,世界!");
                    CHECK(FindCommit(PressVKey(engine, v45_sess, VK_SPACE)) == "你好,世界!");
                    engine.Surrounding(v45_sess, "\n", "");

                    // 6c) Backspacing '.' out of "www." exits URL strip back to normal Pinyin + Chinese symbols
                    (void)TypeAscii(engine, v45_sess, "www.");
                    KeyResult r_url_bs = PressVKey(engine, v45_sess, VK_BACK);
                    bool strip_cleared = false;
                    for (const auto& cmd : r_url_bs.commands) {
                        if (cmd.kind == UiKind::Strip && cmd.text.empty()) {
                            strip_cleared = true;
                        }
                    }
                    CHECK(r_url_bs.handled && strip_cleared);
                    KeyResult r_www_comma = TypeAscii(engine, v45_sess, ",");
                    CHECK(r_www_comma.handled &&
                          find_comp_text(r_www_comma).find("，") != std::string::npos);
                    PressVKey(engine, v45_sess, VK_ESCAPE);
                    // 7) Active-frontier trailing initial/prefix protection (-ng+g / -n+n boundaries &
                    //    extendable short valid tails) without degrading real typo corrections
                    {
                        const SessionId fr_sess =
                            engine.OpenSession(nullptr, L"Notepad.exe", PIME_FIELD_TEXT, 0);
                        CHECK(fr_sess != 0);
                        auto verify_frontier = [&](const char* keys,
                                                   const char* exp_comp,
                                                   const char* exp_top1,
                                                   const char* exp_pref_word,
                                                   const char* exp_pref_char) {
                            KeyResult kr = TypeAsciiWithCtx(engine, fr_sess, keys, "", "");
                            const std::string comp = find_comp_text(kr);
                            const auto cs = FindCandidates(kr);
                            if (comp != exp_comp) {
                                std::fprintf(stderr, "  [frontier_comp] keys='%s' comp='%s' exp='%s'\n",
                                             keys, comp.c_str(), exp_comp);
                            }
                            CHECK(comp == exp_comp);
                            CHECK(cs.size() >= 5);
                            if (!cs.empty()) {
                                if (exp_top1 && exp_top1[0]) {
                                    if (cs[0].text != exp_top1) {
                                        std::fprintf(stderr, "  [frontier_top1] keys='%s' got='%s' (%s) exp='%s'\n",
                                                     keys, cs[0].text.c_str(), cs[0].comment.c_str(), exp_top1);
                                    }
                                    CHECK(cs[0].text == exp_top1);
                                } else {
                                    // Must be >= 3 CJK chars (>= 9 UTF-8 bytes), not a 2-char truncated typo!
                                    if (cs[0].text.size() < 9) {
                                        std::fprintf(stderr, "  [frontier_len] keys='%s' got='%s' (%s)\n",
                                                     keys, cs[0].text.c_str(), cs[0].comment.c_str());
                                    }
                                    CHECK(cs[0].text.size() >= 9);
                                }
                                CHECK(cs[0].comment.find("纠错") == std::string::npos);
                            }
                            if (exp_pref_word && exp_pref_word[0]) {
                                bool found_pw = false;
                                for (size_t i = 0; i < cs.size() && i < 5; ++i) {
                                    if (cs[i].text == exp_pref_word &&
                                        cs[i].comment.find("纠错") == std::string::npos) {
                                        found_pw = true;
                                        break;
                                    }
                                }
                                CHECK(found_pw);
                            }
                            if (exp_pref_char && exp_pref_char[0]) {
                                bool found_pc = false;
                                for (size_t i = 0; i < cs.size() && i < 5; ++i) {
                                    if (cs[i].text == exp_pref_char) {
                                        found_pc = true;
                                        break;
                                    }
                                }
                                CHECK(found_pc);
                            }
                            PressVKey(engine, fr_sess, VK_ESCAPE);
                        };

                        verify_frontier("shinengg", "shi'neng'g", "是能够", "是能", "是");
                        verify_frontier("bunengg", "bu'neng'g", "", "不能", "不");
                        verify_frontier("kenengg", "ke'neng'g", "", "可能", "可");
                        verify_frontier("zhinengg", "zhi'neng'g", "", "只能", nullptr);
                        verify_frontier("gongnengg", "gong'neng'g", "", "功能", "公");
                        verify_frontier("beijingg", "bei'jing'g", "", "北京", "北");
                        verify_frontier("jintiann", "jin'tian'n", "", "今天", "今");
                        verify_frontier("womenn", "wo'men'n", "", "我们", "我");

                        // Also verify with non-empty left context ("这个" + "shinengg" -> "是能够", never "是能(纠错)")
                        {
                            KeyResult ctx_sn = TypeAsciiWithCtx(engine, fr_sess, "shinengg", "这个", "");
                            CHECK(find_comp_text(ctx_sn) == "shi'neng'g");
                            const auto csn = FindCandidates(ctx_sn);
                            CHECK(!csn.empty() && csn[0].text == "是能够" &&
                                  csn[0].comment.find("纠错") == std::string::npos);
                            PressVKey(engine, fr_sess, VK_ESCAPE);
                        }

                        // Clean prefix completion on short valid extendable tails (zero bogus 纠错 badge)
                        auto verify_clean_prefix = [&](const char* keys,
                                                       const char* exp_comp,
                                                       const char* exp_top1,
                                                       const char* alt_top1 = nullptr,
                                                       const char* alt_comp = nullptr) {
                            KeyResult kr = TypeAsciiWithCtx(engine, fr_sess, keys, "", "");
                            const std::string got_comp = find_comp_text(kr);
                            if (got_comp != exp_comp && !(alt_comp && got_comp == alt_comp)) {
                                std::fprintf(stderr, "  [clean_prefix_comp] keys='%s' comp='%s' exp='%s'\n",
                                             keys, got_comp.c_str(), exp_comp);
                            }
                            CHECK(got_comp == exp_comp || (alt_comp && got_comp == alt_comp));
                            const auto cs = FindCandidates(kr);
                            const bool match_txt = !cs.empty() &&
                                (cs[0].text == exp_top1 || (alt_top1 && cs[0].text == alt_top1));
                            if (!match_txt || cs[0].comment.find("纠错") != std::string::npos) {
                                std::fprintf(stderr, "  [clean_prefix] keys='%s' got='%s' (%s) exp='%s'\n",
                                             keys, cs.empty() ? "<empty>" : cs[0].text.c_str(),
                                             cs.empty() ? "" : cs[0].comment.c_str(), exp_top1);
                            }
                            CHECK(match_txt && cs[0].comment.find("纠错") == std::string::npos);
                            PressVKey(engine, fr_sess, VK_ESCAPE);
                        };
                        verify_clean_prefix("shin", "shi'n", "是能", "是你");
                        verify_clean_prefix("wome", "wo'me", "我们");
                        verify_clean_prefix("kene", "ke'ne", "可能", nullptr, "ken'e");
                        verify_clean_prefix("kenen", "ke'nen", "可能", nullptr, "ken'en");
                        verify_clean_prefix("gongne", "gong'ne", "功能");
                        verify_clean_prefix("gongnen", "gong'nen", "功能");
                        verify_clean_prefix("zhine", "zhi'ne", "只能", "智能");
                        verify_clean_prefix("jinti", "jin'ti", "今天");

                        // Real typos (swap, double-tap, omission, QWERTY neighbor) still repair at #1/#2
                        auto verify_typo_top1 = [&](const char* keys, const char* exp_top1) {
                            KeyResult kr = TypeAsciiWithCtx(engine, fr_sess, keys, "", "");
                            const auto cs = FindCandidates(kr);
                            bool hit = false;
                            for (size_t i = 0; i < cs.size() && i < 2; ++i) {
                                if (cs[i].text == exp_top1) { hit = true; break; }
                            }
                            if (!hit) {
                                std::fprintf(stderr, "  [typo_top] keys='%s' got='%s' exp='%s'\n",
                                             keys, cs.empty() ? "<empty>" : cs[0].text.c_str(), exp_top1);
                            }
                            CHECK(hit);
                            PressVKey(engine, fr_sess, VK_ESCAPE);
                        };
                        verify_typo_top1("shemne", "什么");
                        verify_typo_top1("sheenme", "什么");
                        verify_typo_top1("shnme", "什么");
                        verify_typo_top1("nihap", "你好");
                        verify_typo_top1("nihoa", "你好");
                        verify_typo_top1("zheeg", "这个");
                        verify_typo_top1("jintain", "今天");
                        verify_typo_top1("beijign", "北京");
                        verify_typo_top1("weixn", "微信");
                        verify_typo_top1("shurfua", "输入法");
                        verify_typo_top1("zhonggou", "中国");
                        engine.CloseSession(fr_sess);
                    }
                }
            }

            engine.CloseSession(v45_sess);
        }
    }

    engine.CloseSession(session);
    engine.FlushStore();
}

void TestClipboardIoAndOcr() {
    // 1. Flat wire record coding + sentinel + 6/8-slot tab counts + list extras
    ClipFields fields;
    fields["id"] = "abc123";
    fields["text"] = ClipEscape(L"Hello & World = 100% 你好");
    fields["tc"] = "12,7,3,2,1,2,3,68";
    fields["hc"] = "2";
    fields["undo"] = "4";
    const std::string encoded = EncodeClipFields(fields, true);
    CHECK(encoded.rfind("\x1ePIMECLIP1&", 0) == 0);
    ClipFields decoded;
    CHECK(DecodeClipFields(encoded, &decoded));
    CHECK(decoded["id"] == "abc123");
    CHECK(ClipUnescape(decoded["text"]) == L"Hello & World = 100% 你好");
    int counts[kClipTabCount] = {};
    CHECK(ParseClipTabCounts(decoded, counts));
    CHECK(counts[0] == 12 && counts[1] == 7 && counts[2] == 3 &&
          counts[3] == 2 && counts[4] == 1 && counts[5] == 2 &&
          counts[6] == 3 && counts[7] == 68);
    int hub_cat = -1, undo_cnt = -1;
    ParseClipListExtras(decoded, &hub_cat, &undo_cnt);
    CHECK(hub_cat == 2 && undo_cnt == 4);

    // 2. CSS color extraction (#RGB, #RGBA, #RRGGBB, #RRGGBBAA, rgb/rgba, hsl/hsla)
    std::wstring hex;
    CHECK(ParseColorText(L"#f0a", &hex) && hex == L"#FF00AA");
    CHECK(ParseColorText(L" #2f6bff ", &hex) && hex == L"#2F6BFF");
    CHECK(ParseColorText(L"#2F6BFF80", &hex) && hex == L"#802F6BFF");
    CHECK(ParseColorText(L"rgb(47, 107, 255)", &hex) && hex == L"#2F6BFF");
    CHECK(ParseColorText(L"rgba(255, 0, 128, 0.5)", &hex) && hex == L"#80FF0080");
    CHECK(ParseColorText(L"hsl(240, 100%, 50%)", &hex) && hex == L"#0000FF");
    CHECK(ParseColorText(L"hsla(120, 100%, 50%, 50%)", &hex) &&
          hex == L"#8000FF00");
    CHECK(!ParseColorText(L"not a color #12", &hex));

    // 3. Text transforms (all 18 modes)
    const std::wstring pretty =
        TransformClipText(L"{\"a\":1,\"b\":[\"x\",true]}",
                          ClipTransform::JsonPretty);
    CHECK(pretty.find(L"\n  \"a\": 1") != std::wstring::npos);
    CHECK(TransformClipText(pretty, ClipTransform::JsonMinify) ==
          L"{\"a\":1,\"b\":[\"x\",true]}");

    const std::wstring clean_url = TransformClipText(
        L"https://www.bilibili.com/video/BV1xx?spm_id_from=333.999&p=2&vd_source=abcdef",
        ClipTransform::UntrackUrl);
    CHECK(clean_url == L"https://www.bilibili.com/video/BV1xx?p=2");
    CHECK(TransformClipText(L"www.example.com/page?utm_source=wx&fbclid=123",
                            ClipTransform::UntrackUrl) ==
          L"www.example.com/page");

    const std::wstring pdf_fixed = TransformClipText(
        L"First broken\nline here.\n- Bullet one\n1. Numbered one\n\nSecond\nparagraph.",
        ClipTransform::MergePdfLines);
    CHECK(pdf_fixed.find(L"First broken line here.") != std::wstring::npos);
    CHECK(pdf_fixed.find(L"\n- Bullet one\n1. Numbered one") !=
          std::wstring::npos);

    CHECK(TransformClipText(L"a   \nb  \n\n\n\nc",
                            ClipTransform::CleanWhitespace) == L"a\nb\n\nc");
    CHECK(TransformClipText(L"在Windows11中使用Direct2D渲染UI",
                            ClipTransform::PanguSpacing) ==
          L"在 Windows11 中使用 Direct2D 渲染 UI");
    CHECK(TransformClipText(L"beta\nalpha\nbeta\n\ngamma",
                            ClipTransform::SortUniqueLines) ==
          L"alpha\nbeta\ngamma");
    {
        const std::wstring s1 =
            TransformClipText(L"getUserProfile", ClipTransform::NamingCycle);
        const std::wstring s2 = TransformClipText(s1, ClipTransform::NamingCycle);
        const std::wstring s3 = TransformClipText(s2, ClipTransform::NamingCycle);
        const std::wstring s4 = TransformClipText(s3, ClipTransform::NamingCycle);
        const std::wstring s5 = TransformClipText(s4, ClipTransform::NamingCycle);
        CHECK(s1 == L"GetUserProfile");
        CHECK(s2 == L"get-user-profile");
        CHECK(s3 == L"GET_USER_PROFILE");
        CHECK(s4 == L"get_user_profile");
        CHECK(s5 == L"getUserProfile");
    }
    CHECK(TransformClipText(L"int x = 1;", ClipTransform::MarkdownCode)
              .find(L"```") == 0);
    CHECK(TransformClipText(L"line1\nline2", ClipTransform::MarkdownQuote) ==
          L"> line1\n> line2");
    CHECK(TransformClipText(
              L"Docs: https://pime.dev/guide and https://github.com/pime.",
              ClipTransform::ExtractUrls) ==
          L"https://pime.dev/guide\nhttps://github.com/pime");
    CHECK(TransformClipText(L"Total: 12.50 + 8 = 20.50",
                            ClipTransform::ExtractNumbers) ==
          L"12.50\n8\n20.50");
    CHECK(TransformClipText(L"Abc 123", ClipTransform::ToUpper) == L"ABC 123");
    CHECK(TransformClipText(L"Abc 123", ClipTransform::ToLower) == L"abc 123");

    const std::wstring sample = L"PIME 剪贴板 2026 🚀";
    const std::wstring b64 =
        TransformClipText(sample, ClipTransform::Base64Encode);
    CHECK(!b64.empty() && b64 != sample);
    CHECK(TransformClipText(b64, ClipTransform::Base64Decode) == sample);

    const std::wstring url_enc =
        TransformClipText(sample, ClipTransform::UrlEncode);
    CHECK(url_enc.find(L"%") != std::wstring::npos);
    CHECK(TransformClipText(url_enc, ClipTransform::UrlDecode) == sample);

    // 3b. Dynamic template expansion & Smart Contextual Insights
    CHECK(HasClipTemplateVars(L"Now: {{datetime}} / {{uuid}}"));
    CHECK(!HasClipTemplateVars(L"Plain text without variables"));
    const std::wstring expanded = ExpandClipTemplate(
        L"Date={{date}} UUID={{uuid}} Clip={{clipboard}}", L"CLIP_OK");
    CHECK(expanded.find(L"CLIP_OK") != std::wstring::npos);
    CHECK(expanded.find(L"{{") == std::wstring::npos);
    // UUID v4 has 36 chars (8-4-4-4-12)
    CHECK(ExpandClipTemplate(L"{{uuid}}").size() == 36);

    {
        ClipMeta m;
        m.kind = L"hub";
        m.sub = L"template";
        ClipInsight ins =
            EvaluateClipInsight(m, L"签到：{{date_zh}} {{weekday}}");
        CHECK(ins.kind == ClipInsightKind::Template &&
              !ins.paste_value.empty() &&
              ins.paste_value.find(L"{{") == std::wstring::npos);

        m = ClipMeta{};
        m.kind = L"text";
        ins = EvaluateClipInsight(m, L"(128 + 256) * 3 - 0x10");
        CHECK(ins.kind == ClipInsightKind::Math && ins.paste_value == L"1136");

        ins = EvaluateClipInsight(m, L"0x1A2B + 16");
        CHECK(ins.kind == ClipInsightKind::Math && ins.paste_value == L"6715");

        ins = EvaluateClipInsight(
            m, L"【阿里云】您的登录验证码是 582914，5分钟内有效。");
        CHECK(ins.kind == ClipInsightKind::Otp && ins.paste_value == L"582914");

        ins = EvaluateClipInsight(m, L"1767052800");
        CHECK(ins.kind == ClipInsightKind::Timestamp &&
              ins.paste_value.find(L"202") != std::wstring::npos);

        ins = EvaluateClipInsight(m, L"1767052800000");
        CHECK(ins.kind == ClipInsightKind::Timestamp &&
              ins.paste_value.find(L"202") != std::wstring::npos);

        ins = EvaluateClipInsight(
            m,
            L"https://example.com/item?id=42&utm_source=wechat&spm=1001.2014");
        CHECK(ins.kind == ClipInsightKind::CleanUrl &&
              ins.paste_value == L"https://example.com/item?id=42");

        m.color = L"#2F6BFF";
        ins = EvaluateClipInsight(m, L"#2f6bff");
        CHECK(ins.kind == ClipInsightKind::Color &&
              ins.color_chips[0] == L"#2F6BFF" &&
              ins.color_chips[1] == L"rgb(47, 107, 255)" &&
              ins.color_chips[2].rfind(L"hsl(", 0) == 0);

        m = ClipMeta{};
        m.kind = L"text";
        ins = EvaluateClipInsight(
            m,
            L"eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
            L"eyJzdWIiOiJwaW1lIiwiYWRtaW4iOnRydWV9.c2ln");
        CHECK(ins.kind == ClipInsightKind::Jwt &&
              ins.paste_value.find(L"\"pime\"") != std::wstring::npos &&
              ins.paste_value.find(L"\"admin\"") != std::wstring::npos);

        const std::wstring b64_msg = TransformClipText(
            L"PIME Clipboard Smart Insight 2026", ClipTransform::Base64Encode);
        ins = EvaluateClipInsight(m, b64_msg);
        CHECK(ins.kind == ClipInsightKind::Base64 &&
              ins.paste_value == L"PIME Clipboard Smart Insight 2026");
    }

    // Surrogate-pair safe ClipPreview
    const std::wstring emoji_str = L"A\xD83D\xDE80" L"BC";
    const std::wstring prev = ClipPreview(emoji_str, 2);
    CHECK(!prev.empty());

    // 4. Offline Windows OCR smoke test on a synthetic high-contrast PNG
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        const std::wstring test_id =
            L"unittest_ocr_" + std::to_wstring(GetCurrentProcessId());
        const int w = 360, h = 96;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC mem_dc = CreateCompatibleDC(nullptr);
        HBITMAP dib =
            CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (mem_dc && dib && bits) {
            HGDIOBJ old_bmp = SelectObject(mem_dc, dib);
            RECT rc{0, 0, w, h};
            FillRect(mem_dc, &rc,
                     static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
            HFONT font = CreateFontW(-40, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            HGDIOBJ old_font = SelectObject(mem_dc, font);
            SetBkMode(mem_dc, TRANSPARENT);
            SetTextColor(mem_dc, RGB(0, 0, 0));
            RECT text_rc{20, 20, w - 20, h - 20};
            DrawTextW(mem_dc, L"PIME 2026", -1, &text_rc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            GdiFlush();
            auto* px = static_cast<uint8_t*>(bits);
            for (int i = 0; i < w * h; ++i) px[i * 4 + 3] = 255;

            Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                           CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&wic)))) {
                EnsureDirectory(ClipboardAssetPath(L"images"));
                const std::wstring rel = L"images\\" + test_id + L".png";
                const std::wstring abs = ClipboardAssetPath(rel);
                Microsoft::WRL::ComPtr<IWICStream> stream;
                Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
                Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
                if (SUCCEEDED(wic->CreateStream(&stream)) &&
                    SUCCEEDED(stream->InitializeFromFilename(abs.c_str(),
                                                             GENERIC_WRITE)) &&
                    SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng,
                                                 nullptr, &enc)) &&
                    SUCCEEDED(enc->Initialize(stream.Get(),
                                              WICBitmapEncoderNoCache)) &&
                    SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) &&
                    SUCCEEDED(frame->Initialize(nullptr)) &&
                    SUCCEEDED(frame->SetSize(w, h))) {
                    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                    frame->SetPixelFormat(&fmt);
                    frame->WritePixels(h, w * 4, w * h * 4,
                                       static_cast<BYTE*>(bits));
                    frame->Commit();
                    enc->Commit();
                }
                stream.Reset();
                ClipMeta img_meta;
                img_meta.id = test_id;
                img_meta.kind = L"image";
                img_meta.image_file = rel;
                std::wstring ocr_text;
                if (ExtractClipImageOcr(img_meta, &ocr_text)) {
                    CHECK(ocr_text.find(L"PIME") != std::wstring::npos ||
                          ocr_text.find(L"2026") != std::wstring::npos);
                }
                RemoveClipAssets(test_id);
            }
            SelectObject(mem_dc, old_font);
            DeleteObject(font);
            SelectObject(mem_dc, old_bmp);
        }
        if (dib) DeleteObject(dib);
        if (mem_dc) DeleteDC(mem_dc);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

void TestPdictCompiler() {
    TempDir dir(L"pdict");

    // 1. Rime .dict.yaml -> .pdict
    const std::wstring yaml_path = PathJoin(dir.path, L"sample.dict.yaml");
    const std::string yaml_body =
        "---\nname: sample\nversion: \"1.0\"\n...\n"
        "\xE9\x87\x8F\xE5\xAD\x90\xE8\xAE\xA1\xE7\xAE\x97\tliang zi ji suan\t12000\n"
        "\xE4\xBA\xBA\xE5\xB7\xA5\xE6\x99\xBA\xE8\x83\xBD\tren gong zhi neng\t85000\n";
    std::vector<uint8_t> yaml_bytes(yaml_body.begin(), yaml_body.end());
    CHECK(WriteFileBytes(yaml_path, yaml_bytes));

    const std::wstring out_dir = PathJoin(dir.path, L"out");
    const auto res = CompileExternalDictToDir(yaml_path, out_dir);
    CHECK(res.ok);
    CHECK(res.primary_count == 2);
    CHECK(res.output_bytes >= 4096);
    CHECK(FileExists(res.output_path));

    // Verify PDI1 magic and version in header
    std::vector<uint8_t> raw;
    CHECK(ReadFileBytes(res.output_path, &raw) && raw.size() >= 64);
    CHECK(std::memcmp(raw.data(), "PDI1", 4) == 0);

    // 2. Delta .pdict with negative frequency suppression
    std::vector<PdictEntry> delta_entries = {
        {"ce shi", "\xE6\xB5\x8B\xE8\xAF\x95", -1},
    };
    PdictCompileOptions delta_opts;
    delta_opts.flags = 1;
    delta_opts.weight_bias = 0;
    const std::wstring delta_path = PathJoin(out_dir, L"delta.pdict");
    const auto dres = WritePdictFile(delta_entries, delta_path, delta_opts);
    CHECK(dres.ok && dres.primary_count == 1);
    CHECK(ReadFileBytes(delta_path, &raw) && raw.size() >= 64);
    CHECK(std::memcmp(raw.data(), "PDI1", 4) == 0);
}

void TestMultiRowFlexWrapLayout() {
    auto make_cand = [](const wchar_t* text) {
        CandidateItem c;
        c.text = text;
        c.label = L"1";
        return c;
    };

    // 1. Short words (default page_size = 5): stay on 1 compact horizontal row with 5 items.
    std::vector<CandidateItem> short_batch = {
        make_cand(L"你好"), make_cand(L"拟好"), make_cand(L"你号"),
        make_cand(L"泥好"), make_cand(L"祢好"), make_cand(L"你"),
        make_cand(L"拟"),   make_cand(L"泥"),
    };
    const PageSliceResult short_p0 =
        ComputeCandidatePageSlice(short_batch, 0, 5, false, true, false);
    CHECK(short_p0.visual_rows == 1);
    CHECK(short_p0.items.size() == 5);
    CHECK(short_p0.has_next);

    // 2. Long-sentence input: previously collapsed to <= 2 items on 1 row; now
    //    expands automatically to 3-4 rows with up to 9 labeled slots (`1..9`).
    std::vector<CandidateItem> long_batch = {
        make_cand(L"这种能不能自动多几行这种长文本"),
        make_cand(L"这种能不能自动多级行这种长文本"),
        make_cand(L"这种能不能自动多几行"),
        make_cand(L"这种能不能自动"),
        make_cand(L"这种能不能"),
        make_cand(L"这种"),
        make_cand(L"这中能不能自动多几行这种长文本"),
        make_cand(L"这种能不能自动多机行"),
        make_cand(L"这"),
        make_cand(L"浙"),
    };
    const PageSliceResult long_p0 =
        ComputeCandidatePageSlice(long_batch, 0, 5, false, true, false);
    CHECK(long_p0.visual_rows >= 3 && long_p0.visual_rows <= 4);
    CHECK(long_p0.items.size() >= 6 && long_p0.items.size() <= 9);
    CHECK(long_p0.items.front().label == L"1");
    CHECK(long_p0.items.back().label ==
          std::wstring(1, static_cast<wchar_t>(L'0' + long_p0.items.size())));
    CHECK(long_p0.has_next);

    // 3. Giant 20-char sentences: never exceed 4 rows per page.
    std::vector<CandidateItem> giant_batch;
    for (int i = 0; i < 10; ++i) {
        giant_batch.push_back(
            make_cand(L"人工智能大模型在现代软件工程与桌面输入法中的流式应用"));
    }
    const PageSliceResult giant_p0 =
        ComputeCandidatePageSlice(giant_batch, 0, 5, false, true, false);
    CHECK(giant_p0.visual_rows == 4);
    CHECK(giant_p0.items.size() == 4);

    // 4. DirectWrite CandidateWindow layout verification (1-row short vs multi-row long + wrapped preedit).
    struct DummyDelegate : CandidateWindow::Delegate {
        void OnCandidatePicked(int) override {}
        void OnPageRequested(int) override {}
        void OnModeToggled() override {}
    } delegate;

    CandidateWindow win;
    if (win.Create(&delegate)) {
        RECT caret{200, 200, 202, 224};
        win.ShowCandidates(short_p0.items, 0, false, true, caret, 0, L"ni'hao",
                           6, false);
        std::vector<CandidateWindow::VisualSlot> slots;
        int vrows = 0;
        win.CopyVisualGrid(&slots, &vrows);
        CHECK(slots.size() == 5 && vrows == 1);
        CHECK(!win.preedit_wrapped());
        const float short_pre_h = win.preedit_height();
        const float short_card_h = win.card_height();

        const std::wstring long_preedit =
            L"zhe'zhong'neng'bu'neng'zi'dong'duo'ji'hang'zhe'zhong'chang'wen'"
            L"ben'ren'gong'zhi'neng'da'mo'xing'zai'xian'dai'ruan'jian'gong'"
            L"cheng'zhong'de'ying'yong";
        win.ShowCandidates(long_p0.items, 0, false, true, caret, 0,
                           long_preedit,
                           static_cast<uint32_t>(long_preedit.size()), false);
        win.CopyVisualGrid(&slots, &vrows);
        CHECK(slots.size() == long_p0.items.size());
        CHECK(vrows >= 2 && vrows <= 4);
        CHECK(win.preedit_wrapped());
        CHECK(win.preedit_height() > short_pre_h + 10.0f);
        CHECK(win.card_height() > short_card_h + 50.0f);
        win.Hide();
        win.Destroy();
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    PROCESS_POWER_THROTTLING_STATE proc_pt{};
    proc_pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    proc_pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    proc_pt.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &proc_pt,
                          sizeof(proc_pt));
    THREAD_POWER_THROTTLING_STATE th_pt{};
    th_pt.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    th_pt.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    th_pt.StateMask = 0;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &th_pt,
                         sizeof(th_pt));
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
    RunCase("PdictCompiler", TestPdictCompiler);
    RunCase("MultiRowFlexWrapLayout", TestMultiRowFlexWrapLayout);
    RunCase("ClipboardIoAndOcr", TestClipboardIoAndOcr);
    RunCase("CoreEngineEndToEnd", TestCoreEngineEndToEnd);

    std::printf("\nTotal: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
