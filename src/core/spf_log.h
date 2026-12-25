#pragma once

#include "core/spf_types.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace spf {

enum class LogLevel : uint8_t {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
    Off = 4,
};

inline LogLevel ParseLogLevel(std::string_view s) {
    const std::string low = ToLowerAscii(TrimCopy(s));
    if (low == "debug" || low == "trace") return LogLevel::Debug;
    if (low == "warn" || low == "warning") return LogLevel::Warn;
    if (low == "error") return LogLevel::Error;
    if (low == "off" || low == "none") return LogLevel::Off;
    return LogLevel::Info;
}

// Lightweight thread-safe file logger (writes SPF/spf.log; safe to call before Init).
// Supports 100% off-GameThread async flushing via SetAsyncMode(true, wake_cb) so combat /
// character-switch hooks NEVER block on synchronous NTFS/Defender disk writes!
class SpfLogger {
public:
    static SpfLogger& Instance() {
        static SpfLogger g_logger;
        return g_logger;
    }

    void Initialize(const std::string& log_path_utf8, LogLevel level = LogLevel::Info) {
        std::lock_guard<std::mutex> io_lk(io_mu_);
        std::lock_guard<std::mutex> lk(mu_);
        level_.store(static_cast<uint8_t>(level), std::memory_order_release);
        log_path_utf8_ = log_path_utf8;
        lines_written_ = 0;
        bytes_written_ = 0;
        last_flush_ms_ = 0;
        dropped_lines_.store(0, std::memory_order_relaxed);
        pending_buf_.clear();
        pending_urgent_ = false;
        has_pending_.store(false, std::memory_order_release);
        if (ofs_.is_open()) ofs_.close();
        if (log_path_utf8.empty()) {
            file_open_.store(false, std::memory_order_release);
            return;
        }
        try {
            std::error_code ec;
            const auto p = std::filesystem::u8path(log_path_utf8);
            if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
            ofs_.open(p, std::ios::binary | std::ios::trunc);
        } catch (...) {
            ofs_.close();
        }
        file_open_.store(ofs_.is_open(), std::memory_order_release);
    }

    void SetMaxFileBytes(size_t max_bytes) {
        std::lock_guard<std::mutex> io_lk(io_mu_);
        max_file_bytes_ = max_bytes;
    }

    void SetLevel(LogLevel level) {
        level_.store(static_cast<uint8_t>(level), std::memory_order_release);
    }

    LogLevel MinLevel() const noexcept {
        return static_cast<LogLevel>(level_.load(std::memory_order_acquire));
    }

    // Enable off-GameThread async disk flush (WorkerThread drains via FlushPendingToDisk).
    void SetAsyncMode(bool enabled, std::function<void()> wake_cb = {}) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            async_mode_ = enabled;
            wake_cb_ = std::move(wake_cb);
        }
        if (!enabled) {
            FlushPendingToDisk(true);
        }
    }

    bool HasPendingBytes() const {
        return has_pending_.load(std::memory_order_acquire);
    }

    void FlushPendingToDisk(bool force_flush = false) {
        if (!file_open_.load(std::memory_order_acquire)) return;
        std::string chunk;
        bool urgent = false;
        uint64_t lines = 0;
        const uint64_t dropped = dropped_lines_.exchange(0, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pending_buf_.empty() && dropped == 0 && !force_flush) return;
            chunk.swap(pending_buf_);
            urgent = pending_urgent_;
            pending_urgent_ = false;
            lines = lines_written_;
            has_pending_.store(false, std::memory_order_release);
        }
        if (dropped > 0) {
            char note[128];
            const int nlen = std::snprintf(
                note, sizeof(note), "[--:--:--][WARN][LOG] Dropped %llu log lines due to burst buffer cap\n",
                static_cast<unsigned long long>(dropped));
            if (nlen > 0) {
                chunk.insert(0, note, static_cast<size_t>(nlen));
            }
            urgent = true;
        }
        std::lock_guard<std::mutex> io_lk(io_mu_);
        if (!ofs_.is_open()) return;
        if (!chunk.empty()) {
            if (max_file_bytes_ > 0 && bytes_written_ > 0 &&
                bytes_written_ + chunk.size() > max_file_bytes_ && !log_path_utf8_.empty()) {
                RotateLogFileLocked();
            }
            if (ofs_.is_open()) {
                ofs_.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                bytes_written_ += chunk.size();
            }
        }
        const uint64_t now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        if (ofs_.is_open() && (force_flush || urgent || lines <= 80u || (now_ms - last_flush_ms_) >= 500u)) {
            ofs_.flush();
            last_flush_ms_ = now_ms;
        }
    }

    void Shutdown() {
        SetAsyncMode(false, {});
        std::lock_guard<std::mutex> io_lk(io_mu_);
        if (ofs_.is_open()) {
            ofs_.flush();
            ofs_.close();
        }
        file_open_.store(false, std::memory_order_release);
    }

    void Log(LogLevel lvl, const char* tag, const char* fmt, ...) {
        // Lock-free fast-reject when filtered by level or unopened (0 mutex, 0 vsnprintf!).
        const uint8_t cur_lvl = level_.load(std::memory_order_relaxed);
        if (static_cast<uint8_t>(lvl) < cur_lvl || cur_lvl == static_cast<uint8_t>(LogLevel::Off) ||
            !file_open_.load(std::memory_order_relaxed)) {
            return;
        }

        char msg[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);

        const std::time_t now = std::time(nullptr);
        std::tm tm_local{};
#ifdef _WIN32
        localtime_s(&tm_local, &now);
#else
        localtime_r(&now, &tm_local);
#endif
        const char* lvl_str = "INFO";
        switch (lvl) {
            case LogLevel::Debug: lvl_str = "DEBUG"; break;
            case LogLevel::Info:  lvl_str = "INFO";  break;
            case LogLevel::Warn:  lvl_str = "WARN";  break;
            case LogLevel::Error: lvl_str = "ERROR"; break;
            case LogLevel::Off:   return;
        }

        char header[96];
        const int hlen = std::snprintf(
            header, sizeof(header), "[%02d:%02d:%02d][%s][%s] ",
            tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec, lvl_str, tag ? tag : "SPF");

        bool do_sync_flush = false;
        std::function<void()> wake_to_call;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const bool was_empty = pending_buf_.empty();
            if (pending_buf_.size() < 262144u) { // Cap in-memory buffer at 256 KB
                if (hlen > 0) {
                    const size_t safe_hlen = std::min<size_t>(static_cast<size_t>(hlen), sizeof(header) - 1u);
                    pending_buf_.append(header, safe_hlen);
                }
                pending_buf_.append(msg);
                pending_buf_.push_back('\n');
            } else {
                dropped_lines_.fetch_add(1, std::memory_order_relaxed);
            }
            ++lines_written_;
            if (lvl >= LogLevel::Warn) pending_urgent_ = true;
            has_pending_.store(true, std::memory_order_release);
            if (async_mode_) {
                if ((was_empty || lvl >= LogLevel::Warn || pending_buf_.size() >= 4096u) && wake_cb_) {
                    wake_to_call = wake_cb_;
                }
            } else {
                do_sync_flush = true;
            }
        }
        if (wake_to_call) {
            wake_to_call();
        } else if (do_sync_flush) {
            FlushPendingToDisk(false);
        }
    }

    void Flush() {
        FlushPendingToDisk(true);
    }

private:
    void RotateLogFileLocked() {
        if (ofs_.is_open()) {
            ofs_.flush();
            ofs_.close();
        }
        try {
            std::error_code ec;
            const auto cur_path = std::filesystem::u8path(log_path_utf8_);
            auto prev_path = cur_path;
            prev_path.replace_extension(".previous.log");
            std::filesystem::remove(prev_path, ec);
            ec.clear();
            std::filesystem::rename(cur_path, prev_path, ec);
            ofs_.open(cur_path, std::ios::binary | std::ios::trunc);
        } catch (...) {
            ofs_.close();
        }
        bytes_written_ = 0;
        file_open_.store(ofs_.is_open(), std::memory_order_release);
    }

    std::mutex mu_;
    std::mutex io_mu_;
    std::ofstream ofs_;
    std::string log_path_utf8_;
    std::string pending_buf_;
    std::function<void()> wake_cb_;
    std::atomic<uint8_t> level_{static_cast<uint8_t>(LogLevel::Info)};
    std::atomic<bool> file_open_{false};
    std::atomic<bool> has_pending_{false};
    std::atomic<uint64_t> dropped_lines_{0};
    bool async_mode_ = false;
    bool pending_urgent_ = false;
    uint64_t lines_written_ = 0;
    size_t bytes_written_ = 0;
    size_t max_file_bytes_ = 4u * 1024u * 1024u; // Rotate at 4 MB -> spf.previous.log
    uint64_t last_flush_ms_ = 0;
};

} // namespace spf
