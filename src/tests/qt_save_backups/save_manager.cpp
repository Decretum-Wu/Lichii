// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <fstream>
#include <thread>

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "lichii/save_manager.h"

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
namespace Backups = QtCommon::SaveBackups;

class SaveManagerTest final : public QObject {
    Q_OBJECT

private slots:
    void cancelReachesEveryEndedSession() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root);
        fs::create_directories(root / "nand");
        Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, root / "nand");
        std::atomic_int waiting{0};
        std::atomic_bool release{false};
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "wrote the backup") {
                ++waiting;
                while (!release) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        });

        // Runs once the manager has waited for its workers.
        SCOPE_EXIT {
            Files::SetStepHookForTest({});
        };
        SaveManager manager{nullptr};
        SCOPE_EXIT {
            release = true;
        };
        int cancelled = 0;
        connect(&manager, &SaveManager::PlayBackupFinished, this,
                [&cancelled](const Backups::PlayReport& report, bool) {
                    for (const auto& [save, error] : report.failed) {
                        cancelled += error.code == Backups::ErrorCode::Cancelled;
                    }
                });
        QSignalSpy idle(&manager, &SaveManager::Idle);
        constexpr std::array<u64, 2> titles{0x0400F2C0115B6000, 0x0100000000010000};
        for (std::size_t i = 0; i < titles.size(); ++i) {
            QCOMPARE(manager.BeginPlay(titles[i]), QString{});
            QVERIFY(manager.Session()->WaitForCopy(std::chrono::seconds(30)));
            const auto save =
                Files::FindSave(root / "nand", {titles[i], "00112233445566778899AABBCCDDEEFF"});
            fs::create_directories(save);
            std::ofstream(save / "a.sav") << "progress";
            manager.EndPlay();
            QTRY_COMPARE(waiting.load(), static_cast<int>(i) + 1);
        }
        manager.Cancel();
        release = true;
        QVERIFY(idle.wait(30'000));
        QCOMPARE(cancelled, 2);
    }

    void otherGameDoesNotStopABackup() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root);
        fs::create_directories(root / "nand");
        Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, root / "nand");
        std::atomic_bool copying{false};
        std::atomic_bool release{false};
        // Runs once the manager has waited for its workers.
        SCOPE_EXIT {
            Files::SetStepHookForTest({});
        };
        SaveManager manager{nullptr};
        SCOPE_EXIT {
            release = true;
        };
        std::size_t made = 0;
        connect(&manager, &SaveManager::PlayBackupFinished, this,
                [&made](const Backups::PlayReport& report, bool) { made += report.made.size(); });
        QSignalSpy idle(&manager, &SaveManager::Idle);

        constexpr u64 first = 0x0400F2C0115B6000;
        QCOMPARE(manager.BeginPlay(first), QString{});
        QVERIFY(manager.Session()->WaitForCopy(std::chrono::seconds(30)));
        const auto save =
            Files::FindSave(root / "nand", {first, "00112233445566778899AABBCCDDEEFF"});
        fs::create_directories(save);
        std::ofstream(save / "a.sav") << "progress";
        Files::SetStepHookForTest([&](std::string_view step) {
            while (step == "copied" && !release) {
                copying = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        manager.EndPlay();
        QTRY_VERIFY(copying.load());

        const auto start = std::chrono::steady_clock::now();
        QCOMPARE(manager.BeginPlay(0x0100000000010000), QString{});
        QVERIFY(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
        release = true;
        QVERIFY(idle.wait(30'000));
        QCOMPARE(made, std::size_t{1});
        manager.AbortPlay();
    }
};

QTEST_GUILESS_MAIN(SaveManagerTest)

#include "save_manager.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
