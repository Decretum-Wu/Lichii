// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <new>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <regex>
#include <thread>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#endif
#ifdef _WIN32
#include <windows.h> // For OutputDebugStringW
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <boost/algorithm/string/replace.hpp>
#include <fmt/ranges.h>

#include "common/fs/file.h"
#include "common/fs/file_lock.h"
#include "common/fs/fs.h"
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/literals.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"

#include "common/logging.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "common/bounded_threadsafe_queue.h"

namespace Common::Log {

/// @brief A log entry. Log entries are store in a structured format to permit more varied output
/// formatting on different frontends, as well as facilitating filtering and aggregation.
struct Entry {
    char const* message = nullptr;
    size_t message_len = 0;
    std::chrono::microseconds timestamp;
    Class log_class{};
    Level log_level{};
    const char* filename = nullptr;
    const char* function = nullptr;
    uint32_t line_num = 0;
};

namespace {

thread_local bool in_rotation = false;
thread_local int file_writes = 0;

/// @brief Returns the name of the passed log class as a C-string. Subclasses are separated by periods
/// instead of underscores as in the enumeration.
/// @note GetClassName is a macro defined by Windows.h, grrr...
const char* GetLogClassName(Class log_class) {
    switch (log_class) {
#define CLS(x) case Class::x: return #x;
#define SUB(x, y) case Class::x##_##y: return #x "." #y;
#include "common/log_classes.inc"
#undef CLS
#undef SUB
    default: return "?";
    }
}

/// @brief Returns the name of the passed log level as a C-string.
const char* GetLevelName(Level log_level) {
    switch (log_level) {
#define LVL(x) case Level::x: return #x;
    LVL(Trace)
    LVL(Debug)
    LVL(Info)
    LVL(Warning)
    LVL(Error)
    LVL(Critical)
#undef LVL
    default: return "?";
    }
}

// Some IDEs prefer <file>:<line> instead, so let's just do that :)
std::string FormatLogMessage(const Entry& entry) noexcept {
    if (!entry.filename) return "";
    try {
        auto const time_seconds = uint32_t(entry.timestamp.count() / 1000000);
        auto const time_fractional = uint32_t(entry.timestamp.count() % 1000000);
        auto const class_name = GetLogClassName(entry.log_class);
        auto const level_name = GetLevelName(entry.log_level);
        return fmt::format("[{:4d}.{:06d}] {} <{}> {}:{}:{}: {}\n", time_seconds, time_fractional, class_name, level_name, entry.filename, entry.line_num, entry.function, entry.message);
    } catch (const std::bad_alloc&) {
        // This function is noexcept; an allocation failure must not end the emulator.
        return {};
    }
}

template <typename It>
Level GetLevelByName(const It begin, const It end) {
    for (u32 i = 0; i < u32(Level::Count); ++i) {
        const char* level_name = GetLevelName(Level(i));
        if (Common::ComparePartialString(begin, end, level_name))
            return Level(i);
    }
    return Level::Count;
}

template <typename It>
Class GetClassByName(const It begin, const It end) {
    for (u32 i = 0; i < u32(Class::Count); ++i) {
        const char* level_name = GetLogClassName(Class(i));
        if (Common::ComparePartialString(begin, end, level_name))
            return Class(i);
    }
    return Class::Count;
}

template <typename Iterator>
bool ParseFilterRule(Filter& instance, Iterator begin, Iterator end) {
    auto level_separator = std::find(begin, end, ':');
    if (level_separator == end) {
        LOG_ERROR(Log, "Invalid log filter. Must specify a log level after `:`: {}", std::string(begin, end));
        return false;
    }
    const Level level = GetLevelByName(level_separator + 1, end);
    if (level == Level::Count) {
        LOG_ERROR(Log, "Unknown log level in filter: {}", std::string(begin, end));
        return false;
    }
    if (Common::ComparePartialString(begin, level_separator, "*")) {
        instance.class_levels.fill(level);
        return true;
    }
    const Class log_class = GetClassByName(begin, level_separator);
    if (log_class == Class::Count) {
        LOG_ERROR(Log, "Unknown log class in filter: {}", std::string(begin, end));
        return false;
    }
    instance.SetClassLevel(log_class, level);
    return true;
}

/// @brief Trims up to and including the last of ../, ..\, src/, src\ in a string
/// do not be fooled this isn't generating new strings on .rodata :)
constexpr const char* TrimSourcePath(std::string_view source) noexcept {
    const auto rfind = [source](const std::string_view match) {
        return source.rfind(match) == source.npos ? 0 : (source.rfind(match) + match.size());
    };
    auto idx = (std::max)({rfind("src/"), rfind("src\\"), rfind("../"), rfind("..\\")});
    return source.data() + idx;
}

/// @brief Interface for logging backends.
struct Backend {
    virtual ~Backend() noexcept = default;
    virtual void Write(const Entry& entry) noexcept = 0;
    virtual void Flush() noexcept = 0;
};

/// @brief Instead of using fmt::format() just use the system's formatting capabilities directly
struct DirectFormatArgs {
    const char *class_name;
    const char *level_name;
    uint32_t time_seconds;
    uint32_t time_fractional;
};
[[nodiscard]] inline DirectFormatArgs GetDirectFormatArgs(Entry const& entry) noexcept {
    return {
        .class_name = GetLogClassName(entry.log_class),
        .level_name = GetLevelName(entry.log_level),
        .time_seconds = uint32_t(entry.timestamp.count() / 1000000),
        .time_fractional = uint32_t(entry.timestamp.count() % 1000000),
    };
}

/// @brief Backend that writes to stdout and with color
struct ColorConsoleBackend final : public Backend {
#ifdef _WIN32
    explicit ColorConsoleBackend() noexcept {
        console_handle = GetStdHandle(STD_ERROR_HANDLE);
        GetConsoleScreenBufferInfo(console_handle, &original_info);
    }
    ~ColorConsoleBackend() noexcept override {
        SetConsoleTextAttribute(console_handle, original_info.wAttributes);
    }
    void Write(const Entry& entry) noexcept override {
        if (enabled && console_handle != INVALID_HANDLE_VALUE) {
            WORD color = WORD([&entry]() {
                switch (entry.log_level) {
                case Level::Debug: return FOREGROUND_GREEN | FOREGROUND_BLUE; // Cyan
                case Level::Info: return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE; // Bright gray
                case Level::Warning: return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY;
                case Level::Error: return FOREGROUND_RED | FOREGROUND_INTENSITY;
                case Level::Critical: return FOREGROUND_RED | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
                default: break;
                }
                return FOREGROUND_INTENSITY; // Grey
            }());
            SetConsoleTextAttribute(console_handle, color);
            auto const df = GetDirectFormatArgs(entry);
            // One write per line: MinGW's fprintf emits each character separately, and stdout is
            // unbuffered here, so every character became a WriteFile on the thread that logs.
            fmt::memory_buffer line;
            fmt::format_to(fmt::appender(line), "[{:4d}.{:06d}] {} <{}> {}:{}:{}: ", df.time_seconds, df.time_fractional, df.class_name, df.level_name, entry.filename, entry.line_num, entry.function);
            line.append(entry.message, entry.message + entry.message_len);
            line.push_back('\n');
            std::fwrite(line.data(), 1, line.size(), stdout);
        }
    }
    void Flush() noexcept override {}
    CONSOLE_SCREEN_BUFFER_INFO original_info = {};
    HANDLE console_handle = INVALID_HANDLE_VALUE;
    std::atomic_bool enabled = false;
#else // ^^^ Windows vvv POSIX
    explicit ColorConsoleBackend() noexcept {}
    ~ColorConsoleBackend() noexcept override {}
    void Write(const Entry& entry) noexcept override {
        if (enabled) {
            auto const color_str = [&entry]() -> const char* {
                switch (entry.log_level) {
                case Level::Debug: return "[0;36m"; // Cyan
                case Level::Info: return "[0;37m"; // Bright gray
                case Level::Warning: return "[1;33m"; // Bright yellow
                case Level::Error: return "[1;31m"; // Bright red
                case Level::Critical: return "[1;35m"; // Bright magenta
                default: return "[1;30m"; // Grey
                }
            }();
            auto const df = GetDirectFormatArgs(entry);
            // more restrictive, because take for example this simple prelude:
            // [  50.872256] Config <Info> common/settings.cpp:142:LogSettings:
            char buffer[256];
            auto result = fmt::format_to_n(buffer, sizeof(buffer) - 1, "\x1b{}[{:4d}.{:06d}] {} <{}> {}:{}:{}: ", color_str, df.time_seconds, df.time_fractional, df.class_name, df.level_name, entry.filename, entry.line_num, entry.function);
            std::fwrite(buffer, 1, (std::min)(sizeof(buffer) - 1, result.size), stdout);
            std::fwrite(entry.message, 1, entry.message_len, stdout);
            std::fwrite("\x1b[0m\n", 1, sizeof("\x1b[0m\n"), stdout);
        }
    }
    void Flush() noexcept override {
        std::fflush(stdout);
    }
    std::atomic_bool enabled = false;
#endif
};

#ifndef __OPENORBIS__
/// @brief Backend that writes to a file passed into the constructor
struct FileBackend final : public Backend {
    /// One log file and the sessions writing to it. Rotations leave earlier sessions in the
    /// vector for a writer that loaded their pointer before the swap, so no writer ever touches a
    /// closed file and the crash handler needs no lock.
    struct Session {
        explicit Session(std::filesystem::path path_) : path{std::move(path_)} {}

        void Open(FS::FileAccessMode mode) {
            file.Open(path, mode, FS::FileType::TextFile);
            if (mode == FS::FileAccessMode::Append && file.IsOpen()) {
                bytes_written.store(file.GetSize(), std::memory_order_relaxed);
            }
        }

        bool TryBegin() noexcept {
            int count = writers.load(std::memory_order_relaxed);
            while (count >= 0) {
                if (writers.compare_exchange_weak(count, count + 1,
                                                  std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    return true;
                }
            }
            return false;
        }

        void End() noexcept {
            writers.fetch_sub(1, std::memory_order_release);
        }

        void CloseWhenIdle() noexcept {
            int count = writers.load(std::memory_order_acquire);
            while (count != -1) {
                if (count > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                } else if (writers.compare_exchange_weak(count, -1, std::memory_order_acq_rel,
                                                          std::memory_order_acquire)) {
                    file.Close();
                    return;
                }
                count = writers.load(std::memory_order_acquire);
            }
        }

        std::filesystem::path path;
        FS::IOFile file;
        std::atomic<std::size_t> bytes_written{0};
        std::atomic_bool enabled{true};
        std::atomic<int> writers{0};
    };

    explicit FileBackend(const std::filesystem::path filename) noexcept {
        // Move a log over its ".old.txt" copy. The rename replaces the copy atomically, and on
        // Windows fails if the log is still open elsewhere (e.g. in a Lichii process that hasn't
        // exited yet). A log that can't even be checked counts as a failure, so it is never
        // truncated.
        const auto rotate = [](const std::filesystem::path& path) {
            std::error_code ec;
            if (!std::filesystem::exists(FS::NativePath(path), ec))
                return !ec;
            auto old_path = path;
            old_path += ".old.txt";
            std::filesystem::rename(FS::NativePath(path), FS::NativePath(old_path), ec);
            return !ec;
        };
        // On POSIX the rename succeeds on a log another Lichii still writes: that process would go
        // on writing to the ".old.txt" copy, which the next start overwrites. On Windows an open
        // log can't be moved, but a rotation closes and reopens it, leaving a window where another
        // start could take the slot. Each log is held instead with a lock file beside it for as
        // long as this backend lives, and only a log nobody holds is moved. A lock file that can't
        // be made leaves it to the rename. One try, no wait: a log a running Lichii holds stays
        // held.
        bool held_elsewhere = false;
        const auto claim = [this, &rotate, &held_elsewhere](const std::filesystem::path& path) {
            auto lock_path = path;
            lock_path += ".lock";
            lock.emplace(lock_path);
            held_elsewhere = !lock->Held() && lock->Busy();
            if (!lock->Held()) {
                lock.reset();
                if (held_elsewhere)
                    return false;
            }
            return rotate(path);
        };
        // If the log can't be moved, write this session to a second log (eden_log_2.txt) so that
        // the previous session is kept and this one still gets the full size limit. Windows has
        // two logs; outside Windows each further Lichii in the folder takes the next free log
        // (eden_log_3.txt and on), so every writer holds the lock of the file it writes and none
        // is moved under it. If none can be moved, append to the last one, unless another Lichii
        // holds it: with every log held, this session writes no log file at all.
#ifdef _WIN32
        constexpr int log_slots = 2;
#else
        constexpr int log_slots = 8;
#endif
        const auto slot_path = [&filename](int slot) {
            if (slot == 1)
                return filename;
            auto numbered = filename.parent_path() / filename.stem();
            numbered += fmt::format("_{}", slot);
            numbered += filename.extension();
            return numbered;
        };
        auto path = filename;
        auto mode = FS::FileAccessMode::Append;
        for (int slot = 1; slot <= log_slots; ++slot) {
            path = slot_path(slot);
            if (claim(path)) {
                mode = FS::FileAccessMode::Write;
                break;
            }
        }
        if (mode == FS::FileAccessMode::Append && held_elsewhere) {
            // Too early for the log itself.
            fmt::print(stderr, "Every log file in {} is held by another Lichii: this one keeps no "
                               "log file\n",
                       FS::PathToUTF8String(filename.parent_path()));
            return;
        }
        try {
            auto session = std::make_unique<Session>(path);
            session->Open(mode);
            if (!session->file.IsOpen())
                session->enabled.store(false, std::memory_order_release);
            Session* raw = session.get();
            sessions.push_back(std::move(session));
            active_path = path;
            current.store(raw, std::memory_order_release);
        } catch (const std::bad_alloc&) {
            current.store(nullptr, std::memory_order_release);
        }
    }
    ~FileBackend() noexcept override = default;

    void Write(const Entry& entry) noexcept override {
        WriteEntry(entry, true);
    }

    void WriteCrash(const Entry& entry) noexcept {
        Session* session = current.load(std::memory_order_acquire);
        if (!session && rotating.load(std::memory_order_acquire))
            session = retiring.load(std::memory_order_acquire);
        if (session && session->enabled.load(std::memory_order_acquire) &&
            session->TryBegin()) {
            WriteCrashTo(*session, entry);
            return;
        }
        if (!rotating.load(std::memory_order_acquire)) {
            // The rotation may have published its fresh session after the load above.
            session = current.load(std::memory_order_acquire);
            if (session && session->enabled.load(std::memory_order_acquire) &&
                session->TryBegin()) {
                WriteCrashTo(*session, entry);
            }
            return;
        }
        // A rotation between closing the old file and opening the new one has no session to
        // write to; keep the crash line lock-free for the rotation to flush into the fresh log.
        if (in_rotation)
            return;
        auto message = FormatEntry(entry);
        if (message.empty() || message.size() > sizeof(pending_crash[0].text))
            return;
        if (pending_crash_writing.test_and_set(std::memory_order_acquire))
            return;
        const std::size_t read = pending_crash_read.load(std::memory_order_acquire);
        const std::size_t write = pending_crash_write.load(std::memory_order_relaxed);
        if (write - read >= PendingCrashSlots) {
            pending_crash_writing.clear(std::memory_order_release);
            return;
        }
        auto& slot = pending_crash[write % PendingCrashSlots];
        std::memcpy(slot.text, message.data(), message.size());
        slot.length = message.size();
        slot.state.store(1, std::memory_order_release);
        pending_crash_write.store(write + 1, std::memory_order_seq_cst);
        pending_crash_writing.clear(std::memory_order_release);

        // If the rotation published its fresh session while the line was queued, write it now;
        // the rotation's drain skips slots already claimed here.
        Session* now = current.load(std::memory_order_seq_cst);
        if (!now || !now->enabled.load(std::memory_order_acquire) || !now->TryBegin())
            return;
        int expected = 1;
        if (slot.state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
            WriteCrashMessage(*now, message, entry.log_level);
        }
        now->End();
    }

    bool RotateSession(bool has_game) noexcept {
        Session* old = current.load(std::memory_order_acquire);
        if (!old)
            return false;
        using namespace Common::Literals;
        const auto write_limit = Settings::values.extended_logging.GetValue() ? 1_GiB : 100_MiB;
        const bool full = !old->enabled.load(std::memory_order_acquire) ||
                          old->bytes_written.load(std::memory_order_relaxed) > write_limit;
        if (!has_game && !full)
            return false;

        bool expected = false;
        if (!rotating.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return false;
        Session* expected_old = old;
        retiring.store(old, std::memory_order_release);
        if (!current.compare_exchange_strong(expected_old, nullptr, std::memory_order_acq_rel)) {
            retiring.store(nullptr, std::memory_order_release);
            rotating.store(false, std::memory_order_release);
            return false;
        }
        in_rotation = true;

        std::unique_ptr<Session> fresh;
        try {
            sessions.reserve(sessions.size() + 1);
            fresh = std::make_unique<Session>(old->path);
        } catch (const std::bad_alloc&) {
            fresh.reset();
        }
        if (!fresh) {
            current.store(old, std::memory_order_release);
            retiring.store(nullptr, std::memory_order_release);
            in_rotation = false;
            rotating.store(false, std::memory_order_release);
            return false;
        }

        old->CloseWhenIdle();
        auto old_path = old->path;
        old_path += ".old.txt";
        std::error_code ec;
        const auto old_native = FS::NativePath(old->path);
        if (std::filesystem::exists(old_native, ec)) {
            ec.clear();
            std::filesystem::rename(old_native, FS::NativePath(old_path), ec);
        } else if (!ec) {
            // The source is already gone (e.g. retrying after a failed open): just open fresh.
            ec.clear();
        }
        const auto mode = ec ? FS::FileAccessMode::Append : FS::FileAccessMode::Write;
        try {
            fresh->Open(mode);
        } catch (const std::bad_alloc&) {
            // The file handle stays closed; the log stays silent rather than failing the caller.
        }
        const bool open_ok = fresh->file.IsOpen();
        if (!open_ok)
            fresh->enabled.store(false, std::memory_order_release);
        Session* raw = fresh.get();
        sessions.push_back(std::move(fresh));
        current.store(raw, std::memory_order_seq_cst);
        retiring.store(nullptr, std::memory_order_release);
        in_rotation = false;
        if (open_ok)
            FlushPendingCrash(*raw);
        rotating.store(false, std::memory_order_release);
        if (ec && open_ok) {
            LOG_WARNING(Common_Filesystem, "Could not move the log to {} ({}); continuing in {}",
                        FS::PathToUTF8String(old_path), ec.message(),
                        FS::PathToUTF8String(raw->path));
            return false;
        }
        if (!open_ok) {
            LOG_WARNING(Common_Filesystem, "Could not open the log at {}; logging will retry",
                        FS::PathToUTF8String(raw->path));
            return false;
        }
        return true;
    }

    [[nodiscard]] std::filesystem::path Path() const {
        return active_path;
    }

    void Flush() noexcept override {
        if (Session* session = current.load(std::memory_order_acquire);
            session && session->TryBegin()) {
            ++file_writes;
            FlushSession(*session);
            session->End();
            --file_writes;
        }
    }

private:
    void WriteEntry(const Entry& entry, bool wait_for_rotation) noexcept {
        Session* session = nullptr;
        for (;;) {
            session = current.load(std::memory_order_acquire);
            if (!session) {
                if (!wait_for_rotation || in_rotation || file_writes != 0 ||
                    !rotating.load(std::memory_order_acquire))
                    return;
                while (!(session = current.load(std::memory_order_acquire)) &&
                       rotating.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                }
                if (!session)
                    return;
            }
            if (!session->enabled.load(std::memory_order_acquire))
                return;
            if (session->TryBegin()) {
                ++file_writes;
                break;
            }
            if (!wait_for_rotation)
                return;
        }

        auto message = FormatEntry(entry);
        WriteMessage(*session, message, entry.log_level);
        session->End();
        --file_writes;
    }

    void WriteCrashTo(Session& session, const Entry& entry) noexcept {
        auto message = FormatEntry(entry);
        WriteCrashMessage(session, message, entry.log_level);
        session.End();
    }

    void WriteCrashMessage(Session& session, std::string_view message, Level level) noexcept {
        ++file_writes;
        WriteMessage(session, message, level);
        --file_writes;
    }

    static std::string FormatEntry(const Entry& entry) noexcept {
        auto message = FormatLogMessage(entry);
#ifndef __ANDROID__
        if (Settings::values.censor_username.GetValue()) {
            // This must be a static otherwise it would get checked on EVERY
            // instance of logging an entry...
            static std::string username = []() -> std::string {
                // in order of precedence
                // LOGNAME usually works on UNIX, USERNAME on Windows
                // Some UNIX systems suck and don't use LOGNAME so we also need USER :(
                for (auto const var : { "LOGNAME", "USERNAME", "USER", })
                    if (auto const s = ::getenv(var); s != nullptr)
                        return std::string{s};
                return std::string{};
            }();
            if (!username.empty())
                boost::replace_all(message, username, "user");
        }
#endif
        return message;
    }

    static void WriteMessage(Session& session, std::string_view message, Level level) noexcept {
        // Every thread that logs writes here, with no lock (the file's own writes are locked).
        const std::size_t line_bytes =
            session.file.WriteSpan(std::span<const char>{message.data(), message.size()});
        const std::size_t written =
            session.bytes_written.fetch_add(line_bytes, std::memory_order_relaxed) + line_bytes;

        bool flush = Settings::values.log_flush_line.GetValue();
        using namespace Common::Literals;
        // Prevent logs from exceeding a set maximum size in the event that log entries are spammed.
        const auto write_limit = Settings::values.extended_logging.GetValue() ? 1_GiB : 100_MiB;
        const bool write_limit_exceeded = written > write_limit;
        if (level >= Level::Error || write_limit_exceeded) {
            // Stop writing after the write limit is exceeded.
            // Don't close the file so we can print a stacktrace if necessary
            if (write_limit_exceeded)
                session.enabled.store(false, std::memory_order_release);
            flush = true;
        }
        if (flush)
            FlushSession(session);
    }

    void FlushPendingCrash(Session& session) noexcept {
        for (;;) {
            const std::size_t read = pending_crash_read.load(std::memory_order_relaxed);
            const std::size_t write = pending_crash_write.load(std::memory_order_seq_cst);
            if (read == write)
                return;
            auto& slot = pending_crash[read % PendingCrashSlots];
            int expected = 1;
            if (slot.state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel) &&
                slot.length != 0 && slot.length <= sizeof(slot.text)) {
                WriteMessage(session, std::string_view{slot.text, slot.length}, Level::Critical);
                FlushSession(session);
            }
            pending_crash_read.store(read + 1, std::memory_order_release);
        }
    }

    static void FlushSession(Session& session) noexcept {
        // A failed flush logs an Error, whose own flush would fail and log again without end.
        static thread_local bool flushing = false;
        if (flushing)
            return;
        flushing = true;
        session.file.Flush();
        flushing = false;
    }

    // Before the sessions, so their files are closed first.
    std::optional<FS::FileLock> lock;
    std::vector<std::unique_ptr<Session>> sessions;
    std::filesystem::path active_path;
    std::atomic<Session*> current{nullptr};
    std::atomic<Session*> retiring{nullptr};
    std::atomic_bool rotating{false};
    static constexpr std::size_t PendingCrashSlots = 8;
    struct PendingCrash {
        char text[4096];
        std::size_t length;
        std::atomic<int> state{0};
    };
    PendingCrash pending_crash[PendingCrashSlots]{};
    std::atomic<std::size_t> pending_crash_read{0};
    std::atomic<std::size_t> pending_crash_write{0};
    std::atomic_flag pending_crash_writing = ATOMIC_FLAG_INIT;
};
#endif
/// @brief Backend that keeps the last lines in memory, off unless the debug server turns it on
struct RingBackend final : public Backend {
    void Write(const Entry& entry) noexcept override {
        if (capacity.load(std::memory_order_relaxed) == 0) {
            return;
        }
        try {
            std::string text = FormatLogMessage(entry);
            // Formatting can return an empty string on OOM. Preserve buffered diagnostics.
            if (text.empty()) {
                return;
            }
            if (text.back() == '\n') {
                text.pop_back();
            }
            std::scoped_lock lock{mutex};
            lines.push_back({next_sequence++, std::move(text)});
            while (lines.size() > capacity.load(std::memory_order_relaxed)) {
                lines.pop_front();
            }
        } catch (const std::exception&) {
            // Out of memory: drop the line rather than the process.
        }
    }
    void Flush() noexcept override {}

    std::atomic<std::size_t> capacity{};
    std::mutex mutex;
    std::deque<RingLine> lines;
    u64 next_sequence = 1;
};
#ifdef _WIN32
/// @brief Backend that writes to Visual Studio's output window
struct DebuggerBackend final : public Backend {
    explicit DebuggerBackend() noexcept = default;
    ~DebuggerBackend() noexcept override = default;
    void Write(const Entry& entry) noexcept override {
        ::OutputDebugStringW(UTF8ToUTF16W(FormatLogMessage(entry)).c_str());
    }
    void Flush() noexcept override {}
};
#endif
#ifdef __ANDROID__
/// @brief Backend that writes to the Android logcat
struct LogcatBackend : public Backend {
    explicit LogcatBackend() noexcept = default;
    ~LogcatBackend() noexcept override = default;
    void Write(const Entry& entry) noexcept override {
        android_LogPriority android_log_priority = [&]() {
            switch (entry.log_level) {
            case Level::Debug: return ANDROID_LOG_DEBUG;
            case Level::Info: return ANDROID_LOG_INFO;
            case Level::Warning: return ANDROID_LOG_WARN;
            case Level::Error: return ANDROID_LOG_ERROR;
            case Level::Critical: return ANDROID_LOG_FATAL;
            case Level::Count:
            case Level::Trace: return ANDROID_LOG_VERBOSE;
            }
        }();
        auto const df = GetDirectFormatArgs(entry);
        __android_log_print(android_log_priority, "LichiiNative", "%s %s:%u:%s: %s", df.class_name, entry.filename, entry.line_num, entry.function, entry.message);
    }
    void Flush() noexcept override {}
};
#endif

/// @brief Static state as a singleton.
struct Impl {
    // Well, I mean it's the default constructor!
    explicit Impl() noexcept : filter(Level::Trace) {}

    template<typename F>
    void ForEachBackend(F&& lambda) noexcept {
        lambda(static_cast<Backend&>(color_console_backend));
        lambda(static_cast<Backend&>(ring_backend));
#ifndef __OPENORBIS__
        if (file_backend)
            lambda(static_cast<Backend&>(*file_backend));
#endif
#ifdef _WIN32
        lambda(static_cast<Backend&>(debugger_backend));
#endif
#ifdef __ANDROID__
        lambda(static_cast<Backend&>(lc_backend));
#endif
    }

    Filter filter;
    ColorConsoleBackend color_console_backend{};
    RingBackend ring_backend{};
#ifndef __OPENORBIS__
    std::optional<FileBackend> file_backend;
#endif
#ifdef _WIN32
    DebuggerBackend debugger_backend{};
#endif
#ifdef __ANDROID__
    LogcatBackend lc_backend{};
#endif
    std::chrono::steady_clock::time_point time_origin{std::chrono::steady_clock::now()};
#ifndef __OPENORBIS__
    // Last, so it stops before the file backend it flushes is destroyed.
    std::jthread file_flush_thread;
#endif
};
} // Anonymous namespace

void Filter::ParseFilterString(std::string_view filter_view) {
    auto clause_begin = filter_view.cbegin();
    while (clause_begin < filter_view.cend()) {
        auto clause_end = std::find(clause_begin, filter_view.cend(), ' ');
        // If clause isn't empty
        if (clause_end != clause_begin) {
            ParseFilterRule(*this, clause_begin, clause_end);
        }
        if (clause_end != filter_view.cend()) {
            // Skip over the whitespace
            ++clause_end;
        }
        clause_begin = clause_end;
    }
}

// Constructor shall NOT depend upon Settings() or whatever
// it's ran at global static ctor() time... so BE CAREFUL MFER!
static std::optional<Common::Log::Impl> logging_instance{};

void Initialize() {
    if (logging_instance) {
        LOG_WARNING(Log, "Reinitializing logging backend");
    } else {
        logging_instance.emplace();
        logging_instance->filter.ParseFilterString(Settings::values.log_filter.GetValue());
#ifndef __OPENORBIS__
        using namespace Common::FS;
        const auto& log_dir = GetEdenPath(EdenPath::LogDir);
        void(CreateDirs(log_dir));
        logging_instance->file_backend.emplace(log_dir / LOG_FILE);
#endif
    }
}

void Start() {
#ifndef __OPENORBIS__
    // Lines below Error wait in the file's buffer until it fills. Flushing it every second keeps a
    // hang or a kill from losing more than the last second of the log.
    if (!logging_instance || !logging_instance->file_backend || logging_instance->file_flush_thread.joinable())
        return;
    logging_instance->file_flush_thread = std::jthread([&backend = *logging_instance->file_backend](std::stop_token token) {
        Common::SetCurrentThreadName("LogFlush");
        while (Common::StoppableTimedWait(token, std::chrono::seconds{1}))
            backend.Flush();
    });
#endif
}

void Stop() {
    Flush();
}

void Flush() {
    if (logging_instance)
        logging_instance->ForEachBackend([](Backend& backend) { backend.Flush(); });
}

std::filesystem::path FilePath() {
#ifndef __OPENORBIS__
    if (logging_instance && logging_instance->file_backend)
        return logging_instance->file_backend->Path();
#endif
    return {};
}

bool RotateSession(bool has_game) {
#ifndef __OPENORBIS__
    if (logging_instance && logging_instance->file_backend)
        return logging_instance->file_backend->RotateSession(has_game);
#endif
    (void)has_game;
    return false;
}

void FmtCrashMessageImpl(const char* filename, unsigned int line_num, const char* function, fmt::string_view format, const fmt::format_args& args) noexcept {
#ifndef __OPENORBIS__
    if (!logging_instance || !logging_instance->file_backend)
        return;
    char buffer[2048];
    const auto result = fmt::vformat_to_n(buffer, sizeof(buffer) - 1, format, args);
    const std::size_t length = (std::min)(result.size, sizeof(buffer) - 1);
    buffer[length] = '\0';
    const Entry e{
        .message = buffer,
        .message_len = length,
        .timestamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - logging_instance->time_origin),
        .log_class = Class::Common,
        .log_level = Level::Critical,
        .filename = TrimSourcePath(filename),
        .function = function,
        .line_num = line_num,
    };
    logging_instance->file_backend->WriteCrash(e);
    logging_instance->file_backend->Flush();
#endif
}

void SetGlobalFilter(const Filter& filter) {
    if (logging_instance)
        logging_instance->filter = filter;
}

void SetColorConsoleBackendEnabled(bool enabled) {
    if (logging_instance)
        logging_instance->color_console_backend.enabled = enabled;
}

void SetRingCapacity(std::size_t capacity) {
    if (!logging_instance)
        return;
    auto& ring = logging_instance->ring_backend;
    std::scoped_lock lock{ring.mutex};
    ring.capacity.store(capacity, std::memory_order_relaxed);
    while (ring.lines.size() > capacity) {
        ring.lines.pop_front();
    }
}

std::vector<RingLine> ReadRing(u64 after) {
    std::vector<RingLine> result;
    if (!logging_instance)
        return result;
    auto& ring = logging_instance->ring_backend;
    std::scoped_lock lock{ring.mutex};
    for (const RingLine& line : ring.lines) {
        if (line.sequence > after) {
            result.push_back(line);
        }
    }
    return result;
}

bool IsLevelEnabled(Class log_class, Level log_level) {
    return logging_instance && logging_instance->filter.CheckMessage(log_class, log_level);
}

void FmtLogMessageImpl(Class log_class, Level log_level, const char* filename, unsigned int line_num, const char* function, fmt::string_view format, const fmt::format_args& args) {
    if (logging_instance && logging_instance->filter.CheckMessage(log_class, log_level)) {
        auto const flush = ::Settings::values.log_flush_line.GetValue();
        char buffer[BUFSIZ];
        auto result = fmt::vformat_to_n(buffer, sizeof(buffer) - 1, format, args);
        Entry e{
            .message = nullptr,
            .message_len = 0,
            .timestamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - logging_instance->time_origin),
            .log_class = log_class,
            .log_level = log_level,
            .filename = TrimSourcePath(filename),
            .function = function,
            .line_num = line_num,
        };
        if (result.size <= sizeof(buffer) - 1) {
            buffer[(std::min)(result.size, sizeof(buffer) - 1)] = '\0';
            e.message = buffer;
            e.message_len = (std::min)(result.size, sizeof(buffer) - 1);
            logging_instance->ForEachBackend([=](Backend& backend) {
                backend.Write(e);
                if (flush) backend.Flush();
            });
        } else {
            std::string s = fmt::vformat(format, args);
            e.message = s.c_str();
            e.message_len = s.size();
            logging_instance->ForEachBackend([=](Backend& backend) {
                backend.Write(e);
                if (flush) backend.Flush();
            });
        }
    }
}
} // namespace Common::Log
