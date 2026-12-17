// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include "lichii/pc_trial.h"

#ifdef __linux__
#include <algorithm>
#include <filesystem>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <fmt/format.h>
#include <sys/statvfs.h>
#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "qt_common/config/uisettings.h"

namespace {

using Common::FS::EdenPath;
namespace fs = std::filesystem;

struct Directory {
    EdenPath id;
    const char* name;
    const char* relative;
};

constexpr Directory directories[] = {
    {EdenPath::EdenDir, "EdenDir", ""},
    {EdenPath::AmiiboDir, "AmiiboDir", AMIIBO_DIR},
    {EdenPath::CacheDir, "CacheDir", CACHE_DIR},
    {EdenPath::ConfigDir, "ConfigDir", CONFIG_DIR},
    {EdenPath::CrashDumpsDir, "CrashDumpsDir", CRASH_DUMPS_DIR},
    {EdenPath::DumpDir, "DumpDir", DUMP_DIR},
    {EdenPath::KeysDir, "KeysDir", KEYS_DIR},
    {EdenPath::LoadDir, "LoadDir", LOAD_DIR},
    {EdenPath::LogDir, "LogDir", LOG_DIR},
    {EdenPath::LosslessDir, "LosslessDir", LOSSLESS_DIR},
    {EdenPath::NANDDir, "NANDDir", NAND_DIR},
    {EdenPath::PlayTimeDir, "PlayTimeDir", PLAY_TIME_DIR},
    {EdenPath::PostPresetDir, "PostPresetDir", POST_PRESET_DIR},
    {EdenPath::PostShaderDir, "PostShaderDir", POST_SHADER_DIR},
    {EdenPath::SaveDir, "SaveDir", NAND_DIR},
    {EdenPath::ScreenshotsDir, "ScreenshotsDir", SCREENSHOTS_DIR},
    {EdenPath::SDMCDir, "SDMCDir", SDMC_DIR},
    {EdenPath::ShaderDir, "ShaderDir", CACHE_DIR "/" SHADER_DIR},
    {EdenPath::TASDir, "TASDir", TAS_DIR},
    {EdenPath::IconsDir, "IconsDir", ICONS_DIR},
    {EdenPath::StreamlineDir, "StreamlineDir", STREAMLINE_DIR},
    {EdenPath::FidelityFxDir, "FidelityFxDir", FIDELITYFX_DIR},
    {EdenPath::FlyHighDir, "FlyHighDir", FLYHIGH_DIR},
};

bool ReadOnly(const char* path) {
    struct statvfs info{};
    return statvfs(path, &info) == 0 && (info.f_flag & ST_RDONLY) != 0;
}

bool EnvEquals(const char* name, std::string_view expected) {
    const char* value = std::getenv(name);
    return value && value == expected;
}

bool SettingsMatch() {
    const auto& ui = UISettings::values;
    const auto& settings = Settings::values;
    const auto build = ui.last_seen_release.GetValue();
    return build && fmt::format("build-{}", build) == Common::g_build_release_tag &&
           !ui.first_start.GetValue() && !ui.check_for_updates.GetValue() &&
           ui.gui_hide_backend_warning.GetValue() && !ui.gui_force_x11.GetValue() &&
           !ui.enable_gamemode.GetValue() && !ui.enable_discord_presence.GetValue() &&
           settings.airplane_mode.GetValue() && !settings.nextendo_enabled.GetValue() &&
           settings.external_content_dirs.empty() && ui.roms_path.empty() &&
           std::ranges::all_of(ui.game_dirs,
                               [](const auto& dir) {
                                   return dir.path == "SDMC" || dir.path == "UserNAND" ||
                                          dir.path == "SysNAND";
                               }) &&
           settings.use_disk_shader_cache.UsingGlobal() &&
           settings.use_disk_shader_cache.GetValue() &&
           settings.use_vulkan_driver_pipeline_cache.UsingGlobal() &&
           settings.use_vulkan_driver_pipeline_cache.GetValue() &&
           settings.vertex_input_dynamic_state.UsingGlobal() &&
           settings.vertex_input_dynamic_state.GetValue();
}

bool Verify(PcTrial::Stage stage, std::string_view requested, std::string_view filename,
            u64 title) {
    const bool startup = stage == PcTrial::Stage::Global;
    const auto& recent = UISettings::values.recent_files;
    if (startup && !recent.empty()) {
        return false;
    }
    if (!startup &&
        (filename != "/game/title.nup" || !ReadOnly("/game/title.nup") ||
         recent != QStringList{QStringLiteral("/game/title.nup")} || requested == "preflight")) {
        return false;
    }
    if (stage == PcTrial::Stage::PerGame &&
        (!title || requested != fmt::format("{:016X}", title))) {
        return false;
    }
    std::error_code ec;
    if (!Common::FS::IsPortableMode() || fs::current_path(ec) != "/trial" ||
        fs::read_symlink("/proc/self/exe", ec) != "/package/usr/bin/lichii" ||
        !ReadOnly("/package/usr/bin/lichii") || !ReadOnly("/trial/user/keys") ||
        !EnvEquals("HOME", "/trial/home") || !EnvEquals("XDG_DATA_HOME", "/trial/data") ||
        !EnvEquals("XDG_CONFIG_HOME", "/trial/config") ||
        !EnvEquals("XDG_CACHE_HOME", "/trial/cache") ||
        !EnvEquals("XDG_RUNTIME_DIR", "/trial/runtime") ||
        !EnvEquals("__GL_SHADER_DISK_CACHE_PATH", "/trial/driver") ||
        !EnvEquals("__GL_SHADER_DISK_CACHE_SIZE", "10737418240") ||
        !EnvEquals("EDEN_NX2_SPLIT", "2") || !EnvEquals("EDEN_NX2_FENCE_BATCH", "1") ||
        std::getenv("APPIMAGE") || fs::exists("/trial/config/lichii/nx2_switches.txt", ec) || ec ||
        !SettingsMatch()) {
        return false;
    }
    QJsonObject paths;
    const fs::path root{"/trial/user"};
    for (const auto& [id, name, relative] : directories) {
        const auto& path = Common::FS::GetEdenPath(id);
        const auto expected = *relative ? root / relative : root;
        if (path != expected || fs::canonical(path, ec) != expected ||
            !fs::is_directory(path, ec)) {
            return false;
        }
        paths.insert(QString::fromLatin1(name), QString::fromStdString(path.string()));
    }
    const auto data = QJsonDocument(paths).toJson(QJsonDocument::Compact);
    QFile record{QStringLiteral("/trial/user/log/paths-%1.json").arg(static_cast<int>(stage))};
    return record.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
           record.write(data) == data.size() && record.flush();
}

} // namespace
#endif

bool PcTrial::Check(Stage stage, std::string_view filename, u64 title) {
    const char* requested = std::getenv("LICHII_PC_TRIAL");
    if (!requested) {
        return true;
    }
#ifdef __linux__
    if (Verify(stage, requested, filename, title)) {
        return true;
    }
    LOG_ERROR(Frontend, "PC trial refused at stage {}", static_cast<int>(stage));
#else
    static_cast<void>(stage);
    static_cast<void>(filename);
    static_cast<void>(title);
#endif
    return false;
}
