// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>

#include <QObject>
#include <QPixmap>
#include <QString>
#include <QThreadPool>

#include "qt_common/util/save_backups.h"

/// Backs up saves around each game, and runs the work of the Saves page in the background.
class SaveManager final : public QObject {
    Q_OBJECT

public:
    explicit SaveManager(QObject* parent);
    ~SaveManager() override;

    struct Game {
        QString name;
        /// "Switch 1" or "Switch 2"
        QString console;
        QPixmap icon;
        bool in_library = false;
    };

    static SaveManager* Instance();
    static QtCommon::SaveBackups::Folders Folders();
    static std::filesystem::path DefaultBackupFolder();
    static std::size_t VersionsToKeep();
    /// What went wrong, that the save is safe where that is so, and what to do.
    static QString Explain(const QtCommon::SaveBackups::Error& error);

    /// Finishes what a crash left halfway. Call this once, after the settings are read.
    void Start();

    /// Call this before the game loads. Returns why the game can't start, or an empty text.
    QString BeginPlay(u64 title_id);
    /// Null if no game runs.
    std::shared_ptr<QtCommon::SaveBackups::PlaySession> Session() const {
        return session;
    }
    /// Call this once the game has closed its files.
    void EndPlay();
    /// The game did not start.
    void AbortPlay();

    /// Runs on another thread. Lichii doesn't close before it is done.
    void Run(std::function<void()> work, std::function<void()> done);
    bool IsBusy() const {
        return tasks != 0;
    }
    /// Gives up automatic backups that still run.
    void Cancel();

    /// Whether a game runs whose save this is, or any game without a title.
    bool IsPlaying(std::optional<u64> title_id = {}) const;
    /// Also knows games that are no longer in the library.
    Game FindGame(u64 title_id) const;
    /// Uses another folder from now on, and remembers it at once.
    void SetBackupFolder(const std::filesystem::path& folder);

    std::function<std::optional<Game>(u64 title_id)> find_in_library;
    std::function<void()> store_settings;

signals:
    void PlayBackupFinished(const QtCommon::SaveBackups::PlayReport& report, bool before);
    /// A save, its versions or the game that holds it changed.
    void Changed();
    void Idle();

private:
    void Report(QtCommon::SaveBackups::PlayReport report, bool before);

    std::shared_ptr<QtCommon::SaveBackups::PlaySession> session;
    /// Their backups may still run.
    struct EndedSession {
        std::weak_ptr<QtCommon::SaveBackups::PlaySession> session;
        /// Ready once its games can start again.
        std::shared_future<void> copied;
    };
    std::vector<EndedSession> ended_sessions;
    QThreadPool pool;
    int tasks = 0;
    /// The games that are not in the library.
    mutable std::map<u64, Game> others;
};
