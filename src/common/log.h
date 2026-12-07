#pragma once

#include <windows.h>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <share.h>
#include <string>
#include <thread>

namespace hoverdict {

// Non-blocking asynchronous file logger with bounded memory queue & automatic file size cap
// so neither the UI thread nor input hooks ever stall on disk I/O, and long-running sessions
// never grow unbounded log files or queues.
class Logger {
public:
    static Logger& instance() {
        static Logger s;
        return s;
    }

    void init(const std::wstring& logPath) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            logPath_ = logPath;
            reopenLocked(false);
            if (!running_) {
                running_ = true;
                writer_ = std::thread([this]() { writerLoop(); });
            }
        }
        cv_.notify_one();
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_) {
                closeLocked();
                return;
            }
            running_ = false;
        }
        cv_.notify_all();
        if (writer_.joinable()) {
            writer_.join();
        }
        std::lock_guard<std::mutex> lock(mu_);
        closeLocked();
    }

    void log(const char* level, const std::string& msg) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char prefix[64];
        snprintf(prefix, sizeof(prefix), "[%02u:%02u:%02u.%03u][%s] ",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);
        std::string line = std::string(prefix) + msg + "\n";

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_) {
                // Before init() or after shutdown(), write directly to debugger only (never block)
                OutputDebugStringA(line.c_str());
                return;
            }
            if (queue_.size() >= kMaxQueueLines) {
                queue_.pop_front();
            }
            queue_.push_back(std::move(line));
        }
        cv_.notify_one();
    }

    ~Logger() {
        shutdown();
    }

private:
    static constexpr size_t kMaxQueueLines = 2048;
    static constexpr size_t kMaxLogFileBytes = 2 * 1024 * 1024; // 2 MB cap

    void closeLocked() {
        if (fp_) {
            fclose(fp_);
            fp_ = nullptr;
        }
    }

    void reopenLocked(bool truncate) {
        closeLocked();
        if (logPath_.empty()) return;
        fp_ = _wfsopen(logPath_.c_str(), truncate ? L"wb" : L"ab", _SH_DENYNO);
        if (fp_) {
            if (_fseeki64(fp_, 0, SEEK_END) == 0) {
                __int64 pos = _ftelli64(fp_);
                writtenBytes_ = (pos > 0) ? static_cast<size_t>(pos) : 0;
            } else {
                writtenBytes_ = 0;
            }
            if (!truncate && writtenBytes_ > kMaxLogFileBytes) {
                fclose(fp_);
                fp_ = _wfsopen(logPath_.c_str(), L"wb", _SH_DENYNO);
                writtenBytes_ = 0;
            }
        }
    }

    void writerLoop() {
        std::deque<std::string> batch;
        while (true) {
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]() { return !running_ || !queue_.empty(); });
                if (queue_.empty() && !running_) break;
                batch.swap(queue_);
            }

            for (const auto& line : batch) {
                OutputDebugStringA(line.c_str());
            }

            {
                std::lock_guard<std::mutex> lock(mu_);
                if (fp_) {
                    for (const auto& line : batch) {
                        if (writtenBytes_ + line.size() > kMaxLogFileBytes) {
                            reopenLocked(true);
                            if (!fp_) break;
                        }
                        fwrite(line.data(), 1, line.size(), fp_);
                        writtenBytes_ += line.size();
                    }
                    if (fp_) fflush(fp_);
                }
            }
            batch.clear();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::wstring logPath_;
    FILE* fp_ = nullptr;
    size_t writtenBytes_ = 0;
    bool running_ = false;
    std::thread writer_;
};

inline void logInfo(const std::string& msg) { Logger::instance().log("INFO", msg); }
inline void logWarn(const std::string& msg) { Logger::instance().log("WARN", msg); }
inline void logErr(const std::string& msg)  { Logger::instance().log("ERR", msg); }

} // namespace hoverdict
