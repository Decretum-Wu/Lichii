// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A cold scan adds each game's row, and its path for HOME, as soon as it is read, and says the
// content provider is complete before the last row, so a game can start while the rest are read.

#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>

#include <fmt/format.h>
#include <zstd.h>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "frontend_common/play_time_manager.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"
#include "qt_common/game_list/model.h"
#include "qt_common/game_list/scan_wait.h"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif

namespace {

using namespace FileSys;
using Files = std::vector<std::pair<std::string, std::vector<u8>>>;

void Check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        std::cerr << "Game-list worker regression failed at line " << location.line() << '\n';
        std::exit(1);
    }
}

template <typename T>
void Put(std::vector<u8>& out, std::size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

std::vector<u8> MakePfs0(const Files& files) {
    std::string strtab;
    for (const auto& file : files) {
        strtab += file.first;
        strtab += '\0';
    }
    std::vector<u8> out;
    Put(out, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(out, 4, static_cast<u32>(files.size()));
    Put(out, 8, static_cast<u32>(strtab.size()));
    out.resize(0x10 + files.size() * 0x18);
    u64 offset = 0;
    u32 name = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x10 + i * 0x18 + 8, static_cast<u64>(files[i].second.size()));
        Put(out, 0x10 + i * 0x18 + 0x10, name);
        offset += files[i].second.size();
        name += static_cast<u32>(files[i].first.size() + 1);
    }
    out.insert(out.end(), strtab.begin(), strtab.end());
    for (const auto& file : files) {
        out.insert(out.end(), file.second.begin(), file.second.end());
    }
    return out;
}

// A decrypted NCA, which opens without keys, with one PartitionFs section.
std::vector<u8> MakeNca(u64 title_id, NcaHeader::ContentType type, const std::vector<u8>& pfs) {
    std::vector<u8> bytes(0xC00);
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = title_id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((pfs.size() + 0x1FF) / 0x200);
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    Put(bytes, 0, header);
    Put(bytes, sizeof(header), fs);
    bytes.insert(bytes.end(), pfs.begin(), pfs.end());
    bytes.resize(std::size_t{header.fs_info[0].end_sector} * 0x200);
    return bytes;
}

// The NCA as a solid NCZ: the header as is, then one zstd frame of the rest.
std::vector<u8> MakeSolidNcz(const std::vector<u8>& nca) {
    constexpr std::size_t Header = 0x4000;
    std::vector<u8> out(nca.begin(), nca.begin() + Header);
    const std::array<u8, 8> magic{'N', 'C', 'Z', 'S', 'E', 'C', 'T', 'N'};
    out.insert(out.end(), magic.begin(), magic.end());
    Put(out, out.size(), u64{1});
    Put(out, out.size(), u64{Header});
    Put(out, out.size(), static_cast<u64>(nca.size() - Header));
    Put(out, out.size(), u64{1});
    out.resize(out.size() + 0x28);
    std::vector<u8> frame(ZSTD_compressBound(nca.size() - Header));
    const auto size =
        ZSTD_compress(frame.data(), frame.size(), nca.data() + Header, nca.size() - Header, 3);
    Check(!ZSTD_isError(size));
    out.insert(out.end(), frame.begin(), frame.begin() + size);
    return out;
}

std::vector<u8> MakeGame(u64 title_id, u8 id, bool solid) {
    CNMTHeader header{};
    header.title_id = title_id;
    header.type = TitleType::Application;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 1;
    ContentRecord record{};
    record.nca_id.fill(id);
    record.type = ContentRecordType::Program;
    const CNMT cnmt{header, {}, {record}, {}};
    std::vector<u8> main(0x8000);
    for (std::size_t i = 0; i < main.size(); ++i) {
        main[i] = static_cast<u8>(i * 31 + id);
    }
    const auto program = MakeNca(title_id, NcaHeader::ContentType::Program,
                                 MakePfs0({{"main", main}, {"main.npdm", std::vector<u8>(0x400, 1)}}));
    const std::string program_name = fmt::format("{:02x}", id);
    std::string program_file;
    for (int i = 0; i < 16; ++i) {
        program_file += program_name;
    }
    return MakePfs0({
        {"meta.cnmt.nca", MakeNca(title_id, NcaHeader::ContentType::Meta,
                                  MakePfs0({{"title.cnmt", cnmt.Serialize()}}))},
        {program_file + (solid ? ".ncz" : ".nca"), solid ? MakeSolidNcz(program) : program},
    });
}

int CountGames(const QStandardItem* parent) {
    int games = 0;
    for (int row = 0; row < parent->rowCount(); ++row) {
        const auto* item = parent->child(row);
        if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
            GameListItemType::Game) {
            ++games;
        } else if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
                   GameListItemType::CustomDir) {
            games += CountGames(item);
        }
    }
    return games;
}

void WriteBytes(const QString& path, const std::vector<u8>& bytes) {
    QFile file{path};
    Check(file.open(QIODevice::WriteOnly));
    Check(file.write(reinterpret_cast<const char*>(bytes.data()), qint64(bytes.size())) ==
          qint64(bytes.size()));
}

void CheckNonBootableNcaFoldersHidden(const QString& root) {
    const QString library = root + QStringLiteral("/nca_folders");
    const QString updates_dir = library + QStringLiteral("/switch1_updates");
    const QString dlc_dir = library + QStringLiteral("/switch1_dlc");
    const QString fw_dir = library + QStringLiteral("/firmware");
    const QString base_dir = library + QStringLiteral("/standalone_base");
    for (const auto& dir : {updates_dir, dlc_dir, fw_dir, base_dir}) {
        Check(QDir{}.mkpath(dir));
    }

    constexpr u64 Base = 0x0100152000022000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    constexpr u64 SysModule = 0x0100000000000001ULL;
    constexpr u64 QLaunch = 0x0100000000001000ULL;

    const auto exefs = MakePfs0({{"main", std::vector<u8>(0x200, 1)},
                                 {"main.npdm", std::vector<u8>(0x400, 1)}});
    const auto data_pfs = MakePfs0({{"data.bin", std::vector<u8>(0x100, 2)}});

    // Switch 1 exe-only update Program NCA (no BKTR section) + BKTR update + Meta + Control.
    WriteBytes(updates_dir + QStringLiteral("/exe_update.nca"),
               MakeNca(Update, NcaHeader::ContentType::Program, exefs));
    auto bktr = MakeNca(Update, NcaHeader::ContentType::Program, exefs);
    NcaFsHeader fs{};
    std::memcpy(&fs, bktr.data() + sizeof(NcaHeader), sizeof(fs));
    fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    Put(bktr, sizeof(NcaHeader), fs);
    WriteBytes(updates_dir + QStringLiteral("/bktr_update.nca"), bktr);
    WriteBytes(updates_dir + QStringLiteral("/update.cnmt.nca"),
               MakeNca(Update, NcaHeader::ContentType::Meta, data_pfs));
    WriteBytes(updates_dir + QStringLiteral("/control.nca"),
               MakeNca(Base, NcaHeader::ContentType::Control, data_pfs));

    // Switch 1 DLC PublicData + Data + Meta + Manual NCAs.
    WriteBytes(dlc_dir + QStringLiteral("/dlc_public.nca"),
               MakeNca(Dlc, NcaHeader::ContentType::PublicData, data_pfs));
    WriteBytes(dlc_dir + QStringLiteral("/dlc_data.nca"),
               MakeNca(Dlc, NcaHeader::ContentType::Data, data_pfs));
    WriteBytes(dlc_dir + QStringLiteral("/dlc.cnmt.nca"),
               MakeNca(Dlc, NcaHeader::ContentType::Meta, data_pfs));
    WriteBytes(dlc_dir + QStringLiteral("/manual.nca"),
               MakeNca(Base, NcaHeader::ContentType::Manual, data_pfs));

    // Firmware system program NCAs + Program NCA without ExeFS + corrupt NCA.
    WriteBytes(fw_dir + QStringLiteral("/sysmodule.nca"),
               MakeNca(SysModule, NcaHeader::ContentType::Program, exefs));
    WriteBytes(fw_dir + QStringLiteral("/qlaunch.nca"),
               MakeNca(QLaunch, NcaHeader::ContentType::Program, exefs));
    WriteBytes(fw_dir + QStringLiteral("/no_exefs.nca"),
               MakeNca(Base, NcaHeader::ContentType::Program, data_pfs));
    WriteBytes(fw_dir + QStringLiteral("/corrupt.nca"), std::vector<u8>(0xC00, 0xA5));

    // One valid standalone base Application Program NCA.
    WriteBytes(base_dir + QStringLiteral("/valid_base_game.nca"),
               MakeNca(Base, NcaHeader::ContentType::Program, exefs));

    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};

    QEventLoop loop;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, &loop, &QEventLoop::quit);
    QTimer::singleShot(60000, &loop, [&loop] { loop.exit(1); });
    QVector<UISettings::GameDir> dirs{{.path = library.toStdString(), .deep_scan = true}};
    model.PopulateAsync(dirs);
    Check(loop.exec() == 0);

    // Only the single valid standalone base Application Program NCA should be listed.
    Check(CountGames(model.invisibleRootItem()) == 1);
    const QStandardItem* folder = nullptr;
    for (int row = 0; row < model.invisibleRootItem()->rowCount(); ++row) {
        const auto* item = model.invisibleRootItem()->child(row);
        if (item->data(GameListItem::TypeRole).value<GameListItemType>() ==
            GameListItemType::CustomDir) {
            folder = item;
            break;
        }
    }
    Check(folder != nullptr && folder->rowCount() == 1);
    const auto* game = folder->child(0);
    Check(game != nullptr);
    Check(game->data(GameListItemPath::ProgramIdRole).toULongLong() == Base);
    Check(game->data(GameListItemPath::TitleRole).toString() == QStringLiteral("valid_base_game"));

    // Non-base NCAs must not be registered as Application entries in ManualContentProvider.
    Check(provider.HasEntry(Base, ContentRecordType::Program));
    Check(!provider.HasEntry(Update, ContentRecordType::Program));
    Check(!provider.HasEntry(SysModule, ContentRecordType::Program));
    Check(!provider.HasEntry(QLaunch, ContentRecordType::Program));
}

bool SpinUntil(const std::function<bool()>& done, int timeout_ms) {
    QElapsedTimer clock;
    clock.start();
    while (!done()) {
        if (clock.elapsed() >= timeout_ms) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    return true;
}

// A stop inside a container's entry loop keeps the rest of that container out of the provider, so a
// scan that is stopping cannot change the content a running game reads.
void CheckStoppedContainerAddsNoEntries(const QString& games) {
    const QString path = games + QStringLiteral("/game0.nsp");

    auto vfs = std::make_shared<RealVfsFilesystem>();
    const auto open = [&] {
        auto file = vfs->OpenFile(path.toStdString(), FileSys::OpenMode::Read);
        Check(file != nullptr);
        return file;
    };

    ManualContentProvider all;
    Check(all.AddEntriesFromContainer(open()));
    Check(all.ListEntriesFilter(std::nullopt, std::nullopt, std::nullopt).size() == 2);

    int checks = 0;
    ManualContentProvider stopped;
    Check(stopped.AddEntriesFromContainer(open(), false, std::nullopt, nullptr,
                                          [&] { return ++checks > 1; }));
    Check(stopped.ListEntriesFilter(std::nullopt, std::nullopt, std::nullopt).size() == 1);
}

// A scan stopped before its end clears IsVerifying() without emitting PopulatingCompleted, so a
// launch parked on the scan cannot wait for that signal alone.
void CheckStoppedScanReportsNoCompletion(const QString& games) {
    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};

    int completions = 0;
    bool started = false;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, [&] { ++completions; });
    // The first scan of an empty model announces itself after the worker starts, so stopping it
    // here never races the scan.
    QObject::connect(&model, &GameListModel::PopulatingStarted, [&] {
        started = true;
        model.SetScanEnabled(false);
    });

    QVector<UISettings::GameDir> dirs{{.path = games.toStdString(), .deep_scan = false}};
    model.PopulateAsync(dirs);
    Check(started);
    Check(!model.IsVerifying());
    for (int i = 0; i < 20; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    Check(completions == 0);
}

// A stop requested while one is already pending queues behind it and both callbacks run once, after
// the worker has returned; a callback whose context died in the meantime is dropped, and no launch
// can start a scan beside the stopped one.
void CheckStopScanThenCallbacks(const QString& games) {
    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};
    QVector<UISettings::GameDir> dirs{{.path = games.toStdString(), .deep_scan = false}};

    int starts = 0;
    QList<QString> ran;
    QMetaObject::Connection start;
    start = QObject::connect(&model, &GameListModel::PopulatingStarted, [&] {
        if (std::exchange(starts, starts + 1) != 0) {
            return;
        }
        QObject::disconnect(start);
        // A caller that goes away before the scan returns is not called back.
        auto* gone = new QObject;
        model.StopWorkerThen(gone, [&] { ran.append(QStringLiteral("gone")); });
        delete gone;
        model.StopWorkerThen(&model, [&] { ran.append(QStringLiteral("first")); });
        model.StopWorkerThen(&model, [&] { ran.append(QStringLiteral("second")); });
        // A launch cannot start another scan beside the stopped one.
        model.PopulateAsync(dirs);
    });
    model.PopulateAsync(dirs);
    Check(starts == 1);
    Check(SpinUntil([&] { return ran.size() >= 2; }, 60000));
    Check(ran == QList<QString>{QStringLiteral("first"), QStringLiteral("second")});
    Check(starts == 1);
    Check(!model.IsVerifying());

    int completions = 0;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, [&] { ++completions; });
    model.SetScanEnabled(true);
    model.PopulateAsync(dirs);
    Check(SpinUntil([&] { return completions != 0; }, 60000));
    Check(QThreadPool::globalInstance()->waitForDone(60000));
}

// The wait a launch parks on resumes on its own when the scan state clears without a completion,
// resumes at once on the completion, and boots at the deadline when the scan never reports.
void CheckScanWait() {
    bool busy = true;
    int resumes = 0;
    bool stalled = false;
    GameListScanWait wait{[&] { return busy; },
                          [&](bool timed_out) {
                              ++resumes;
                              stalled = timed_out;
                          },
                          std::chrono::milliseconds{5}};
    const auto wait_for_resume = [&](int expected) {
        return SpinUntil([&] { return resumes == expected; }, 5000);
    };

    // A scan that is stopped instead of finished reports no completion, and the state clears.
    wait.Start(std::chrono::milliseconds{5000});
    Check(!resumes);
    busy = false;
    Check(wait_for_resume(1));
    Check(!stalled);

    // The scan's completion wakes the wait without a tick.
    wait.Start(std::chrono::milliseconds{5000});
    wait.Poll();
    Check(wait_for_resume(2));
    Check(!stalled);

    // A scan that never returns cannot hold the launch past the deadline, and it boots once.
    busy = true;
    wait.Start(std::chrono::milliseconds{40});
    Check(wait_for_resume(3));
    Check(stalled);
    wait.Poll();
    Check(!SpinUntil([&] { return resumes != 3; }, 50));
    Check(resumes == 3);

    // A scan that finished before the deadline is complete, not late, even when the deadline runs
    // out first.
    busy = false;
    wait.Start(std::chrono::milliseconds{0});
    wait.Poll();
    Check(resumes == 4);
    Check(!stalled);
    Check(!SpinUntil([&] { return resumes != 4; }, 50));

    // A launch superseded before the scan ends never resumes.
    busy = false;
    wait.Start(std::chrono::milliseconds{5000});
    wait.Cancel();
    Check(!SpinUntil([&] { return resumes != 4; }, 50));
    Check(resumes == 4);
}

// A scan stopped past its deadline leaves the model usable: the stop never blocks the caller, the
// model reports the scan until the worker has returned, and the library can scan again afterwards.
void CheckStopScanThenLeavesTheModelUsable(const QString& games) {
    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};

    bool started = false;
    bool stopped = false;
    QMetaObject::Connection stop;
    stop = QObject::connect(&model, &GameListModel::PopulatingStarted, [&] {
        QObject::disconnect(stop);
        started = true;
        model.StopWorkerThen(&model, [&] { stopped = true; });
    });
    QVector<UISettings::GameDir> dirs{{.path = games.toStdString(), .deep_scan = false}};
    model.PopulateAsync(dirs);
    Check(started);
    // The worker is still there until it returns, so a launch keeps waiting instead of racing it.
    Check(model.IsVerifying());
    Check(SpinUntil([&] { return stopped; }, 60000));
    Check(!model.IsVerifying());

    int completions = 0;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, [&] { ++completions; });
    model.SetScanEnabled(true);
    model.PopulateAsync(dirs);
    Check(SpinUntil([&] { return completions != 0; }, 60000));
    Check(CountGames(model.invisibleRootItem()) == 3);

    // A stop with no worker left still calls back.
    bool again = false;
    model.StopWorkerThen(&model, [&] { again = true; });
    Check(SpinUntil([&] { return again; }, 5000));
    Check(QThreadPool::globalInstance()->waitForDone(60000));
}

} // namespace

int main(int argc, char** argv) {
    QTemporaryDir root;
    Check(root.isValid());
    for (const char* variable : {"XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME",
                                 "EDEN_APPDATA_ROAMING"}) {
        qputenv(variable, QDir::toNativeSeparators(root.path()).toLocal8Bit());
    }
    QApplication app{argc, argv};

    const QString games = root.path() + QStringLiteral("/games");
    Check(QDir{}.mkpath(games));
    constexpr int GameCount = 3;
    for (int i = 0; i < GameCount; ++i) {
        const bool solid = i != 0;
        const u64 title_id = 0x0100000000010000ULL + (static_cast<u64>(i) << 16);
        QFile file{games + QStringLiteral("/game%1.%2")
                                .arg(i)
                                .arg(solid ? QStringLiteral("nsz") : QStringLiteral("nsp"))};
        Check(file.open(QIODevice::WriteOnly));
        const auto bytes = MakeGame(title_id, static_cast<u8>(0x11 * (i + 1)), solid);
        Check(file.write(reinterpret_cast<const char*>(bytes.data()), qint64(bytes.size())) ==
              qint64(bytes.size()));
    }

    UISettings::values.cache_game_list.SetValue(false);
    Settings::values.ext_content_from_game_dirs.SetValue(true);
    Core::System system{Service::Account::ProfileStorage::Scratch};
    auto vfs = std::make_shared<RealVfsFilesystem>();
    ManualContentProvider provider;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);
    system.GetFileSystemController().CreateFactories(*vfs);
    PlayTime::PlayTimeManager play_time;
    GameListModel model{vfs, &provider, play_time, system};

    struct Batch {
        int games;
        std::size_t application_paths;
        bool content_ready;
        bool scanning;
    };
    std::vector<Batch> batches;
    bool rows_ready_while_scanning = false;
    QObject::connect(&model, &GameListModel::RowsAdded, [&] {
        batches.push_back({CountGames(model.invisibleRootItem()),
                           provider.ListApplicationFiles().size(), model.IsContentReady(),
                           model.IsVerifying()});
    });
    QObject::connect(&model, &GameListModel::RowsReady, [&] {
        rows_ready_while_scanning |= model.IsVerifying();
    });
    QEventLoop loop;
    QObject::connect(&model, &GameListModel::PopulatingCompleted, &loop, &QEventLoop::quit);
    QTimer::singleShot(60000, &loop, [&loop] { loop.exit(1); });
    QVector<UISettings::GameDir> dirs{{.path = games.toStdString(), .deep_scan = false}};
    model.PopulateAsync(dirs);
    Check(loop.exec() == 0);

    Check(CountGames(model.invisibleRootItem()) == GameCount);
    // One batch per game, each before the scan ended, the first with only its own game.
    Check(batches.size() == GameCount);
    for (std::size_t i = 0; i < batches.size(); ++i) {
        Check(batches[i].games == static_cast<int>(i) + 1);
        // A game started now stops the scan, so the rows shown already have their paths.
        Check(batches[i].application_paths == i + 1);
        Check(batches[i].content_ready);
        Check(batches[i].scanning);
    }
    // The view was shown before the first row instead of after the last.
    Check(rows_ready_while_scanning);

    CheckNonBootableNcaFoldersHidden(root.path());
    CheckStoppedContainerAddsNoEntries(games);
    CheckStoppedScanReportsNoCompletion(games);
    CheckStopScanThenLeavesTheModelUsable(games);
    CheckStopScanThenCallbacks(games);
    CheckScanWait();
    return 0;
}
