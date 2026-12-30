// Glue between pime-win's host UI and the user-dictionary entries that
// pime-neural-context / pime-pinyin-rank keep in their plugin KV store.
//
// Key:   usr/<code>\x1f<word>   (code is PIME's raw: lower-case letters, no
//                               spaces, apostrophes kept; 100% dynamic length)
// Value: <count>:<day>          (counter format)
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pimewin {

struct UserWord {
    std::string code;
    std::string word;
    uint32_t weight = 1;
};

constexpr char kUserDictAlias[] = "pime-pinyin-rank";
constexpr char kUserDictPrefix[] = "usr/";

// Cross-word learning (frequencies, raw->word pairs, bigrams, undo log) lives
// in a second plugin's namespace. Clearing the user dictionary resets it too.
constexpr char kLearnDictAlias[] = "pime-learn-user-dict";
constexpr char kLearnWordPrefix[] = "word/";
constexpr char kLearnPairPrefix[] = "pair/";
constexpr char kLearnNextPrefix[] = "next/";
constexpr char kLearnLogPrefix[] = "log/";

constexpr char kLearnedPickPrefix[] = "pick/";
constexpr char kLearnedRecencyPrefix[] = "last/";
constexpr char kUserDictSep = '\x1f';
constexpr uint32_t kMaxWeight = 1000000;

// Lower-cases, drops whitespace, keeps [a-z']. Dynamically allocated with no
// arbitrary byte-length cap; returns false for invalid bytes or empty input.
bool NormalizeUserCode(std::string_view input, std::string* out);

// Checks an already-normalized entry. `error` receives a short reason.
bool ValidateUserWord(const UserWord& word, std::string* error);

std::string MakeUserDictKey(const std::string& code, const std::string& word);
bool ParseUserDictKey(std::string_view key, std::string* code, std::string* word);

std::string EncodeUserDictValue(uint32_t count);
uint32_t DecodeUserDictValue(std::string_view value);

// Inserts Rime-style spaces between syllables ("nihao" -> "ni hao"). Unknown
// stretches are left untouched so an imported odd code still round-trips.
std::string DisplayUserCode(const std::string& code);

uint32_t ClampUserWeight(uint64_t weight);

}  // namespace pimewin
