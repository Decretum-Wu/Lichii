// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <vector>

#include <QElapsedTimer>
#include <QPixmap>
#include <QTimer>
#include <QWidget>

namespace Spotlight {

namespace CurrentBootMath {

enum class Profile { TV, Tablet, Phone };

struct Track {
    int index;
    int k;
    int count;
    double rank;
    double x;
    double y;
    double side;
    double launch;
    double land;
    double turn;
    double end;
    double angle;
    double bend;
};

struct MarkPose {
    double x;
    double y;
    double scale;
    double angle;
    double show;
    double dock;
};

struct TilePose {
    double x;
    double y;
    double size;
    double tilt;
    double fade;
    double enter;
    bool visible;
};

Profile ProfileForSize(QSize size);
std::vector<Track> Compose(int count, Profile profile);
MarkPose EvaluateMark(double t, bool has_games, Profile profile,
                      const std::optional<QPointF>& dock_mark_center = std::nullopt,
                      std::optional<double> dock_mark_height = std::nullopt);
QPointF ContactPoint(const MarkPose& mark);
TilePose EvaluateTile(const Track& track, double t, const MarkPose& mark, Profile profile);
double Duration(int game_count);
double SkipTarget(int game_count, double current = 0.0);

} // namespace CurrentBootMath

class BigPictureBootOverlay final : public QWidget {
    Q_OBJECT

public:
    struct GameEntry {
        QString title;
        QPixmap icon;
    };

    explicit BigPictureBootOverlay(QWidget* parent = nullptr);

    void SetGames(std::vector<GameEntry> games);
    void SetMarkImage(const QImage& mark_image);
    void SetDockTarget(QPointF mark_center, qreal mark_height, QPointF wordmark_center,
                       qreal wordmark_pixel_size);
    void SetChromelessLanding(bool chromeless);
    void Start();
    void Stop();
    void Skip();
    void Seek(double seconds);
    double CurrentTime() const;
    double TotalDuration() const;
    bool IsRunning() const;
    bool IsFinished() const;

signals:
    void Finished();
    void Skipped();

protected:
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

private:
    struct Dock {
        QPointF mark_center;
        qreal mark_height;
        QPointF wordmark_center;
        qreal wordmark_pixel_size;
    };

    void Finish(bool skipped);
    void DrawTiles(QPainter& painter, double t, const CurrentBootMath::MarkPose& pose);

    std::vector<GameEntry> games;
    std::vector<QPixmap> tiles;
    QPixmap tile_mask;
    std::size_t next_tile = 0;
    std::vector<CurrentBootMath::Track> tracks;
    CurrentBootMath::Profile profile = CurrentBootMath::Profile::TV;
    QPixmap mark;
    std::optional<Dock> dock;
    bool chromeless_landing = false;
    QTimer timer;
    QElapsedTimer elapsed;
    double start_time = 0;
    double current = 0;
};

} // namespace Spotlight
