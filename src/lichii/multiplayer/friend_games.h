// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <QCoreApplication>
#include <QString>
#include "friend_play/session.h"

namespace FriendLink {

enum class Compatibility { Works, Possible, Unavailable };

struct LocalPlay {
    int consoles;
    QString instructions;
    bool tested{};
    Compatibility status{Compatibility::Possible};
    QString reason = status == Compatibility::Works
                         ? QCoreApplication::translate("FakeOnline", "Tested with two players")
                         : QCoreApplication::translate("FakeOnline", "Local mode, not yet tested");
    bool known{true};

    static LocalPlay Unavailable(const QString& why) {
        return {0, {}, false, Compatibility::Unavailable, why};
    }

    QString StatusText() const {
        if (status == Compatibility::Unavailable) {
            return QCoreApplication::translate("FakeOnline", "Can't be played online");
        }
        return status == Compatibility::Works
                   ? QCoreApplication::translate("FakeOnline", "Works online")
                   : QCoreApplication::translate("FakeOnline", "Might work");
    }
};

inline LocalPlay GameMode(const FriendPlay::Game& game) {
    const auto id = QString::fromStdString(game.title_id).toULongLong(nullptr, 16);
    static constexpr std::uint64_t single_player[]{
        0x010011C028A2A000ULL, 0x010012101468C000ULL, 0x010019A01E2F2000ULL, 0x01001CC00FA1A000ULL,
        0x01002C9022770000ULL, 0x01002DA013484000ULL, 0x010038B015560000ULL, 0x01003EC027CC8000ULL,
        0x010046F022B3A000ULL, 0x010049900F546002ULL, 0x01004C3025908000ULL, 0x01005AC025FDC000ULL,
        0x0100606026F12000ULL, 0x01006BB00C6F0000ULL, 0x01006D0017F7A000ULL, 0x010075D026910000ULL,
        0x01007CD01FAE0000ULL, 0x01007E301AA90000ULL, 0x01007EF00011E000ULL, 0x01008DD013200000ULL,
        0x010090C022978000ULL, 0x0100A00019DE0000ULL, 0x0100A2902051A000ULL, 0x0100B76027538000ULL,
        0x0100B8A026F14000ULL, 0x0100DC70174E0000ULL, 0x0100EB6025964000ULL, 0x0100ECD018EBE000ULL,
        0x0100F2C0115B6000ULL, 0x0100F3400A432000ULL, 0x04000470212CE000ULL, 0x0400101024F7A000ULL,
        0x040012F028BC2000ULL, 0x040019A01E2F2001ULL, 0x040023502410A000ULL, 0x0400245021D2C000ULL,
        0x0400341027E14000ULL, 0x04003DC020784000ULL, 0x0400486024DEC000ULL, 0x0400569027BF4000ULL,
        0x040057C02159A000ULL, 0x0400617024E42000ULL, 0x04006CC0223D2000ULL, 0x040074F013262001ULL,
        0x04007C6028AA8000ULL, 0x04007EF00011E001ULL, 0x04007EF01F8AE000ULL, 0x04008150213A2000ULL,
        0x04008BE0262BC000ULL, 0x04008C6024BB4000ULL, 0x040091C0232EE000ULL, 0x0400921025B32000ULL,
        0x040093D0233B0000ULL, 0x040094B02455C000ULL, 0x04009570209F8000ULL, 0x04009B802881A000ULL,
        0x0400A58024718000ULL, 0x0400C11023B5A000ULL, 0x0400C76024710000ULL, 0x0400CA902660C000ULL,
        0x0400D1E0237CC000ULL, 0x0400DCD01F306000ULL, 0x0400DDB020648000ULL, 0x0400E95004038001ULL,
        0x0400F2C0115B6001ULL, 0x0400FED0215A4000ULL, 0x0400FF500E34A001ULL,
    };
    if (std::ranges::find(single_player, id) != std::end(single_player)) {
        return LocalPlay::Unavailable(
            QCoreApplication::translate("FakeOnline", "Single player only"));
    }
    switch (id) {
    case 0x010027502A090000ULL:
    case 0x01004D300C5AE000ULL:
    case 0x01006BF025E36000ULL:
    case 0x0100704020A44000ULL:
    case 0x0100755004608000ULL:
    case 0x0100CE60261E4000ULL:
    case 0x0100D9F01D474000ULL:
    case 0x0100EA80032EA000ULL:
    case 0x0100F5E0177AC000ULL:
    case 0x04004D300C5AE001ULL:
    case 0x0400FD8022DAA000ULL:
        return LocalPlay::Unavailable(
            QCoreApplication::translate("FakeOnline", "Players must share one console."));
    case 0x010015100B514000ULL:
    case 0x010054400D2E6000ULL:
    case 0x01008F701C074000ULL:
    case 0x0100965017338000ULL:
    case 0x040004F027560000ULL:
    case 0x0400208024DFE000ULL:
    case 0x04008E001F098000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Multiplayer needs one console or the game's online service."));
    case 0x01000F1021FB0000ULL:
    case 0x0400453019AA8001ULL:
    case 0x0400F5802371E000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Multiplayer needs the game's online service."));
    case 0x04005B902517C000ULL:
    case 0x0400A4802437E000ULL:
    case 0x0400D1D02399A000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "This event only works through the game's online service."));
    case 0x0100000000010000ULL:
    case 0x0400000000010000ULL:
    case 0x04003F40232DE000ULL:
    case 0x040041E0212AE000ULL:
    case 0x040074A01BF12000ULL:
    case 0x0400B7C00933A000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Multiplayer needs one console or GameShare."));
    case 0x040032B023CA4000ULL:
    case 0x0400965017338001ULL:
    case 0x0400E88025B1A000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Only same-console play, GameShare or online services are available."));
    case 0x010049900F546000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Only Super Mario Galaxy supports two players on one console."));
    case 0x01006F900BF8E000ULL:
        return LocalPlay::Unavailable(
            QCoreApplication::translate("FakeOnline", "Players need one console or phones."));
    case 0x010099C022B96000ULL:
    case 0x0100FD8022DAA000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Co-Star Mode needs two players on one console."));
    case 0x01009EA00B714000ULL:
        return LocalPlay::Unavailable(QCoreApplication::translate(
            "FakeOnline", "Only split-screen and online ghosts are available."));
    case 0x01000CA004DCA000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "Local wireless"), false};
    case 0x0100152000022000ULL:
    case 0x0400152000022000ULL:
    case 0x0400C3F00006E000ULL:
        return {
            8,
            QCoreApplication::translate("FakeOnline",
                                        "Wireless Play → 1P → Create Room or join host"),
            (id == 0x0100152000022000ULL && (game.version == "4.0.1" || game.version == "1.4.0")) ||
                (id == 0x0400152000022000ULL && game.version == "4.0.1") ||
                (id == 0x0400C3F00006E000ULL && game.version == "1.9.0"),
            Compatibility::Works};
    case 0x010019401051C000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "Quick Battle → Local Wireless"),
                game.version == "1.0.0", Compatibility::Works};
    case 0x01001AE005166000ULL:
    case 0x0100C3601518C000ULL:
        return {6, QCoreApplication::translate("FakeOnline", "Local wireless"), false};
    case 0x01001F5010DFA000ULL:
        return {2,
                QCoreApplication::translate("FakeOnline",
                                            "Trading post → Local wireless (trades only)"),
                false};
    case 0x010028600EBDA000ULL:
        return {4,
                QCoreApplication::translate("FakeOnline",
                                            "3D World → World Map → R → Local Wireless Play"),
                false};
    case 0x01003BC0000A0000ULL:
    case 0x01003C700009C000ULL:
    case 0x0100C2500FC20000ULL:
    case 0x0100F8F0000A2000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "The Shoal → Private Battle"), false};
    case 0x010051F0207B2000ULL:
        return {2, QCoreApplication::translate("FakeOnline", "X → Local Play (exchange only)"),
                false};
    case 0x0100559011740000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "Courier → Play Locally"), false};
    case 0x01005D2011EA8000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "Free-For-All (local wireless)"),
                false};
    case 0x01006A800016E000ULL:
        return {4,
                QCoreApplication::translate("FakeOnline",
                                            "ZR → Local Wireless → Create a Room or join host"),
                game.version == "1.0.0", Compatibility::Works};
    case 0x01006F8002326000ULL:
    case 0x04006F8002326000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "Airport → Via local play"), false};
    case 0x01008EC006BE2000ULL:
        return {2, QCoreApplication::translate("FakeOnline", "Local wireless"), false};
    case 0x0100A3D008C5C000ULL:
    case 0x0400A3D008C5C000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "Poké Portal → Union Circle (local)"),
                false};
    case 0x0100B3F000BE2000ULL:
        return {2, QCoreApplication::translate("FakeOnline", "Wireless Battle"), false};
    case 0x0100BDE00862A000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "Free Play → Local wireless"), false};
    case 0x0100D2F00D5C0000ULL:
        return {4,
                QCoreApplication::translate(
                    "FakeOnline", "Play with Friends → hold L + R + left stick → LAN Play"),
                false};
    case 0x0100D71004694000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "Y → Local Network"), false};
    case 0x0100DCA0064A6000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "ScareScraper → Local Play"), false};
    case 0x0100F43008C44000ULL:
    case 0x0400F43008C44001ULL:
        return {4,
                QCoreApplication::translate("FakeOnline",
                                            "Link Play → Private Battle → Nearby Players"),
                false};
    case 0x040015100B514001ULL:
        return {8,
                QCoreApplication::translate("FakeOnline",
                                            "Bellabel Park → Game Rooms → Local Wireless"),
                false};
    case 0x0400380020056000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "Hideout radio → Local Play"), false};
    case 0x040077201BE50000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "Connect → Local Play → Host or Join"),
                game.version == "1.3.3", Compatibility::Works};
    case 0x04008A90274EC000ULL:
        return {8, QCoreApplication::translate("FakeOnline", "Local wireless"), false};
    case 0x04009360204A8000ULL:
        return {3, QCoreApplication::translate("FakeOnline", "Local wireless"), false};
    case 0x0400A3A01EE4C000ULL:
        return {4, QCoreApplication::translate("FakeOnline", "Pokémon Center PC → Link Play"),
                false};
    case 0x0400D4201C6EA000ULL:
        return {4,
                QCoreApplication::translate("FakeOnline", "Local Play → Create Room or join host"),
                game.version == "5.0.0", Compatibility::Works};
    default:
        return {FriendPlay::MaxPlayers,
                QCoreApplication::translate(
                    "FakeOnline",
                    "Look for Local Wireless or LAN Play. Online services won’t work here."),
                false,
                Compatibility::Possible,
                QCoreApplication::translate("FakeOnline", "We don't know this game yet"),
                false};
    }
}

} // namespace FriendLink
