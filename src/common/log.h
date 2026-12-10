#pragma once

#include "common/utf8.h"
#include "platform/platform.h"

#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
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

    void initUtf8(const std::string& logPathUtf8) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            logPathUtf8_ = logPathUtf8;
            reopenLocked(false);
            if (!running_) {
                running_ = true;
                writer_ = std::thread([this]() { writerLoop(); });
            }
        }
        cv_.notify_one();
    }

    void init(const std::wstring& logPath) {
        initUtf8(wideToUtf8(logPath));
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
        uint32_t hour = 0, minute = 0, second = 0, millis = 0;
        platform::getLocalTimeFields(hour, minute, second, millis);
        char prefix[64];
        std::snprintf(prefix, sizeof(prefix), "[%02u:%02u:%02u.%03u][%s] ",
                      hour, minute, second, millis, level);
        std::string line = std::string(prefix) + msg + "\n";

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!running_) {
                platform::debugOutput(line);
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
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

    void reopenLocked(bool truncate) {
        closeLocked();
        if (logPathUtf8_.empty()) return;
        size_t sz = 0;
        fp_ = platform::openLogFile(logPathUtf8_, truncate, sz);
        if (fp_) {
            writtenBytes_ = sz;
            if (!truncate && writtenBytes_ > kMaxLogFileBytes) {
                std::fclose(fp_);
                fp_ = platform::openLogFile(logPathUtf8_, true, sz);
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
                platform::debugOutput(line);
            }

            {
                std::lock_guard<std::mutex> lock(mu_);
                if (fp_) {
                    for (const auto& line : batch) {
                        if (writtenBytes_ + line.size() > kMaxLogFileBytes) {
                            reopenLocked(true);
                            if (!fp_) break;
                        }
                        std::fwrite(line.data(), 1, line.size(), fp_);
                        writtenBytes_ += line.size();
                    }
                    if (fp_) std::fflush(fp_);
                }
            }
            batch.clear();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::string logPathUtf8_;
    std::FILE* fp_ = nullptr;
    size_t writtenBytes_ = 0;
    bool running_ = false;
    std::thread writer_;
};

inline void logInfo(const std::string& msg) { Logger::instance().log("INFO", msg); }
inline void logWarn(const std::string& msg) { Logger::instance().log("WARN", msg); }
inline void logErr(const std::string& msg)  { Logger::instance().log("ERR", msg); }

} // namespace hoverdict
