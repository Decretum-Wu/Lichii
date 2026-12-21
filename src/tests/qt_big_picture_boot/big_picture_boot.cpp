// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>

#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/theme.h"

#include <QDir>
#include <QFontInfo>
#include <QPainter>
#include <QSignalSpy>
#include <QTest>

namespace {

using Spotlight::BigPictureBootOverlay;
using namespace Spotlight::CurrentBootMath;
using GameEntry = BigPictureBootOverlay::GameEntry;

constexpr QRgb Night = qRgb(11, 12, 16);

std::vector<GameEntry> Library(int count) {
    std::vector<GameEntry> games;
    games.reserve(count);
    for (int i = 0; i < count; ++i) {
        games.push_back({QStringLiteral("Library entry %1").arg(i), {}});
    }
    return games;
}

QImage Frame(BigPictureBootOverlay& overlay, double seconds) {
    overlay.Seek(seconds);
    QImage image(overlay.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    overlay.render(&image, {}, {}, QWidget::DrawChildren);
    return image;
}

QRect InkBounds(const QImage& image, QRect area) {
    const auto background = image.pixel(0, 0);
    QRect result;
    for (int y = area.top(); y <= area.bottom(); ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        for (int x = area.left(); x <= area.right(); ++x) {
            if (line[x] != background) {
                result |= QRect(x, y, 1, 1);
            }
        }
    }
    return result;
}

void CheckCorners(const QImage& image) {
    QCOMPARE(image.pixel(image.rect().topLeft()), Night);
    QCOMPARE(image.pixel(image.rect().topRight()), Night);
    QCOMPARE(image.pixel(image.rect().bottomLeft()), Night);
    QCOMPARE(image.pixel(image.rect().bottomRight()), Night);
}

class BigPictureBootTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        Spotlight::LoadFonts();
        QCOMPARE(QFontInfo(Spotlight::DisplayFont(100)).family(), QStringLiteral("Cal Sans"));
        QVERIFY(mark.load(QStringLiteral(LICHII_MARK_PATH)));
        QCOMPARE(mark.size(), QSize(1254, 1254));
    }

    void profiles() {
        QCOMPARE(ProfileForSize({1920, 1080}), Profile::TV);
        QCOMPARE(ProfileForSize({1194, 834}), Profile::TV);
        QCOMPARE(ProfileForSize({960, 959}), Profile::TV);
        QCOMPARE(ProfileForSize({960, 960}), Profile::Tablet);
        QCOMPARE(ProfileForSize({959, 540}), Profile::Tablet);
        QCOMPARE(ProfileForSize({834, 1194}), Profile::Tablet);
        QCOMPARE(ProfileForSize({600, 830}), Profile::Tablet);
        QCOMPARE(ProfileForSize({599, 830}), Profile::Phone);
        QCOMPARE(ProfileForSize({390, 844}), Profile::Phone);
    }

    void referencePoses() {
        struct Sample {
            Profile profile;
            int count;
            int k;
            double t;
            MarkPose mark;
            TilePose tile;
        };
        const Sample samples[]{
            {Profile::TV, 1, 0, 1.4,
             {1655.399336035945, 545.123336669852, 0.335629600308, -0.105, 0.026795594703, 0},
             {562.99109042266, 373.371488516442, 373.33236100596, 0.034150660913, 1, 0, true}},
            {Profile::Phone, 3, 2, 2.65,
             {174.99971355536, 635.999079502565, 0.144000058525, -0.105000564922, 1, 0},
             {114.234610166052, 81.034847956242, 55.718308405885, -0.15819183194, 1, 0, true}},
            {Profile::TV, 10, 4, 3.6,
             {1453.043406047817, 467.927304912906, 0.402897516994, -0.124530537898, 1, 0},
             {1074.004148367967, 323.765258663914, 119.640092642069, -0.003941158789, 1,
              0.482350142497, true}},
            {Profile::Tablet, 64, 33, 3.8,
             {341.653345994522, 786.047398702834, 0.257408874887, -0.122614632237, 1, 0},
             {383.937716445255, 685.606518592563, 11.626618221521, -0.013501829744, 1,
              0.722514208355, true}},
            {Profile::Phone, 4096, 999, 2.92,
             {174.263708412667, 633.596764549586, 0.144152507666, -0.106444754289, 1, 0},
             {304.895535121533, 468.253954328079, 2.157058348649, -0.00565978434, 1,
              0.072099467483, true}},
        };
        for (const auto& sample : samples) {
            const auto track = Compose(sample.count, sample.profile)[sample.k];
            const auto fruit = EvaluateMark(sample.t, true, sample.profile);
            const auto tile = EvaluateTile(track, sample.t, fruit, sample.profile);
            QVERIFY(std::abs(fruit.x - sample.mark.x) < 1e-9);
            QVERIFY(std::abs(fruit.y - sample.mark.y) < 1e-9);
            QVERIFY(std::abs(fruit.scale - sample.mark.scale) < 1e-9);
            QVERIFY(std::abs(fruit.angle - sample.mark.angle) < 1e-9);
            QVERIFY(std::abs(fruit.show - sample.mark.show) < 1e-9);
            QCOMPARE(fruit.dock, sample.mark.dock);
            QVERIFY(std::abs(tile.x - sample.tile.x) < 1e-9);
            QVERIFY(std::abs(tile.y - sample.tile.y) < 1e-9);
            QVERIFY(std::abs(tile.size - sample.tile.size) < 1e-9);
            QVERIFY(std::abs(tile.tilt - sample.tile.tilt) < 1e-9);
            QVERIFY(std::abs(tile.enter - sample.tile.enter) < 1e-9);
            QCOMPARE(tile.fade, sample.tile.fade);
            QCOMPARE(tile.visible, sample.tile.visible);
        }
    }

    void allTracksReachFruit() {
        constexpr int casting[]{0, 5, 2, 9, 1, 6, 3, 7, 4, 8};
        for (const QSize size : {QSize(1920, 1080), QSize(834, 1194), QSize(390, 844)}) {
            const auto profile = ProfileForSize(size);
            QVERIFY(Compose(-1, profile).empty());
            QVERIFY(Compose(0, profile).empty());
            QCOMPARE(Compose(4097, profile).size(), 4096u);
            for (const int count : {1, 3, 10, 11, 64, 500, 1000, 4096}) {
                const auto tracks = Compose(count, profile);
                QCOMPARE(tracks.size(), static_cast<std::size_t>(count));
                double last_turn = 0;
                double first_end = 5.1;
                for (int k = 0; k < count; ++k) {
                    const auto& track = tracks[k];
                    QCOMPARE(track.k, k);
                    QCOMPARE(track.count, count);
                    QCOMPARE(track.index, count == 10 ? casting[k] : k);
                    QVERIFY(track.side > 0);
                    QVERIFY(track.x >= track.side / 2 && track.x + track.side / 2 <= size.width());
                    QVERIFY(track.y >= track.side / 2 && track.y + track.side / 2 <= size.height());
                    QVERIFY(track.launch < track.land && track.land < track.turn);
                    QVERIFY(track.turn < track.end && track.end < 5.1);
                    last_turn = std::max(last_turn, track.turn);
                    first_end = std::min(first_end, track.end);
                    const auto mid =
                        EvaluateTile(track, 2.1, EvaluateMark(2.1, true, profile), profile);
                    QVERIFY(mid.visible);
                    QCOMPARE(mid.enter, 0.0);
                    if (count == 10) {
                        const double radius = mid.size * (std::abs(std::cos(mid.tilt)) +
                                                          std::abs(std::sin(mid.tilt))) / 2;
                        QVERIFY(mid.x >= radius && mid.x + radius <= size.width());
                        QVERIFY(mid.y >= radius && mid.y + radius <= size.height());
                    }
                    const double near = track.end - 0.01;
                    const auto gone =
                        EvaluateTile(track, near, EvaluateMark(near, true, profile), profile);
                    QVERIFY(gone.enter >= 0.989);
                    QVERIFY(!gone.visible);
                    const auto fruit = EvaluateMark(track.end, true, profile);
                    const auto tile = EvaluateTile(track, track.end, fruit, profile);
                    QCOMPARE(tile.enter, 1.0);
                    QCOMPARE(tile.size, 0.0);
                    QVERIFY(!tile.visible);
                    QCOMPARE(QPointF(tile.x, tile.y), ContactPoint(fruit));
                }
                QVERIFY(last_turn < first_end);
            }
        }
    }

    void emptyLibrary() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetMarkImage(mark);
        overlay.SetGames({});
        QVERIFY(std::abs(overlay.TotalDuration() - 2.76) < 1e-6);
        QVERIFY(std::abs(SkipTarget(0) - 1.94) < 1e-6);
        QVERIFY(std::abs(SkipTarget(0, 2.0) - 2.76) < 1e-6);
        const auto blank = Frame(overlay, 0);
        CheckCorners(blank);
        QVERIFY(InkBounds(blank, blank.rect()).isEmpty());
        const auto fruit = Frame(overlay, 0.38);
        CheckCorners(fruit);
        const auto bounds = InkBounds(fruit, fruit.rect());
        QVERIFY(!bounds.isEmpty());
        QVERIFY(QRect(730, 220, 460, 452).contains(bounds));
        const auto lock = Frame(overlay, 1.3);
        QImage expected(1920, 645, QImage::Format_ARGB32_Premultiplied);
        expected.fill(Night);
        QPainter painter(&expected);
        painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        painter.translate(960, 446);
        const auto source = QPixmap::fromImage(mark.copy(0, 19, 1200, 1235));
        painter.drawPixmap(QRectF(-600 * 0.314, -617.5 * 0.314, 1200 * 0.314, 1235 * 0.314),
                           source, source.rect());
        painter.end();
        QCOMPARE(lock.copy(expected.rect()), expected);
        QVERIFY(!InkBounds(lock, QRect(0, 645, 1920, 435)).isEmpty());
        overlay.SetGames(Library(10));
        QCOMPARE(Frame(overlay, 6.35), lock);
    }

    void roundedCenterCrop() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        QPixmap icon(400, 100);
        icon.fill(Qt::red);
        QPainter painter(&icon);
        painter.fillRect(150, 0, 100, 100, Qt::green);
        painter.end();
        overlay.SetGames({{QStringLiteral("Test"), icon}});
        const auto image = Frame(overlay, 2.38);
        CheckCorners(image);
        QCOMPARE(image.pixel(725, 481), qRgb(0, 255, 0));
        QCOMPARE(image.pixel(585, 481), qRgb(0, 255, 0));
        QCOMPARE(image.pixel(865, 481), qRgb(0, 255, 0));
        QCOMPARE(image.pixel(575, 326), Night);
        overlay.SetGames(Library(1));
        const auto title = Frame(overlay, 2.38);
        QCOMPARE(title.pixel(725, 481), qRgb(255, 107, 149));
        bool has_text = false;
        for (int y = 540; y < 610; ++y) {
            for (int x = 635; x < 810; ++x) {
                has_text |= qRed(title.pixel(x, y)) < 50;
            }
        }
        QVERIFY(has_text);
        auto games = Library(500);
        games.back().icon = icon;
        overlay.SetGames(std::move(games));
        const auto last = Compose(500, Profile::TV).back();
        const auto pose =
            EvaluateTile(last, 2.38, EvaluateMark(2.38, true, Profile::TV), Profile::TV);
        const auto full = Frame(overlay, 2.38);
        QCOMPARE(full.pixel(qRound(pose.x), qRound(pose.y)), qRgb(0, 255, 0));
    }

    void responsiveDock() {
        BigPictureBootOverlay overlay;
        QImage padded(280, 300, QImage::Format_ARGB32_Premultiplied);
        padded.fill(Qt::transparent);
        QPainter painter(&padded);
        painter.fillRect(15, 112, 120, 124, Qt::red);
        painter.end();
        overlay.SetMarkImage(padded);
        overlay.SetGames(Library(10));
        QVERIFY(std::abs(overlay.TotalDuration() - 7.81) < 1e-6);
        QVERIFY(std::abs(SkipTarget(10) - 6.99) < 1e-6);
        QVERIFY(std::abs(SkipTarget(10, 6.99) - 7.81) < 1e-6);
        QVERIFY(std::abs(SkipTarget(10, 7.0) - 7.81) < 1e-6);
        const QPointF mark_target(49, 47);
        const QPointF name_target(140, 47);
        overlay.SetDockTarget(mark_target, 36, name_target, 24);
        for (const QSize size : {QSize(1920, 1080), QSize(1194, 834), QSize(834, 1194),
                                 QSize(390, 844)}) {
            const auto profile = ProfileForSize(size);
            overlay.resize(size);
            const auto docked = EvaluateMark(7.81, true, profile, mark_target, 36);
            QCOMPARE(docked.dock, 1.0);
            QCOMPARE(QPointF(docked.x, docked.y), mark_target);
            QCOMPARE(docked.scale * 1235, 36.0);
            const auto gathered = Frame(overlay, 2.1);
            CheckCorners(gathered);
            const auto handoff = Frame(overlay, 7.49);
            QVERIFY(std::abs(qAlpha(handoff.pixel(0, 0)) - 128) <= 2);
            const auto near = Frame(overlay, 7.77);
            const auto mark_box = InkBounds(near, QRect(0, 0, 85, 90));
            const auto name_box = InkBounds(near, QRect(85, 0, 110, 90));
            QVERIFY((mark_box.center() - mark_target.toPoint()).manhattanLength() <= 3);
            QVERIFY(std::abs(mark_box.height() - 36) < 3);
            QVERIFY((name_box.center() - name_target.toPoint()).manhattanLength() <= 3);
            const auto home = Frame(overlay, 7.81);
            QVERIFY(InkBounds(home, home.rect()).isEmpty());
            QCOMPARE(home.pixel(0, 0), 0u);
        }
    }

    void chromelessLanding() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetMarkImage(mark);
        overlay.SetDockTarget({49, 47}, 36, {140, 47}, 24);
        overlay.SetChromelessLanding(true);
        overlay.SetGames(Library(10));
        QSignalSpy finished(&overlay, &BigPictureBootOverlay::Finished);
        QSignalSpy skipped(&overlay, &BigPictureBootOverlay::Skipped);
        overlay.Start();
        const auto gathered = Frame(overlay, 2.38);
        CheckCorners(gathered);
        QVERIFY(InkBounds(gathered, gathered.rect()).width() > gathered.width() / 2);
        const QString path = qEnvironmentVariable("LICHII_BP_BOOT_RENDER_DIR");
        if (!path.isEmpty()) {
            const QDir output(path);
            QVERIFY(output.mkpath(QStringLiteral(".")));
            const auto file = output.filePath(QStringLiteral("boot-current-v4.png"));
            QVERIFY2(gathered.save(file), qPrintable(file));
            QCOMPARE(QImage(file).size(), overlay.size());
        }

        const auto lock = Frame(overlay, 6.85);
        const QRect centered = InkBounds(lock, lock.rect());
        QVERIFY(centered.contains(lock.rect().center()));
        QVERIFY(std::abs(centered.center().x() - lock.rect().center().x()) <= 5);
        const auto fade = Frame(overlay, 7.38);
        QVERIFY(std::abs(qAlpha(fade.pixel(0, 0)) - 128) <= 2);
        const auto bounds = InkBounds(fade, fade.rect());
        QVERIFY((bounds.center() - centered.center()).manhattanLength() <= 2);
        QVERIFY(std::abs(bounds.height() - centered.height()) <= 2);
        QVERIFY(InkBounds(fade, QRect(0, 0, 200, 100)).isEmpty());
        const auto home = Frame(overlay, 7.81);
        QCOMPARE(home.pixel(0, 0), 0u);
        QVERIFY(InkBounds(home, home.rect()).isEmpty());
        overlay.Seek(overlay.TotalDuration());
        QVERIFY(overlay.IsFinished() && !overlay.IsRunning() && overlay.isHidden());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(skipped.count(), 0);
        overlay.Start();
        overlay.Skip();
        QVERIFY(overlay.IsFinished() && !overlay.IsRunning() && overlay.isHidden());
        QCOMPARE(finished.count(), 2);
        QCOMPARE(skipped.count(), 1);
    }

    void revealLiveHome() {
        QWidget home;
        home.resize(1194, 834);
        home.setAutoFillBackground(true);
        home.setPalette(QPalette(Qt::red));
        BigPictureBootOverlay overlay(&home);
        overlay.setGeometry(home.rect());
        overlay.SetGames(Library(10));
        overlay.show();
        const auto corner = [&](double t) {
            overlay.Seek(t);
            QImage frame(home.size(), QImage::Format_ARGB32_Premultiplied);
            home.render(&frame);
            return frame.pixel(0, 0);
        };
        QCOMPARE(corner(7.17), Night);
        QVERIFY(std::abs(qRed(corner(7.49)) - 133) <= 2);
        QCOMPARE(corner(7.81), qRgb(255, 0, 0));
        home.setPalette(QPalette(Qt::green));
        QCOMPARE(corner(8.0), qRgb(0, 255, 0));
    }

    void skipping() {
        BigPictureBootOverlay overlay;
        QSignalSpy skipped(&overlay, &BigPictureBootOverlay::Skipped);
        QSignalSpy finished(&overlay, &BigPictureBootOverlay::Finished);
        for (const auto key : {Qt::Key_Escape, Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space}) {
            overlay.Start();
            QVERIFY(overlay.IsRunning());
            QVERIFY(!overlay.IsFinished());
            QTest::keyPress(&overlay, key);
            QVERIFY(!overlay.IsRunning());
            QVERIFY(overlay.IsFinished());
            QVERIFY(overlay.isHidden());
            QCOMPARE(overlay.CurrentTime(), overlay.TotalDuration());
        }
        QCOMPARE(skipped.count(), 4);
        QCOMPARE(finished.count(), 4);
        overlay.SetGames(Library(3));
        overlay.Start();
        QTest::mousePress(&overlay, Qt::LeftButton);
        QCOMPARE(skipped.count(), 5);
        QCOMPARE(finished.count(), 5);
        overlay.Start();
        overlay.Skip();
        overlay.Skip();
        QCOMPARE(skipped.count(), 6);
        QCOMPARE(finished.count(), 6);
        QVERIFY(std::abs(overlay.CurrentTime() - 7.81) < 1e-6);
    }

    void wallClock() {
        BigPictureBootOverlay overlay;
        QSignalSpy finished(&overlay, &BigPictureBootOverlay::Finished);
        QSignalSpy skipped(&overlay, &BigPictureBootOverlay::Skipped);
        overlay.Start();
        QTest::qSleep(80);
        QCoreApplication::processEvents();
        QVERIFY(overlay.CurrentTime() >= 0.075);
        overlay.Stop();
        QVERIFY(!overlay.IsRunning());
        QCOMPARE(finished.count(), 0);
        overlay.Start();
        overlay.Seek(overlay.TotalDuration() - 0.04);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 500);
        QVERIFY(overlay.IsFinished());
        QVERIFY(!overlay.IsRunning());
        QCOMPARE(overlay.CurrentTime(), overlay.TotalDuration());
        QCOMPARE(skipped.count(), 0);
    }

    void largeLibrary() {
        BigPictureBootOverlay overlay;
        overlay.resize(1920, 1080);
        overlay.SetMarkImage(mark);
        QImage frame(overlay.size(), QImage::Format_ARGB32_Premultiplied);
        for (const int count : {500, 1000, 4096}) {
            auto games = Library(count);
            QElapsedTimer clock;
            clock.start();
            overlay.SetGames(std::move(games));
            const double setup_ms = clock.nsecsElapsed() / 1.0e6;
            overlay.Seek(2.1);
            clock.restart();
            overlay.render(&frame);
            const double cold_ms = clock.nsecsElapsed() / 1.0e6;
            CheckCorners(frame);
            for (int i = 0; i < 60; ++i) {
                overlay.Seek(i / 60.0);
                overlay.render(&frame);
            }
            overlay.Seek(2.1);
            clock.restart();
            overlay.render(&frame);
            const double warm_ms = clock.nsecsElapsed() / 1.0e6;
            qInfo("Games: %d; SetGames: %.3f ms; render (cold/ready): %.3f/%.3f ms", count,
                  setup_ms, cold_ms, warm_ms);
            QVERIFY(setup_ms < 50);
            if (count == 1000) {
                QVERIFY(cold_ms < 50);
                QVERIFY(warm_ms < 50);
            }
        }
    }

private:
    QImage mark;
};

} // namespace

QTEST_MAIN(BigPictureBootTest)
#include "big_picture_boot.moc"
