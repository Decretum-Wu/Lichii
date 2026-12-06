using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Text;

public static class Win {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct MONITORINFO { public int cbSize; public RECT rcMonitor; public RECT rcWork; public int dwFlags; }
    [StructLayout(LayoutKind.Sequential)]
    public struct MOUSEINPUT { public int dx, dy; public uint mouseData, dwFlags, time; public IntPtr dwExtraInfo; }
    [StructLayout(LayoutKind.Sequential)]
    public struct KEYBDINPUT { public ushort wVk, wScan; public uint dwFlags, time; public IntPtr dwExtraInfo; }
    [StructLayout(LayoutKind.Explicit)]
    public struct InputUnion { [FieldOffset(0)] public MOUSEINPUT mi; [FieldOffset(0)] public KEYBDINPUT ki; }
    [StructLayout(LayoutKind.Sequential)]
    public struct INPUT { public uint type; public InputUnion u; }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct DEVMODE {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
        public int dmFields, dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
        public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2, dmPanningWidth, dmPanningHeight;
    }

    public delegate bool EnumProc(IntPtr hwnd, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr lp);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool IsZoomed(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr hwnd, out RECT r);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr hwnd, ref POINT p);
    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW")] public static extern IntPtr GetWindowLongPtr(IntPtr hwnd, int idx);
    [DllImport("user32.dll")] public static extern int GetWindowRgnBox(IntPtr hwnd, out RECT r);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowText(IntPtr hwnd, StringBuilder sb, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr hwnd, StringBuilder sb, int n);
    [DllImport("user32.dll")] public static extern IntPtr GetWindow(IntPtr hwnd, uint cmd);
    [DllImport("user32.dll")] public static extern IntPtr MonitorFromWindow(IntPtr hwnd, uint flags);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern bool GetMonitorInfo(IntPtr mon, ref MONITORINFO mi);
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
    [DllImport("user32.dll", SetLastError = true)] public static extern uint SendInput(uint n, INPUT[] inputs, int size);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern bool AllowSetForegroundWindow(int pid);
    [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
    [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr ctx);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern bool EnumDisplaySettings(string dev, int mode, ref DEVMODE dm);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int ChangeDisplaySettings(ref DEVMODE dm, int flags);
    [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr hwnd, int attr, out RECT r, int size);
    [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr hwnd, int attr, out int v, int size);
    [DllImport("dwmapi.dll")] public static extern int DwmIsCompositionEnabled(out bool enabled);
    [DllImport("user32.dll")] public static extern bool SystemParametersInfo(uint action, uint uiParam, ref int pvParam, uint winIni);
    [DllImport("user32.dll")] public static extern bool SystemParametersInfo(uint action, uint uiParam, IntPtr pvParam, uint winIni);

    public static int DragFullWindows() { int v = 0; SystemParametersInfo(0x26, 0, ref v, 0); return v; }
    public static bool SetDragFullWindows(bool on) { return SystemParametersInfo(0x25, on ? 1u : 0u, IntPtr.Zero, 3); }
    public static string Foreground() {
        var h = GetForegroundWindow(); uint pid; GetWindowThreadProcessId(h, out pid);
        return "0x" + h.ToInt64().ToString("X") + " pid " + pid + " " + Class(h) + " '" + Text(h) + "'";
    }

    public static List<long> TopLevel(int pid, bool visibleOnly) {
        var list = new List<long>();
        EnumWindows((h, l) => {
            uint p; GetWindowThreadProcessId(h, out p);
            if (p == pid && (!visibleOnly || IsWindowVisible(h))) list.Add(h.ToInt64());
            return true;
        }, IntPtr.Zero);
        return list;
    }

    public static string Text(IntPtr h) { var sb = new StringBuilder(512); GetWindowText(h, sb, 512); return sb.ToString(); }
    public static string Class(IntPtr h) { var sb = new StringBuilder(256); GetClassName(h, sb, 256); return sb.ToString(); }

    public static int[] R(RECT r) { return new[] { r.Left, r.Top, r.Right, r.Bottom }; }

    public static Dictionary<string, object> Describe(long handle) {
        var h = new IntPtr(handle);
        var d = new Dictionary<string, object>();
        RECT r;
        d["hwnd"] = "0x" + handle.ToString("X");
        d["title"] = Text(h);
        d["class"] = Class(h);
        d["visible"] = IsWindowVisible(h);
        d["iconic"] = IsIconic(h);
        d["zoomed"] = IsZoomed(h);
        GetWindowRect(h, out r); d["window"] = R(r);
        GetClientRect(h, out r);
        var p = new POINT(); ClientToScreen(h, ref p);
        d["client"] = R(r);
        d["clientOrigin"] = new[] { p.X, p.Y };
        long style = GetWindowLongPtr(h, -16).ToInt64();
        long ex = GetWindowLongPtr(h, -20).ToInt64();
        d["style"] = "0x" + style.ToString("X8");
        d["exstyle"] = "0x" + ex.ToString("X8");
        d["layered"] = (ex & 0x80000) != 0;
        d["caption"] = (style & 0xC00000) == 0xC00000;
        d["thickframe"] = (style & 0x40000) != 0;
        int rgn = GetWindowRgnBox(h, out r);
        d["rgnType"] = rgn == 0 ? "ERROR(no region)" : rgn == 1 ? "NULLREGION" : rgn == 2 ? "SIMPLEREGION" : rgn == 3 ? "COMPLEXREGION" : rgn.ToString();
        d["rgnBox"] = rgn > 0 ? R(r) : null;
        int hr = DwmGetWindowAttribute(h, 9, out r, Marshal.SizeOf(typeof(RECT)));
        d["dwmFrame"] = hr == 0 ? R(r) : null;
        d["dwmFrameHr"] = "0x" + hr.ToString("X");
        int corner;
        hr = DwmGetWindowAttribute(h, 33, out corner, 4);
        d["dwmCorner"] = hr == 0 ? (object)corner : "hr=0x" + hr.ToString("X");
        var mi = new MONITORINFO(); mi.cbSize = Marshal.SizeOf(typeof(MONITORINFO));
        GetMonitorInfo(MonitorFromWindow(h, 2), ref mi);
        d["monitor"] = R(mi.rcMonitor);
        d["work"] = R(mi.rcWork);
        try { d["dpi"] = GetDpiForWindow(h); } catch { }
        d["owner"] = "0x" + GetWindow(h, 4).ToInt64().ToString("X");
        return d;
    }

    [DllImport("user32.dll")] public static extern IntPtr WindowFromPoint(POINT p);
    [DllImport("user32.dll")] public static extern IntPtr GetAncestor(IntPtr h, uint flags);
    public static long RootAt(int x, int y) { var p = new POINT(); p.X = x; p.Y = y; return GetAncestor(WindowFromPoint(p), 2).ToInt64(); }

    public static int HitTest(long h, int x, int y) {
        var lp = new IntPtr((y << 16) | (x & 0xFFFF));
        return SendMessage(new IntPtr(h), 0x84, IntPtr.Zero, lp).ToInt32();
    }

    static INPUT Mouse(uint flags, int dx, int dy) {
        var i = new INPUT(); i.type = 0; i.u.mi.dwFlags = flags; i.u.mi.dx = dx; i.u.mi.dy = dy; return i;
    }
    static INPUT Key(ushort vk, bool up) {
        var i = new INPUT(); i.type = 1; i.u.ki.wVk = vk; i.u.ki.dwFlags = up ? 2u : 0u; return i;
    }
    static uint Send(params INPUT[] inputs) { return SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(INPUT))); }

    public static uint MoveTo(int x, int y) {
        int vx = GetSystemMetrics(76), vy = GetSystemMetrics(77), vw = GetSystemMetrics(78), vh = GetSystemMetrics(79);
        int ax = (int)Math.Round((x - vx) * 65535.0 / (vw - 1));
        int ay = (int)Math.Round((y - vy) * 65535.0 / (vh - 1));
        return Send(Mouse(0x0001 | 0x8000 | 0x4000, ax, ay));
    }
    public static uint LeftDown() { return Send(Mouse(0x0002, 0, 0)); }
    public static uint LeftUp() { return Send(Mouse(0x0004, 0, 0)); }
    public static uint Keys(ushort[] vks) {
        var list = new List<INPUT>();
        foreach (var v in vks) list.Add(Key(v, false));
        for (int i = vks.Length - 1; i >= 0; --i) list.Add(Key(vks[i], true));
        return Send(list.ToArray());
    }
    [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
    [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
    public static bool Activate(long handle) {
        var h = new IntPtr(handle);
        if (GetForegroundWindow() == h) return true;
        uint pid;
        uint fg = GetWindowThreadProcessId(GetForegroundWindow(), out pid);
        uint me = GetCurrentThreadId();
        bool attached = fg != 0 && fg != me && AttachThreadInput(me, fg, true);
        Send(Key(0x87, false), Key(0x87, true));
        BringWindowToTop(h);
        bool ok = SetForegroundWindow(h);
        if (attached) AttachThreadInput(me, fg, false);
        return ok;
    }

    public static Bitmap Grab() {
        int vx = GetSystemMetrics(76), vy = GetSystemMetrics(77), vw = GetSystemMetrics(78), vh = GetSystemMetrics(79);
        var bmp = new Bitmap(vw, vh, PixelFormat.Format32bppArgb);
        using (var g = Graphics.FromImage(bmp)) g.CopyFromScreen(vx, vy, 0, 0, new Size(vw, vh));
        return bmp;
    }

    public static string SetResolution(int w, int hgt) {
        var dm = new DEVMODE(); dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
        if (!EnumDisplaySettings(null, -1, ref dm)) return "EnumDisplaySettings failed";
        dm.dmPelsWidth = w; dm.dmPelsHeight = hgt; dm.dmFields = 0x80000 | 0x100000;
        int test = ChangeDisplaySettings(ref dm, 2);
        int res = ChangeDisplaySettings(ref dm, 0);
        return "test=" + test + " change=" + res;
    }
}
