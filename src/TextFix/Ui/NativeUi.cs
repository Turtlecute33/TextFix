// SPDX-License-Identifier: GPL-3.0-only
using TextFix.Interop;

namespace TextFix.Ui;

/// <summary>Small shared helpers for the hand-built Win32 UI: module handle, DPI, and the UI font.</summary>
internal static unsafe class NativeUi
{
    internal static nint Instance { get; } = Win32.GetModuleHandle(0);

    /// <summary>The icon compiled into the exe. Resource 32512 is where the app icon lands.</summary>
    private const nint AppIconResource = 32512;

    internal static nint LoadAppIcon(int size)
    {
        nint icon = Win32.LoadImage(Instance, AppIconResource, Win32.IMAGE_ICON, size, size, Win32.LR_DEFAULTCOLOR);
        if (icon != 0) return icon;
        // Falling back to the generic application icon is better than a blank tray slot.
        return Win32.LoadIcon(0, 32512);
    }

    internal static int Scale(int value, uint dpi) => (int)Math.Round(value * dpi / 96.0);

    /// <summary>
    /// False when the user has turned off "Animate controls and elements inside windows", which is
    /// the Windows spelling of reduce-motion. Read fresh rather than cached: it can change while
    /// the agent is resident, and the cost is one call per fix.
    /// </summary>
    internal static bool AnimationsEnabled()
    {
        int enabled = 1;
        if (!Win32.SystemParametersInfo(Win32.SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) return true;
        return enabled != 0;
    }

    internal static uint DpiFor(nint hwnd)
    {
        uint dpi = hwnd == 0 ? 0 : Win32.GetDpiForWindow(hwnd);
        if (dpi == 0) dpi = Win32.GetDpiForSystem();
        return dpi == 0 ? 96 : dpi;
    }

    /// <summary>
    /// Segoe UI at the shell's usual 9 pt, scaled for the window's DPI. Created directly rather
    /// than read out of NONCLIENTMETRICS: it is the same answer on every supported Windows
    /// version, for one API call instead of a 500-byte struct.
    /// </summary>
    internal static nint CreateUiFont(uint dpi, bool bold = false)
    {
        var logFont = new LOGFONTW
        {
            lfHeight = -(int)Math.Round(9.0 * dpi / 72.0),
            lfWeight = bold ? 700 : 400,
            lfCharSet = 1,      // DEFAULT_CHARSET
            lfQuality = 5,      // CLEARTYPE_QUALITY
            lfPitchAndFamily = 0,
        };
        const string face = "Segoe UI";
        for (int i = 0; i < face.Length; i++) logFont.lfFaceName[i] = face[i];
        logFont.lfFaceName[face.Length] = '\0';
        return Win32.CreateFontIndirect(&logFont);
    }

    internal static void InitCommonControls()
    {
        var icc = new INITCOMMONCONTROLSEX
        {
            dwSize = (uint)sizeof(INITCOMMONCONTROLSEX),
            dwICC = Win32.ICC_STANDARD_CLASSES | Win32.ICC_HOTKEY_CLASS,
        };
        Win32.InitCommonControlsEx(icc);
    }

    /// <summary>
    /// Keeps a window inside the work area of the monitor its centre is on: never under the
    /// taskbar, and never in the dead space a virtual desktop of mismatched monitors contains.
    /// </summary>
    internal static void ClampToWorkArea(ref int x, ref int y, int width, int height)
    {
        if (!TryGetWorkArea(x + width / 2, y + height / 2, out RECT work))
        {
            ClampToScreen(ref x, ref y, width, height);
            return;
        }
        x = Math.Clamp(x, work.Left, Math.Max(work.Left, work.Right - width));
        y = Math.Clamp(y, work.Top, Math.Max(work.Top, work.Bottom - height));
    }

    /// <summary>The work area of the monitor nearest to a point: the screen without the taskbar.</summary>
    internal static bool TryGetWorkArea(int x, int y, out RECT work)
    {
        nint monitor = Win32.MonitorFromPoint(new POINT { X = x, Y = y }, Win32.MONITOR_DEFAULTTONEAREST);
        var info = new MONITORINFO { cbSize = (uint)sizeof(MONITORINFO) };
        bool found = monitor != 0 && Win32.GetMonitorInfo(monitor, ref info);
        work = found ? info.rcWork : default;
        return found;
    }

    /// <summary>Keeps a rectangle inside the virtual desktop, so an indicator never lands offscreen.</summary>
    internal static void ClampToScreen(ref int x, ref int y, int width, int height)
    {
        int left = Win32.GetSystemMetrics(Win32.SM_XVIRTUALSCREEN);
        int top = Win32.GetSystemMetrics(Win32.SM_YVIRTUALSCREEN);
        int right = left + Win32.GetSystemMetrics(Win32.SM_CXVIRTUALSCREEN);
        int bottom = top + Win32.GetSystemMetrics(Win32.SM_CYVIRTUALSCREEN);
        x = Math.Clamp(x, left, Math.Max(left, right - width));
        y = Math.Clamp(y, top, Math.Max(top, bottom - height));
    }
}
