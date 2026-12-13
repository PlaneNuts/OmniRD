#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <share.h>
#include <cstdarg>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace omni::common {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error
};

inline const char* LogLevelToString(LogLevel l) {
    switch (l) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
        default: return "INFO ";
    }
}

// Ensures BUILTIN\Users and NT AUTHORITY\LOCAL SERVICE (FrameServer) can read/append shared logs.
inline void GrantUsersModifyAcl(const std::string& path, bool is_directory) {
    if (path.empty() || GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    PSID users_sid = nullptr;
    PSID ls_sid = nullptr;
    if (!ConvertStringSidToSidA("S-1-5-32-545", &users_sid) || !users_sid) {
        return;
    }
    ConvertStringSidToSidA("S-1-5-19", &ls_sid);

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD err = GetNamedSecurityInfoA(
        path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &old_dacl, nullptr, &sd);
    if (err == ERROR_SUCCESS) {
        EXPLICIT_ACCESSA ea[2]{};
        DWORD ea_count = 1;
        ea[0].grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
        ea[0].grfAccessMode = GRANT_ACCESS;
        ea[0].grfInheritance = is_directory ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : NO_INHERITANCE;
        ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea[0].Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
        ea[0].Trustee.ptstrName = static_cast<LPSTR>(users_sid);

        if (ls_sid) {
            ea[1] = ea[0];
            ea[1].Trustee.ptstrName = static_cast<LPSTR>(ls_sid);
            ea_count = 2;
        }

        PACL new_dacl = nullptr;
        if (SetEntriesInAclA(ea_count, ea, old_dacl, &new_dacl) == ERROR_SUCCESS && new_dacl) {
            SetNamedSecurityInfoA(
                const_cast<LPSTR>(path.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                nullptr, nullptr, new_dacl, nullptr);
            LocalFree(new_dacl);
        }
    }
    if (sd) LocalFree(sd);
    if (ls_sid) LocalFree(ls_sid);
    LocalFree(users_sid);
}

inline std::string GetFallbackUserLogsDirectory() {
    char local_app[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", local_app, MAX_PATH);
    std::string base = (len > 0) ? std::string(local_app) : ".";
    std::string dir = base + "\\Omni_RD\\logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline std::string GetLogsDirectory() {
    char override_dir[MAX_PATH] = {};
    DWORD ov_len = GetEnvironmentVariableA("OMNI_RD_LOG_DIR", override_dir, MAX_PATH);
    if (ov_len > 0 && ov_len < MAX_PATH) {
        std::string custom_dir(override_dir);
        std::error_code ec;
        std::filesystem::create_directories(custom_dir, ec);
        return custom_dir;
    }

    char progdata[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableA("PROGRAMDATA", progdata, MAX_PATH);
    std::string base = (len > 0) ? std::string(progdata) : "C:\\ProgramData";
    std::string dir = base + "\\Omni_RD\\logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    GrantUsersModifyAcl(dir, true);
    return dir;
}

inline void EnsureSharedLogsDirectoryAcl() {
    std::string dir = GetLogsDirectory();
    GrantUsersModifyAcl(dir, true);
    GrantUsersModifyAcl(dir + "\\omni_host.log", false);
}

inline void OpenLogsFolderInExplorer() {
    std::string dir = GetLogsDirectory();
    ShellExecuteA(nullptr, "open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

struct ClearLogsStats {
    size_t deleted_files = 0;
    size_t locked_skipped = 0;
};

class Logger {
public:
    static constexpr size_t kMaxFileBytes = 20 * 1024 * 1024; // 20 MB rotation limit

    static Logger& Instance() {
        static Logger s_instance;
        return s_instance;
    }

    void Init(const std::string& app_name, bool single_log_file = false) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            app_name_ = app_name;
            single_log_file_ = single_log_file;
            OpenLogFileLocked(false);
            LogWindowsSystemEvents();
        }
        if (!writer_running_.exchange(true)) {
            writer_thread_ = std::thread([this]() { WriterLoop(); });
        }
        InstallCrashHandler();
    }

    static LONG WINAPI UnhandledExceptionLogFilter(EXCEPTION_POINTERS* ep) {
        DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
        void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
        char mod_name[MAX_PATH] = "unknown";
        HMODULE hMod = nullptr;
        uintptr_t offset = 0;
        if (addr && GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCSTR>(addr), &hMod) && hMod) {
            GetModuleFileNameA(hMod, mod_name, MAX_PATH);
            offset = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(hMod);
        }
        Instance().WriteCrashLineSync(code, addr, mod_name, offset);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static void InstallCrashHandler() {
        static std::atomic<bool> s_installed{false};
        if (!s_installed.exchange(true, std::memory_order_acq_rel)) {
            SetUnhandledExceptionFilter(UnhandledExceptionLogFilter);
        }
    }

    void WriteCrashLineSync(DWORD code, void* addr, const char* mod_path, uintptr_t offset) {
        const char* base = mod_path ? std::strrchr(mod_path, '\\') : nullptr;
        const char* mod_short = base ? (base + 1) : (mod_path ? mod_path : "unknown");
        char line_buf[512] = {};
        int written = snprintf(
            line_buf, sizeof(line_buf),
            "[FATAL] UnhandledException code=0x%08lX addr=%p module=%s+0x%llX pid=%lu tid=%lu\n",
            code, addr, mod_short, static_cast<unsigned long long>(offset),
            GetCurrentProcessId(), GetCurrentThreadId());
        if (written > 0 && mutex_.try_lock()) {
            WriteLineLocked(line_buf, static_cast<size_t>(written));
            if (file_) std::fflush(file_);
            mutex_.unlock();
        }
    }

    void FlushSync() {
        std::vector<std::string> batch;
        {
            std::lock_guard<std::mutex> qlock(queue_mutex_);
            batch.swap(pending_lines_);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& line : batch) {
            WriteLineLocked(line.data(), line.size());
        }
        if (file_) {
            std::fflush(file_);
        }
    }

    void Shutdown() {
        if (writer_running_.exchange(false)) {
            queue_cv_.notify_all();
            if (writer_thread_.joinable()) {
                writer_thread_.join();
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        CloseCurrentFile();
    }

    ~Logger() {
        Shutdown();
    }

    void SetEnhancedLogging(bool enabled) {
        bool prev = enhanced_logging_.exchange(enabled, std::memory_order_relaxed);
        if (prev != enabled) {
            Log(LogLevel::Info, "CORE ", __FILE__, __LINE__,
                "Enhanced diagnostic logging %s", enabled ? "ENABLED (Verbose mode)" : "DISABLED (Standard mode)");
        }
    }

    bool IsEnhancedLoggingEnabled() const {
        return enhanced_logging_.load(std::memory_order_relaxed);
    }

    bool ShouldLog(LogLevel level) const {
        return level != LogLevel::Debug || enhanced_logging_.load(std::memory_order_relaxed);
    }

    void Log(LogLevel level, const char* category, const char* file, int line, const char* fmt, ...) {
        if (!ShouldLog(level)) return;

        char msg_buf[2048] = {};
        va_list args;
        va_start(args, fmt);
        vsnprintf(msg_buf, sizeof(msg_buf), fmt, args);
        va_end(args);

        const char* lvl_str = LogLevelToString(level);
        const char* cat_str = category ? category : "CORE ";

        // Extract base filename
        const char* base_file = file;
        const char* p1 = std::strrchr(file, '\\');
        const char* p2 = std::strrchr(file, '/');
        if (p1 && (!p2 || p1 > p2)) base_file = p1 + 1;
        else if (p2) base_file = p2 + 1;

        char time_buf[64] = {};
        GetTimestampString(time_buf, sizeof(time_buf));

        char line_buf[2560] = {};
        int written = 0;
        if (single_log_file_.load(std::memory_order_relaxed)) {
            written = snprintf(line_buf, sizeof(line_buf), "[%s] [PID %5lu] [TID %5lu] [%s] [%-5s] [%s:%d] %s\n",
                               time_buf, GetCurrentProcessId(), GetCurrentThreadId(), lvl_str, cat_str, base_file, line, msg_buf);
        } else {
            written = snprintf(line_buf, sizeof(line_buf), "[%s] [TID %5lu] [%s] [%-5s] [%s:%d] %s\n",
                               time_buf, GetCurrentThreadId(), lvl_str, cat_str, base_file, line, msg_buf);
        }

        if (written > 0) {
            if (writer_running_.load(std::memory_order_relaxed)) {
                std::lock_guard<std::mutex> qlock(queue_mutex_);
                if (pending_lines_.size() < 16384) {
                    pending_lines_.emplace_back(line_buf, static_cast<size_t>(written));
                }
                queue_cv_.notify_one();
            } else {
                std::lock_guard<std::mutex> lock(mutex_);
                WriteLineLocked(line_buf, static_cast<size_t>(written));
            }
        }
        if (level != LogLevel::Debug) {
            OutputDebugStringA(line_buf);
        }
    }

    // Queries recent Windows System & Application event logs for warnings/errors related to display, DWM, or graphics
    void LogWindowsSystemEvents() {
        const char* channels[] = { "System", "Application" };
        for (const char* ch : channels) {
            HANDLE hEventLog = OpenEventLogA(nullptr, ch);
            if (!hEventLog) continue;

            DWORD bytes_read = 0, min_bytes = 0;
            BYTE buffer[4096] = {};
            if (ReadEventLogA(hEventLog,
                              EVENTLOG_BACKWARDS_READ | EVENTLOG_SEQUENTIAL_READ,
                              0, buffer, sizeof(buffer), &bytes_read, &min_bytes)) {
                BYTE* p = buffer;
                int count = 0;
                while (p < buffer + bytes_read && count < 5) {
                    auto* pev = reinterpret_cast<EVENTLOGRECORD*>(p);
                    if (pev->EventType == EVENTLOG_ERROR_TYPE || pev->EventType == EVENTLOG_WARNING_TYPE) {
                        std::time_t now_t = std::time(nullptr);
                        std::time_t ev_t = static_cast<std::time_t>(pev->TimeGenerated);
                        if (now_t - ev_t > 900) {
                            p += pev->Length;
                            continue;
                        }
                        const char* src_name = reinterpret_cast<const char*>(p + sizeof(EVENTLOGRECORD));
                        if (std::strstr(src_name, "Display") || std::strstr(src_name, "DWM") ||
                            std::strstr(src_name, "Graphics") || std::strstr(src_name, "Omni") ||
                            std::strstr(src_name, "MttVDD") || std::strstr(src_name, "Parsec") ||
                            std::strstr(src_name, "Application Error")) {
                            char time_str[64] = {};
                            std::tm tm_buf = {};
                            localtime_s(&tm_buf, &ev_t);
                            snprintf(time_str, sizeof(time_str), "%04d-%02d-%02d %02d:%02d:%02d",
                                     tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                                     tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);

                            if (file_) {
                                std::fprintf(file_, "[%s] [WINDOWS_EVENT_LOG] [%s] Source: '%s' EventID: %lu\n",
                                             time_str, (pev->EventType == EVENTLOG_ERROR_TYPE) ? "OS_ERROR" : "OS_WARN",
                                             src_name, pev->EventID & 0xFFFF);
                                std::fflush(file_);
                            }
                            count++;
                        }
                    }
                    p += pev->Length;
                }
            }
            CloseEventLog(hEventLog);
        }
    }

    std::string GetCurrentLogPath() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return current_log_path_;
    }

    ClearLogsStats ClearAllLogs() {
        ClearLogsStats stats;
        {
            std::lock_guard<std::mutex> qlock(queue_mutex_);
            pending_lines_.clear();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        bool had_app = !app_name_.empty();
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
            current_file_bytes_ = 0;
        }
        std::string dir = GetLogsDirectory();
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() == ".log") {
                std::error_code rm_ec;
                if (std::filesystem::remove(entry.path(), rm_ec)) {
                    stats.deleted_files++;
                } else {
                    stats.locked_skipped++;
                }
            }
        }
        if (had_app) {
            OpenLogFileLocked(false);
            if (file_) {
                char time_buf[64] = {};
                GetTimestampString(time_buf, sizeof(time_buf));
                std::fprintf(file_, "[%s] [CORE ] Logs cleared by user (%zu deleted, %zu locked by another process)\n",
                             time_buf, stats.deleted_files, stats.locked_skipped);
                std::fflush(file_);
            }
        }
        return stats;
    }

    // Reads up to max_bytes from the end of the active log file (CRLF-normalized for Win32 EDIT preview).
    std::string ReadRecentLogTail(size_t max_bytes = 24576) const {
        std::string path = GetCurrentLogPath();
        if (path.empty()) return "Log session not initialized yet.";
        FILE* fp = _fsopen(path.c_str(), "rb", _SH_DENYNO);
        if (!fp) return "Unable to open log file: " + path;

        _fseeki64(fp, 0, SEEK_END);
        long long total = _ftelli64(fp);
        long long offset = (total > static_cast<long long>(max_bytes))
                               ? (total - static_cast<long long>(max_bytes))
                               : 0LL;
        _fseeki64(fp, offset, SEEK_SET);

        std::string raw;
        if (total > offset) {
            raw.resize(static_cast<size_t>(total - offset));
            size_t got = std::fread(raw.data(), 1, raw.size(), fp);
            raw.resize(got);
        }
        std::fclose(fp);

        if (offset > 0) {
            size_t nl = raw.find('\n');
            if (nl != std::string::npos) raw.erase(0, nl + 1);
        }

        std::string crlf;
        crlf.reserve(raw.size() + 256);
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\n' && (i == 0 || raw[i - 1] != '\r')) crlf.push_back('\r');
            crlf.push_back(raw[i]);
        }
        return crlf;
    }

private:
    Logger() = default;

    void CloseCurrentFile() {
        if (file_) {
            char time_buf[64] = {};
            GetTimestampString(time_buf, sizeof(time_buf));
            std::fprintf(file_, "=== %s Session Closed at %s ===\n", app_name_.c_str(), time_buf);
            std::fclose(file_);
            file_ = nullptr;
            current_file_bytes_ = 0;
        }
    }

    void OpenLogFileLocked(bool force_rotate) {
        CloseCurrentFile();

        std::string dir = GetLogsDirectory();
        bool unified = single_log_file_.load(std::memory_order_relaxed);
        if (unified) {
            current_log_path_ = dir + "\\" + app_name_ + ".log";
            std::error_code ec;
            auto existing_bytes = std::filesystem::file_size(current_log_path_, ec);
            bool rotated = false;
            if (force_rotate || (!ec && existing_bytes >= kMaxFileBytes)) {
                std::string prev_path = dir + "\\" + app_name_ + "_prev.log";
                rotated = (MoveFileExA(current_log_path_.c_str(), prev_path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0);
            }

            // Open with _fsopen using _SH_DENYNO and append ("a") so all Host sessions/PIDs
            // append cleanly to one unified omni_host.log without sharing violations.
            file_ = _fsopen(current_log_path_.c_str(), "a", _SH_DENYNO);
            if (file_) {
                GrantUsersModifyAcl(current_log_path_, false);
            } else {
                // Fallback if an older SYSTEM/Admin service created omni_host.log without Users write permission
                std::string user_path = dir + "\\" + app_name_ + "_user.log";
                file_ = _fsopen(user_path.c_str(), "a", _SH_DENYNO);
                if (file_) {
                    current_log_path_ = user_path;
                } else {
                    std::string local_dir = GetFallbackUserLogsDirectory();
                    std::string local_path = local_dir + "\\" + app_name_ + ".log";
                    file_ = _fsopen(local_path.c_str(), "a", _SH_DENYNO);
                    if (file_) current_log_path_ = local_path;
                }
            }
            if (file_) {
                std::error_code post_ec;
                auto sz = std::filesystem::file_size(current_log_path_, post_ec);
                if (!post_ec) {
                    current_file_bytes_ = static_cast<size_t>(sz);
                    // If rotation was blocked because another concurrent PID held the file,
                    // back off 5 MB before attempting rotation again rather than spinning.
                    if (!rotated && current_file_bytes_ >= kMaxFileBytes) {
                        current_file_bytes_ = kMaxFileBytes - (5 * 1024 * 1024);
                    }
                } else {
                    current_file_bytes_ = 0;
                }
                char time_buf[64] = {};
                GetTimestampString(time_buf, sizeof(time_buf));
                std::fprintf(file_, "================================================================================\n");
                std::fprintf(file_, "=== %s Log Session Started at %s (PID: %lu) ===\n",
                             app_name_.c_str(), time_buf, GetCurrentProcessId());
                std::fprintf(file_, "=== Log File: %s (Unified Single Log, Max: 20 MB Rotation) ===\n",
                             current_log_path_.c_str());
                std::fprintf(file_, "================================================================================\n");
                std::fflush(file_);
            }
            return;
        }

        char file_stamp[64] = {};
        auto now = std::chrono::system_clock::now();
        auto now_c = std::chrono::system_clock::to_time_t(now);
        std::tm tm_buf = {};
        localtime_s(&tm_buf, &now_c);
        snprintf(file_stamp, sizeof(file_stamp), "%04d%02d%02d_%02d%02d%02d",
                 tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                 tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);

        current_log_path_ = dir + "\\" + app_name_ + "_" + file_stamp + ".log";
        if (GetFileAttributesA(current_log_path_.c_str()) != INVALID_FILE_ATTRIBUTES) {
            current_log_path_ = dir + "\\" + app_name_ + "_" + file_stamp + "_p" +
                                std::to_string(GetCurrentProcessId()) + ".log";
        }

        // Open with _fsopen using _SH_DENYNO so other processes (Notepad, VS Code, tail tools)
        // can open and read the log simultaneously without "file in use by another process" errors!
        file_ = _fsopen(current_log_path_.c_str(), "a", _SH_DENYNO);
        if (!file_) {
            std::string local_dir = GetFallbackUserLogsDirectory();
            std::string local_path = local_dir + "\\" + app_name_ + "_" + file_stamp + ".log";
            file_ = _fsopen(local_path.c_str(), "a", _SH_DENYNO);
            if (file_) current_log_path_ = local_path;
        }
        if (file_) {
            current_file_bytes_ = 0;
            char time_buf[64] = {};
            GetTimestampString(time_buf, sizeof(time_buf));
            std::fprintf(file_, "================================================================================\n");
            std::fprintf(file_, "=== %s Log Session Started at %s (PID: %lu) ===\n",
                         app_name_.c_str(), time_buf, GetCurrentProcessId());
            std::fprintf(file_, "=== Log File: %s (Max: 20 MB Rotation) ===\n", current_log_path_.c_str());
            std::fprintf(file_, "================================================================================\n");
            std::fflush(file_);
        }
    }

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

    void WriteLineLocked(const char* line_str, size_t len) {
        if (!file_) return;
        std::fwrite(line_str, 1, len, file_);
        current_file_bytes_ += len;
        if (current_file_bytes_ >= kMaxFileBytes) {
            OpenLogFileLocked(true);
        }
    }

    void WriterLoop() {
        std::vector<std::string> batch;
        batch.reserve(256);
        while (true) {
            {
                std::unique_lock<std::mutex> qlock(queue_mutex_);
                queue_cv_.wait(qlock, [this]() {
                    return !writer_running_.load(std::memory_order_relaxed) || !pending_lines_.empty();
                });
                if (pending_lines_.empty() && !writer_running_.load(std::memory_order_relaxed)) {
                    break;
                }
                batch.swap(pending_lines_);
            }
            if (!batch.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                for (const auto& line : batch) {
                    WriteLineLocked(line.data(), line.size());
                }
                if (file_) {
                    std::fflush(file_);
                }
                batch.clear();
            }
        }
    }

    mutable std::mutex mutex_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::vector<std::string> pending_lines_;
    std::thread writer_thread_;
    std::atomic<bool> writer_running_{false};
    std::atomic<bool> enhanced_logging_{false};
    std::atomic<bool> single_log_file_{false};
    FILE* file_ = nullptr;
    size_t current_file_bytes_ = 0;
    std::string app_name_;
    std::string current_log_path_;
};

inline ClearLogsStats ClearAllLogs() {
    return Logger::Instance().ClearAllLogs();
}

inline std::string GetUserDownloadsDirectory() {
    PWSTR wpath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &wpath)) && wpath) {
        int needed = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, nullptr, 0, nullptr, nullptr);
        std::string result;
        if (needed > 1) {
            result.resize(static_cast<size_t>(needed - 1));
            WideCharToMultiByte(CP_UTF8, 0, wpath, -1, result.data(), needed, nullptr, nullptr);
        }
        CoTaskMemFree(wpath);
        if (!result.empty() && GetFileAttributesA(result.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return result;
        }
    }
    char profile[MAX_PATH] = {};
    if (GetEnvironmentVariableA("USERPROFILE", profile, MAX_PATH) > 0 && profile[0] != '\0') {
        std::string dl = std::string(profile) + "\\Downloads";
        if (GetFileAttributesA(dl.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return dl;
        }
        return std::string(profile);
    }
    return "C:\\";
}

inline bool PickDirectoryWithModernDialog(HWND owner,
                                          const std::string& initial_dir,
                                          const std::string& title,
                                          std::string& out_selected_dir) {
    out_selected_dir.clear();
    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool should_uninit = SUCCEEDED(hr_com);

    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || !dlg) {
        if (should_uninit) CoUninitialize();
        return false;
    }

    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    if (!title.empty()) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring wtitle(static_cast<size_t>(wlen - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, wtitle.data(), wlen);
            dlg->SetTitle(wtitle.c_str());
        }
    }
    if (!initial_dir.empty()) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, initial_dir.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring wdir(static_cast<size_t>(wlen - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, initial_dir.c_str(), -1, wdir.data(), wlen);
            IShellItem* start_item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(wdir.c_str(), nullptr, IID_PPV_ARGS(&start_item))) && start_item) {
                dlg->SetFolder(start_item);
                start_item->Release();
            }
        }
    }

    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* res = nullptr;
        if (SUCCEEDED(dlg->GetResult(&res)) && res) {
            PWSTR wsel = nullptr;
            if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &wsel)) && wsel) {
                int needed = WideCharToMultiByte(CP_UTF8, 0, wsel, -1, nullptr, 0, nullptr, nullptr);
                if (needed > 1) {
                    out_selected_dir.resize(static_cast<size_t>(needed - 1));
                    WideCharToMultiByte(CP_UTF8, 0, wsel, -1, out_selected_dir.data(), needed, nullptr, nullptr);
                    ok = !out_selected_dir.empty();
                }
                CoTaskMemFree(wsel);
            }
            res->Release();
        }
    }

    dlg->Release();
    if (should_uninit) CoUninitialize();
    return ok;
}

inline bool CopyFileSharedForLogCollect(const std::filesystem::path& src, const std::filesystem::path& dst) {
    HANDLE hIn = CreateFileW(src.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hIn == INVALID_HANDLE_VALUE) return false;

    std::error_code ec;
    std::filesystem::create_directories(dst.parent_path(), ec);
    HANDLE hOut = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) {
        CloseHandle(hIn);
        return false;
    }

    std::vector<uint8_t> buf(65536);
    DWORD rd = 0, wr = 0;
    bool ok = true;
    while (ReadFile(hIn, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr) && rd > 0) {
        if (!WriteFile(hOut, buf.data(), rd, &wr, nullptr) || wr != rd) {
            ok = false;
            break;
        }
    }
    CloseHandle(hOut);
    CloseHandle(hIn);
    return ok;
}

inline bool RunHiddenProcessWait(const std::string& cmd, DWORD timeout_ms = 30000) {
    STARTUPINFOA si = { sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::vector<char> mcmd(cmd.begin(), cmd.end());
    mcmd.push_back('\0');
    if (!CreateProcessA(nullptr, mcmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        return false;
    }
    DWORD wait_rc = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (wait_rc == WAIT_OBJECT_0 && exit_code == 0);
}

// Collects all Omni RD logs (handling live open files via shared reads) and zips them into
// <dest_dir>\Omni_RD_Logs_<COMPUTERNAME>_<YYYYMMDD_HHMMSS>.zip.
inline bool CollectAndZipAllLogs(const std::string& dest_dir,
                                 std::string& out_zip_path,
                                 size_t& out_file_count,
                                 std::string& out_error,
                                 const std::string& override_source_dir = {}) {
    out_zip_path.clear();
    out_file_count = 0;
    out_error.clear();

    if (dest_dir.empty()) {
        out_error = "Destination folder is empty.";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (!std::filesystem::exists(dest_dir, ec)) {
        out_error = "Unable to access or create destination folder.";
        return false;
    }

    Logger::Instance().FlushSync();

    char tmp_root[MAX_PATH] = {};
    if (GetTempPathA(MAX_PATH, tmp_root) == 0) {
        out_error = "GetTempPathA failed.";
        return false;
    }
    std::filesystem::path staging = std::filesystem::path(tmp_root) /
        ("OmniRD_CollectLogs_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    std::filesystem::create_directories(staging, ec);

    auto collect_dir = [&](const std::string& src_dir, const std::string& sub_name) {
        if (src_dir.empty() || !std::filesystem::exists(src_dir, ec)) return;
        for (const auto& entry : std::filesystem::directory_iterator(src_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = entry.path().extension().string();
            for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (ext == ".log" || ext == ".old" || ext == ".txt" || ext == ".ini" || ext == ".xml") {
                std::filesystem::path target = staging / sub_name / entry.path().filename();
                if (CopyFileSharedForLogCollect(entry.path(), target)) {
                    ++out_file_count;
                }
            }
        }
    };

    if (!override_source_dir.empty()) {
        collect_dir(override_source_dir, "logs");
    } else {
        std::string primary_dir = GetLogsDirectory();
        std::string fallback_dir = GetFallbackUserLogsDirectory();
        collect_dir(primary_dir, "logs");
        if (_stricmp(primary_dir.c_str(), fallback_dir.c_str()) != 0) {
            collect_dir(fallback_dir, "user_logs");
        }
        char progdata[MAX_PATH] = {};
        std::string pd = (GetEnvironmentVariableA("PROGRAMDATA", progdata, MAX_PATH) > 0 && progdata[0])
            ? std::string(progdata) : std::string("C:\\ProgramData");
        const std::pair<std::string, std::string> cfg_files[] = {
            { pd + "\\Omni_RD\\stream_tuning.ini", "config\\stream_tuning.ini" },
            { pd + "\\Omni_RD\\MttVDD\\vdd_settings.xml", "config\\vdd_settings.xml" }
        };
        for (const auto& cf : cfg_files) {
            if (std::filesystem::exists(cf.first, ec) &&
                CopyFileSharedForLogCollect(cf.first, staging / cf.second)) {
                ++out_file_count;
            }
        }
    }

    if (out_file_count == 0) {
        std::filesystem::remove_all(staging, ec);
        out_error = "No Omni RD log files were found to collect.";
        return false;
    }

    char comp[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD comp_len = MAX_COMPUTERNAME_LENGTH + 1;
    std::string host_tag = (GetComputerNameA(comp, &comp_len) && comp[0]) ? std::string(comp) : std::string("PC");
    for (char& ch : host_tag) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_') ch = '_';
    }
    auto now = std::chrono::system_clock::now();
    auto now_c = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf = {};
    localtime_s(&tm_buf, &now_c);
    char ts[32] = {};
    snprintf(ts, sizeof(ts), "%04d%02d%02d_%02d%02d%02d",
             tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
             tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);

    std::filesystem::path zip_path = std::filesystem::path(dest_dir) / ("Omni_RD_Logs_" + host_tag + "_" + ts + ".zip");
    std::string zip_str = zip_path.string();
    std::string stage_str = staging.string();

    // Primary: Windows built-in bsdtar ZIP archiver (fast, native, zero PowerShell startup latency)
    std::string tar_cmd = "tar.exe -a -c -f \"" + zip_str + "\" -C \"" + stage_str + "\" .";
    bool zipped = RunHiddenProcessWait(tar_cmd, 30000) &&
                  std::filesystem::exists(zip_path, ec) &&
                  std::filesystem::file_size(zip_path, ec) >= 22;

    if (!zipped) {
        auto ps_esc = [](const std::string& s) {
            std::string r;
            for (char c : s) { r.push_back(c); if (c == '\'') r.push_back('\''); }
            return r;
        };
        std::string ps_cmd =
            "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \""
            "Compress-Archive -Path '" + ps_esc(stage_str) + "\\*' -DestinationPath '" + ps_esc(zip_str) + "' -Force\"";
        zipped = RunHiddenProcessWait(ps_cmd, 45000) &&
                 std::filesystem::exists(zip_path, ec) &&
                 std::filesystem::file_size(zip_path, ec) >= 22;
    }

    std::filesystem::remove_all(staging, ec);

    if (!zipped) {
        out_error = "Failed to create ZIP archive in destination folder.";
        return false;
    }
    out_zip_path = zip_str;
    return true;
}

} // namespace omni::common

#define LOG_LEVEL_DEBUG ::omni::common::LogLevel::Debug
#define LOG_LEVEL_INFO  ::omni::common::LogLevel::Info
#define LOG_LEVEL_WARN  ::omni::common::LogLevel::Warn
#define LOG_LEVEL_ERROR ::omni::common::LogLevel::Error

// Categorized logging macros (zero formatting/queue overhead for LOG_LEVEL_DEBUG when enhanced logging is off)
#define OMNI_LOG_CORE(level, fmt, ...)   do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "CORE ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_NET(level, fmt, ...)    do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "NET  ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_CAP(level, fmt, ...)    do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "CAP  ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_ENC(level, fmt, ...)    do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "ENC  ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_DEC(level, fmt, ...)    do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "DEC  ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_INPUT(level, fmt, ...)  do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "INPUT", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_VDD(level, fmt, ...)    do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "VDD  ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_SYS(level, fmt, ...)    do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "SYS  ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_PERF(level, fmt, ...)   do { if (::omni::common::Logger::Instance().ShouldLog(level)) ::omni::common::Logger::Instance().Log(level, "PERF ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
#define OMNI_LOG_ACT(fmt, ...)           ::omni::common::Logger::Instance().Log(::omni::common::LogLevel::Info, "ACTN ", __FILE__, __LINE__, fmt, ##__VA_ARGS__)

// General logging macros
#define OMNI_LOG_INFO(fmt, ...)  ::omni::common::Logger::Instance().Log(::omni::common::LogLevel::Info,  "CORE ", __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define OMNI_LOG_WARN(fmt, ...)  ::omni::common::Logger::Instance().Log(::omni::common::LogLevel::Warn,  "CORE ", __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define OMNI_LOG_ERROR(fmt, ...) ::omni::common::Logger::Instance().Log(::omni::common::LogLevel::Error, "CORE ", __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define OMNI_LOG_DEBUG(fmt, ...) do { if (::omni::common::Logger::Instance().ShouldLog(::omni::common::LogLevel::Debug)) ::omni::common::Logger::Instance().Log(::omni::common::LogLevel::Debug, "CORE ", __FILE__, __LINE__, fmt, ##__VA_ARGS__); } while (0)
