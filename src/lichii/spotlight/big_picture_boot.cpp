// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/theme.h"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QtMath>

namespace Spotlight {
namespace {

using CurrentBootMath::Profile;
using std::numbers::pi;

constexpr int MaxGames = 4096;
constexpr double MarkHeight = 1235;
constexpr double MarkOnlyOffset = 5.05;
constexpr QRgb Palette[]{0xff6b95, 0xffd37a, 0x7ee2a8, 0xff8fae, 0xffffff, 0x22232e};

struct Anchor {
    double x;
    double y;
    double side;
};

struct Layout {
    double width;
    double height;
    QPointF source;
    double source_scale;
    double lock_scale;
    double lock_y;
    double name_y;
    double name_size;
    double arc;
    QPointF mark_center;
    double mark_height;
    QPointF name_center;
    double dock_name_size;
    Anchor single;
    Anchor anchors[10];
};

constexpr Layout Layouts[]{
    {1920, 1080, {1590, 522}, 0.393, 0.314, 446, 713, 134, 74, {115, 78}, 39, {180, 78}, 27,
     {725, 481, 314},
     {{1182, 658, 184}, {1069, 473, 124}, {872, 482, 143}, {929, 299, 107}, {703, 274, 186},
      {566, 474, 105}, {405, 337, 134}, {373, 587, 150}, {221, 646, 107}, {127, 836, 102}}},
    {834, 1194, {369, 930}, 0.248, 0.248, 515, 727, 98, 63, {50, 50}, 29, {98, 50}, 20,
     {415, 394, 293},
     {{252, 702, 149}, {422, 684, 91}, {593, 613, 121}, {391, 492, 121}, {705, 444, 108},
      {518, 296, 140}, {700, 215, 90}, {316, 316, 131}, {180, 239, 99}, {111, 105, 98}}},
    {390, 844, {175, 636}, 0.144, 0.148, 369, 496, 61, 29, {32.5, 82}, 26, {76, 82}, 18,
     {205, 291, 170},
     {{110, 485, 83}, {224, 464, 67}, {290, 375, 79}, {165, 365, 61}, {320, 266, 62},
      {223, 224, 84}, {308, 122, 49}, {114, 251, 71}, {63, 155, 54}, {109, 72, 55}}},
};

const Layout& LayoutFor(Profile profile) {
    return Layouts[static_cast<int>(profile)];
}

double Segment(double t, double start, double end) {
    return std::clamp((t - start) / (end - start), 0.0, 1.0);
}

double Ease(double t, double start, double end) {
    const double u = Segment(t, start, end);
    return u * u * (3 - 2 * u);
}

double Slow(double t, double start, double end) {
    const double u = Segment(t, start, end);
    return u * u * u * (u * (u * 6 - 15) + 10);
}

} // namespace

namespace CurrentBootMath {

Profile ProfileForSize(QSize size) {
    if (size.width() > size.height() && size.width() >= 960) {
        return Profile::TV;
    }
    return size.width() < 600 ? Profile::Phone : Profile::Tablet;
}

std::vector<Track> Compose(int count, Profile profile) {
    struct Voice {
        double launch;
        double land;
        double turn;
        double end;
        double angle;
        double bend;
    };
    static constexpr Voice voices[]{
        {0, 1.77, 2.16, 3.62, 0.087, 1},       {0.115, 1.95, 2.38, 3.79, 0.064, -0.28},
        {0.24, 2.08, 2.45, 4.02, -0.08, 0.63}, {0.3, 2.01, 2.65, 3.96, 0.11, -0.9},
        {0.37, 2.02, 2.77, 4.34, 0.038, -0.42}, {0.45, 2.19, 2.74, 4.27, -0.047, 0.75},
        {0.54, 2.07, 2.89, 4.62, -0.095, -1}, {0.55, 2.27, 2.88, 4.74, -0.101, 0.11},
        {0.6, 2.53, 3.14, 4.7, -0.055, 0.43}, {0.7, 2.76, 3.1, 4.98, -0.147, 0.88},
    };
    static constexpr int casting[]{0, 5, 2, 9, 1, 6, 3, 7, 4, 8};
    if (count <= 0) {
        return {};
    }
    count = std::min(count, MaxGames);
    const Layout& layout = LayoutFor(profile);
    const bool tv = profile == Profile::TV;
    const int lanes = static_cast<int>(std::ceil(std::sqrt(count / 7.0)));
    const int columns = (count + lanes - 1) / lanes;
    std::vector<Track> tracks;
    tracks.reserve(count);
    for (int k = 0; k < count; ++k) {
        const int index = count == 10 ? casting[k] : k;
        const double rank = count == 1 ? 0.43 : static_cast<double>(k) / (count - 1);
        const int slot = qRound(rank * 9);
        auto [x, y, side] = count == 1 ? layout.single : layout.anchors[slot];
        auto [launch, land, turn, end, angle, bend] = voices[slot];
        if (count == 1) {
            bend = 0.66;
        } else if (count > 10) {
            const double u = 1 - (k / lanes + 0.5) / columns;
            const double v = (k % lanes + 0.5) / lanes - 0.5;
            const double crest = 4 * u * (1 - u);
            const double along = tv ? layout.width * 0.66 : layout.height * 0.6;
            const double across = tv ? layout.height * 0.49 : layout.width * 0.55;
            const double main = (tv ? layout.width * 0.04 : layout.height * 0.064) + u * along;
            const double cross = (tv ? layout.height * (0.65 - 0.29 * crest)
                                     : layout.width * (0.36 + 0.28 * crest)) +
                                 across * v;
            x = tv ? main : cross;
            y = tv ? cross : main;
            side = std::min(along / columns, across / lanes) * 0.7;
            angle *= 0.38;
            launch = 0.63 * rank + 0.1 * v;
            land = 1.79 + 0.87 * rank + 0.06 * v;
            turn = 2.45 + 0.86 * rank + 0.073 * v;
            end = 3.51 + 1.34 * rank + 0.25 * v;
            bend = 1.6 * v;
        }
        tracks.push_back({index, k, count, rank, x, y, side, launch, land, turn, end, angle, bend});
    }
    return tracks;
}

MarkPose EvaluateMark(double t, bool has_games, Profile profile,
                      const std::optional<QPointF>& dock_mark_center,
                      std::optional<double> dock_mark_height) {
    const Layout& layout = LayoutFor(profile);
    const bool tv = profile == Profile::TV;
    const QPointF center = dock_mark_center.value_or(layout.mark_center);
    const double height = dock_mark_height.value_or(layout.mark_height);
    const double show = Slow(t, 1.2, 2.53);
    const double dock = Slow(t, 6.85, 7.81);
    const double gather = has_games ? Slow(t, 2.63, 5.32) : 1;
    const double close = has_games ? Slow(t, 4.76, 5.94) : 1;
    const double swell = 4 * gather * (1 - gather);
    const double x = std::lerp(layout.source.x(), layout.width / 2, gather) +
                     (tv ? 0.015 : -0.058) * layout.width * swell +
                     (1 - show) * layout.width * 0.035;
    const double y = std::lerp(layout.source.y(), tv ? 540 : layout.lock_y, gather) +
                     (tv ? -0.072 : 0.012) * layout.height * swell +
                     (1 - show) * layout.height * 0.022;
    const double size = layout.source_scale * std::lerp(0.85 + 0.15 * show, 1.1, gather);
    const double flex = Slow(t, 4.41, 5.16) - Slow(t, 5.16, 5.99);
    const double scale = std::lerp(size, layout.lock_scale, close) * (1 + 0.037 * flex);
    return {std::lerp(x, center.x(), dock),
            std::lerp(std::lerp(y, layout.lock_y, close), center.y(), dock) -
                layout.arc * std::sin(pi * dock),
            std::lerp(scale, height / MarkHeight, dock),
            -0.105 * (1 - gather) - 0.061 * swell + 0.028 * flex,
            show,
            dock};
}

QPointF ContactPoint(const MarkPose& mark) {
    return {mark.x - 42 * mark.scale, mark.y - 56 * mark.scale};
}

TilePose EvaluateTile(const Track& track, double t, const MarkPose& mark, Profile profile) {
    const Layout& layout = LayoutFor(profile);
    const bool tv = profile == Profile::TV;
    const double length = tv ? layout.width : layout.height;
    const double width = tv ? layout.height : layout.width;
    const double main = tv ? track.x : track.y;
    const double cross = tv ? track.y : track.x;
    const double rank = track.rank;
    const double bend = track.bend;
    const double lead = Segment(t, track.launch, track.land);
    const double approach = std::pow(1 - lead, 2.48);
    const double travel = t - 2.38;
    const double depth = track.count > 10 ? 0.13 : 1;
    const double lift = 4 * lead * (1 - lead) * (1 - 0.47 * rank);
    const double carry = (0.029 + 0.013 * bend * depth) * travel;
    const double entry = rank == 0 ? 0.025 : 0.116 + 0.105 * rank;
    const double along = main - (main + length * entry) * approach + length * carry;
    const double sweep = tv ? 0.292 + 0.102 * bend - 0.101 * rank
                            : 0.116 + 0.089 * bend - 0.053 * rank;
    const double start = width * (tv ? 0.83 - 0.16 * bend : 0.19 + 0.16 * bend);
    const double drift = width * (0.043 - 0.099 * rank + 0.012 * bend) * travel * depth;
    const double curve = (0.335 - cross / width) * width * lift * lift * 0.36 -
                         width * sweep * lift * lift * (tv ? 0.53 : 0.83);
    const double across = std::lerp(cross, start, approach) + (tv ? 1 : -1) * (drift + curve);
    const QPointF aim = ContactPoint(mark);
    const double u = Segment(t, track.turn, track.end);
    const double enter = u * u * (2.54 - 1.54 * u);
    const double arc = 4 * enter * (1 - enter);
    const double curl = width * (0.012 + 0.067 * bend - 0.12 * rank * rank * rank) * arc;
    const double glide = length * (-0.005 + 0.021 * bend + 0.018 * rank) * arc;
    const double size = track.side *
                        (1 + 1.44 * approach + 0.16 * lift * lift + 0.043 * bend * travel * depth) *
                        std::pow(1 - std::pow(enter, 1.76 + 0.42 * bend + 0.25 * rank), 1.22);
    const double x = std::lerp(tv ? along : across, aim.x(), enter) + (tv ? glide : -curl);
    const double y = std::lerp(tv ? across : along, aim.y(), enter) + (tv ? curl : glide);
    const double tilt = (track.angle * (1 + travel * 0.31) + (tv ? -1 : 1) * 0.29 * approach +
                         0.09 * bend * lift * lift + 0.143 * bend * arc) *
                        (1 - enter);
    const double fade = Ease(t, track.launch, track.launch + 0.26);
    const bool visible = fade > 0 && enter < 0.989 && x + size >= 0 && x - size <= layout.width &&
                         y + size >= 0 && y - size <= layout.height;
    return {x, y, size, tilt, fade, enter, visible};
}

double Duration(int game_count) {
    return game_count > 0 ? 7.81 : 7.81 - MarkOnlyOffset;
}

double SkipTarget(int game_count, double current) {
    const double duration = Duration(game_count);
    constexpr double DissolveLead = 0.82;
    return current + DissolveLead < duration ? duration - DissolveLead : duration;
}

} // namespace CurrentBootMath

namespace {

int TileResolution(std::size_t count) {
    if (count <= 36) {
        return 256;
    }
    if (count <= 180) {
        return 144;
    }
    if (count <= 540) {
        return 96;
    }
    return count <= 1800 ? 64 : 48;
}

void DrawTitle(QPainter& painter, const QString& title, double side) {
    const QStringList words = title.simplified().split(QLatin1Char(' '));
    const double width = side * 0.82;
    double size = side * (title.size() < 18 ? 0.15 : title.size() < 26 ? 0.125 : 0.108);
    QStringList lines;
    for (;;) {
        painter.setFont(DisplayFont(qRound(size)));
        const QFontMetricsF metrics(painter.font());
        lines.clear();
        QString line;
        for (const QString& word : words) {
            const QString next = line.isEmpty() ? word : line + QLatin1Char(' ') + word;
            if (!line.isEmpty() && metrics.horizontalAdvance(next) > width) {
                lines.append(line);
                line = word;
                if (lines.size() == 16) {
                    break;
                }
            } else {
                line = next;
            }
        }
        if (lines.size() < 16) {
            lines.append(line);
        }
        if (lines.size() * size * 1.02 < width || size <= side * 0.045) {
            break;
        }
        size *= 0.9;
    }
    const QFontMetricsF metrics(painter.font());
    double y = side * 0.91 - metrics.descent();
    for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
        painter.save();
        painter.translate(side * 0.09, y);
        painter.scale(width / std::max(width, metrics.horizontalAdvance(*it)), 1);
        painter.drawText(QPointF(), *it);
        painter.restore();
        y -= size * 1.02;
    }
}

QRectF CenterSquare(const QPixmap& icon) {
    const int side = std::min(icon.width(), icon.height());
    return {(icon.width() - side) / 2.0, (icon.height() - side) / 2.0, qreal(side), qreal(side)};
}

QPixmap TileMask(int side) {
    QPixmap mask(side, side);
    mask.fill(Qt::transparent);
    QPainter painter(&mask);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(Qt::white);
    painter.drawRoundedRect(mask.rect(), side * 0.103, side * 0.103);
    return mask;
}

QPixmap MakeTile(const BigPictureBootOverlay::GameEntry& game, QRgb color, const QPixmap& mask) {
    QPixmap tile(mask.size());
    tile.fill(Qt::transparent);
    QPainter painter(&tile);
    if (game.icon.isNull()) {
        painter.fillRect(tile.rect(), QColor::fromRgb(color));
        painter.setPen(QColor::fromRgb(color == 0x22232e ? 0xffffff : 0x150c14));
        DrawTitle(painter, game.title, tile.width());
    } else {
        if (game.icon.hasAlphaChannel()) {
            painter.fillRect(tile.rect(), QColor::fromRgb(0x12131a));
        }
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawPixmap(tile.rect(), game.icon, CenterSquare(game.icon));
    }
    painter.setCompositionMode(QPainter::CompositionMode_DestinationIn);
    painter.drawPixmap(0, 0, mask);
    return tile;
}

} // namespace

BigPictureBootOverlay::BigPictureBootOverlay(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("spotlightBigPictureBoot"));
    hide();
    setFocusPolicy(Qt::StrongFocus);
    QImage image(QStringLiteral(":/img/lichii_mark.png"));
    if (image.isNull()) {
        image.load(QStringLiteral(":/img/lichii.ico"));
    }
    SetMarkImage(image);
    timer.setInterval(16);
    timer.setTimerType(Qt::PreciseTimer);
    connect(&timer, &QTimer::timeout, this, [this] {
        const double seconds = start_time + elapsed.nsecsElapsed() / 1.0e9;
        if (seconds >= TotalDuration()) {
            Finish(false);
        } else {
            current = seconds;
            update();
        }
    });
}

void BigPictureBootOverlay::SetGames(std::vector<GameEntry> entries) {
    if (entries.size() > MaxGames) {
        entries.resize(MaxGames);
    }
    games = std::move(entries);
    tiles.clear();
    tiles.resize(games.size());
    tile_mask = games.empty() ? QPixmap() : TileMask(TileResolution(games.size()));
    tracks.clear();
    next_tile = 0;
    Seek(0);
}

void BigPictureBootOverlay::SetMarkImage(const QImage& mark_image) {
    const QImage image = mark_image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    QRect bounds;
    for (int y = 0; y < image.height(); ++y) {
        const auto* row = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        int left = 0;
        int right = image.width() - 1;
        while (left <= right && !qAlpha(row[left])) {
            ++left;
        }
        if (left > right) {
            continue;
        }
        while (!qAlpha(row[right])) {
            --right;
        }
        bounds |= QRect(left, y, right - left + 1, 1);
    }
    mark = bounds.isEmpty() ? QPixmap() : QPixmap::fromImage(image.copy(bounds));
    update();
}

void BigPictureBootOverlay::SetDockTarget(QPointF mark_center, qreal mark_height,
                                          QPointF wordmark_center, qreal wordmark_pixel_size) {
    dock = Dock{mark_center, mark_height, wordmark_center, wordmark_pixel_size};
    update();
}

void BigPictureBootOverlay::SetChromelessLanding(bool chromeless) {
    chromeless_landing = chromeless;
    if (chromeless_landing) {
        dock.reset();
    }
    update();
}

void BigPictureBootOverlay::Start() {
    Seek(0);
    show();
    if (parentWidget()) {
        raise();
    }
    setFocus();
    elapsed.start();
    timer.start();
}

void BigPictureBootOverlay::Stop() {
    timer.stop();
    hide();
}

void BigPictureBootOverlay::Skip() {
    Finish(true);
}

void BigPictureBootOverlay::Finish(bool skipped) {
    if (IsFinished()) {
        return;
    }
    current = TotalDuration();
    Stop();
    if (skipped) {
        const QPointer<BigPictureBootOverlay> guard(this);
        emit Skipped();
        if (!guard) {
            return;
        }
    }
    emit Finished();
}

void BigPictureBootOverlay::Seek(double seconds) {
    if (seconds >= TotalDuration()) {
        Finish(false);
        return;
    }
    start_time = current = std::max(0.0, seconds);
    if (IsRunning()) {
        elapsed.restart();
    }
    update();
}

double BigPictureBootOverlay::CurrentTime() const {
    return current;
}

double BigPictureBootOverlay::TotalDuration() const {
    return CurrentBootMath::Duration(static_cast<int>(games.size()));
}

bool BigPictureBootOverlay::IsRunning() const {
    return timer.isActive();
}

bool BigPictureBootOverlay::IsFinished() const {
    return current >= TotalDuration();
}

void BigPictureBootOverlay::keyPressEvent(QKeyEvent* event) {
    event->accept();
    Skip();
}

void BigPictureBootOverlay::mousePressEvent(QMouseEvent* event) {
    event->accept();
    Skip();
}

void BigPictureBootOverlay::DrawTiles(QPainter& painter, double t,
                                      const CurrentBootMath::MarkPose& pose) {
    const auto prepare = [this](std::size_t index) {
        auto& game = games[index];
        tiles[index] = MakeTile(game, Palette[index % std::size(Palette)], tile_mask);
        game = {};
    };
    const auto limit = games.size() <= 180 ? games.size() : std::min(games.size(), next_tile + 96);
    for (; next_tile < limit; ++next_tile) {
        if (tiles[next_tile].isNull()) {
            prepare(next_tile);
        }
    }
    const Layout& layout = LayoutFor(profile);
    painter.setClipRect(QRectF(0, 0, layout.width, layout.height));
    for (auto it = tracks.crbegin(); it != tracks.crend(); ++it) {
        if (t <= it->launch || t >= it->end) {
            continue;
        }
        const auto tile = CurrentBootMath::EvaluateTile(*it, t, pose, profile);
        if (!tile.visible) {
            continue;
        }
        const auto index = static_cast<std::size_t>(it->index);
        if (!games[index].icon.isNull()) {
            prepare(index);
        }
        const double side = tile.size;
        const QRectF box(-side / 2, -side / 2, side, side);
        painter.save();
        painter.setOpacity(tile.fade * (1 - Ease(tile.enter, 0.81, 0.989)));
        painter.translate(tile.x, tile.y);
        painter.rotate(qRadiansToDegrees(tile.tilt));
        if (!tiles[index].isNull()) {
            painter.drawPixmap(box, tiles[index], tiles[index].rect());
        } else {
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor::fromRgb(Palette[index % std::size(Palette)]));
            painter.drawRoundedRect(box, side * 0.103, side * 0.103);
        }
        painter.restore();
    }
}

void BigPictureBootOverlay::paintEvent(QPaintEvent*) {
    const double t = current + (games.empty() ? MarkOnlyOffset : 0);
    if (t >= 7.81 || size().isEmpty()) {
        return;
    }
    const auto next_profile = CurrentBootMath::ProfileForSize(size());
    if (profile != next_profile || tracks.size() != games.size()) {
        profile = next_profile;
        tracks = CurrentBootMath::Compose(static_cast<int>(games.size()), profile);
    }
    const Layout& layout = LayoutFor(profile);
    const double scale = std::min(width() / layout.width, height() / layout.height);
    const QPointF offset((width() - layout.width * scale) / 2,
                         (height() - layout.height * scale) / 2);
    const Dock target = dock ? Dock{(dock->mark_center - offset) / scale, dock->mark_height / scale,
                                    (dock->wordmark_center - offset) / scale,
                                    dock->wordmark_pixel_size / scale}
                             : Dock{layout.mark_center, layout.mark_height, layout.name_center,
                                    layout.dock_name_size};
    const double pose_t = chromeless_landing ? std::min(t, 6.85) : t;
    const auto pose = CurrentBootMath::EvaluateMark(pose_t, !games.empty(), profile,
                                                    target.mark_center, target.mark_height);
    QPainter painter(this);
    const double chromeless_fade = 1 - Ease(t, 6.95, 7.81);
    painter.setOpacity(chromeless_landing ? chromeless_fade : (1 - Ease(t, 7.17, 7.81)));
    painter.fillRect(rect(), QColor::fromRgb(0x0b0c10));
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    painter.translate(offset);
    painter.scale(scale, scale);
    const double opacity = chromeless_landing ? chromeless_fade : (1 - Ease(t, 7.73, 7.81));
    const double show = games.empty() ? Ease(t, MarkOnlyOffset, 5.64) : pose.show;
    if (show > 0 && !mark.isNull()) {
        const double v = Segment(t, MarkOnlyOffset, 5.91) - 1;
        const double pop = games.empty() ? 1 + v * v * (1.7 * v + 0.7) : 1;
        const double height = MarkHeight * pose.scale * pop;
        const double width = height * mark.width() / mark.height();
        painter.save();
        painter.setOpacity(opacity * show);
        painter.translate(pose.x, pose.y);
        painter.rotate(qRadiansToDegrees(pose.angle));
        painter.drawPixmap(QRectF(-width / 2, -height / 2, width, height), mark, mark.rect());
        painter.restore();
    }
    if (t < 5.1 && !games.empty()) {
        DrawTiles(painter, t, pose);
    }
    if (t > 5.44) {
        const bool tv = profile == Profile::TV;
        const double d = pose.dock;
        const double rise = std::pow(1 - Segment(t, 5.44, 6.19), 2.4);
        const double name_y = layout.name_y + (tv ? 50 : layout.name_size * 0.37) * rise;
        const double x = std::lerp(layout.width / 2, target.wordmark_center.x(), d) +
                         (tv ? 91 : layout.arc) * std::sin(pi * d);
        const double y = std::lerp(name_y, target.wordmark_center.y(), d) -
                         (tv ? 38 : layout.arc * 0.42) * std::sin(pi * d);
        const double size = std::lerp(layout.name_size, target.wordmark_pixel_size, d);
        const QString name = QStringLiteral("Lichii");
        painter.setOpacity(opacity * Ease(t, 5.44, 5.94));
        painter.setPen(Qt::white);
        painter.setFont(DisplayFont(134));
        painter.translate(x, y);
        painter.scale(size / 134, size / 134);
        painter.drawText(-QFontMetricsF(painter.font()).tightBoundingRect(name).center(), name);
    }
}

} // namespace Spotlight
