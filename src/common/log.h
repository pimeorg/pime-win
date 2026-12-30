#pragma once

#include <string>

namespace pimewin {

enum class LogLevel { Error = 0, Warn = 1, Info = 2, Debug = 3 };

// Configures <data-dir>\pime-<pid>.log lazily (opened on first write). Safe to call repeatedly.
void InitLog(const std::wstring& data_dir);
// Garbage-collects zombie pime-<pid>.log files left behind by exited host/engine processes.
void PruneStaleLogs(const std::wstring& data_dir);
void WriteLog(LogLevel level, const char* tag, const std::string& message);
void WriteLog(LogLevel level, const char* tag, const std::wstring& message);

}  // namespace pimewin
