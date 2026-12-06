#!/usr/bin/env python3
"""Screenshots the new design at several background brightness values.

For each tone: a fresh portable user dir with backgroundTone set, then the home screen, the
Artwork size dropdown, the "More menus" menu, Settings > General, a confirmation dialog from
Settings, and Game settings. At the default tone it also moves the Background brightness slider
in Settings through UI Automation and shoots the live preview.

Usage: tone_harness.py <app dir> <out dir> <tone> [<tone> ...]
"""
import json
import shutil
import subprocess
import sys
import time
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import settings_harness as sh  # noqa: E402
from PIL import ImageGrab  # noqa: E402

user32 = sh.user32


def shot(name, h=None):
    sh.park_cursor() if h is not None else None
    time.sleep(0.5)
    image = sh.grab(h) if h is not None else ImageGrab.grab(all_screens=True)
    sh.save(image, name)
    print("SHOT", name, flush=True)


def screen_shot(name):
    time.sleep(0.6)
    sh.save(ImageGrab.grab(all_screens=True), name)
    print("SHOT", name, flush=True)


def find(h, predicate):
    for e in sh.scan(h):
        if predicate(e) and not e["offscreen"] and sh.width(e) > 0:
            return e
    return None


def named(h, text, exact=False):
    match = (lambda e: e["name"].strip() == text) if exact else (lambda e: text.lower() in e["name"].lower())
    return find(h, lambda e: match(e) and e["type"] in sh.BUTTON_TYPES) or find(h, match)


def click_element(e):
    x, y = sh.center(e)
    sh.click(x, y)


def open_popup(main, name, label):
    e = named(main, name)
    if e is None:
        sh.note(f"{label}: '{name}' not found")
        return
    before = sh.top_windows(sh.pid)
    click_element(e)
    time.sleep(1.0)
    screen_shot(label)
    sh.keys(0x1B)
    time.sleep(0.6)
    for w in sh.top_windows(sh.pid):
        if w not in before:
            user32.PostMessageW(w, 0x10, 0, 0)


def find_slider(h):
    return find(h, lambda e: e["range"] and "brightness" in e["name"].lower()) or \
        find(h, lambda e: e["type"] == 50015 and e["range"])


def run_tone(exe, user, fixture, tone, preview):
    tag = f"tone{tone:+d}".replace("+", "p").replace("-", "m")
    if user.exists():
        shutil.rmtree(user)
    (user / "config").mkdir(parents=True)
    (user / "config" / "qt-config.ini").write_text(
        "[UI]\nPaths\\gamedirs\\size=1\n"
        f"Paths\\gamedirs\\1\\path={fixture.as_posix()}\nPaths\\gamedirs\\1\\deep_scan=false\n"
        "Paths\\gamedirs\\1\\expanded=true\n"
        f"backgroundTone\\default=false\nbackgroundTone={tone}\n", encoding="ascii")
    proc = subprocess.Popen([str(exe)], cwd=str(exe.parent))
    sh.pid = proc.pid
    user32.AllowSetForegroundWindow(proc.pid)
    main = None
    try:
        for _ in range(120):
            if proc.poll() is not None:
                raise RuntimeError(f"lichii exited during startup with code {proc.returncode}")
            owned = [h for h in sh.top_windows(proc.pid) if not user32.GetWindow(sh.wt.HWND(h), 4)]
            if owned:
                main = max(owned, key=sh.area)
                break
            time.sleep(0.5)
        if not main:
            raise RuntimeError("no main window")
        time.sleep(4)
        sh.fill_work_area(main)
        sh.activate(main)
        time.sleep(2)
        shot(f"{tag}-01-home", main)
        open_popup(main, "Artwork size", f"{tag}-02-home-artwork-size")
        sh.activate(main)
        open_popup(main, "Recently played", f"{tag}-03-home-sort")
        sh.activate(main)
        open_popup(main, "More menus", f"{tag}-04-home-more-menu")

        sh.activate(main)
        before = sh.top_windows(proc.pid)
        sh.keys(0x11, 0xBC)
        settings = sh.wait_new_window(proc.pid, before)
        if settings:
            time.sleep(1.5)
            sh.fill_work_area(settings)
            general = named(settings, "General", exact=True)
            if general:
                click_element(general)
                time.sleep(0.8)
            shot(f"{tag}-05-settings-general", settings)
            combo = find(settings, lambda e: e["type"] == 50003 and e["enabled"])
            if combo:
                b = sh.top_windows(proc.pid)
                click_element(combo)
                time.sleep(1.0)
                screen_shot(f"{tag}-06-settings-combo-open")
                sh.keys(0x1B)
                time.sleep(0.5)
            reset = named(settings, "Reset all settings") or named(settings, "Reset", exact=True)
            if reset is None:
                # The reset row sits further down the General page.
                for _ in range(6):
                    x, y = sh.center({"rect": list(sh.window_rect(settings))})
                    user32.SetCursorPos(x + 100, y)
                    user32.mouse_event(0x0800, 0, 0, sh.ctypes.c_uint32(-120 * 6 & 0xFFFFFFFF).value, 0)
                    time.sleep(0.5)
                    reset = named(settings, "Reset all settings") or named(settings, "Reset", exact=True)
                    if reset:
                        break
            if reset:
                b = sh.top_windows(proc.pid)
                click_element(reset)
                time.sleep(1.2)
                screen_shot(f"{tag}-08-dialog-reset")
                sh.keys(0x1B)
                time.sleep(0.8)
                for w in sh.top_windows(proc.pid):
                    if w not in b and w != settings:
                        user32.PostMessageW(w, 0x10, 0, 0)
            else:
                sh.note(f"{tag}: no reset button found")
            if preview:
                chip = named(settings, "UI", exact=True)
                if chip:
                    click_element(chip)
                    time.sleep(1.0)
                    shot(f"{tag}-07-settings-ui", settings)
                slider = find_slider(settings)
                if slider is None:
                    sh.note("brightness slider not found")
                    (sh.out_dir / f"{tag}-uia-settings.json").write_text(
                        json.dumps([sh.plain(e) for e in sh.scan(settings)], indent=1), encoding="utf-8")
                else:
                    pattern = sh.range_value(slider)
                    sh.note(f"slider {slider['name']!r} {pattern.CurrentMinimum}..{pattern.CurrentMaximum} at {pattern.CurrentValue}")
                    for value, name in ((pattern.CurrentMaximum, "max"), (pattern.CurrentMinimum, "min")):
                        pattern.SetValue(value)
                        time.sleep(1.5)
                        shot(f"{tag}-07-settings-preview-{name}", settings)
                        screen_shot(f"{tag}-07-screen-preview-{name}")
                    pattern.SetValue(0)
                    time.sleep(1.0)
                if general:
                    click_element(general)
                    time.sleep(0.8)
            sh.close(settings)
        else:
            sh.note("Settings did not open on Ctrl+,")

        sh.activate(main)
        tile = sh.library_tile(main, titles)
        if tile:
            sh.click(tile["rect"][0] + sh.width(tile) * 0.3, tile["rect"][1] + sh.height(tile) * 0.3)
            time.sleep(0.8)
            before = sh.top_windows(proc.pid)
            sh.keys(0x11, 0x45)
            game = sh.wait_new_window(proc.pid, before)
            if game:
                time.sleep(1.5)
                sh.fill_work_area(game)
                shot(f"{tag}-09-game-settings", game)
                sh.close(game)
            else:
                sh.note("Game settings did not open")
            sh.activate(main)
            sx, sy = sh.center(tile)
            b = sh.top_windows(proc.pid)
            user32.SetCursorPos(sx, sy)
            time.sleep(0.2)
            user32.mouse_event(0x0008, 0, 0, 0, 0)
            time.sleep(0.05)
            user32.mouse_event(0x0010, 0, 0, 0, 0)
            time.sleep(1.0)
            screen_shot(f"{tag}-10-game-context-menu")
            sh.keys(0x1B)
            time.sleep(0.5)
    except Exception:
        sh.note(f"{tag}: {traceback.format_exc()}")
        screen_shot(f"{tag}-error")
    finally:
        if proc.poll() is None:
            if main:
                user32.PostMessageW(sh.wt.HWND(main), 0x10, 0, 0)
            try:
                proc.wait(30)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(10)
        log = user / "log" / "eden_log.txt"
        if log.exists():
            (sh.out_dir / f"{tag}-eden_log.txt").write_bytes(log.read_bytes())


def main():
    global titles
    app_dir, out_dir = Path(sys.argv[1]), Path(sys.argv[2])
    tones = [int(t) for t in sys.argv[3:]] or [-25, 0, 100]
    out_dir.mkdir(parents=True, exist_ok=True)
    sh.out_dir = out_dir
    exe = next(p for p in app_dir.rglob("*.exe") if p.name.lower() in ("lichii.exe", "eden.exe", "yuzu.exe"))
    user = exe.parent / "user"
    fixture = Path(__import__("os").environ.get("RUNNER_TEMP", str(out_dir.parent))) / "lichii-fixture"
    listing = subprocess.run([sys.executable, "-I", str(Path(__file__).with_name("make_fixture.py")), str(fixture)],
                             check=True, capture_output=True, text=True).stdout
    titles = [line.split("\t")[3] for line in listing.splitlines() if line.count("\t") == 3]
    for tone in tones:
        run_tone(exe, user, fixture, tone, preview=(tone == 0))
    (out_dir / "summary.json").write_text(json.dumps(sh.summary, indent=1, default=str), encoding="utf-8")


titles = []
if __name__ == "__main__":
    main()
