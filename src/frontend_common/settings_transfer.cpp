// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

#ifndef SI_NO_CONVERSION
#define SI_NO_CONVERSION 1
#endif
#include <SimpleIni.h>
#undef LoadString
#undef CreateFile
#undef DeleteFile
#undef CopyFile
#undef CreateDirectory
#undef MoveFile

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "frontend_common/settings_transfer.h"

namespace FrontendCommon::SettingsTransfer {

namespace {

namespace fs = std::filesystem;

constexpr char GlobalFile[] = "qt-config.ini";
constexpr char SwitchesFile[] = "nx2_switches.txt";
constexpr char ManifestFile[] = "manifest.ini";
constexpr char BackupDir[] = "settings_import_backup";
constexpr std::array FileDirs{"custom", "input"};

#ifdef _WIN32
constexpr char ThisOs[] = "Windows";
#elif defined(__ANDROID__)
constexpr char ThisOs[] = "Android";
#elif defined(__APPLE__)
constexpr char ThisOs[] = "macOS";
#elif defined(__linux__)
constexpr char ThisOs[] = "Linux";
#else
constexpr char ThisOs[] = "Other";
#endif

fs::path U8Path(std::string_view utf8) {
    return fs::path{Common::FS::ToU8String(utf8)};
}

fs::path ConfigDir() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
}

std::string Slashes(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

std::string Lower(std::string_view text) {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower;
}

bool IsIni(std::string_view name) {
    return name.size() > 4 && name.ends_with(".ini");
}

bool IsSettingsFile(std::string_view name) {
    if (name == GlobalFile || name == SwitchesFile) {
        return true;
    }
    for (const std::string_view dir : FileDirs) {
        if (name.size() > dir.size() + 1 && name.starts_with(dir) && name[dir.size()] == '/') {
            const auto file = name.substr(dir.size() + 1);
            return IsIni(file) && file.front() != '.' &&
                   file.find_first_of("/\\:") == std::string_view::npos;
        }
    }
    return false;
}

std::optional<std::string> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return std::nullopt;
    }
    std::string contents{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    if (file.bad()) {
        return std::nullopt;
    }
    return contents;
}

// Replaces the file only after the whole of it is written.
bool WriteFile(const fs::path& path, const std::string& contents) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path temporary = path;
    temporary += ".import.tmp";
    {
        std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
        file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        file.close();
        if (!file) {
            fs::remove(temporary, ec);
            return false;
        }
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

// The settings files under a config directory (or a copy of one).
Files ReadFiles(const fs::path& root) {
    Files files;
    std::error_code ec;
    for (const char* name : {GlobalFile, SwitchesFile}) {
        if (fs::is_regular_file(root / name, ec)) {
            if (auto contents = ReadFile(root / name)) {
                files.emplace(name, std::move(*contents));
            }
        }
    }
    for (const char* dir : FileDirs) {
        for (fs::directory_iterator it{root / dir, ec}, end; !ec && it != end; it.increment(ec)) {
            const auto relative =
                std::string(dir) + "/" + Common::FS::PathToUTF8String(it->path().filename());
            if (it->is_regular_file(ec) && IsSettingsFile(relative)) {
                if (auto contents = ReadFile(it->path())) {
                    files.emplace(relative, std::move(*contents));
                }
            }
        }
    }
    return files;
}

bool WriteFiles(const fs::path& root, const Files& files) {
    for (const auto& [name, contents] : files) {
        if (!WriteFile(root / U8Path(name), contents)) {
            LOG_ERROR(Config, "Could not write {}", name);
            return false;
        }
    }
    return true;
}

void RemoveSettingsFiles(const fs::path& root) {
    std::error_code ec;
    for (const auto& [name, contents] : ReadFiles(root)) {
        fs::remove(root / U8Path(name), ec);
    }
}

std::unique_ptr<CSimpleIniA> LoadIni(const std::string& text) {
    auto ini = std::make_unique<CSimpleIniA>();
    ini->SetUnicode(true);
    ini->SetSpaces(false);
    ini->LoadData(text);
    return ini;
}

std::string SaveIni(const CSimpleIniA& ini) {
    std::string text;
    ini.Save(text);
    return text;
}

std::vector<std::pair<std::string, std::string>> Entries(const CSimpleIniA& ini) {
    std::vector<std::pair<std::string, std::string>> entries;
    CSimpleIniA::TNamesDepend sections;
    ini.GetAllSections(sections);
    sections.sort(CSimpleIniA::Entry::LoadOrder());
    for (const auto& section : sections) {
        CSimpleIniA::TNamesDepend keys;
        ini.GetAllKeys(section.pItem, keys);
        keys.sort(CSimpleIniA::Entry::LoadOrder());
        for (const auto& key : keys) {
            entries.emplace_back(section.pItem, key.pItem);
        }
    }
    return entries;
}

std::vector<std::string> Components(std::string_view key) {
    std::vector<std::string> components;
    std::size_t start = 0;
    for (std::size_t end; (end = key.find('\\', start)) != std::string_view::npos;
         start = end + 1) {
        components.emplace_back(key.substr(start, end - start));
    }
    components.emplace_back(key.substr(start));
    return components;
}

// Tokens, passwords and API keys, with their \default and \use_global flags.
bool IsSecret(std::string_view key) {
    for (const auto& component : Components(key)) {
        const auto lower = Lower(component);
        for (const std::string_view word : {"token", "password", "api_key", "secret"}) {
            if (lower.find(word) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

bool RemoveSecrets(CSimpleIniA& ini) {
    bool removed = false;
    for (const auto& [section, key] : Entries(ini)) {
        if (IsSecret(key)) {
            removed |= ini.Delete(section.c_str(), key.c_str());
        }
    }
    return removed;
}

bool IsFlag(std::string_view key) {
    return key.ends_with("\\default") || key.ends_with("\\use_global");
}

// Values are written with '/' separators and quoted when they hold a special character
// (Config::AdjustOutputString).
std::string Unquote(std::string_view value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    return std::string(value);
}

std::string Quote(std::string value) {
    if (value.find_first_of("!#$%^&*|;'\",<>?`~=") != std::string::npos) {
        return '"' + value + '"';
    }
    return value;
}

bool IsAbsolutePath(std::string_view value) {
    if (value.size() >= 2 && (value[0] == '/' || value[0] == '\\')) {
        return value[1] != ' ';
    }
    return value.size() >= 3 && std::isalpha(static_cast<unsigned char>(value[0])) &&
           value[1] == ':' && (value[2] == '/' || value[2] == '\\');
}

struct Root {
    std::string path;
    bool case_insensitive;

    // What follows the root in the path ("" for the root itself), or nullopt outside it.
    std::optional<std::string> Rest(const std::string& value) const {
        if (path.empty() || value.size() < path.size()) {
            return std::nullopt;
        }
        const auto head = value.substr(0, path.size());
        if (case_insensitive ? Lower(head) != Lower(path) : head != path) {
            return std::nullopt;
        }
        if (value.size() > path.size() && value[path.size()] != '/') {
            return std::nullopt;
        }
        return value.substr(path.size());
    }
};

#ifdef _WIN32
constexpr bool HostCaseInsensitive = true;
#else
constexpr bool HostCaseInsensitive = false;
#endif

struct PathRules {
    // The source install's directories, longest first, each with this install's equivalent.
    std::vector<std::pair<Root, std::string>> moves;
    std::vector<Root> local;

    explicit PathRules(const Manifest& manifest) {
        using Common::FS::EdenPath;
        const bool windows = manifest.os == "Windows";
        const std::array<std::pair<std::string, EdenPath>, 3> dirs{{
            {manifest.data_dir, EdenPath::EdenDir},
            {manifest.config_dir, EdenPath::ConfigDir},
            {manifest.cache_dir, EdenPath::CacheDir},
        }};
        for (const auto& [source, dir] : dirs) {
            const auto here = Slashes(Common::FS::GetEdenPathString(dir));
            local.push_back({here, HostCaseInsensitive});
            if (IsAbsolutePath(source)) {
                moves.push_back({{Slashes(source), windows}, here});
            }
        }
        std::sort(moves.begin(), moves.end(), [](const auto& a, const auto& b) {
            return a.first.path.size() > b.first.path.size();
        });
    }

    std::optional<std::string> Move(const std::string& path) const {
        for (const auto& [source, here] : moves) {
            if (const auto rest = source.Rest(path)) {
                return here + *rest;
            }
        }
        return std::nullopt;
    }

    bool Keeps(const std::string& path) const {
        for (const auto& root : local) {
            if (root.Rest(path)) {
                return true;
            }
        }
        std::error_code ec;
        return fs::exists(U8Path(path), ec);
    }
};

// The element of a numbered config array (Config::BeginArray) the key belongs to: the array's key
// prefix, such as "gamedirs\\", and the element's 1-based index.
std::optional<std::pair<std::string, int>> ArrayElement(const CSimpleIniA& ini, const char* section,
                                                        std::string_view key) {
    const auto components = Components(key);
    for (std::size_t i = components.size() - 1; i-- > 0;) {
        const auto& index = components[i];
        if (index.empty() || !std::all_of(index.begin(), index.end(),
                                          [](unsigned char c) { return std::isdigit(c); })) {
            continue;
        }
        std::string prefix;
        for (std::size_t j = 0; j < i; ++j) {
            prefix.append(components[j]).push_back('\\');
        }
        if (ini.GetValue(section, (prefix + "size").c_str(), nullptr) != nullptr) {
            return std::make_pair(prefix, std::stoi(index));
        }
    }
    return std::nullopt;
}

// Removes an array element and moves the ones after it down, as if it was never written.
void RemoveArrayElement(CSimpleIniA& ini, const char* section, const std::string& prefix,
                        int index) {
    std::vector<std::pair<int, std::pair<std::string, std::string>>> later;
    for (const auto& [entry_section, key] : Entries(ini)) {
        if (entry_section != section || !key.starts_with(prefix)) {
            continue;
        }
        const auto rest = std::string_view(key).substr(prefix.size());
        const auto slash = rest.find('\\');
        if (slash == std::string_view::npos || slash == 0 ||
            !std::all_of(rest.begin(), rest.begin() + slash,
                         [](unsigned char c) { return std::isdigit(c); })) {
            continue;
        }
        const int element = std::stoi(std::string(rest.substr(0, slash)));
        if (element == index) {
            ini.Delete(section, key.c_str());
        } else if (element > index) {
            later.push_back({element, {key, std::string(rest.substr(slash))}});
        }
    }
    std::sort(later.begin(), later.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [element, names] : later) {
        const std::string value = ini.GetValue(section, names.first.c_str(), "");
        ini.Delete(section, names.first.c_str());
        ini.SetValue(section, (prefix + std::to_string(element - 1) + names.second).c_str(),
                     value.c_str());
    }
    const auto size_key = prefix + "size";
    const long size = ini.GetLongValue(section, size_key.c_str(), 0);
    ini.SetLongValue(section, size_key.c_str(), std::max(0L, size - 1));
}

void RemoveSetting(CSimpleIniA& ini, const char* section, const std::string& key) {
    for (const auto& [entry_section, entry_key] : Entries(ini)) {
        if (entry_section == section && (entry_key == key || entry_key.starts_with(key + "\\"))) {
            ini.Delete(section, entry_key.c_str());
        }
    }
}

// Moves the paths inside the source install's directories to this install's, and drops the paths
// this machine lacks. True when it changed the file.
bool MapPaths(CSimpleIniA& ini, const std::string& file, const PathRules& rules,
              const CSimpleIniA* local, ImportPlan& plan) {
    bool changed = false;
    for (const auto& [section, key] : Entries(ini)) {
        if (IsFlag(key)) {
            continue;
        }
        const auto value = Slashes(Unquote(ini.GetValue(section.c_str(), key.c_str(), "")));
        if (!IsAbsolutePath(value)) {
            continue;
        }
        if (auto moved = rules.Move(value); moved && *moved != value) {
            ini.SetValue(section.c_str(), key.c_str(), Quote(*moved).c_str());
            plan.moved.push_back({file, section + "/" + key, value, *moved});
            changed = true;
        }
    }
    // Each removal can renumber an array, so look again from the start after every one.
    for (bool again = true; again;) {
        again = false;
        for (const auto& [section, key] : Entries(ini)) {
            if (IsFlag(key)) {
                continue;
            }
            const auto value = Slashes(Unquote(ini.GetValue(section.c_str(), key.c_str(), "")));
            if (!IsAbsolutePath(value) || rules.Keeps(value)) {
                continue;
            }
            PathChange change{file, section + "/" + key, value, {}};
            if (const auto element = ArrayElement(ini, section.c_str(), key)) {
                RemoveArrayElement(ini, section.c_str(), element->first, element->second);
            } else {
                RemoveSetting(ini, section.c_str(), key);
                // A folder this install already uses, such as its own NAND, stays.
                const char* here =
                    local ? local->GetValue(section.c_str(), key.c_str(), nullptr) : nullptr;
                if (here != nullptr) {
                    change.to = Slashes(Unquote(here));
                    for (const auto& [local_section, local_key] : Entries(*local)) {
                        if (local_section == section &&
                            (local_key == key || local_key.starts_with(key + "\\"))) {
                            ini.SetValue(section.c_str(), local_key.c_str(),
                                         local->GetValue(section.c_str(), local_key.c_str(), ""));
                        }
                    }
                }
            }
            plan.dropped.push_back(std::move(change));
            changed = again = true;
            break;
        }
    }
    return changed;
}

std::string Now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    std::array<char, 32> text{};
    const auto length = std::strftime(text.data(), text.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(text.data(), length);
}

} // namespace

Bundle Collect() {
    using Common::FS::EdenPath;
    Bundle bundle;
    bundle.manifest.build = Common::g_build_fullname;
    while (!bundle.manifest.build.empty() && bundle.manifest.build.back() == ' ') {
        bundle.manifest.build.pop_back();
    }
    bundle.manifest.revision = Common::g_scm_rev;
    bundle.manifest.os = ThisOs;
    bundle.manifest.created = Now();
    bundle.manifest.data_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::EdenDir));
    bundle.manifest.config_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::ConfigDir));
    bundle.manifest.cache_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::CacheDir));
    bundle.files = ReadFiles(ConfigDir());
    for (auto& [name, contents] : bundle.files) {
        if (IsIni(name)) {
            auto ini = LoadIni(contents);
            if (RemoveSecrets(*ini)) {
                contents = SaveIni(*ini);
            }
        }
    }
    return bundle;
}

Files Pack(const Bundle& bundle) {
    const auto& manifest = bundle.manifest;
    CSimpleIniA ini;
    ini.SetUnicode(true);
    ini.SetSpaces(false);
    ini.SetLongValue("Lichii", "format_version", manifest.format_version);
    ini.SetValue("Lichii", "build", manifest.build.c_str());
    ini.SetValue("Lichii", "revision", manifest.revision.c_str());
    ini.SetValue("Lichii", "os", manifest.os.c_str());
    ini.SetValue("Lichii", "created", manifest.created.c_str());
    ini.SetValue("Paths", "data_dir", manifest.data_dir.c_str());
    ini.SetValue("Paths", "config_dir", manifest.config_dir.c_str());
    ini.SetValue("Paths", "cache_dir", manifest.cache_dir.c_str());
    Files entries = bundle.files;
    entries[ManifestFile] = SaveIni(ini);
    return entries;
}

Opened Unpack(const Files& entries) {
    Opened opened;
    const auto found = entries.find(ManifestFile);
    if (found == entries.end()) {
        opened.error = OpenError::NotSettingsFile;
        return opened;
    }
    const auto ini = LoadIni(found->second);
    auto& manifest = opened.manifest;
    manifest.format_version = static_cast<int>(ini->GetLongValue("Lichii", "format_version", 0));
    manifest.build = ini->GetValue("Lichii", "build", "");
    manifest.revision = ini->GetValue("Lichii", "revision", "");
    manifest.os = ini->GetValue("Lichii", "os", "");
    manifest.created = ini->GetValue("Lichii", "created", "");
    manifest.data_dir = ini->GetValue("Paths", "data_dir", "");
    manifest.config_dir = ini->GetValue("Paths", "config_dir", "");
    manifest.cache_dir = ini->GetValue("Paths", "cache_dir", "");
    if (manifest.format_version <= 0) {
        opened.error = OpenError::NotSettingsFile;
        return opened;
    }
    if (manifest.format_version > FormatVersion) {
        opened.error = OpenError::NewerFormat;
        return opened;
    }
    Bundle bundle{manifest, {}};
    for (const auto& [name, contents] : entries) {
        if (IsSettingsFile(name)) {
            bundle.files.emplace(name, contents);
        }
    }
    opened.bundle = std::move(bundle);
    return opened;
}

ImportPlan Plan(const Bundle& bundle) {
    ImportPlan plan;
    const PathRules rules{bundle.manifest};
    const auto config_dir = ConfigDir();
    const auto here = LoadIni(ReadFile(config_dir / GlobalFile).value_or(std::string{}));
    for (const auto& [name, contents] : bundle.files) {
        std::string written = contents;
        if (IsIni(name)) {
            auto ini = LoadIni(contents);
            const bool global = name == GlobalFile;
            bool changed = MapPaths(*ini, name, rules, global ? here.get() : nullptr, plan);
            if (global) {
                changed |= RemoveSecrets(*ini);
                for (const auto& [section, key] : Entries(*here)) {
                    if (IsSecret(key)) {
                        ini->SetValue(section.c_str(), key.c_str(),
                                      here->GetValue(section.c_str(), key.c_str(), ""));
                        changed = true;
                    }
                }
            }
            if (changed) {
                written = SaveIni(*ini);
            }
        }
        std::error_code ec;
        if (name == GlobalFile) {
            plan.global = true;
        } else if (name == SwitchesFile) {
            plan.switches = true;
        } else if (name.starts_with("custom/")) {
            ++plan.games;
            plan.games_replaced += fs::exists(config_dir / U8Path(name), ec) ? 1 : 0;
        } else {
            ++plan.input_profiles;
        }
        plan.files.emplace(name, std::move(written));
    }
    return plan;
}

bool Apply(const ImportPlan& plan) {
    const auto config_dir = ConfigDir();
    const auto backup = config_dir / BackupDir;
    auto staging = backup;
    staging += ".tmp";
    std::error_code ec;
    fs::remove_all(staging, ec);
    if (!fs::create_directories(staging, ec) || !WriteFiles(staging, ReadFiles(config_dir))) {
        LOG_ERROR(Config, "Could not keep a copy of the current settings; nothing was imported");
        fs::remove_all(staging, ec);
        return false;
    }
    fs::remove_all(backup, ec);
    fs::rename(staging, backup, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not keep a copy of the current settings; nothing was imported");
        fs::remove_all(staging, ec);
        return false;
    }
    if (!WriteFiles(config_dir, plan.files)) {
        RestoreBackup();
        return false;
    }
    LOG_INFO(Config, "Imported {} settings files; the previous ones are in {}", plan.files.size(),
             Common::FS::PathToUTF8String(backup));
    return true;
}

bool HasBackup() {
    std::error_code ec;
    return fs::is_directory(ConfigDir() / BackupDir, ec);
}

bool RestoreBackup() {
    if (!HasBackup()) {
        return false;
    }
    const auto config_dir = ConfigDir();
    const auto backup = config_dir / BackupDir;
    const auto files = ReadFiles(backup);
    RemoveSettingsFiles(config_dir);
    if (!WriteFiles(config_dir, files)) {
        return false;
    }
    std::error_code ec;
    fs::remove_all(backup, ec);
    LOG_INFO(Config, "Restored the {} settings files from before the import", files.size());
    return true;
}

} // namespace FrontendCommon::SettingsTransfer
