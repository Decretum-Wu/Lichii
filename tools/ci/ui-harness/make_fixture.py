#!/usr/bin/env python3
"""Writes a library fixture for the UI harness: tiny homebrew NROs whose NACP names real games.

Each NRO is a header with an empty text segment followed by an ASET section holding a NACP and,
for some, a generated PNG icon. Lichii lists an NRO by the NACP's application name and uses its
save_data_owner_id as the program id. The files hold no game code or data.

Usage: make_fixture.py <out dir> [extra placeholder games]
"""
import struct
import sys
import zlib
from pathlib import Path

# (file name, title, publisher, program id, icon colour or None)
GAMES = [
    ("super-mario-odyssey", "Super Mario Odyssey", "Nintendo", 0x0100000000010000, None),
    ("zelda-botw", "The Legend of Zelda: Breath of the Wild", "Nintendo", 0x01007EF00011E000, None),
    ("mario-kart-8-deluxe", "Mario Kart 8 Deluxe", "Nintendo", 0x0100152000022000, None),
    ("splatoon-3", "Splatoon 3", "Nintendo", 0x0100C2500FC20000, None),
    ("donkey-kong-bananza", "Donkey Kong Bananza", "Nintendo", 0x040074A01BF12000, None),
    ("celeste", "Celeste", "Maddy Makes Games", 0x01002B30028F6000, (0x7A, 0x3E, 0xC8)),
    ("hollow-knight", "Hollow Knight", "Team Cherry", 0x0100633007D48000, (0x2B, 0x3A, 0x55)),
]

NRO_HEADER_SIZE = 0x80
TEXT_SIZE = 0x1000
ASSET_HEADER_SIZE = 0x38
NACP_SIZE = 0x4000
LANGUAGE_ENTRIES = 16
LANGUAGE_ENTRY_SIZE = 0x300
NACP_VERSION_STRING = 0x3060
NACP_SAVE_DATA_OWNER_ID = 0x3078
NACP_TITLES_DATA_FORMAT = 0x3215


def png(rgb, side=256):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    r, g, b = rgb
    rows = bytearray()
    for y in range(side):
        rows.append(0)
        for x in range(side):
            # A lighter diagonal band, so the icon is plainly a generated placeholder.
            k = 60 if abs(x - y) < side // 8 else 0
            rows += bytes((min(r + k, 255), min(g + k, 255), min(b + k, 255)))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))


def nacp(title, publisher, program_id):
    data = bytearray(NACP_SIZE)
    name = title.encode("utf-8")[:0x1FF]
    dev = publisher.encode("utf-8")[:0xFF]
    for i in range(LANGUAGE_ENTRIES):
        base = i * LANGUAGE_ENTRY_SIZE
        data[base:base + len(name)] = name
        data[base + 0x200:base + 0x200 + len(dev)] = dev
    data[NACP_VERSION_STRING:NACP_VERSION_STRING + 5] = b"1.0.0"
    struct.pack_into("<Q", data, NACP_SAVE_DATA_OWNER_ID, program_id)
    data[NACP_TITLES_DATA_FORMAT] = 0  # uncompressed language entries
    return bytes(data)


def nro(title, publisher, program_id, icon_rgb):
    header = bytearray(NRO_HEADER_SIZE)
    struct.pack_into("<I", header, 0x04, 0)  # module header offset
    header[0x08:0x10] = b"HOMEBREW"
    header[0x10:0x14] = b"NRO0"
    struct.pack_into("<I", header, 0x18, TEXT_SIZE)  # file size up to the assets
    struct.pack_into("<6I", header, 0x20, 0, TEXT_SIZE, TEXT_SIZE, 0, TEXT_SIZE, 0)
    body = bytes(header) + bytes(TEXT_SIZE - NRO_HEADER_SIZE)

    icon = png(icon_rgb) if icon_rgb else b""
    control = nacp(title, publisher, program_id)
    icon_offset = ASSET_HEADER_SIZE
    nacp_offset = icon_offset + len(icon)
    romfs_offset = nacp_offset + len(control)
    asset = b"ASET" + struct.pack("<I6Q", 0, icon_offset if icon else 0, len(icon), nacp_offset,
                                  len(control), romfs_offset, 0)
    assert len(asset) == ASSET_HEADER_SIZE
    return body + asset + icon + control


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    games = list(GAMES)
    for i in range(int(sys.argv[2]) if len(sys.argv) == 3 else 0):
        colour = ((37 * i + 90) % 200 + 30, (71 * i + 40) % 200 + 30, (113 * i + 150) % 200 + 30)
        games.append((f"placeholder-{i + 1:02}", f"Placeholder Game {i + 1:02}", "Lichii UI harness",
                      0x01FF000000000000 + (i + 1) * 0x1000, colour))
    for file_name, title, publisher, program_id, icon in games:
        path = out / (file_name + ".nro")
        path.write_bytes(nro(title, publisher, program_id, icon))
        print(f"{path.name}\t{program_id:016X}\t{'icon' if icon else 'no icon'}\t{title}")


if __name__ == "__main__":
    main()
