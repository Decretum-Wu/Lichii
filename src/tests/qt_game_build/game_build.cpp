// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QAbstractButton>
#include <QApplication>
#include <QLabel>
#include <QSignalSpy>
#include <QtTest/QtTest>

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
};

QTEST_MAIN(GameBuildTest)

#include "game_build.moc"
