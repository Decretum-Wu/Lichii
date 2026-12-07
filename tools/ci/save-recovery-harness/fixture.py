import hashlib
import os
import struct
from datetime import datetime, timezone
from pathlib import Path

PROFILE = "1032547698BADCFE0123456789ABCDEF"
ORPHAN = "2F9751B96431EA804C049BB3EDF81267"
PROFILE_NAME = "Fixture Player"
PROFILE_DATA = Path("nand/system/save/8000000000000010/su/avators/profiles.dat")
COLLISION = "01007EF00011E000"
ORPHAN_ONLY = "0400C3F00006E000"
PROFILE_ONLY = "0100152000022000"
DESTINATION_DATE = datetime(2026, 4, 6, 12, tzinfo=timezone.utc)
ORPHAN_DATE = datetime(2026, 11, 23, 12, tzinfo=timezone.utc)


def prepare(user: Path, custom_saves: bool) -> Path:
    user.mkdir()
    nand = user / "nand"
    profile_dat = user / PROFILE_DATA
    profile_dat.parent.mkdir(parents=True)
    uuid_le = bytes.fromhex(PROFILE)[::-1]
    data = struct.pack("<16x16s16sQ32s", uuid_le, uuid_le, 0, PROFILE_NAME.encode("ascii"))
    profile_dat.write_bytes(data.ljust(0x650, b"\0"))

    save_dir = user / "test-saves" if custom_saves else nand
    if custom_saves:
        ini = user / "config/qt-config.ini"
        ini.parent.mkdir()
        ini.write_text(f"[Data%20Storage]\nsave_directory={save_dir.as_posix()}\n",
                       encoding="utf-8")
    root = save_dir / "user/save/0000000000000000"
    for owner, title, modified, text in (
        (PROFILE, COLLISION, DESTINATION_DATE, "Existing save in Fixture Player"),
        (PROFILE, PROFILE_ONLY, DESTINATION_DATE, "This save belongs only to Fixture Player"),
        (ORPHAN, COLLISION, ORPHAN_DATE, "Different save for the same title in the orphan"),
        (ORPHAN, ORPHAN_ONLY, ORPHAN_DATE, "This save belongs only to the orphan"),
    ):
        title_dir = root / owner / title
        title_dir.mkdir(parents=True)
        save = title_dir / "progress.dat"
        save.write_text(text + "\n", encoding="ascii")
        timestamp = modified.timestamp()
        for path in (save, title_dir, title_dir.parent):
            os.utime(path, (timestamp, timestamp))
    return root


def stamp(path: Path) -> list:
    return [hashlib.sha256(path.read_bytes()).hexdigest(), path.stat().st_mtime_ns]


def manifest(root: Path) -> dict:
    return {
        path.relative_to(root).as_posix(): stamp(path)
        for path in sorted(root.rglob("*"))
        if path.is_file()
    }
