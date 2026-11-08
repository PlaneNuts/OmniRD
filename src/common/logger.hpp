#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <shellapi.h>
#include <cstdarg>
#include <cstdio>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>

namespace sonic::common {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error
};

inline std::string GetLogsDirectory() {
    char progdata[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableA("PROGRAMDATA", progdata, MAX_PATH);
    std::string base = (len > 0) ? std::string(progdata) : "C:\\ProgramData";
    std::string dir = base + "\\Sonic_VD\\logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline void OpenLogsFolderInExplorer() {
    std::string dir = GetLogsDirectory();
    ShellExecuteA(nullptr, "open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

class Logger {
public:
    static Logger& Instance() {
        static Logger s_instance;
        return s_instance;
    }

    void Init(const std::string& app_name) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
        app_name_ = app_name;
        std::string dir = GetLogsDirectory();
        log_path_ = dir + "\\" + app_name + ".log";

        // Open in append mode so multi-session history is preserved (with session header)
        fopen_s(&file_, log_path_.c_str(), "a");
        if (file_) {
            char time_buf[64] = {};
            GetTimestampString(time_buf, sizeof(time_buf));
            std::fprintf(file_, "\n================================================================================\n");
            std::fprintf(file_, "=== %s Log Session Started at %s (PID: %lu) ===\n",
                         app_name_.c_str(), time_buf, GetCurrentProcessId());
            std::fprintf(file_, "================================================================================\n");
            std::fflush(file_);
        }
    }

    ~Logger() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_) {
            char time_buf[64] = {};
            GetTimestampString(time_buf, sizeof(time_buf));
            std::fprintf(file_, "=== %s Log Session Closed at %s ===\n\n", app_name_.c_str(), time_buf);
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    void Log(LogLevel level, const char* file, int line, const char* fmt, ...) {
        char msg_buf[2048] = {};
        va_list args;
        va_start(args, fmt);
        vsnprintf(msg_buf, sizeof(msg_buf), fmt, args);
        va_end(args);

        const char* lvl_str = "INFO";
        switch (level) {
            case LogLevel::Debug: lvl_str = "DEBUG"; break;
            case LogLevel::Info:  lvl_str = "INFO";  break;
            case LogLevel::Warn:  lvl_str = "WARN";  break;
            case LogLevel::Error: lvl_str = "ERROR"; break;
        }

        // Extract base filename
        const char* base_file = file;
        const char* p1 = std::strrchr(file, '\\');
        const char* p2 = std::strrchr(file, '/');
        if (p1 && (!p2 || p1 > p2)) base_file = p1 + 1;
        else if (p2) base_file = p2 + 1;

        char time_buf[64] = {};
        GetTimestampString(time_buf, sizeof(time_buf));

        char line_buf[2560] = {};
        snprintf(line_buf, sizeof(line_buf), "[%s] [TID %5lu] [%-5s] [%s:%d] %s\n",
                 time_buf, GetCurrentThreadId(), lvl_str, base_file, line, msg_buf);

        std::lock_guard<std::mutex> lock(mutex_);
        if (file_) {
            std::fputs(line_buf, file_);
            std::fflush(file_);
        }
        OutputDebugStringA(line_buf);
    }

    std::string GetLogPath() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return log_path_;
    }

private:
    Logger() = default;

    static void GetTimestampString(char* buf, size_t buf_len) {
        auto now = std::chrono::system_clock::now();
        auto now_c = std::chrono::system_clock::to_time_t(now);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
        std::tm tm_buf = {};
        localtime_s(&tm_buf, &now_c);
        snprintf(buf, buf_len, "%04d-%02d-%02d %02d:%02d:%02d.%03lld",
                 tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                 tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                 static_cast<long long>(ms.count()));
    }

    mutable std::mutex mutex_;
    FILE* file_ = nullptr;
    std::string app_name_;
    std::string log_path_;
};

} // namespace sonic::common

#define SONIC_LOG_DEBUG(fmt, ...) ::sonic::common::Logger::Instance().Log(::sonic::common::LogLevel::Debug, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define SONIC_LOG_INFO(fmt, ...)  ::sonic::common::Logger::Instance().Log(::sonic::common::LogLevel::Info,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define SONIC_LOG_WARN(fmt, ...)  ::sonic::common::Logger::Instance().Log(::sonic::common::LogLevel::Warn,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define SONIC_LOG_ERROR(fmt, ...) ::sonic::common::Logger::Instance().Log(::sonic::common::LogLevel::Error, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
