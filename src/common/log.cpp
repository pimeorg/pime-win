#include "common/log.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common/win_util.h"

namespace pimewin {
namespace {

std::mutex g_mutex;
HANDLE g_file = INVALID_HANDLE_VALUE;
bool g_configured = false;
bool g_open_attempted = false;
std::wstring g_data_dir;
std::wstring g_log_path;

const char* LevelName(LogLevel level) {
    switch (level) {
        case LogLevel::Error: return "E";
        case LogLevel::Warn: return "W";
        case LogLevel::Info: return "I";
        case LogLevel::Debug: return "D";
    }
    return "?";
}

bool IsProcessAlive(DWORD pid) {
    if (pid == 0) return false;
    if (pid == GetCurrentProcessId()) return true;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(proc, &code) && code == STILL_ACTIVE;
    CloseHandle(proc);
    return alive;
}

uint64_t FileTimeToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) |
           static_cast<uint64_t>(ft.dwLowDateTime);
}

}  // namespace

void InitLog(const std::wstring& data_dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_configured) return;
    g_configured = true;
    g_data_dir = data_dir;
    g_log_path = PathJoin(
        data_dir, L"pime-" + std::to_wstring(GetCurrentProcessId()) + L".log");
}

void PruneStaleLogs(const std::wstring& data_dir) {
    if (data_dir.empty()) return;
    const std::wstring pattern = PathJoin(data_dir, L"pime-*.log");
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;

    struct DeadLog {
        std::wstring path;
        uint64_t mtime = 0;
    };
    std::vector<DeadLog> keep_candidates;
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now_ticks = FileTimeToU64(now_ft);
    // 6 hours in 100-ns FILETIME units.
    constexpr uint64_t kMaxAgeTicks = 6ULL * 3600ULL * 10000000ULL;

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const std::wstring name = fd.cFileName;
        if (name.size() <= 9 || name.rfind(L"pime-", 0) != 0) continue;
        const size_t dot = name.rfind(L".log");
        if (dot == std::wstring::npos || dot <= 5) continue;
        wchar_t* endp = nullptr;
        const unsigned long pid =
            std::wcstoul(name.c_str() + 5, &endp, 10);
        if (!endp || static_cast<size_t>(endp - name.c_str()) != dot) continue;
        if (IsProcessAlive(static_cast<DWORD>(pid))) continue;

        const std::wstring full = PathJoin(data_dir, name);
        const uint64_t fsize =
            (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
            static_cast<uint64_t>(fd.nFileSizeLow);
        const uint64_t mtime = FileTimeToU64(fd.ftLastWriteTime);
        if (fsize == 0 || (now_ticks > mtime && now_ticks - mtime > kMaxAgeTicks)) {
            DeleteFileW(full.c_str());
        } else {
            keep_candidates.push_back(DeadLog{full, mtime});
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);

    constexpr size_t kKeepRecentLogs = 16;
    if (keep_candidates.size() > kKeepRecentLogs) {
        std::sort(keep_candidates.begin(), keep_candidates.end(),
                  [](const DeadLog& a, const DeadLog& b) {
                      return a.mtime > b.mtime;
                  });
        for (size_t i = kKeepRecentLogs; i < keep_candidates.size(); ++i) {
            DeleteFileW(keep_candidates[i].path.c_str());
        }
    }
}

void WriteLog(LogLevel level, const char* tag, const std::string& message) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const char* safe_tag = tag ? tag : "pime";
    char prefix[64];
    const int plen = std::snprintf(
        prefix, sizeof(prefix), "[%02u:%02u:%02u.%03u][%s][%s] ",
        now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
        LevelName(level), safe_tag);
    if (plen <= 0) return;

    std::string line;
    line.reserve(static_cast<size_t>(plen) + message.size() + 2);
    line.append(prefix, static_cast<size_t>(plen));
    line.append(message);
    line.push_back('\n');

    OutputDebugStringA(line.c_str());

    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_open_attempted && g_configured && !g_log_path.empty()) {
        // In TSF host processes, don't materialize a disk log file solely for
        // routine Info/Debug chatter; open lazily on Warn/Error or inside the
        // out-of-proc engine / settings tools.
        bool should_open = (level <= LogLevel::Warn);
        if (!should_open && safe_tag &&
            (std::strcmp(safe_tag, "engine") == 0 ||
             std::strcmp(safe_tag, "chain") == 0 ||
             std::strcmp(safe_tag, "ipc") == 0)) {
            should_open = true;
        }
        if (should_open) {
            g_open_attempted = true;
            EnsureDirectory(g_data_dir);
            g_file = CreateFileW(
                g_log_path.c_str(), FILE_APPEND_DATA,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
    }
    if (g_file != INVALID_HANDLE_VALUE) {
        size_t off = 0;
        while (off < line.size()) {
            const size_t chunk =
                std::min<size_t>(line.size() - off, 1024u * 1024u);
            DWORD count = 0;
            if (!WriteFile(g_file, line.data() + off,
                           static_cast<DWORD>(chunk), &count, nullptr) ||
                count == 0) {
                break;
            }
            off += count;
        }
    }
}

void WriteLog(LogLevel level, const char* tag, const std::wstring& message) {
    WriteLog(level, tag, ToUtf8(message));
}

}  // namespace pimewin
