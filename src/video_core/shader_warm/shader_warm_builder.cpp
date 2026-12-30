// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>

#include "common/cityhash.h"
#include "common/fs/fs_util.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/loader.h"
#include "video_core/pipeline_cache_files.h"
#include "video_core/shader_warm/emission_stamp.h"
#include "video_core/shader_warm/shader_archives.h"
#include "video_core/shader_warm/shader_warm_builder.h"
#include "video_core/shader_warm/warm_records.h"

namespace VideoCommon::ShaderWarm {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view StageReading = "Reading game files";
constexpr std::string_view StageExtracting = "Extracting shaders";
constexpr std::string_view StageConverting = "Converting";
constexpr std::string_view StageWriting = "Writing";
constexpr std::string_view StagePacks = "Reading asset packs (MiB)";
/// Conversions in flight (each holds a copy of its program).
constexpr size_t MaxPendingJobs = 2048;

fs::path TitleDir(u64 title_id) {
    const auto& root = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    return Common::FS::NativePath(root / fmt::format("{:016x}", title_id),
                                  Common::FS::PathUsage::Tree);
}

struct ArchiveFile {
    std::string path; ///< Inside the RomFS, '/' separated (the archive identity)
    FileSys::VirtualFile file;
};

/// Appends every file under `dir` to `out`, recursively, with its '/' separated path.
void ListFiles(const FileSys::VirtualDir& dir, const std::string& prefix,
               std::vector<ArchiveFile>& out) {
    for (const auto& file : dir->GetFiles()) {
        out.push_back({prefix + file->GetName(), file});
    }
    for (const auto& sub : dir->GetSubdirectories()) {
        ListFiles(sub, prefix + sub->GetName() + "/", out);
    }
}

/// The game's RomFS trees in the order the offline pipeline read them: a .nup gives its base
/// and newest update package (both are read, like the exported packages 0 and 1); other
/// formats give the loader's RomFS.
struct GameFiles {
    std::unique_ptr<FileSys::NupContainer> nup;
    std::unique_ptr<Loader::AppLoader> loader;
    std::vector<FileSys::VirtualDir> romfs;
};

struct ReadingSteps {
    void Advance(std::string_view next, std::optional<size_t> files = std::nullopt) {
        const auto now = std::chrono::steady_clock::now();
        if (!current.empty()) {
            LOG_INFO(Render_Vulkan, "Shader precache {:016x}: {} finished in {} ms", title_id,
                     current,
                     std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count());
        }
        current = next;
        if (current.empty()) {
            return;
        }
        if (files) {
            LOG_INFO(Render_Vulkan, "Shader precache {:016x}: {} started ({} files)", title_id,
                     current, *files);
        } else {
            LOG_INFO(Render_Vulkan, "Shader precache {:016x}: {} started", title_id, current);
        }
        started = std::chrono::steady_clock::now();
    }

    u64 title_id;
    std::string_view current{};
    std::chrono::steady_clock::time_point started{};
};

/// Opens the game file and collects its RomFS trees into `game`. Returns the error text when the
/// file cannot be opened or has no RomFS.
std::optional<std::string> OpenGame(Core::System& system, const fs::path& game_path,
                                    GameFiles& game, ReadingSteps& steps) {
    FileSys::VirtualFilesystem filesystem = system.GetFilesystem();
    if (filesystem == nullptr) {
        filesystem = std::make_shared<FileSys::RealVfsFilesystem>();
    }
    const auto file =
        filesystem->OpenFile(Common::FS::PathToUTF8String(game_path), FileSys::OpenMode::Read);
    if (file == nullptr) {
        return "Cannot open the game file";
    }
    if (FileSys::NupContainer::IsNupFile(file)) {
        steps.Advance("NUP opening and RomFS directory lookup");
        // Small memory cache: every member is read once.
        game.nup = std::make_unique<FileSys::NupContainer>(file, 128 * 1024 * 1024);
        if (game.nup->GetStatus() != Loader::ResultStatus::Success) {
            return "The game file is not a valid package";
        }
        std::vector<size_t> packages;
        if (const auto base = game.nup->FindBasePackage()) {
            packages.push_back(*base);
        }
        if (const auto update = game.nup->FindEnabledUpdatePackage()) {
            packages.push_back(*update);
        }
        std::sort(packages.begin(), packages.end());
        for (const size_t package : packages) {
            if (auto dir = game.nup->GetRomFSDir(package)) {
                game.romfs.push_back(std::move(dir));
            }
        }
    } else {
        game.loader = Loader::GetLoader(system, file);
        if (game.loader == nullptr) {
            return "Unsupported game file format";
        }
        steps.Advance("RomFS loader read");
        FileSys::VirtualFile romfs;
        if (game.loader->ReadRomFS(romfs) != Loader::ResultStatus::Success || romfs == nullptr) {
            return "Cannot read the game's RomFS (are the keys installed?)";
        }
        steps.Advance("RomFS directory extraction");
        if (auto dir = FileSys::ExtractRomFS(romfs)) {
            game.romfs.push_back(std::move(dir));
        }
    }
    if (game.romfs.empty()) {
        return "The game has no RomFS";
    }
    return std::nullopt;
}

struct PairHash {
    u128 a{};
    u128 b{};
    bool operator==(const PairHash&) const = default;
};
struct PairHasher {
    size_t operator()(const PairHash& h) const noexcept {
        return static_cast<size_t>(h.a[0] ^ (h.b[0] * 0x9E3779B97F4A7C15ULL));
    }
};
struct U128Hasher {
    size_t operator()(const u128& h) const noexcept {
        return static_cast<size_t>(h[0]);
    }
};

u128 Hash128(std::span<const u8> bytes) {
    return Common::CityHash128(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

/// One unique vertex or fragment program (make_graphics_warm.py: first manifest program per
/// code and constants hash, with the origins of that program's code + control identity).
struct GraphicsProgram {
    u32 stage{};
    u128 control{};
    std::vector<u32> archives;
    bool built{};
    u64 hash{};
    u128 environment{};
};

struct Job {
    size_t seq{};
    bool graphics{};
    u32 stage{};
    size_t graphics_index{};
    std::vector<u8> program;
    std::vector<u8> constants;
    ComputeControl control{};
};

struct JobResult {
    bool ok{};
    std::vector<u8> bytes; ///< Compute: full entry. Graphics: env record.
    ComputeKey compute_key{};
    u64 hash{};
};

class Converter {
public:
    /// Starts `threads` workers that convert pushed jobs until `stop` is requested.
    Converter(size_t threads, std::stop_token stop_) : stop{std::move(stop_)} {
        for (size_t i = 0; i < threads; ++i) {
            workers.emplace_back([this] { Work(); });
        }
    }

    /// Lets the workers finish the queued jobs, then joins them.
    ~Converter() {
        {
            std::scoped_lock lock{mutex};
            closing = true;
        }
        jobs_cv.notify_all();
        for (auto& worker : workers) {
            worker.join();
        }
    }

    void Push(Job job) {
        {
            std::scoped_lock lock{mutex};
            jobs.push_back(std::move(job));
            ++pushed;
        }
        jobs_cv.notify_one();
    }

    /// Next result in submission order; waits when `wait` is set, else empty when not ready.
    std::optional<JobResult> Next(bool wait) {
        std::unique_lock lock{mutex};
        for (;;) {
            const auto it = results.find(next);
            if (it != results.end()) {
                JobResult result = std::move(it->second);
                results.erase(it);
                ++next;
                return result;
            }
            if (!wait || next == pushed || stop.stop_requested()) {
                return std::nullopt;
            }
            results_cv.wait_for(lock, std::chrono::milliseconds{100});
        }
    }

    size_t Pending() {
        std::scoped_lock lock{mutex};
        return pushed - next;
    }

private:
    /// Worker loop: takes jobs in order, converts each one (skipped once stopping) and files the
    /// result under its sequence number. Returns once closing with no job left.
    void Work() {
        Common::SetCurrentThreadName("ShaderWarmBuild");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        for (;;) {
            Job job;
            {
                std::unique_lock lock{mutex};
                jobs_cv.wait(lock, [this] { return closing || !jobs.empty(); });
                if (jobs.empty()) {
                    return;
                }
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            JobResult result;
            if (!stop.stop_requested()) {
                result = Convert(job);
            }
            {
                std::scoped_lock lock{mutex};
                results.emplace(job.seq, std::move(result));
            }
            results_cv.notify_all();
        }
    }

    /// Lowers one program and makes its compute entry or graphics env record. The result is not ok
    /// when lowering or conversion failed.
    static JobResult Convert(const Job& job) {
        JobResult result;
        try {
            LoweredCode lowered;
            if (const auto error = LowerProgram(job.program, job.graphics, lowered)) {
                LOG_DEBUG(Render_Vulkan, "Shader precache: program not converted: {}", *error);
                return result;
            }
            if (job.graphics) {
                result.hash = StageHash(lowered.code);
                result.bytes = GraphicsEnv(job.stage, lowered, job.program, job.constants);
            } else {
                result.bytes =
                    ComputeEntry(lowered, job.control, job.constants, result.compute_key);
            }
            result.ok = true;
        } catch (const std::exception& e) {
            LOG_DEBUG(Render_Vulkan, "Shader precache: conversion failed: {}", e.what());
        }
        return result;
    }

    std::stop_token stop;
    std::mutex mutex;
    std::condition_variable jobs_cv;
    std::condition_variable results_cv;
    std::deque<Job> jobs;
    std::map<size_t, JobResult> results;
    size_t pushed{};
    size_t next{};
    bool closing{};
    std::vector<std::thread> workers;
};

template <typename T>
void Write(std::ofstream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

void WriteHeader(std::ofstream& out) {
    out.write("yuzucach", 8);
    Write(out, WarmCacheVersion);
}

std::atomic<bool> warm_before_start{false};
std::atomic<bool> skip_warm{false};

/// Records `entries` for the finished precache file at `warm_file` (see WarmCountPath).
void WriteWarmCount(const fs::path& warm_file, u64 entries) {
    std::error_code ec;
    const auto size = fs::file_size(warm_file, ec);
    if (ec) {
        return;
    }
    std::ofstream out(WarmCountPath(warm_file), std::ios::trunc);
    out << entries << ' ' << size << ' ' << WarmBuilderVersion << '\n';
}

} // Anonymous namespace

fs::path ComputeWarmPath(u64 title_id) {
    return TitleDir(title_id) / "warm-compute.bin";
}

fs::path GraphicsWarmPath(u64 title_id) {
    return TitleDir(title_id) / "warm-graphics.bin";
}

fs::path WarmMarkerPath(const fs::path& warm_file) {
    fs::path marker = warm_file;
    marker.replace_extension(".done");
    return marker;
}

fs::path WarmRetryPath(const fs::path& warm_file) {
    fs::path retry = warm_file;
    retry.replace_filename(warm_file.stem().string() + "-retry" + warm_file.extension().string());
    return retry;
}

fs::path WarmCountPath(const fs::path& warm_file) {
    fs::path count = warm_file;
    count.replace_extension(".count");
    return count;
}

u64 ReadWarmCount(const fs::path& warm_file) {
    std::ifstream in(WarmCountPath(warm_file));
    u64 entries{};
    u64 size{};
    if (!(in >> entries >> size)) {
        return 0;
    }
    std::error_code ec;
    const auto actual = fs::file_size(warm_file, ec);
    return !ec && actual == size ? entries : 0;
}

u64 EmissionStamp() {
    return GeneratedEmissionStamp;
}

std::optional<WarmStamp> CurrentWarmStamp(const fs::path& warm_file, u64 entries, u32 driver,
                                          u32 device_id, u32 cache_version, u64 variant) {
    std::error_code ec;
    const auto size = fs::file_size(warm_file, ec);
    if (ec) {
        return std::nullopt;
    }
    // Hashed in chunks (the file is ~70 MB): tens of milliseconds at boot.
    std::ifstream in(warm_file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::vector<char> chunk(8u << 20);
    u64 hash = size;
    u64 read_total = 0;
    while (in) {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto got = static_cast<size_t>(in.gcount());
        if (got == 0) {
            break;
        }
        hash = Common::CityHash64WithSeed(chunk.data(), got, hash);
        read_total += got;
    }
    if (read_total != size) {
        return std::nullopt;
    }
    return WarmStamp{.size = size,
                     .content_hash = hash,
                     .entries = entries,
                     .driver = driver,
                     .device_id = device_id,
                     .cache_version = cache_version,
                     .variant = variant};
}

std::optional<WarmStamp> ReadWarmMarker(const fs::path& warm_file) {
    std::ifstream in(WarmMarkerPath(warm_file));
    WarmStamp stamp;
    // A marker of the older format (last-write time, no variant) fails here: the compute
    // programs not in the cache are built once more.
    std::string format;
    if (!(in >> format) || format != "v2" ||
        !(in >> stamp.size >> stamp.content_hash >> stamp.entries >> stamp.driver >>
          stamp.device_id >> stamp.cache_version >> stamp.variant)) {
        return std::nullopt;
    }
    return stamp;
}

bool WriteWarmMarker(const fs::path& warm_file, const WarmStamp& stamp) {
    std::ofstream out(WarmMarkerPath(warm_file), std::ios::trunc);
    out << "v2 " << stamp.size << ' ' << stamp.content_hash << ' ' << stamp.entries << ' '
        << stamp.driver << ' ' << stamp.device_id << ' ' << stamp.cache_version << ' '
        << stamp.variant << '\n';
    out.close();
    return static_cast<bool>(out);
}

void DropStaleWarmMarker(const fs::path& warm_file, const fs::path& new_file) {
    if (const auto marker = ReadWarmMarker(warm_file)) {
        const auto incoming = CurrentWarmStamp(new_file, 0, 0, 0, 0);
        if (incoming && incoming->size == marker->size &&
            incoming->content_hash == marker->content_hash) {
            return;
        }
    }
    std::error_code ignored;
    fs::remove(WarmMarkerPath(warm_file), ignored);
}

fs::path WarmProgressPath(const fs::path& warm_file) {
    fs::path progress = warm_file;
    progress.replace_extension(".progress");
    return progress;
}

std::unordered_set<u64> ReadWarmProgress(const fs::path& warm_file, const WarmStamp& current) {
    std::ifstream in(WarmProgressPath(warm_file));
    WarmStamp stamp;
    std::string format;
    if (!(in >> format) || format != "v1" ||
        !(in >> stamp.size >> stamp.content_hash >> stamp.entries >> stamp.driver >>
          stamp.device_id >> stamp.cache_version >> stamp.variant) ||
        !stamp.Matches(current)) {
        return {};
    }
    std::unordered_set<u64> built;
    u64 key{};
    while (in >> std::hex >> key) {
        built.insert(key);
    }
    return built;
}

bool WriteWarmProgress(const fs::path& warm_file, const WarmStamp& stamp,
                       const std::unordered_set<u64>& built) {
    std::ofstream out(WarmProgressPath(warm_file), std::ios::trunc);
    out << "v1 " << stamp.size << ' ' << stamp.content_hash << ' ' << stamp.entries << ' '
        << stamp.driver << ' ' << stamp.device_id << ' ' << stamp.cache_version << ' '
        << stamp.variant << '\n'
        << std::hex;
    for (const u64 key : built) {
        out << key << '\n';
    }
    out.close();
    return static_cast<bool>(out);
}

fs::path WarmRequestPath(const fs::path& warm_file) {
    fs::path request = warm_file;
    request.replace_extension(".requested");
    return request;
}

bool WarmRequested(const fs::path& warm_file) {
    std::error_code ec;
    return fs::exists(WarmRequestPath(warm_file), ec);
}

bool SetWarmRequested(const fs::path& warm_file, bool requested) {
    std::error_code ec;
    if (!requested) {
        fs::remove(WarmRequestPath(warm_file), ec);
        return !ec;
    }
    fs::create_directories(warm_file.parent_path(), ec);
    std::ofstream out(WarmRequestPath(warm_file), std::ios::trunc);
    return static_cast<bool>(out);
}

bool WarmPending(u64 title_id) {
    const auto file = ComputeWarmPath(title_id);
    std::error_code ec;
    return !fs::exists(file, ec) || !fs::exists(WarmMarkerPath(file), ec);
}

void RequestWarmBeforeStart(bool before_start) {
    skip_warm.store(false, std::memory_order_relaxed);
    warm_before_start.store(before_start, std::memory_order_relaxed);
}

bool TakeWarmBeforeStart() {
    return warm_before_start.exchange(false, std::memory_order_relaxed);
}

void RequestSkipWarm() {
    skip_warm.store(true, std::memory_order_relaxed);
}

bool TakeSkipWarm() {
    return skip_warm.exchange(false, std::memory_order_relaxed);
}

bool DeleteWarmFiles(u64 title_id, std::string* error) {
    LOG_INFO(Render_Vulkan, "Shader precache: deleting the precache files of {:016x}", title_id);
    bool ok = true;
    const auto remove = [&](const fs::path& path) {
        std::error_code ec;
        fs::remove(path, ec);
        if (ec) {
            ok = false;
            if (error != nullptr) {
                *error = ec.message();
            }
        }
    };
    for (const auto& warm : {ComputeWarmPath(title_id), GraphicsWarmPath(title_id)}) {
        fs::path tmp = warm;
        tmp += ".tmp";
        for (const auto& path : {warm, WarmMarkerPath(warm), WarmCountPath(warm),
                                 WarmProgressPath(warm), WarmRequestPath(warm), tmp,
                                 WarmMarkerPath(WarmRetryPath(warm))}) {
            remove(path);
        }
    }
    std::error_code ignored;
    fs::remove(TitleDir(title_id) / "precache-graphics.bin", ignored);
    return ok;
}

std::optional<std::string> WarmFilesStale(const fs::path& warm_file) {
    std::error_code ec;
    if (!fs::exists(warm_file, ec)) {
        return "none built yet";
    }
    {
        std::ifstream in(warm_file, std::ios::binary);
        std::array<char, 8> magic{};
        u32 version{};
        in.read(magic.data(), magic.size())
            .read(reinterpret_cast<char*>(&version), sizeof(version));
        const auto& compatible = VideoCommon::CompatibleVulkanPipelineCacheVersions;
        if (!in || magic != VideoCommon::PipelineCacheMagic ||
            (version != WarmCacheVersion &&
             std::ranges::find(compatible, version) == compatible.end())) {
            return "built for another cache version";
        }
    }
    std::ifstream in(WarmCountPath(warm_file));
    u64 entries{};
    u64 size{};
    u32 builder{};
    if (!(in >> entries >> size >> builder) || builder != WarmBuilderVersion) {
        return "built by an older version";
    }
    if (fs::file_size(warm_file, ec) != size || ec) {
        return "changed since it was built";
    }
    return std::nullopt;
}

Result BuildWarmFiles(Core::System& system, const fs::path& game_path, u64 title_id,
                      const std::function<void(const Progress&)>& progress,
                      std::stop_token stop) {
    return BuildWarmFilesWith(system, game_path, title_id, BuildOptions{}, progress,
                              std::move(stop));
}

Result BuildWarmFilesWith(Core::System& system, const fs::path& game_path, u64 title_id,
                          const BuildOptions& options,
                          const std::function<void(const Progress&)>& progress,
                          std::stop_token stop) {
    Result result;
    const auto report = [&](std::string_view stage, size_t done, size_t total) {
        if (progress) {
            progress(Progress{std::string(stage), done, total});
        }
    };
    const auto begin = std::chrono::steady_clock::now();
    ReadingSteps steps{title_id};
    steps.Advance("output preparation");
    report(StageReading, 0, 0);

    const auto output_dir =
        options.output_dir.empty()
            ? TitleDir(title_id)
            : Common::FS::NativePath(options.output_dir, Common::FS::PathUsage::Tree);
    std::error_code ec;
    fs::create_directories(output_dir, ec);
    const fs::path compute_path = output_dir / "warm-compute.bin";
    const fs::path graphics_path = output_dir / "warm-graphics.bin";
    fs::path compute_tmp = compute_path;
    compute_tmp += ".tmp";
    fs::path graphics_tmp = graphics_path;
    graphics_tmp += ".tmp";
    std::ofstream compute_out;
    std::ofstream graphics_out;
    const auto fail = [&](std::string error) {
        compute_out.close();
        graphics_out.close();
        std::error_code ignored;
        fs::remove(compute_tmp, ignored);
        fs::remove(graphics_tmp, ignored);
        result.ok = false;
        result.error = std::move(error);
        LOG_WARNING(Render_Vulkan, "Shader precache build for {:016x} failed: {}", title_id,
                    result.error);
        return result;
    };

    // Draw state guesses.
    std::vector<fs::path> caches;
    if (options.runtime_caches) {
        caches = *options.runtime_caches;
    } else {
        // The title's play history the guesses come from: its v2 log, else an older disk cache
        caches = FindRuntimeCaches(TitleDir(title_id));
    }
    const u32 state_variants =
        options.state_variants ? *options.state_variants
                               : Settings::values.shader_warm_states.GetValue();
    RuntimeStats stats = ReadRuntimeStats(caches, state_variants);
    if (!options.runtime_caches && stats.occurrences == 0 && !caches.empty()) {
        // A cache without graphics records (a v2 log unreadable or with only compute so far, or
        // a disk cache barely used): an older disk cache may still hold the title's draw states
        for (auto& older : FindOlderRuntimeCaches(TitleDir(title_id))) {
            std::vector<fs::path> candidate{std::move(older)};
            if (candidate == caches) {
                continue;
            }
            RuntimeStats older_stats = ReadRuntimeStats(candidate, state_variants);
            if (older_stats.occurrences != 0) {
                caches = std::move(candidate);
                stats = std::move(older_stats);
                break;
            }
        }
    }
    const bool use_stats = stats.occurrences != 0;
    std::array<std::vector<GraphicsKey>, 2> templates;
    for (size_t stage = 0; stage < 2; ++stage) {
        if (!stats.templates[stage].empty()) {
            templates[stage] = std::move(stats.templates[stage]);
        } else {
            templates[stage].push_back(DefaultTemplate(stage == 0));
        }
    }
    LOG_INFO(Render_Vulkan,
             "Shader precache build for {:016x}: {} runtime stage records from {} cache(s), {} / {} "
             "draw-state template(s){}",
             title_id, stats.occurrences, caches.size(), templates[0].size(),
             templates[1].size(), use_stats ? "" : " (built-in defaults)");

    GameFiles game;
    steps.Advance("game opening and loader identification");
    if (const auto error = OpenGame(system, game_path, game, steps)) {
        return fail(*error);
    }
    // A header probe opens a loose file or decodes a NUP member, so those only probe PDAT paths.
    const bool probe_pdat_paths_only =
        game.nup != nullptr ||
        (game.loader && game.loader->GetFileType() == Loader::FileType::DeconstructedRomDirectory);

    // Archive list, in the offline pipeline's order: every shader archive of each package, then
    // each package's effects, sorted by path inside a package (see ClassifyGameFile).
    std::vector<ArchiveFile> archives;
    std::vector<ArchiveFile> effects;
    std::vector<ArchiveFile> packs;
    ZstdDictionaries dictionaries;
    FileSys::VirtualFile dictionary_pack;
    for (const auto& romfs : game.romfs) {
        steps.Advance("RomFS file enumeration and sorting");
        std::vector<ArchiveFile> files;
        ListFiles(romfs, "", files);
        std::sort(files.begin(), files.end(),
                  [](const ArchiveFile& a, const ArchiveFile& b) { return a.path < b.path; });
        steps.Advance("RomFS file classification and header probing", files.size());
        std::vector<ArchiveFile> package_effects;
        for (auto& file : files) {
            if (stop.stop_requested()) {
                return fail("Stopped");
            }
            switch (ClassifyGameFile(file.path)) {
            case GameFileKind::ShaderArchive:
                archives.push_back(file);
                break;
            case GameFileKind::Effect:
                package_effects.push_back(file);
                break;
            case GameFileKind::ZstdDictionaries:
                dictionary_pack = file.file; // the newest package wins
                break;
            case GameFileKind::Other: {
                const auto size = file.file->GetSize();
                if (IsFramePack({}, file.path, size) ||
                    (size >= 4 && (!probe_pdat_paths_only || IsPdatPackPath(file.path)) &&
                     IsFramePack(file.file->ReadBytes(4, 0), file.path, size))) {
                    packs.push_back(file);
                }
                break;
            }
            }
        }
        effects.insert(effects.end(), package_effects.begin(), package_effects.end());
    }
    if (stop.stop_requested()) {
        return fail("Stopped");
    }
    archives.insert(archives.end(), effects.begin(), effects.end());
    if (dictionary_pack) {
        steps.Advance("zstd dictionary loading");
        try {
            dictionaries.Load(dictionary_pack->ReadAllBytes());
        } catch (const ArchiveError& e) {
            LOG_WARNING(Render_Vulkan, "Shader precache: zstd dictionary pack: {}", e.what());
        }
    }
    steps.Advance({});
    // Without archives the files are written empty: the precache then has only the pipeline
    // cache of earlier sessions to build.
    result.archives = archives.size();
    result.packs = packs.size();
    LOG_INFO(Render_Vulkan,
             "Shader precache build: {} archives, {} asset packs, {} zstd dictionaries",
             archives.size(), packs.size(), dictionaries.Count());

    compute_out.open(compute_tmp, std::ios::binary | std::ios::trunc);
    graphics_out.open(graphics_tmp, std::ios::binary | std::ios::trunc);
    if (!compute_out || !graphics_out) {
        return fail("Cannot write to " + Common::FS::PathToUTF8String(output_dir));
    }
    WriteHeader(compute_out);
    WriteHeader(graphics_out);

    // Bookkeeping in program order (the order the manifest lists programs).
    std::unordered_set<PairHash, PairHasher> compute_identities;
    std::unordered_map<u128, size_t, U128Hasher> graphics_index; // code -> program
    std::vector<GraphicsProgram> graphics;
    std::unordered_set<u128, U128Hasher> compute_keys;
    std::unordered_set<PairHash, PairHasher> fragment_keys;
    std::vector<std::unordered_set<u128, U128Hasher>> vertex_hashes;
    vertex_hashes.resize(templates[0].size());
    struct WrittenVertex {
        size_t program;
        size_t template_index;
        u64 key_offset;
    };
    std::vector<WrittenVertex> written_vertices;
    struct HeldVertex {
        size_t program;
        size_t template_index;
        std::shared_ptr<const std::vector<u8>> env;
    };
    std::vector<HeldVertex> held_vertices;
    size_t archive_errors = 0;
    size_t member_errors = 0;
    size_t seq = 0;
    size_t compute_seq = 0;

    const size_t threads =
        options.threads != 0 ? options.threads
                             : std::max<size_t>(std::thread::hardware_concurrency(), 1);
    auto converter = std::make_unique<Converter>(threads, stop);

    // Consumes finished conversions in submission order (first program wins on equal keys).
    std::vector<std::pair<bool, size_t>> job_kinds; // graphics?, graphics program index
    size_t consumed = 0;
    const auto consume = [&](JobResult&& r) {
        const auto [is_graphics, index] = job_kinds[consumed++];
        if (!r.ok) {
            ++result.skipped;
            return;
        }
        if (!is_graphics) {
            const u128 key = Hash128(r.bytes);
            if (compute_keys.insert(key).second) {
                compute_out.write(reinterpret_cast<const char*>(r.bytes.data()),
                                  static_cast<std::streamsize>(r.bytes.size()));
                ++result.compute_programs;
            }
            return;
        }
        GraphicsProgram& program = graphics[index];
        program.built = true;
        program.hash = r.hash;
        program.environment = Hash128(r.bytes);
        if (program.stage == 4) {
            for (const GraphicsKey& fragment_template : templates[1]) {
                const auto key = GraphicsEntryKey(4, fragment_template, r.hash, 0);
                if (!fragment_keys.insert(PairHash{program.environment, Hash128(key)}).second) {
                    continue; // same environment and key as an earlier entry
                }
                Write(graphics_out, u32{1});
                graphics_out.write(reinterpret_cast<const char*>(r.bytes.data()),
                                   static_cast<std::streamsize>(r.bytes.size()));
                graphics_out.write(reinterpret_cast<const char*>(key.data()),
                                   static_cast<std::streamsize>(key.size()));
                ++result.fragment_programs;
            }
            return;
        }
        std::shared_ptr<const std::vector<u8>> shared_env;
        for (size_t template_index = 0; template_index < templates[0].size(); ++template_index) {
            if (!vertex_hashes[template_index].insert(program.environment).second) {
                // Same stage hash: same key only if the attribute guess matches, known at the end.
                if (!shared_env) {
                    shared_env = std::make_shared<const std::vector<u8>>(r.bytes);
                }
                held_vertices.push_back({index, template_index, shared_env});
                continue;
            }
            const auto key = GraphicsEntryKey(0, templates[0][template_index], r.hash, 0);
            Write(graphics_out, u32{1});
            graphics_out.write(reinterpret_cast<const char*>(r.bytes.data()),
                               static_cast<std::streamsize>(r.bytes.size()));
            const auto key_offset = static_cast<u64>(graphics_out.tellp());
            graphics_out.write(reinterpret_cast<const char*>(key.data()),
                               static_cast<std::streamsize>(key.size()));
            written_vertices.push_back({index, template_index, key_offset});
        }
    };
    const auto drain = [&](bool wait_all = false) {
        while (auto r = converter->Next(wait_all)) {
            consume(std::move(*r));
        }
    };

    // Origin identity of a program: the path inside the RomFS (the same file in both packages is
    // one). Archives come first, then asset packs.
    std::vector<std::string> origin_names;
    origin_names.reserve(archives.size() + packs.size());
    for (const auto& archive : archives) {
        origin_names.push_back(archive.path);
    }
    for (const auto& pack : packs) {
        origin_names.push_back(pack.path);
    }
    std::unordered_map<std::string, u32> origin_ids;
    for (size_t i = 0; i < origin_names.size(); ++i) {
        origin_ids.try_emplace(origin_names[i], static_cast<u32>(origin_ids.size()));
    }

    // Every program the readers find, from archives and asset packs alike
    const auto on_record = [&](u32 origin, const ShaderRecord& record) {
        const bool is_graphics =
            record.stage == ProgramStage::Vertex || record.stage == ProgramStage::Fragment;
        if (record.stage != ProgramStage::Compute && !is_graphics) {
            return;
        }
        const std::array program_parts{Hash128(record.code), Hash128(record.constants)};
        const u128 code = Common::CityHash128(
            reinterpret_cast<const char*>(program_parts.data()), sizeof(program_parts));
        const u128 control = Hash128(record.control);
        Job job;
        if (is_graphics) {
            const auto [it, inserted] = graphics_index.try_emplace(code, graphics.size());
            if (!inserted) {
                GraphicsProgram& program = graphics[it->second];
                if (program.control == control) {
                    program.archives.push_back(origin);
                }
                return;
            }
            graphics.push_back({record.stage == ProgramStage::Vertex ? 0U : 4U, control, {origin}});
            job.graphics = true;
            job.stage = graphics.back().stage;
            job.graphics_index = it->second;
        } else {
            if (!compute_identities.insert(PairHash{code, control}).second) {
                return;
            }
            const auto values = ReadComputeControl(record.control);
            if (!values || !values->workgroup[0] || !values->workgroup[1] ||
                !values->workgroup[2]) {
                ++result.skipped;
                return;
            }
            job.control = *values;
            job.stage = 5;
            ++compute_seq;
        }
        job.seq = seq++;
        job.program.assign(record.code.begin(), record.code.end());
        job.constants.assign(record.constants.begin(), record.constants.end());
        job_kinds.emplace_back(job.graphics, job.graphics_index);
        converter->Push(std::move(job));
        while (converter->Pending() > MaxPendingJobs && !stop.stop_requested()) {
            if (auto r = converter->Next(true)) {
                consume(std::move(*r));
            }
        }
    };

    for (size_t archive_index = 0; archive_index < archives.size(); ++archive_index) {
        if (stop.stop_requested()) {
            converter.reset();
            return fail("Stopped");
        }
        report(StageExtracting, archive_index, archives.size());
        const auto& archive = archives[archive_index];
        const auto data = archive.file->ReadAllBytes();
        const auto name = archive.path.substr(archive.path.rfind('/') + 1);
        const auto on_member_error = [&](const std::string& error) {
            ++member_errors;
            LOG_DEBUG(Render_Vulkan, "Shader precache: {}: {}", archive.path, error);
        };
        try {
            WalkArchive(data, name, &dictionaries,
                        [&](const ShaderRecord& record) { on_record(static_cast<u32>(archive_index), record); },
                        on_member_error);
        } catch (const ArchiveError& e) {
            ++archive_errors;
            LOG_WARNING(Render_Vulkan, "Shader precache: {}: {}", archive.path, e.what());
        }
        drain(false);
    }
    report(StageExtracting, archives.size(), archives.size());

    // Asset packs, read a window at a time: Kirby Air Riders' is 16.6 GB.
    u64 pack_bytes = 0;
    for (const auto& pack : packs) {
        pack_bytes += pack.file->GetSize();
    }
    u64 packs_done = 0;
    FrameScanResult frames;
    for (const auto& pack : packs) {
        const u64 size = pack.file->GetSize();
        const auto read = [&](u64 offset, size_t length) {
            report(StagePacks, static_cast<size_t>((packs_done + offset) >> 20),
                   static_cast<size_t>(pack_bytes >> 20));
            auto bytes = pack.file->ReadBytes(length, static_cast<size_t>(offset));
            drain();
            return bytes;
        };
        const size_t compute_before = compute_seq;
        const u32 pack_origin = static_cast<u32>(archives.size() + (&pack - packs.data()));
        const auto scanned = ScanFrames(
            size, read, &dictionaries,
            [&](const ShaderRecord& record) { on_record(pack_origin, record); }, stop);
        frames.frames += scanned.frames;
        frames.failed += scanned.failed;
        frames.oversized += scanned.oversized;
        frames.bytes_read += scanned.bytes_read;
        packs_done += size;
        LOG_INFO(Render_Vulkan,
                 "Shader precache: {}: {} zstd frames, {} failed, {} too large, {} new compute "
                 "programs",
                 pack.path, scanned.frames, scanned.failed, scanned.oversized,
                 compute_seq - compute_before);
        if (scanned.stopped) {
            converter.reset();
            return fail("Stopped");
        }
        if (scanned.read_failed) {
            converter.reset();
            return fail(fmt::format("Reading {} failed", pack.path));
        }
    }

    const size_t total_jobs = seq;
    while (consumed < total_jobs) {
        if (stop.stop_requested()) {
            converter.reset();
            return fail("Stopped");
        }
        report(StageConverting, consumed, total_jobs);
        if (auto r = converter->Next(true)) {
            consume(std::move(*r));
        }
    }
    report(StageConverting, total_jobs, total_jobs);
    converter.reset();
    for (auto& archive : archives) {
        archive.file = nullptr;
    }
    effects.clear();
    dictionary_pack = nullptr;
    game.romfs.clear();
    game.loader.reset();
    game.nup.reset();

    // Vertex attribute types (make_graphics_warm.py attr_types): per slot, the most common
    // nonzero value among the runtime pipelines of the OTHER vertex shaders of the same
    // archive(s); slots without data are 1 (float). Without runtime data: built-in default.
    const auto archive_id = [&](u32 index) { return origin_ids.at(origin_names[index]); };
    // Archive identity: the path inside the RomFS (the same file in both packages is one).
    std::unordered_map<u32, std::set<u64>> by_archive;
    for (const auto& program : graphics) {
        if (program.stage == 0 && program.built &&
            stats.vertex_attributes.contains(program.hash)) {
            for (const u32 a : program.archives) {
                by_archive[archive_id(a)].insert(program.hash);
            }
        }
    }
    const auto attribute_types = [&](const GraphicsProgram& program) -> u64 {
        if (!use_stats) {
            return DefaultAttributeTypes;
        }
        std::set<u64> others;
        for (const u32 a : program.archives) {
            if (const auto it = by_archive.find(archive_id(a)); it != by_archive.end()) {
                others.insert(it->second.begin(), it->second.end());
            }
        }
        others.erase(program.hash);
        std::array<std::array<size_t, 4>, 32> counts{};
        std::array<std::array<size_t, 4>, 32> first{};
        size_t order = 0;
        for (const u64 hash : others) {
            for (const u64 value : stats.vertex_attributes.at(hash)) {
                for (size_t i = 0; i < 32; ++i) {
                    const auto x = static_cast<size_t>((value >> (2 * i)) & 3);
                    if (x != 0) {
                        if (counts[i][x]++ == 0) {
                            first[i][x] = order++;
                        }
                    }
                }
            }
        }
        u64 types = 0;
        for (size_t i = 0; i < 32; ++i) {
            u64 best = 1;
            size_t best_count = 0;
            size_t best_first = 0;
            for (size_t x = 1; x < 4; ++x) {
                if (counts[i][x] > best_count ||
                    (counts[i][x] == best_count && counts[i][x] != 0 && first[i][x] < best_first)) {
                    best = x;
                    best_count = counts[i][x];
                    best_first = first[i][x];
                }
            }
            types |= best << (2 * i);
        }
        return types;
    };

    if (stop.stop_requested()) {
        return fail("Stopped");
    }
    report(StageWriting, 0, written_vertices.size() + held_vertices.size());
    // Per template: (environment, attribute types) already written.
    std::vector<std::set<std::pair<u128, u64>>> vertex_keys(templates[0].size());
    std::vector<std::pair<u64, u64>> patches; // key offset, attribute types
    for (const auto& written : written_vertices) {
        const auto& program = graphics[written.program];
        const u64 types = attribute_types(program);
        vertex_keys[written.template_index].emplace(program.environment, types);
        patches.emplace_back(written.key_offset + AttributeTypesOffset, types);
    }
    for (auto& held : held_vertices) {
        const auto& program = graphics[held.program];
        const u64 types = attribute_types(program);
        if (!vertex_keys[held.template_index].emplace(program.environment, types).second) {
            continue;
        }
        const auto key = GraphicsEntryKey(0, templates[0][held.template_index], program.hash,
                                          types);
        Write(graphics_out, u32{1});
        graphics_out.write(reinterpret_cast<const char*>(held.env->data()),
                           static_cast<std::streamsize>(held.env->size()));
        graphics_out.write(reinterpret_cast<const char*>(key.data()),
                           static_cast<std::streamsize>(key.size()));
        held.env.reset();
    }
    result.vertex_programs = 0;
    for (const auto& keys : vertex_keys) {
        result.vertex_programs += keys.size();
    }
    compute_out.close();
    graphics_out.close();
    if (!compute_out || !graphics_out) {
        return fail("Writing the precache files failed");
    }
    {
        std::fstream patch(graphics_tmp, std::ios::binary | std::ios::in | std::ios::out);
        if (!patch) {
            return fail("Cannot reopen " + Common::FS::PathToUTF8String(graphics_tmp));
        }
        size_t done = 0;
        for (const auto& [offset, types] : patches) {
            patch.seekp(static_cast<std::streamoff>(offset));
            patch.write(reinterpret_cast<const char*>(&types), sizeof(types));
            if (++done % 4096 == 0) {
                report(StageWriting, done, patches.size());
            }
        }
        patch.close();
        if (!patch) {
            return fail("Writing the precache files failed");
        }
    }
    // Stopped while writing: the old files stay as they are.
    if (stop.stop_requested()) {
        return fail("Stopped");
    }
    // New files: the markers and counts of the old ones no longer apply. Each marker is dropped
    // only when the finalized contents differ, right before its file is replaced, so an
    // identical rebuild keeps it and a failed replacement leaves the other marker intact.
    std::error_code ignored;
    DropStaleWarmMarker(compute_path, compute_tmp);
    fs::remove(WarmCountPath(compute_path), ignored);
    fs::rename(compute_tmp, compute_path, ec);
    if (ec) {
        return fail("Cannot replace " + Common::FS::PathToUTF8String(compute_path));
    }
    DropStaleWarmMarker(graphics_path, graphics_tmp);
    fs::remove(WarmCountPath(graphics_path), ignored);
    fs::rename(graphics_tmp, graphics_path, ec);
    if (ec) {
        return fail("Cannot replace " + Common::FS::PathToUTF8String(graphics_path));
    }
    WriteWarmCount(compute_path, result.compute_programs);
    WriteWarmCount(graphics_path, result.vertex_programs + result.fragment_programs);
    report(StageWriting, patches.size(), patches.size());
    result.ok = true;
    LOG_INFO(Render_Vulkan,
             "Shader precache build for {:016x}: {} compute, {} vertex, {} fragment entries, {} "
             "programs skipped, {} archive and {} member errors, {} pack frames ({} failed, {} too "
             "large), {:.1f} s",
             title_id, result.compute_programs, result.vertex_programs, result.fragment_programs,
             result.skipped, archive_errors, member_errors, frames.frames, frames.failed,
             frames.oversized,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
    return result;
}

} // namespace VideoCommon::ShaderWarm
