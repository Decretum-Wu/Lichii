// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>
#include <map>
#include <system_error>
#include <thread>
#include <utility>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "common/fs/file.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/fs/symlink.h"
#include "common/logging.h"
#include "common/string_util.h"
#include "core/file_sys/savedata_factory.h"
#include "frontend_common/save_files.h"

namespace FrontendCommon::SaveFiles {

namespace fs = std::filesystem;
using Common::FS::NativePath;
using Common::FS::PathUsage;

namespace {

constexpr std::size_t OwnerDigits = 32;
constexpr std::string_view JournalSuffix = ".json";

std::function<void(std::string_view)> step_hook;

std::string Text(const fs::path& path) {
    return Common::FS::PathToUTF8String(path);
}

fs::path Host(const fs::path& path) {
    return NativePath(path, PathUsage::Tree);
}

/// The name in upper case if it is a hex number of this many digits, else empty.
std::string HexName(const fs::path& path, std::size_t digits) {
    const auto name = path.filename().native();
    if (name.size() != digits) {
        return {};
    }
    std::string hex;
    for (const auto c : name) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        if (!digit && !lower && !(c >= 'A' && c <= 'F')) {
            return {};
        }
        hex += static_cast<char>(lower ? c - ('a' - 'A') : c);
    }
    return hex;
}

u64 ParseTitle(std::string_view hex) {
    u64 title{};
    std::from_chars(hex.data(), hex.data() + hex.size(), title, 16);
    return title;
}

/// The two layouts of the save directory write a profile's bytes in opposite order.
std::string Reversed(std::string_view hex) {
    std::string out;
    for (std::size_t i = hex.size(); i >= 2; i -= 2) {
        out += hex.substr(i - 2, 2);
    }
    return out;
}

template <typename F>
void ForEachFolder(const fs::path& parent, F&& visit) {
    std::error_code ec;
    for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
        if (std::error_code type_ec; it->is_directory(type_ec)) {
            visit(it->path());
        }
    }
}

bool Exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(NativePath(path), ec));
}

void RemoveAll(const fs::path& path) {
    std::error_code ec;
    const auto host = Host(path);
    fs::remove_all(host, ec);
    if (!ec) {
        return;
    }
    // Windows keeps read-only files.
    std::error_code walk;
    for (fs::recursive_directory_iterator it(host, walk), end; !walk && it != end;
         it.increment(walk)) {
        std::error_code type;
        if (!it->is_symlink(type) && !type) {
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ec);
        }
    }
    fs::remove_all(host, ec);
    if (ec) {
        LOG_WARNING(Frontend, "Could not remove '{}': {}", Text(path), ec.message());
    }
}

bool Rename(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(Host(from), Host(to), ec);
    if (ec) {
        LOG_ERROR(Frontend, "Could not rename '{}' to '{}': {}", Text(from), Text(to),
                  ec.message());
    }
    return !ec;
}

fs::path Sibling(const fs::path& live, std::string_view suffix) {
    auto name = fs::path{"."};
    name += live.filename();
    name += suffix;
    auto path = live.parent_path() / name;
    for (int number = 2; Exists(path); ++number) {
        path.replace_filename(name);
        path += fmt::format("-{}", number);
    }
    return path;
}

bool IsUtf8(const std::string& text) {
    const auto json =
        nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::ignore);
    return nlohmann::json::parse(json).get<std::string>() == text;
}

fs::path JournalFolder(const fs::path& state) {
    return state / "unfinished";
}

struct Journal {
    u64 title_id = 0;
    fs::path live;
    fs::path staging;
    fs::path old;
    fs::path backup;
    bool remove = false;
};

std::optional<Journal> ReadJournal(const fs::path& path) {
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                                  Common::FS::FileType::BinaryFile};
    if (!file.IsOpen()) {
        return std::nullopt;
    }
    const auto json = nlohmann::json::parse(file.ReadString(file.GetSize()), nullptr, false);
    const auto text = [&json](const char* key) -> std::string {
        const auto it = json.find(key);
        return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    if (!json.is_object() || text("live").empty() || text("staging").empty() ||
        text("old").empty()) {
        return std::nullopt;
    }
    return Journal{
        .title_id = ParseTitle(text("title")),
        .live = FromUtf8(text("live")),
        .staging = FromUtf8(text("staging")),
        .old = FromUtf8(text("old")),
        .backup = FromUtf8(text("backup")),
        .remove = text("action") == "remove",
    };
}

/// True once the save is whole and in its place, and nothing is left beside it.
bool RepairOne(const fs::path& path, const Journal& journal) {
    std::error_code ec;
    if (!fs::is_directory(NativePath(journal.live.parent_path()), ec)) {
        // The drive with the saves is not there now.
        return false;
    }
    const bool has_old = Exists(journal.old);
    const bool has_new = Exists(journal.staging);
    bool has_live = Exists(journal.live);
    LOG_WARNING(Frontend, "Finishing a stopped save change of '{}': live={} new={} old={}",
                Text(journal.live), has_live, has_new, has_old);

    if (has_live && has_old && has_new) {
        // It stopped between the two renames, and something made a save since. A fresh folder
        // makes room for the real save again.
        Tree tree;
        if (!Scan(journal.live, tree) && tree.IsEmpty()) {
            RemoveAll(journal.live);
            has_live = Exists(journal.live);
        }
    }
    if (!has_live && has_old && !journal.remove) {
        if (!Rename(journal.old, journal.live)) {
            return false;
        }
        Sync(journal.live.parent_path(), true);
    } else if (has_old) {
        Tree tree;
        const bool had_progress = Scan(journal.old, tree) || !tree.IsEmpty();
        if (had_progress && !Exists(journal.backup)) {
            LOG_ERROR(Frontend, "Keeping '{}': its backup is gone", Text(journal.old));
            return false;
        }
        RemoveAll(journal.old);
    }
    RemoveAll(journal.staging);
    if (Exists(journal.old) || Exists(journal.staging)) {
        return false;
    }
    fs::remove(path, ec);
    Sync(path.parent_path(), true);
    return !ec;
}

template <typename F>
void ForEachJournal(const fs::path& state, F&& visit) {
    std::vector<fs::path> paths;
    std::error_code ec;
    for (fs::directory_iterator it(JournalFolder(state), ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->path().extension() == JournalSuffix) {
            paths.push_back(it->path());
        }
    }
    for (const auto& path : paths) {
        if (const auto journal = ReadJournal(path)) {
            visit(path, *journal);
        } else {
            LOG_ERROR(Frontend, "Unreadable save change record '{}'", Text(path));
        }
    }
}

fs::path LockPath(const fs::path& state, u64 title_id, std::string_view kind) {
    return state / "locks" / fmt::format("{:016X}.{}", BaseTitle(title_id), kind);
}

Error LockError(FileLock::Outcome outcome, ErrorCode held, const fs::path& path) {
    return outcome == FileLock::Outcome::Held ? Error{held} : Error{ErrorCode::WriteFailed, path};
}

} // Anonymous namespace

bool SaveKey::IsShared() const {
    return owner.find_first_not_of('0') == std::string::npos;
}

bool Tree::IsEmpty() const {
    return std::ranges::all_of(
        files, [](const auto& file) { return file.path == FileSys::GetSaveDataSizeFileName(); });
}

fs::path StateFolder() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_manager";
}

std::string OwnerOf(u128 user_id) {
    return fmt::format("{:016X}{:016X}", user_id[1], user_id[0]);
}

u64 BaseTitle(u64 title_id) {
    return title_id & ~u64{0xFF};
}

bool IsGame(u64 title_id) {
    // Super Mario Odyssey has the lowest id of all games.
    return (title_id & 0x00FF'FFFF'FFFF'FFFF) >= 0x1'0000;
}

std::vector<Save> FindSaves(const fs::path& save_root) {
    const auto root = Host(save_root) / "user" / "save";
    std::map<std::pair<u64, std::string>, fs::path> found;

    const auto future_title = [&found](const fs::path& title, const std::string& owner) {
        const auto id = HexName(title, 16);
        std::error_code ec;
        if (!id.empty() && fs::is_directory(title / "0", ec)) {
            found.emplace(std::pair{ParseTitle(id), owner}, title / "0");
        }
    };
    ForEachFolder(root / "account", [&](const fs::path& profile) {
        if (const auto owner = HexName(profile, OwnerDigits); !owner.empty()) {
            ForEachFolder(profile,
                          [&](const fs::path& title) { future_title(title, Reversed(owner)); });
        }
    });
    ForEachFolder(root / "device", [&](const fs::path& title) {
        future_title(title, std::string(OwnerDigits, '0'));
    });
    ForEachFolder(root / "0000000000000000", [&](const fs::path& profile) {
        const auto owner = HexName(profile, OwnerDigits);
        if (owner.empty()) {
            return;
        }
        ForEachFolder(profile, [&](const fs::path& title) {
            const auto id = HexName(title, 16);
            // Lichii prefers the newer layout where both exist.
            if (!id.empty() && !found.contains({BaseTitle(ParseTitle(id)), owner})) {
                found.emplace(std::pair{ParseTitle(id), owner}, title);
            }
        });
    });

    std::vector<Save> saves;
    saves.reserve(found.size());
    for (auto& [key, path] : found) {
        saves.push_back({{key.first, key.second}, std::move(path)});
    }
    return saves;
}

fs::path FindSave(const fs::path& save_root, const SaveKey& key) {
    for (auto& save : FindSaves(save_root)) {
        if (save.key == key ||
            (save.key.owner == key.owner && save.key.title_id == BaseTitle(key.title_id) &&
             save.path.filename() == "0")) {
            return std::move(save.path);
        }
    }
    const auto root = Host(save_root) / "user" / "save";
    // Deleting a save in the newer layout leaves the folder of its title.
    const auto newer = (key.IsShared() ? root / "device"
                                       : root / "account" / Common::ToLower(Reversed(key.owner))) /
                       fmt::format("{:016X}", BaseTitle(key.title_id));
    std::error_code ec;
    if (fs::is_directory(newer, ec)) {
        return newer / "0";
    }
    return root / "0000000000000000" / key.owner / fmt::format("{:016X}", key.title_id);
}

Error Scan(const fs::path& root, Tree& out) {
    out = {};
    const auto host = Host(root);
    std::error_code ec;
    if (!fs::is_directory(host, ec)) {
        return {ErrorCode::SaveFolderMissing, root};
    }
    fs::recursive_directory_iterator it(host, ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        const auto status = it->symlink_status(entry_ec);
        if (entry_ec) {
            return {ErrorCode::ReadFailed, it->path()};
        }
        if (Common::FS::IsSymlink(it->path()) ||
            (!fs::is_directory(status) && !fs::is_regular_file(status))) {
            return {ErrorCode::Unsupported, it->path()};
        }
        std::string relative;
        try {
            const auto name = it->path().lexically_relative(host).generic_u8string();
            relative.assign(name.begin(), name.end());
        } catch (...) {
            return {ErrorCode::Unsupported, it->path()};
        }
        if (!IsUtf8(relative)) {
            return {ErrorCode::Unsupported, it->path()};
        }
        if (fs::is_directory(status)) {
            out.folders.push_back(std::move(relative));
            continue;
        }
        FileEntry file{.path = std::move(relative)};
        file.size = it->file_size(entry_ec);
        if (!entry_ec) {
            file.modified = ToUnixNanoseconds(it->last_write_time(entry_ec));
        }
        if (entry_ec) {
            return {ErrorCode::ReadFailed, it->path()};
        }
        out.size += file.size;
        if (file.path != FileSys::GetSaveDataSizeFileName()) {
            out.modified = std::max(out.modified, file.modified);
        }
        out.files.push_back(std::move(file));
    }
    if (ec) {
        return {ErrorCode::ReadFailed, root};
    }
    std::ranges::sort(out.files, {}, &FileEntry::path);
    std::ranges::sort(out.folders);
    return {};
}

s64 ToUnixNanoseconds(fs::file_time_type time) {
#ifdef _MSC_VER
    const auto system = std::chrono::clock_cast<std::chrono::system_clock>(time);
#else
    const auto system = fs::file_time_type::clock::to_sys(time);
#endif
    return std::chrono::duration_cast<std::chrono::nanoseconds>(system.time_since_epoch()).count();
}

fs::file_time_type FromUnixNanoseconds(s64 time) {
    // In the file clock's own steps: Windows counts from 1601, which nanoseconds can't reach.
    const std::chrono::sys_time<fs::file_time_type::duration> system{
        std::chrono::duration_cast<fs::file_time_type::duration>(std::chrono::nanoseconds{time})};
#ifdef _MSC_VER
    return std::chrono::clock_cast<std::chrono::file_clock>(system);
#else
    return std::chrono::time_point_cast<fs::file_time_type::duration>(
        fs::file_time_type::clock::from_sys(system));
#endif
}

fs::path FromUtf8(std::string_view path) {
    return fs::path{std::u8string{path.begin(), path.end()}};
}

bool IsSafeRelative(std::string_view path) {
    if (path.empty() || path.size() > 4096 || path.find('\0') != std::string_view::npos) {
        return false;
    }
#ifdef _WIN32
    if (path.find_first_of("\\:") != std::string_view::npos) {
        return false;
    }
#endif
    for (std::size_t begin = 0; begin <= path.size();) {
        const auto end = std::min(path.find('/', begin), path.size());
        const auto part = path.substr(begin, end - begin);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        begin = end + 1;
    }
    return true;
}

bool Sync(const fs::path& path, bool folder) {
#ifdef _WIN32
    if (folder) {
        return true;
    }
    const auto handle = CreateFileW(NativePath(path).c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool synced = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    return synced;
#else
    const int file = open(path.c_str(), O_RDONLY | O_CLOEXEC | (folder ? O_DIRECTORY : 0));
    if (file < 0) {
        return false;
    }
    int result;
    do {
        result = fsync(file);
    } while (result != 0 && errno == EINTR);
    // Some network and FUSE file systems can't sync a folder.
    const bool synced = result == 0 || (folder && (errno == EINVAL || errno == ENOTSUP));
    close(file);
    return synced;
#endif
}

bool WriteDurably(const fs::path& path, std::string_view text) {
    auto temporary = path;
    temporary += ".new";
    {
        const Common::FS::IOFile file{temporary, Common::FS::FileAccessMode::Write,
                                      Common::FS::FileType::BinaryFile};
        if (!file.IsOpen() || file.WriteString(text) != text.size() || !file.Commit()) {
            return false;
        }
    }
    std::error_code ec;
    fs::rename(NativePath(temporary), NativePath(path), ec);
    if (ec) {
        fs::remove(NativePath(temporary), ec);
        return false;
    }
    return Sync(path.parent_path(), true);
}

FileLock::~FileLock() {
    Unlock();
}

FileLock::FileLock(FileLock&& other) noexcept : FileLock() {
    std::swap(handle, other.handle);
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
    std::swap(handle, other.handle);
    return *this;
}

FileLock::Outcome FileLock::Try(const fs::path& path, bool exclusive) {
    Unlock();
    std::error_code ec;
    fs::create_directories(NativePath(path.parent_path()), ec);
#ifdef _WIN32
    const auto file = CreateFileW(NativePath(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return Outcome::Failed;
    }
    OVERLAPPED range{};
    if (!LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0,
                    1, 0, &range)) {
        const auto error = GetLastError();
        CloseHandle(file);
        return error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING ? Outcome::Held
                                                                          : Outcome::Failed;
    }
#else
    const int file = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (file < 0) {
        return Outcome::Failed;
    }
    if (flock(file, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
        const int error = errno;
        close(file);
        return error == EWOULDBLOCK ? Outcome::Held : Outcome::Failed;
    }
#endif
    handle = file;
    return Outcome::Locked;
}

FileLock::Outcome FileLock::TryFor(const fs::path& path, bool exclusive,
                                   std::chrono::milliseconds wait) {
    const auto until = std::chrono::steady_clock::now() + wait;
    for (;;) {
        const auto outcome = Try(path, exclusive);
        if (outcome != Outcome::Held || std::chrono::steady_clock::now() >= until) {
            return outcome;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void FileLock::Unlock() {
#ifdef _WIN32
    if (handle != nullptr) {
        CloseHandle(std::exchange(handle, nullptr));
    }
#else
    if (handle >= 0) {
        close(std::exchange(handle, -1));
    }
#endif
}

Error TakeGameLock(const fs::path& state, u64 title_id, GameLock& out,
                   std::chrono::milliseconds wait) {
    const auto working = LockPath(state, title_id, "working");
    const auto running = LockPath(state, title_id, "running");
    if (const auto outcome = out.working.TryFor(working, true, wait);
        outcome != FileLock::Outcome::Locked) {
        return LockError(outcome, ErrorCode::Busy, working);
    }
    // Nobody else takes the second lock while the first one is held.
    out.alone = out.running.Try(running, true) == FileLock::Outcome::Locked;
    if (const auto outcome = out.running.Try(running, false);
        outcome != FileLock::Outcome::Locked) {
        out.working.Unlock();
        return LockError(outcome, ErrorCode::Busy, running);
    }
    return {};
}

Error HoldForGame(const fs::path& state, u64 title_id, GameLock& out) {
    if (const auto error = TakeGameLock(state, title_id, out, std::chrono::seconds(10))) {
        return error.code == ErrorCode::WriteFailed ? Error{} : error;
    }
    const auto error = out.alone ? RepairTitle(state, title_id) : Error{};
    out.working.Unlock();
    return error;
}

Error TakeChangeLock(const fs::path& state, u64 title_id, ChangeLock& out) {
    const auto working = LockPath(state, title_id, "working");
    const auto running = LockPath(state, title_id, "running");
    if (const auto outcome = out.working.TryFor(working, true, std::chrono::seconds(3));
        outcome != FileLock::Outcome::Locked) {
        return LockError(outcome, ErrorCode::Busy, working);
    }
    if (const auto outcome = out.running.Try(running, true); outcome != FileLock::Outcome::Locked) {
        out.working.Unlock();
        return LockError(outcome, ErrorCode::GameRunning, running);
    }
    return {};
}

Replacement::~Replacement() {
    if (!active) {
        return;
    }
    if (!Exists(live) && Exists(old)) {
        // The save could not be put back: the record lets the next start do it.
        return;
    }
    RemoveAll(staging);
    if (!Exists(staging)) {
        std::error_code ec;
        fs::remove(journal, ec);
    }
}

Error Replacement::Begin(const fs::path& state, const Save& save, const fs::path& backup,
                         bool remove_) {
    std::error_code ec;
    live = Host(save.path);
    remove = remove_;
    if (Exists(live)) {
        // A save linked to Ryujinx changes in Ryujinx's folder, and the link stays.
        live = fs::canonical(live, ec);
        if (ec) {
            return {ErrorCode::SaveFolderMissing, save.path};
        }
    } else {
        fs::create_directories(live.parent_path(), ec);
        if (ec) {
            return {ErrorCode::WriteFailed, save.path};
        }
    }
    staging = Sibling(live, ".lichii-new");
    old = Sibling(live, ".lichii-old");
    journal = JournalFolder(state) /
              fmt::format("{:016X}-{}{}", save.key.title_id, save.key.owner, JournalSuffix);
    if (Exists(journal)) {
        return {ErrorCode::Unfinished, save.path};
    }

    const nlohmann::json record{
        {"action", remove ? "remove" : "replace"},
        {"title", fmt::format("{:016X}", save.key.title_id)},
        {"live", Text(live)},
        {"staging", Text(staging)},
        {"old", Text(old)},
        {"backup", Text(backup)},
    };
    fs::create_directories(NativePath(journal.parent_path()), ec);
    if (!WriteDurably(journal, record.dump())) {
        return {ErrorCode::WriteFailed, journal};
    }
    active = true;
    ReachedStep("recorded");
    if (!remove && !fs::create_directory(staging, ec)) {
        return {ErrorCode::WriteFailed, staging};
    }
    return {};
}

Error Replacement::Commit(const Tree& current) {
    const auto parent = live.parent_path();
    const bool had_live = Exists(live);
    if (had_live) {
        if (!Rename(live, old)) {
            return {ErrorCode::SaveInUse, live};
        }
        ReachedStep("moved the old save");
        // Nobody finds the save under its new name, so what is there now stays the same.
        Tree tree;
        if (const auto error = Scan(old, tree); error || tree != current) {
            if (!Rename(old, live)) {
                return {ErrorCode::Unfinished, live};
            }
            return error ? error : Error{ErrorCode::SaveChanged, live};
        }
    } else if (!current.files.empty()) {
        return {ErrorCode::SaveChanged, live};
    }
    if (!remove && !Rename(staging, live)) {
        if (had_live && !Rename(old, live)) {
            return {ErrorCode::Unfinished, live};
        }
        return {ErrorCode::WriteFailed, live};
    }
    Sync(parent, true);
    ReachedStep("swapped");
    active = false;
    RemoveAll(old);
    ReachedStep("removed the old save");
    // What could not be removed yet goes at the next start.
    if (!Exists(old)) {
        std::error_code ec;
        fs::remove(journal, ec);
    }
    return {};
}

std::vector<u64> Repair(const fs::path& state) {
    std::vector<u64> unfinished;
    ForEachJournal(state, [&](const fs::path& path, const Journal& journal) {
        ChangeLock lock;
        if (TakeChangeLock(state, journal.title_id, lock)) {
            return;
        }
        if (!RepairOne(path, journal) && !Exists(journal.live) && !journal.remove) {
            unfinished.push_back(journal.title_id);
        }
    });
    return unfinished;
}

Error RepairTitle(const fs::path& state, u64 title_id) {
    Error error;
    ForEachJournal(state, [&](const fs::path& path, const Journal& journal) {
        if (BaseTitle(journal.title_id) == BaseTitle(title_id) && !RepairOne(path, journal) &&
            !Exists(journal.live) && !journal.remove) {
            error = {ErrorCode::Unfinished, journal.live};
        }
    });
    return error;
}

void SetStepHookForTest(std::function<void(std::string_view step)> hook) {
    step_hook = std::move(hook);
}

void ReachedStep(std::string_view step) {
    if (step_hook) {
        step_hook(step);
    }
}

} // namespace FrontendCommon::SaveFiles
