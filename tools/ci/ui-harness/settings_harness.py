#!/usr/bin/env python3
"""Screenshots every page of Lichii's Settings dialog and of one game's settings window.

Launches lichii.exe from <app dir> with a portable user dir whose only game folder is the
make_fixture.py library, opens Settings with Ctrl+, and walks it through UI Automation: each
sidebar button, then each chip of the page, with more shots down pages taller than the window.
A header switch with an "Everyday" button (the nx2 layout) is walked once per mode. Then it
selects a fixture game, opens Game settings with Ctrl+E and walks that window the same way.
Nothing is hard-coded about the categories or chips: they are read from the UIA tree each time.

Usage: settings_harness.py <app dir> <out dir>
"""
import ctypes
import ctypes.wintypes as wt
import json
import re
import subprocess
import sys
import time
import traceback
from pathlib import Path

ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))

import comtypes.client  # noqa: E402
from PIL import ImageChops, ImageGrab  # noqa: E402

user32 = ctypes.windll.user32
kernel32 = ctypes.windll.kernel32
dwmapi = ctypes.windll.dwmapi
user32.GetForegroundWindow.restype = wt.HWND
user32.GetWindow.restype = wt.HWND

UIA = comtypes.client.GetModule("UIAutomationCore.dll")
iuia = comtypes.client.CreateObject("{ff48dba4-60ef-4201-aa87-54103eef594e}", interface=UIA.IUIAutomation)

P_RECT, P_TYPE, P_NAME, P_ENABLED, P_CLASS, P_OFFSCREEN = 30001, 30003, 30005, 30010, 30012, 30022
P_TOGGLE_AVAILABLE, P_TOGGLE_STATE, P_RANGE_AVAILABLE = 30041, 30086, 30033
PROPS = (P_RECT, P_TYPE, P_NAME, P_ENABLED, P_CLASS, P_OFFSCREEN, P_TOGGLE_AVAILABLE, P_TOGGLE_STATE, P_RANGE_AVAILABLE)
RANGE_VALUE_PATTERN = 10003
BUTTON_TYPES = {50000: "Button", 50002: "CheckBox", 50013: "RadioButton", 50007: "ListItem", 50019: "TabItem"}
SCROLLBAR = 50014
WINDOW_CONTROLS = {"minimize", "maximize", "restore", "close", "restore down", "minimize window",
                   "maximize or restore window", "close window"}
MAX_SCROLL_SHOTS = 8

cache = iuia.CreateCacheRequest()
for prop in PROPS:
    cache.AddProperty(prop)

out_dir = Path()
pid = 0
summary = {"notes": [], "pages": []}
shot_index = 0


def note(text):
    print("NOTE:", text, flush=True)
    summary["notes"].append(text)


def slug(text):
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")[:40] or "page"


# Windows

def top_windows(pid):
    found = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def visit(h, _):
        owner = wt.DWORD()
        user32.GetWindowThreadProcessId(h, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(h):
            found.append(h)
        return True

    user32.EnumWindows(visit, 0)
    return found


def window_rect(h):
    r = wt.RECT()
    if dwmapi.DwmGetWindowAttribute(wt.HWND(h), 9, ctypes.byref(r), ctypes.sizeof(r)) != 0:
        user32.GetWindowRect(wt.HWND(h), ctypes.byref(r))
    return r.left, r.top, r.right, r.bottom


def title(h):
    buf = ctypes.create_unicode_buffer(512)
    user32.GetWindowTextW(wt.HWND(h), buf, 512)
    return buf.value


def area(h):
    l, t, r, b = window_rect(h)
    return (r - l) * (b - t)


def key_event(vk, up):
    user32.keybd_event(vk, 0, 2 if up else 0, 0)


def keys(*vks):
    for vk in vks:
        key_event(vk, False)
        time.sleep(0.03)
    for vk in reversed(vks):
        key_event(vk, True)
        time.sleep(0.03)


def activate(h):
    if user32.GetForegroundWindow() == h:
        return
    fg_thread = user32.GetWindowThreadProcessId(user32.GetForegroundWindow(), None)
    me = kernel32.GetCurrentThreadId()
    attached = fg_thread and fg_thread != me and user32.AttachThreadInput(me, fg_thread, True)
    keys(0x87)
    user32.BringWindowToTop(wt.HWND(h))
    user32.SetForegroundWindow(wt.HWND(h))
    if attached:
        user32.AttachThreadInput(me, fg_thread, False)
    time.sleep(0.4)
    if user32.GetForegroundWindow() != h:
        note(f"focus: foreground is {user32.GetForegroundWindow()}, wanted {h}")


def click(x, y):
    user32.SetCursorPos(int(x), int(y))
    time.sleep(0.15)
    user32.mouse_event(0x0002, 0, 0, 0, 0)
    time.sleep(0.06)
    user32.mouse_event(0x0004, 0, 0, 0, 0)


def park_cursor():
    user32.SetCursorPos(user32.GetSystemMetrics(0) - 2, user32.GetSystemMetrics(1) // 2)


def wait_new_window(pid, before, min_width=300, seconds=10):
    end = time.time() + seconds
    while time.time() < end:
        new = [h for h in top_windows(pid) if h not in before]
        new = [h for h in new if window_rect(h)[2] - window_rect(h)[0] > min_width]
        if new:
            return max(new, key=area)
        time.sleep(0.25)
    return None


def fill_work_area(h):
    work = wt.RECT()
    user32.SystemParametersInfoW(0x30, 0, ctypes.byref(work), 0)
    user32.ShowWindow(wt.HWND(h), 9)
    time.sleep(0.3)
    user32.SetWindowPos(wt.HWND(h), None, work.left, work.top, work.right - work.left,
                        work.bottom - work.top, 0x0004 | 0x0010)
    time.sleep(1.0)
    note(f"'{title(h)}' resized to the work area: window {window_rect(h)}")


# UI Automation

def scan(h):
    root = iuia.ElementFromHandle(h)
    found = root.FindAllBuildCache(4, iuia.CreateTrueCondition(), cache)
    elements = []
    for i in range(found.Length):
        e = found.GetElement(i)
        try:
            x, y, w, ht = e.GetCachedPropertyValue(P_RECT)
            elements.append({
                "name": e.GetCachedPropertyValue(P_NAME) or "",
                "type": e.GetCachedPropertyValue(P_TYPE),
                "cls": e.GetCachedPropertyValue(P_CLASS) or "",
                "rect": [int(x), int(y), int(x + w), int(y + ht)],
                "offscreen": bool(e.GetCachedPropertyValue(P_OFFSCREEN)),
                "enabled": bool(e.GetCachedPropertyValue(P_ENABLED)),
                "toggle": bool(e.GetCachedPropertyValue(P_TOGGLE_AVAILABLE)),
                "checked": e.GetCachedPropertyValue(P_TOGGLE_STATE) == 1,
                "range": bool(e.GetCachedPropertyValue(P_RANGE_AVAILABLE)),
                "element": e,
            })
        except Exception as err:  # an element that went away mid-scan
            print("scan:", err)
    return elements


def plain(e):
    return {k: v for k, v in e.items() if k != "element"}


def width(e):
    return e["rect"][2] - e["rect"][0]


def height(e):
    return e["rect"][3] - e["rect"][1]


def center(e):
    return (e["rect"][0] + e["rect"][2]) // 2, (e["rect"][1] + e["rect"][3]) // 2


def buttons(elements, dialog):
    l, t, r, b = dialog
    return [e for e in elements if e["type"] in BUTTON_TYPES and e["name"].strip() and not e["offscreen"]
            and e["enabled"] and width(e) > 0 and height(e) > 0 and e["rect"][0] >= l and e["rect"][2] <= r
            and e["rect"][1] >= t and e["rect"][3] <= b and e["name"].strip().lower() not in WINDOW_CONTROLS]


def dpi_scale(h):
    return (user32.GetDpiForWindow(wt.HWND(h)) or 96) / 96


def find_sidebar(elements, dialog, scale):
    """The column of wide buttons at the dialog's left edge, top to bottom."""
    candidates = [e for e in buttons(elements, dialog) if e["rect"][0] < dialog[0] + 360 * scale
                  and width(e) >= 120 * scale and 28 * scale <= height(e) <= 56 * scale]
    groups = {}
    for e in candidates:
        groups.setdefault((e["rect"][0] // 4, width(e) // 4), []).append(e)
    if not groups:
        return []
    column = max(groups.values(), key=len)
    return sorted(column, key=lambda e: e["rect"][1])


def find_modes(elements, dialog):
    """Header segments next to an "Everyday" button (the nx2 Everyday/Advanced switch)."""
    everyday = [e for e in buttons(elements, dialog) if e["name"].strip() == "Everyday"]
    if not everyday:
        return []
    row = everyday[0]["rect"]
    segments = [e for e in buttons(elements, dialog) if e["toggle"] and abs(e["rect"][1] - row[1]) <= 6
                and abs(height(e) - (row[3] - row[1])) <= 4 and abs(e["rect"][0] - row[0]) < 400]
    return sorted(segments, key=lambda e: e["rect"][0])


def find_chips(elements, dialog, sidebar_right, scale, exclude):
    """The chip bar: checkable buttons 30 px high right of the sidebar, in the topmost rows."""
    candidates = [e for e in buttons(elements, dialog) if e["rect"][0] >= sidebar_right
                  and 27 * scale <= height(e) <= 31.5 * scale and 30 * scale <= width(e) <= 360 * scale
                  and e["name"].strip() not in exclude]
    candidates = [e for e in candidates if e["toggle"]]
    if len(candidates) < 2:
        return []
    candidates.sort(key=lambda e: (e["rect"][1], e["rect"][0]))
    first = candidates[0]
    chips = [e for e in candidates if e["rect"][1] - first["rect"][1] <= 3 * 40 * scale
             and abs(height(e) - height(first)) <= 1]
    return chips if len(chips) >= 2 else []


def vertical_scrollbar(elements, dialog, sidebar_right, scale):
    bars = [e for e in elements if e["type"] == SCROLLBAR and not e["offscreen"] and e["range"]
            and e["rect"][0] >= sidebar_right and height(e) > 200 * scale and height(e) > 2 * width(e)
            and dialog[0] <= e["rect"][0] <= dialog[2]]
    return max(bars, key=height) if bars else None


def range_value(e):
    return e["element"].GetCurrentPattern(RANGE_VALUE_PATTERN).QueryInterface(UIA.IUIAutomationRangeValuePattern)


# Shots

def grab(h):
    return ImageGrab.grab(bbox=window_rect(h), all_screens=True)


def save(image, name):
    image.save(out_dir / f"{name}.png")
    return f"{name}.png"


def same(a, b):
    return a.size == b.size and ImageChops.difference(a.convert("RGB"), b.convert("RGB")).getbbox() is None


def shoot_page(h, label, sidebar_right, scale):
    """One shot of the window, then one more per screen down the page while it scrolls."""
    global shot_index
    shot_index += 1
    base = f"{shot_index:02d}-{label}"
    park_cursor()
    time.sleep(0.6)
    image = grab(h)
    files = [save(image, base)]
    page = {"page": label, "files": files}
    elements = scan(h)
    dialog = window_rect(h)
    bar = vertical_scrollbar(elements, dialog, sidebar_right, scale)
    wheel = False
    if bar is not None:
        try:
            pattern = range_value(bar)
            start, top = pattern.CurrentValue, pattern.CurrentMaximum
            step = max(int(height(bar) * 0.85), 100)
            page["scroll"] = {"value": start, "maximum": top, "step": step}
            value = start
            while value < top and len(files) <= MAX_SCROLL_SHOTS:
                value = min(value + step, top)
                pattern.SetValue(value)
                time.sleep(0.5)
                files.append(save(grab(h), f"{base}-p{len(files) + 1}"))
            if value < top:
                note(f"{label}: stopped after {len(files)} shots at {value} of {top}")
            pattern.SetValue(start)
            time.sleep(0.3)
        except Exception as err:
            note(f"{label}: scroll bar did not scroll ({err}); trying the wheel")
            wheel = True
    if wheel:
        l, t, r, b = dialog
        x, y = (max(sidebar_right, l) + r) // 2, (t + b) // 2
        previous = image
        for _ in range(MAX_SCROLL_SHOTS):
            user32.SetCursorPos(x, y)
            user32.mouse_event(0x0800, 0, 0, ctypes.c_uint32(-120 * 6 & 0xFFFFFFFF).value, 0)
            time.sleep(0.5)
            park_cursor()
            time.sleep(0.2)
            current = grab(h)
            if same(current, previous):
                break
            files.append(save(current, f"{base}-p{len(files) + 1}"))
            previous = current
        if len(files) > 1:
            page["scroll"] = "wheel"
    summary["pages"].append(page)
    print(f"SHOT {label}: {len(files)} file(s)", flush=True)


def press(h, name, near=None):
    """Clicks the visible button with this name (the one closest to near when several match)."""
    dialog = window_rect(h)
    matches = [e for e in buttons(scan(h), dialog) if e["name"].strip() == name]
    if not matches:
        return False
    if near is not None:
        matches.sort(key=lambda e: abs(center(e)[0] - near[0]) + abs(center(e)[1] - near[1]))
    x, y = center(matches[0])
    before = top_windows(pid)
    click(x, y)
    time.sleep(0.9)
    dismiss_popups(h, before, name)
    return True


def dismiss_popups(h, before, cause):
    """Closes any window a click opened (a binding prompt, a file dialog) so the walk can go on."""
    for _ in range(3):
        popups = [w for w in top_windows(pid) if w not in before and w != h and area(w) > 0]
        if not popups:
            return
        note(f"'{cause}' opened '{title(popups[0])}' {window_rect(popups[0])}; closing it")
        save(grab(popups[0]), f"popup-{slug(cause)}")
        activate(popups[0])
        keys(0x1B)
        time.sleep(0.8)
        if user32.IsWindowVisible(wt.HWND(popups[0])):
            user32.PostMessageW(wt.HWND(popups[0]), 0x10, 0, 0)
            time.sleep(0.8)


def walk(h, prefix):
    """Every sidebar category, and every chip of each, in each header mode."""
    activate(h)
    scale = dpi_scale(h)
    dialog = window_rect(h)
    elements = scan(h)
    (out_dir / "uia").mkdir(exist_ok=True)
    (out_dir / "uia" / f"{prefix}-opened.json").write_text(
        json.dumps([plain(e) for e in elements], indent=1), encoding="utf-8")
    modes = find_modes(elements, dialog)
    mode_names = [e["name"].strip() for e in modes]
    note(f"{prefix}: dpi scale {scale}, {len(elements)} UIA elements, header modes {mode_names or 'none'}")
    first = find_sidebar(elements, dialog, scale)
    for mode in mode_names or [None]:
        if mode is not None:
            if first:
                press(h, first[0]["name"].strip(), center(first[0]))
            mode_at = center([e for e in modes if e["name"].strip() == mode][0])
            if not press(h, mode, mode_at):
                note(f"{prefix}: mode '{mode}' not found")
                continue
        elements = scan(h)
        sidebar = find_sidebar(elements, window_rect(h), scale)
        categories = [e["name"].strip() for e in sidebar]
        note(f"{prefix}{' ' + mode if mode else ''}: sidebar {categories}")
        if not sidebar:
            (out_dir / "uia" / f"{prefix}-{slug(mode or 'main')}-no-sidebar.json").write_text(
                json.dumps([plain(e) for e in elements], indent=1), encoding="utf-8")
            continue
        sidebar_right = max(e["rect"][2] for e in sidebar)
        for category in categories:
            at = center(next(e for e in sidebar if e["name"].strip() == category))
            label = f"{prefix}-{slug(category)}" if prefix else slug(category)
            try:
                if not press(h, category, at):
                    note(f"{label}: sidebar button not found")
                    continue
                elements = scan(h)
                chips = find_chips(elements, window_rect(h), sidebar_right, scale, set(mode_names))
                (out_dir / "uia" / f"{label}-{slug(mode or 'main')}.json").write_text(
                    json.dumps([plain(e) for e in elements if e["type"] in BUTTON_TYPES or e["type"] == SCROLLBAR],
                               indent=1), encoding="utf-8")
                chip_names = [e["name"].strip() for e in chips]
                summary.setdefault("layout", {}).setdefault(prefix or "settings", {}).setdefault(
                    mode or "main", {})[category] = chip_names
                if not chips:
                    shoot_page(h, f"{label}-{slug(mode or 'main')}", sidebar_right, scale)
                    continue
                for chip in chips:
                    name = chip["name"].strip()
                    tab = f"{slug(mode)}-{slug(name)}" if mode else slug(name)
                    if not press(h, name, center(chip)):
                        note(f"{label}-{tab}: chip not found")
                        continue
                    shoot_page(h, f"{label}-{tab}", sidebar_right, scale)
            except Exception:
                note(f"{label}: {traceback.format_exc()}")


def close(h):
    for attempt in range(4):
        if not user32.IsWindowVisible(wt.HWND(h)):
            return
        for w in top_windows(pid):
            if w != h and user32.GetWindow(wt.HWND(w), 4) == h:
                note(f"closing '{title(w)}' over the window")
                user32.PostMessageW(wt.HWND(w), 0x10, 0, 0)
                time.sleep(0.8)
        activate(h)
        if attempt < 2:
            keys(0x1B)
        else:
            user32.PostMessageW(wt.HWND(h), 0x10, 0, 0)
        time.sleep(1.5)
    note(f"'{title(h)}' still open after Escape and WM_CLOSE")


# Run

def library_tile(h, titles):
    for e in scan(h):
        if e["type"] == 50007 and not e["offscreen"] and width(e) > 0:
            for name in titles:
                if name in e["name"]:
                    return e
    return None


def main():
    global out_dir, pid
    app_dir, out_dir = Path(sys.argv[1]), Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)
    exe = next(app_dir.rglob("lichii.exe"))
    user = exe.parent / "user"
    (user / "config").mkdir(parents=True, exist_ok=True)
    fixture = Path(__import__("os").environ.get("RUNNER_TEMP", str(out_dir.parent))) / "lichii-fixture"
    listing = subprocess.run([sys.executable, "-I", str(Path(__file__).with_name("make_fixture.py")), str(fixture)],
                             check=True, capture_output=True, text=True).stdout
    titles = [line.split("\t")[3] for line in listing.splitlines() if line.count("\t") == 3]
    (user / "config" / "qt-config.ini").write_text(
        "[UI]\nPaths\\gamedirs\\size=1\n"
        f"Paths\\gamedirs\\1\\path={fixture.as_posix()}\nPaths\\gamedirs\\1\\deep_scan=false\n"
        "Paths\\gamedirs\\1\\expanded=true\n", encoding="ascii")
    note(f"exe {exe}; portable user dir {user}; fixture {len(titles)} games")
    note(f"screen {user32.GetSystemMetrics(0)}x{user32.GetSystemMetrics(1)}")

    proc = subprocess.Popen([str(exe)], cwd=str(exe.parent))
    pid = proc.pid
    user32.AllowSetForegroundWindow(proc.pid)
    main_window = None
    try:
        for _ in range(120):
            if proc.poll() is not None:
                raise RuntimeError(f"lichii exited during startup with code {proc.returncode}")
            owned = [h for h in top_windows(proc.pid) if not user32.GetWindow(wt.HWND(h), 4)]
            if owned:
                main_window = max(owned, key=area)
                break
            time.sleep(0.5)
        if not main_window:
            raise RuntimeError("no main window")
        time.sleep(4)
        note(f"main window '{title(main_window)}' {window_rect(main_window)}")
        activate(main_window)
        save(grab(main_window), "00-library")

        before = top_windows(proc.pid)
        activate(main_window)
        keys(0x11, 0xBC)
        settings = wait_new_window(proc.pid, before)
        if settings:
            time.sleep(1.5)
            fill_work_area(settings)
            walk(settings, "")
            close(settings)
        else:
            note("Settings did not open on Ctrl+,")
            save(ImageGrab.grab(all_screens=True), "settings-missing")

        activate(main_window)
        tile = library_tile(main_window, titles)
        if tile is None:
            note("no library tile for a fixture game")
        else:
            note(f"game settings for '{tile['name']}'")
            click(tile["rect"][0] + width(tile) * 0.3, tile["rect"][1] + height(tile) * 0.3)
            time.sleep(0.8)
            before = top_windows(proc.pid)
            keys(0x11, 0x45)
            game = wait_new_window(proc.pid, before)
            if game:
                time.sleep(1.5)
                fill_work_area(game)
                walk(game, "game")
                close(game)
            else:
                note("Game settings did not open on Ctrl+E")
                save(ImageGrab.grab(all_screens=True), "game-settings-missing")
    except Exception:
        note(f"harness error: {traceback.format_exc()}")
        save(ImageGrab.grab(all_screens=True), "error-desktop")
    finally:
        if proc.poll() is None:
            if main_window:
                user32.PostMessageW(wt.HWND(main_window), 0x10, 0, 0)
            try:
                proc.wait(30)
            except subprocess.TimeoutExpired:
                note("lichii did not exit after WM_CLOSE; killing")
                proc.kill()
        note(f"lichii exit code {proc.returncode}")
        log = user / "log" / "eden_log.txt"
        if log.exists():
            (out_dir / "eden_log.txt").write_bytes(log.read_bytes())
        summary["shots"] = sum(len(p["files"]) for p in summary["pages"])
        (out_dir / "summary.json").write_text(json.dumps(summary, indent=1, default=str), encoding="utf-8")


if __name__ == "__main__":
    main()
