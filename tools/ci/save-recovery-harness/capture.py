import ctypes
import ctypes.wintypes as wt
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fixture import PROFILE_NAME, manifest, prepare


def require_hosted_windows():
    if sys.platform != "win32" or os.environ.get("GITHUB_ACTIONS") != "true" or \
            os.environ.get("RUNNER_ENVIRONMENT") != "github-hosted":
        raise SystemExit("Use a GitHub-hosted Windows runner; do not run on a device.")


def windows(pid):
    found = {}

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def visit(hwnd, _):
        owner = wt.DWORD()
        user32.GetWindowThreadProcessId(wt.HWND(hwnd), ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(wt.HWND(hwnd)):
            buf = ctypes.create_unicode_buffer(512)
            user32.GetWindowTextW(wt.HWND(hwnd), buf, len(buf))
            found[hwnd] = buf.value
        return True

    user32.EnumWindows(visit, 0)
    return found


def wait_for_window(proc, title):
    deadline = time.monotonic() + 75
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"Lichii exited early: {proc.returncode:#x}")
        for hwnd, visible_title in windows(proc.pid).items():
            if visible_title == title:
                return hwnd
        time.sleep(0.25)
    raise RuntimeError(f"Did not see {title!r}. Lichii windows: {list(windows(proc.pid).values())}")


def capture(hwnd, path):
    if user32.GetForegroundWindow() != hwnd:
        user32.SetForegroundWindow(wt.HWND(hwnd))
        time.sleep(0.25)
    if user32.GetForegroundWindow() != hwnd:
        raise RuntimeError(f"Cannot foreground {path.stem}; refusing to capture a covered window")
    rect = wt.RECT()
    if dwmapi.DwmGetWindowAttribute(wt.HWND(hwnd), 9, ctypes.byref(rect), ctypes.sizeof(rect)):
        if not user32.GetWindowRect(wt.HWND(hwnd), ctypes.byref(rect)):
            raise ctypes.WinError()
    user32.SetCursorPos(user32.GetSystemMetrics(0) - 2, 0)
    time.sleep(0.5)
    ImageGrab.grab(bbox=(rect.left, rect.top, rect.right, rect.bottom), all_screens=True).save(path)


def automation():
    import comtypes.client

    api = comtypes.client.GetModule("UIAutomationCore.dll")
    return comtypes.client.CreateObject(
        "{ff48dba4-60ef-4201-aa87-54103eef594e}", interface=api.IUIAutomation), api


def controls(hwnd):
    return uia.ElementFromHandle(hwnd).FindAll(4, uia.CreateTrueCondition())


def accessible_names(hwnd):
    elements = controls(hwnd)
    return sorted({element.CurrentName for i in range(elements.Length)
                   if (element := elements.GetElement(i)).CurrentName and
                   not element.CurrentIsOffscreen})


def invoke_button(hwnd, name):
    elements = controls(hwnd)
    for i in range(elements.Length):
        element = elements.GetElement(i)
        if (element.CurrentControlType == 50000 and element.CurrentName == name and
                element.CurrentIsEnabled and not element.CurrentIsOffscreen):
            element.GetCurrentPattern(10000).QueryInterface(uia_api.IUIAutomationInvokePattern).Invoke()
            return
    raise RuntimeError(f"No enabled button {name!r}; controls: {accessible_names(hwnd)}")


def main():
    require_hosted_windows()
    global user32, dwmapi, ImageGrab, uia, uia_api
    user32, dwmapi = ctypes.windll.user32, ctypes.windll.dwmapi
    user32.GetForegroundWindow.restype = wt.HWND
    user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    from PIL import ImageGrab

    target = json.loads(Path(__file__).with_name("target.json").read_text(encoding="utf-8"))
    mode = target["mode"]
    if mode not in {"baseline", "recovery"}:
        raise ValueError(f"Unknown screenshot mode {mode!r}")
    if mode == "recovery":
        uia, uia_api = automation()

    out = Path(sys.argv[1]).resolve()
    out.mkdir()
    temp = Path(os.environ["RUNNER_TEMP"]).resolve(strict=True)
    app = temp / "save-recovery-app"
    (exe,) = app.rglob("lichii.exe")
    if exe.resolve(strict=True) != exe:
        raise RuntimeError(f"Executable is not directly inside the scratch artifact: {exe}")
    user = exe.parent / "user"
    save_root = prepare(user)
    before = manifest(save_root)
    summary = {
        "target": target,
        "before": before,
        "windows": {},
    }
    proc = subprocess.Popen([str(exe)], cwd=exe.parent)
    user32.AllowSetForegroundWindow(proc.pid)
    try:
        title = "Orphaned Profiles Detected!" if mode == "baseline" else "Recover save data"
        dialog = wait_for_window(proc, title)
        if mode == "baseline":
            capture(dialog, out / "00-legacy-warning.png")
        else:
            capture(dialog, out / "01-recover-save-data.png")
            summary["windows"][title] = accessible_names(dialog)
            invoke_button(dialog, "Merge into a profile")
            picker = wait_for_window(proc, "Choose a profile")
            names = accessible_names(picker)
            summary["windows"]["Choose a profile"] = names
            if not any(PROFILE_NAME in name for name in names):
                raise RuntimeError("The profile picker did not show the fixture profile")
            invoke_button(picker, "OK")
            conflicts = wait_for_window(proc, "Review save conflicts")
            capture(conflicts, out / "02-review-save-conflicts.png")
            summary["windows"]["Review save conflicts"] = accessible_names(conflicts)
    except Exception:
        summary["failure_windows"] = list(windows(proc.pid).values())
        ImageGrab.grab(all_screens=True).save(out / "error-desktop.png")
        raise
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=10)
        log = user / "log/eden_log.txt"
        if log.is_file():
            shutil.copyfile(log, out / log.name)
        after = manifest(save_root)
        summary["after"] = after
        (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        if before != after:
            raise RuntimeError("A screenshot-only run changed the fake save files")


if __name__ == "__main__":
    main()
