// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <future>
#include <memory>

#include <QObject>
#include <QString>
#include <QThreadPool>

#include "qt_common/util/save_backups.h"

/// Backs up saves around each game, and runs the work of the Saves page in the background.
class SaveManager final : public QObject {
    Q_OBJECT

public:
    explicit SaveManager(QObject* parent);
    ~SaveManager() override;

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

signals:
    void PlayBackupFinished(const QtCommon::SaveBackups::PlayReport& report, bool before);
    void VersionsChanged();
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
};
