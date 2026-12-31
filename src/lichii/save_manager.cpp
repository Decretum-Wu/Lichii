// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fmt/format.h>

#include <QDir>
#include <QPointer>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "frontend_common/data_manager.h"
#include "lichii/save_manager.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/game.h"

namespace fs = std::filesystem;
namespace Backups = QtCommon::SaveBackups;
namespace Files = FrontendCommon::SaveFiles;

namespace {

SaveManager* instance = nullptr;

QString PathText(const fs::path& path) {
    auto text = QString::fromStdString(Common::FS::PathToUTF8String(path));
    if (text.startsWith(QStringLiteral("\\\\?\\"))) {
        text.remove(0, 4);
    }
    return QDir::toNativeSeparators(text);
}

QString SizeText(u64 bytes) {
    return QString::fromStdString(FrontendCommon::DataManager::ReadableBytesSize(bytes));
}

} // namespace

SaveManager::SaveManager(QObject* parent) : QObject(parent) {
    instance = this;
    pool.setMaxThreadCount(4);
}

SaveManager::~SaveManager() {
    session.reset();
    pool.waitForDone();
    instance = nullptr;
}

SaveManager* SaveManager::Instance() {
    return instance;
}

fs::path SaveManager::DefaultBackupFolder() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_backups";
}

Backups::Folders SaveManager::Folders() {
    const auto& chosen = UISettings::values.save_backup_folder.GetValue();
    Backups::Folders folders{Files::StateFolder(), Files::FromUtf8(chosen)};
    if (chosen.empty()) {
        folders.backups = DefaultBackupFolder();
        void(Common::FS::CreateDirs(folders.backups));
    }
    return folders;
}

std::size_t SaveManager::VersionsToKeep() {
    return std::max(UISettings::values.save_backups_kept.GetValue(), 1U);
}

QString SaveManager::Explain(const Backups::Error& error) {
    using enum Backups::ErrorCode;
    switch (error.code) {
    case None:
        return {};
    case GameRunning:
        return tr(
            "The game is running, so its save can change at any moment. Stop the game first.");
    case Busy:
        return tr("Another Lichii window is working on this save. Try again when it is done.");
    case SaveFolderMissing:
        return tr("%1 can't be found. Is a drive unplugged?").arg(PathText(error.path));
    case BackupFolderMissing:
        return tr("The backup folder %1 can't be found. Is a drive unplugged?")
            .arg(PathText(error.path));
    case NoRoom:
        return tr("There is no room for a backup. It needs %1 and the drive has %2 left.")
            .arg(SizeText(error.first), SizeText(error.second));
    case ReadFailed:
        return tr("%1 can't be read.").arg(PathText(error.path));
    case WriteFailed:
        return tr("%1 can't be written.").arg(PathText(error.path));
    case SaveChanged:
        return tr("Another program changed the save meanwhile. Close it and try again.");
    case SaveInUse:
        return tr("Another program has the save open. Close it and try again.");
    case Unsupported:
        return tr("The save has a link or a file name that Lichii can't back up: %1")
            .arg(PathText(error.path));
    case Damaged:
        return error.second == 0 ? tr("The backup can't be read back.")
                                 : tr("%1 of %2 files in the backup changed since Lichii made it.")
                                       .arg(error.first)
                                       .arg(error.second);
    case NoSuchVersion:
        return tr("This backup is gone.");
    case LastCopy:
        return tr("This is the only copy of this save.");
    case Unfinished:
        return tr("An earlier restore stopped halfway, and Lichii can't put the save back yet: %1")
            .arg(PathText(error.path));
    case Cancelled:
        return tr("The backup took too long.");
    }
    return {};
}

void SaveManager::Start() {
    for (const u64 title_id : Files::Repair(Files::StateFolder())) {
        LOG_ERROR(Frontend, "The save of {:016X} is still not in its place", title_id);
    }
    Run([folders = Folders()] { Backups::CleanUp(folders); }, {});
}

QString SaveManager::BeginPlay(u64 title_id) {
    // The same game can start again while its last save is still copied. Other games don't wait.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (const auto& ended : ended_sessions) {
        const auto last = ended.session.lock();
        if (last && last->Includes(title_id) &&
            ended.copied.wait_until(until) != std::future_status::ready) {
            last->Cancel();
        }
    }
    std::unique_ptr<Backups::PlaySession> next;
    const auto error = Backups::PlaySession::Begin(
        {
            .folders = Folders(),
            .save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir),
            .title_id = title_id,
            .back_up = UISettings::values.save_backups.GetValue(),
            .keep = VersionsToKeep(),
            .before =
                [this](Backups::PlayReport report) {
                    QMetaObject::invokeMethod(
                        this,
                        [this, report = std::move(report)]() mutable {
                            Report(std::move(report), true);
                        },
                        Qt::QueuedConnection);
                },
        },
        std::chrono::seconds(10), next);
    if (error) {
        LOG_ERROR(Frontend, "The saves of {:016X} are not ready: {}", title_id,
                  static_cast<int>(error.code));
        return Explain(error);
    }
    session = std::move(next);
    emit Changed();
    return {};
}

void SaveManager::EndPlay() {
    if (!session) {
        return;
    }
    auto ended = std::exchange(session, nullptr);
    std::erase_if(ended_sessions, [](const auto& old) { return old.session.expired(); });
    const auto copied = std::make_shared<std::promise<void>>();
    ended_sessions.push_back({ended, copied->get_future().share()});
    const auto report = std::make_shared<Backups::PlayReport>();
    Run(
        [ended = std::move(ended), copied, report]() mutable {
            bool told = false;
            *report = ended->Finish([&] {
                copied->set_value();
                told = true;
            });
            if (!told) {
                copied->set_value();
            }
            ended.reset();
        },
        [this, report] {
            Report(std::move(*report), false);
            emit Changed();
        });
}

void SaveManager::AbortPlay() {
    session.reset();
}

void SaveManager::Cancel() {
    for (const auto& ended : ended_sessions) {
        if (const auto pending = ended.session.lock()) {
            pending->Cancel();
        }
    }
}

bool SaveManager::IsPlaying(std::optional<u64> title_id) const {
    return session && (!title_id || session->Includes(*title_id));
}

SaveManager::Game SaveManager::FindGame(u64 title_id) const {
    if (find_in_library) {
        if (auto game = find_in_library(title_id)) {
            return *std::move(game);
        }
    }
    const auto [entry, added] = others.try_emplace(title_id);
    auto& game = entry->second;
    if (added) {
        game.console = title_id >> 56 == 4 ? tr("Switch 2") : tr("Switch 1");
        const auto artwork = QtCommon::Game::ReadCustomArtwork(title_id);
        game.icon.loadFromData(artwork.data(), static_cast<uint>(artwork.size()));
        auto& name = game.name;
        name = QString::fromStdString(QtCommon::Game::ReadCustomTitle(title_id));
        if (name.isEmpty()) {
            const FileSys::PatchManager patch{title_id, QtCommon::system->GetFileSystemController(),
                                              QtCommon::system->GetContentProvider()};
            if (const auto control = patch.GetControlMetadata().first) {
                name = QString::fromStdString(control->GetApplicationName());
            }
        }
        if (name.isEmpty()) {
            name =
                tr("Unknown game %1").arg(QString::fromStdString(fmt::format("{:016X}", title_id)));
        }
    }
    return game;
}

void SaveManager::SetBackupFolder(const fs::path& folder) {
    std::error_code ec;
    UISettings::values.save_backup_folder = fs::equivalent(folder, DefaultBackupFolder(), ec)
                                                ? std::string{}
                                                : Common::FS::PathToUTF8String(folder);
    if (store_settings) {
        store_settings();
    }
}

void SaveManager::Run(std::function<void()> work, std::function<void()> done) {
    ++tasks;
    pool.start([this, work = std::move(work), done = std::move(done)]() mutable {
        work();
        work = {};
        QMetaObject::invokeMethod(
            this,
            [this, done = std::move(done)] {
                --tasks;
                if (done) {
                    done();
                }
                if (tasks == 0) {
                    emit Idle();
                }
            },
            Qt::QueuedConnection);
    });
}

void SaveManager::Report(Backups::PlayReport report, bool before) {
    for (const auto& [save, error] : report.failed) {
        LOG_ERROR(Frontend, "Save backup of {:016X} {} the game failed: {} '{}'", save.key.title_id,
                  before ? "before" : "after", static_cast<int>(error.code),
                  Common::FS::PathToUTF8String(error.path));
    }
    emit PlayBackupFinished(report, before);
    if (before && !report.made.empty()) {
        emit Changed();
    }
}
