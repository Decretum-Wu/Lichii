// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QAbstractButton>
#include <QApplication>
#include <QLabel>
#include <QSignalSpy>
#include <QtTest/QtTest>

#include "lichii/game_builds.h"
#include "lichii/spotlight/build_choice.h"
#include "lichii/spotlight/build_line.h"
#include "lichii/spotlight/build_storage.h"
#include "lichii/spotlight/build_strip.h"
#include "lichii/spotlight/hero.h"
#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/play_ways.h"
#include "lichii/spotlight/theme.h"

namespace Spotlight {
NextendoGameLine::NextendoGameLine(QWidget* parent) : QWidget(parent) {
    hide();
}
void NextendoGameLine::SetProgramId(u64) {}
QSize NextendoGameLine::sizeHint() const {
    return {0, 20};
}
void NextendoGameLine::paintEvent(QPaintEvent*) {}
void NextendoGameChip::paintEvent(QPaintEvent*) {}
bool NextendoGameChip::eventFilter(QObject*, QEvent*) {
    return false;
}
QSize NextendoGameChip::sizeHint() const {
    return {};
}
} // namespace Spotlight

using Spotlight::GameBuildView;
using Spotlight::PlayWay;
using State = GameBuildView::State;

Q_DECLARE_METATYPE(Spotlight::PlayWay)

class GameBuildTest final : public QObject {
    Q_OBJECT

private:
    Spotlight::Hero hero;

    Spotlight::PlayWays* Arrow() {
        return hero.findChild<Spotlight::PlayWays*>();
    }

    QWidget* OpenMenu(const GameBuildView& view) {
        hero.SetBuild(view);
        QTest::mouseClick(Arrow(), Qt::LeftButton);
        return QApplication::activePopupWidget();
    }

    static QAbstractButton* Button(QWidget* menu, const QString& name) {
        for (auto* button : menu->findChildren<QAbstractButton*>()) {
            if (button->text() == name || button->accessibleName() == name) {
                return button;
            }
        }
        return nullptr;
    }

    static bool Says(QWidget* menu, const QString& text) {
        for (const auto* label : menu->findChildren<QLabel*>()) {
            if (label->text() == text) {
                return true;
            }
        }
        return false;
    }

    static QString VisibleText(QWidget* widget) {
        QStringList text;
        for (const auto* label : widget->findChildren<QLabel*>()) {
            if (label->isVisible()) {
                text << label->text();
            }
        }
        return text.join(QLatin1Char('\n'));
    }

private slots:
    void initTestCase() {
        Spotlight::LoadFonts();
        hero.resize(1200, 210);
        hero.SetGame(QStringLiteral("Test game"), Lichii::LibraryPlatform::Switch2, 0, 1,
                     QStringLiteral("1.0.0"));
        hero.show();
        QVERIFY(QTest::qWaitForWindowExposed(&hero));
    }

    void cleanup() {
        if (auto* menu = QApplication::activePopupWidget()) {
            menu->close();
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    void NothingShowsWithoutBuilds() {
        hero.SetBuild({});
        QVERIFY(!Arrow()->isVisible());
    }

    void NoArrowWithoutAGame() {
        hero.SetBuild({.state = State::NotBuilt});
        QVERIFY(Arrow()->isVisible());
        hero.SetEmpty(true, false);
        QVERIFY(!Arrow()->isVisible());
        hero.SetGame(QStringLiteral("Test game"), Lichii::LibraryPlatform::Switch2, 0, 1, {});
        QVERIFY(Arrow()->isVisible());
    }

    void PlayStaysTheMainButton() {
        hero.SetBuild({.state = State::NotBuilt});
        QSignalSpy play(&hero, &Spotlight::Hero::PlayRequested);
        QTest::mouseClick(Button(&hero, QStringLiteral("Play")), Qt::LeftButton);
        QCOMPARE(play.count(), 1);
        QVERIFY(QApplication::activePopupWidget() == nullptr);
    }

    void OffersToBuild() {
        QSignalSpy build(&hero, &Spotlight::Hero::BuildRequested);
        QWidget* menu = OpenMenu({.state = State::NotBuilt});
        QVERIFY(menu != nullptr);
        QTest::mouseClick(Button(menu, QStringLiteral("Build for this PC")), Qt::LeftButton);
        QCOMPARE(build.count(), 1);
        QVERIFY(QApplication::activePopupWidget() == nullptr);
    }

    void KeyboardReachesTheChoice() {
        QSignalSpy build(&hero, &Spotlight::Hero::BuildRequested);
        QWidget* menu = OpenMenu({.state = State::NotBuilt});
        QVERIFY(menu != nullptr);
        QTest::keyClick(menu, Qt::Key_Tab);
        QTest::keyClick(menu->focusWidget(), Qt::Key_Return);
        QCOMPARE(build.count(), 1);

        menu = OpenMenu({.state = State::NotBuilt});
        QVERIFY(menu != nullptr);
        QTest::keyClick(menu, Qt::Key_Escape);
        QVERIFY(QApplication::activePopupWidget() == nullptr);
        QCOMPARE(build.count(), 1);
    }

    void SaysWhyAGameCannotBeBuilt() {
        const auto why = QStringLiteral("This is a 32-bit game.");
        QWidget* menu = OpenMenu({.state = State::Unavailable, .why_not = why});
        QVERIFY(menu != nullptr);
        QVERIFY(Says(menu, why));
        QVERIFY(Button(menu, QStringLiteral("Build for this PC")) == nullptr);
    }

    void SwitchesOnceOrForGood_data() {
        QTest::addColumn<PlayWay>("used");
        QTest::addColumn<PlayWay>("other");
        QTest::newRow("built") << PlayWay::Build << PlayWay::Emulation;
        QTest::newRow("emulated") << PlayWay::Emulation << PlayWay::Build;
    }

    void SwitchesOnceOrForGood() {
        QFETCH(PlayWay, used);
        QFETCH(PlayWay, other);
        const GameBuildView view{.state = State::Ready, .way = used, .size_on_disk = 1 << 30};
        QSignalSpy once(&hero, &Spotlight::Hero::PlayOnceRequested);
        QSignalSpy always(&hero, &Spotlight::Hero::PlayWayChosen);
        QSignalSpy storage(&hero, &Spotlight::Hero::BuildStorageRequested);

        QTest::mouseClick(Button(OpenMenu(view), QStringLiteral("Play once")), Qt::LeftButton);
        QCOMPARE(once.count(), 1);
        QCOMPARE(once[0][0].value<PlayWay>(), other);
        QCOMPARE(always.count(), 0);

        QTest::mouseClick(Button(OpenMenu(view), QStringLiteral("Always")), Qt::LeftButton);
        QCOMPARE(always.count(), 1);
        QCOMPARE(always[0][0].value<PlayWay>(), other);
        QCOMPARE(once.count(), 1);

        QTest::mouseClick(Button(OpenMenu(view), QStringLiteral("Storage")), Qt::LeftButton);
        QCOMPARE(storage.count(), 1);
    }

    void ChoiceSaysOnlyWhatIsKnown() {
        constexpr u64 GiB = 1ULL << 30;
        Spotlight::BuildPlan plan{.game = QStringLiteral("Test game"), .space_free = 312 * GiB};
        Spotlight::BuildChoiceDialog plain(plan, {}, &hero);
        QVERIFY(Says(&plain, QStringLiteral("You have 312 GB free.")));

        plan.space_needed = 5 * GiB;
        Spotlight::BuildChoiceDialog sized(plan, {}, &hero);
        QVERIFY(Says(&sized,
                     QStringLiteral("Lichii needs 5 GB free while it works. You have 312 GB.")));
    }

    void ChoiceBuildsOnlyWhenAsked() {
        Spotlight::BuildChoiceDialog dialog({.game = QStringLiteral("Test game")}, {}, &hero);
        QSignalSpy finished(&dialog, &QDialog::finished);
        dialog.open();
        Button(&dialog, QStringLiteral("Not now"))->click();
        QCOMPARE(finished.takeFirst()[0].toInt(), int(QDialog::Rejected));
        dialog.open();
        Button(&dialog, QStringLiteral("Build for this PC"))->click();
        QCOMPARE(finished.takeFirst()[0].toInt(), int(QDialog::Accepted));
    }

    void PanelShowsMeasuredProgress() {
        Spotlight::BuildStrip strip;
        Spotlight::BuildProgress progress;
        progress.fraction = 0.429;
        progress.code = {.kept = 0, .made = 0.58, .left = 0.42};
        strip.SetProgress(progress);
        strip.show();
        QVERIFY(Says(&strip, QStringLiteral("58%")));
        QVERIFY(!VisibleText(&strip).contains(QStringLiteral("min left")));
        QVERIFY(!VisibleText(&strip).contains(QStringLiteral("Shaders")));

        progress.seconds_left = 9 * 60;
        progress.shaders = Spotlight::BuildPart{.kept = 0.94, .made = 0.04, .left = 0.02};
        strip.SetProgress(progress);
        QVERIFY(VisibleText(&strip).contains(QStringLiteral("About 9 min left")));
        QVERIFY(VisibleText(&strip).contains(QStringLiteral("94% kept · 6% redone")));
    }

    void BuildsFromStartToFinish() {
        // The stand-in never reads the file, so any pointer that isn't null will do.
        const auto file = std::shared_ptr<FileSys::VfsFile>(std::make_shared<int>(),
                                                            reinterpret_cast<FileSys::VfsFile*>(1));
        GameBuilds builds(Core::GameBuild::MakeStandIn(1.0), [file](const QString&) { return file; });
        const GameBuilds::Game game{1, QStringLiteral("Test game"), QStringLiteral("game.nsp")};
        QCOMPARE(builds.PageOf(game).view.state, State::NotBuilt);

        bool asked = false;
        connect(&builds, &GameBuilds::ChoiceReady, &builds, [&] { asked = true; });
        builds.Ask(game);
        QTRY_VERIFY(asked);
        QCOMPARE(builds.PageOf(game).view.state, State::NotBuilt);

        QSignalSpy finished(&builds, &GameBuilds::Finished);
        builds.Start(game);
        QTRY_VERIFY(builds.PageOf(game).progress &&
                    builds.PageOf(game).progress->code.made > 0.1);
        QCOMPARE(builds.PageOf(game).view.state, State::Building);

        builds.Pause(game);
        const auto paused = builds.PageOf(game).progress;
        QVERIFY(paused && paused->stage == Spotlight::BuildProgress::Stage::Paused);
        builds.Start(game);
        QTRY_COMPARE(finished.count(), 1);
        auto page = builds.PageOf(game);
        QCOMPARE(page.view.state, State::Ready);
        QCOMPARE(page.view.way, PlayWay::Build);
        QVERIFY(!page.progress && !page.view.update);

        builds.Choose(game, PlayWay::Emulation);
        QCOMPARE(builds.PageOf(game).view.way, PlayWay::Emulation);

        // An update keeps the game ready and never turns the build back on.
        builds.Start(game);
        QTRY_VERIFY(builds.PageOf(game).view.update.has_value());
        page = builds.PageOf(game);
        QCOMPARE(page.view.state, State::Ready);
        QVERIFY(!page.progress);
        QVERIFY(page.view.update->code.kept > 0.9);
        QTRY_VERIFY(!builds.PageOf(game).view.update);
        QCOMPARE(builds.PageOf(game).view.way, PlayWay::Emulation);
        QCOMPARE(finished.count(), 1);
    }

    void CancelLeavesNothing() {
        const auto file = std::shared_ptr<FileSys::VfsFile>(std::make_shared<int>(),
                                                            reinterpret_cast<FileSys::VfsFile*>(1));
        GameBuilds builds(Core::GameBuild::MakeStandIn(5.0), [file](const QString&) { return file; });
        const GameBuilds::Game game{1, QStringLiteral("Test game"), QStringLiteral("game.nsp")};
        builds.Start(game);
        QTRY_VERIFY(builds.PageOf(game).progress.has_value());
        builds.Cancel(game);
        QCOMPARE(builds.PageOf(game).view.state, State::NotBuilt);
        QVERIFY(!builds.PageOf(game).progress);
    }

    void StorageRemovesOnlyAfterAsking() {
        constexpr u64 GiB = 1ULL << 30;
        Spotlight::BuildStorageDialog dialog(
            {{.id = 1, .game = QStringLiteral("Small"), .size = GiB, .complete = true},
             {.id = 2, .game = QStringLiteral("Large"), .size = 2 * GiB, .complete = false}},
            {}, &hero);
        QSignalSpy removed(&dialog, &Spotlight::BuildStorageDialog::RemoveRequested);
        dialog.show();
        QVERIFY(VisibleText(&dialog).contains(QStringLiteral("3 GB on this PC")));
        const auto press = [&](const char* name) {
            auto* button = dialog.findChild<QAbstractButton*>(QString::fromLatin1(name));
            QVERIFY(button != nullptr);
            button->click();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        };
        press("remove2");
        QCOMPARE(removed.count(), 0);
        QVERIFY(VisibleText(&dialog).contains(QStringLiteral("Your save stays")));
        press("keep2");
        QCOMPARE(removed.count(), 0);
        press("remove2");
        press("confirm2");
        QCOMPARE(removed.count(), 1);
        QCOMPARE(removed[0][0].toULongLong(), 2ULL);
        QVERIFY(VisibleText(&dialog).contains(QStringLiteral("1 GB on this PC")));
        QVERIFY(!VisibleText(&dialog).contains(QStringLiteral("Large")));
        press("remove1");
        press("confirm1");
        QVERIFY(VisibleText(&dialog).contains(QStringLiteral("No game is built")));
    }

    void LineMarksABuiltGame() {
        auto* line = hero.findChild<Spotlight::BuildLine*>();
        GameBuildView view{.state = State::Ready, .way = PlayWay::Build};
        hero.SetBuild(view);
        QVERIFY(line->isVisible());
        QCOMPARE(line->text(), QStringLiteral("Built for this PC"));
        QTest::mouseClick(line, Qt::LeftButton);
        QVERIFY(QApplication::activePopupWidget() == nullptr);
        view.way = PlayWay::Emulation;
        hero.SetBuild(view);
        QVERIFY(!line->isVisible());
        hero.SetBuild({.state = State::NotBuilt});
        QVERIFY(!line->isVisible());
    }

    void LineShowsWhatAnUpdateKeeps() {
        auto* line = hero.findChild<Spotlight::BuildLine*>();
        QSignalSpy pause(&hero, &Spotlight::Hero::BuildPauseRequested);
        QSignalSpy go_on(&hero, &Spotlight::Hero::BuildContinueRequested);
        GameBuildView view{.state = State::Ready, .way = PlayWay::Build};
        view.update = Spotlight::BuildUpdate{.title = QStringLiteral("Version 1.1.0 is in"),
                                             .fraction = 0.8,
                                             .seconds_left = 180,
                                             .code = {.kept = 0.94, .made = 0.04, .left = 0.02}};
        hero.SetBuild(view);
        QCOMPARE(line->text(),
                 QStringLiteral("94% kept, 6% being redone · About 3 min left"));
        QTest::mouseClick(line, Qt::LeftButton);
        QWidget* details = QApplication::activePopupWidget();
        QVERIFY(details != nullptr);
        QVERIFY(VisibleText(details).contains(QStringLiteral("Version 1.1.0 is in")));
        QVERIFY(!VisibleText(details).contains(QStringLiteral("Shaders")));
        Button(details, QStringLiteral("Pause"))->click();
        QCOMPARE(pause.count(), 1);

        view.update->paused = true;
        hero.SetBuild(view);
        QVERIFY(line->text().endsWith(QStringLiteral("paused")));
        Button(details, QStringLiteral("Continue"))->click();
        QCOMPARE(go_on.count(), 1);

        view.update.reset();
        hero.SetBuild(view);
        QVERIFY(QApplication::activePopupWidget() == nullptr);
        QCOMPARE(line->text(), QStringLiteral("Built for this PC"));
    }

    void MessageShowsOnlyTheButtonsItHas() {
        Spotlight::BuildNotice notice;
        QSignalSpy action(&notice, &Spotlight::BuildNotice::ActionRequested);
        QSignalSpy dismissed(&notice, &Spotlight::BuildNotice::Dismissed);
        notice.SetMessage({.icon = QStringLiteral("hard-drives"),
                           .title = QStringLiteral("The disk is full"),
                           .action = QStringLiteral("Free up space")});
        notice.show();
        QVERIFY(Button(&notice, QStringLiteral("Free up space"))->isVisible());
        int buttons = 0;
        for (const auto* button : notice.findChildren<QAbstractButton*>()) {
            buttons += button->isVisible();
        }
        QCOMPARE(buttons, 1);
        Button(&notice, QStringLiteral("Free up space"))->click();
        QCOMPARE(action.count(), 1);
        notice.SetMessage({.title = QStringLiteral("It stopped"),
                           .dismiss = QStringLiteral("Close")});
        QVERIFY(!VisibleText(&notice).contains(QStringLiteral("disk")));
        Button(&notice, QStringLiteral("Close"))->click();
        QCOMPARE(dismissed.count(), 1);
    }

    void PanelPausesAndGoesOn() {
        Spotlight::BuildStrip strip;
        QSignalSpy pause(&strip, &Spotlight::BuildStrip::PauseRequested);
        QSignalSpy go_on(&strip, &Spotlight::BuildStrip::ContinueRequested);
        QSignalSpy cancel(&strip, &Spotlight::BuildStrip::CancelRequested);
        Button(&strip, QStringLiteral("Pause"))->click();
        QCOMPARE(pause.count(), 1);
        Spotlight::BuildProgress paused;
        paused.stage = Spotlight::BuildProgress::Stage::Paused;
        paused.seconds_left = 60;
        strip.SetProgress(paused);
        strip.show();
        QVERIFY(!VisibleText(&strip).contains(QStringLiteral("min left")));
        Button(&strip, QStringLiteral("Continue"))->click();
        QCOMPARE(go_on.count(), 1);
        QCOMPARE(pause.count(), 1);
        Button(&strip, QStringLiteral("Cancel"))->click();
        QCOMPARE(cancel.count(), 1);
    }
};

QTEST_MAIN(GameBuildTest)

#include "game_build.moc"
