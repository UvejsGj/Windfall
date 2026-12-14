using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Interop;

namespace Windfall.App;

/// <summary>
/// Window chrome from DWM: dark border, rounded corners, and a shadow, on a window that
/// has no system title bar.
///
/// The window paints its own opaque paper; DWM supplies only the frame around it.
/// </summary>
public static class WindowBackdrop
{
    private const int DwmwaUseImmersiveDarkMode = 20;
    private const int DwmwaWindowCornerPreference = 33;
    private const int DwmwaSystemBackdropType = 38;

    private const int CornerRound = 2;
    private const int BackdropNone = 1;

    [StructLayout(LayoutKind.Sequential)]
    private struct Margins
    {
        public int Left, Right, Top, Bottom;
    }

    [DllImport("dwmapi.dll")]
    private static extern int DwmExtendFrameIntoClientArea(IntPtr hwnd, ref Margins margins);

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int size);

    /// <summary>Call from SourceInitialized: the HWND does not exist before it.</summary>
    public static void Apply(Window window, bool dark)
    {
        IntPtr hwnd = new WindowInteropHelper(window).Handle;
        if (hwnd == IntPtr.Zero) return;

        // Every call degrades quietly: on a build without an attribute it returns a failure
        // HRESULT, ignored, and the window is merely square-cornered.
        SetDark(window, dark);
        Set(hwnd, DwmwaWindowCornerPreference, CornerRound);
        Set(hwnd, DwmwaSystemBackdropType, BackdropNone);

        // A borderless window has no frame for DWM to hang a shadow on. Extending the frame
        // one pixel into the client area gives it one. Only one pixel: DWM blends whatever
        // part of the client the frame covers with the desktop behind it, and the whole
        // window extended (-1) let the wallpaper show through the paper.
        var edge = new Margins { Left = 0, Right = 0, Top = 0, Bottom = 1 };
        DwmExtendFrameIntoClientArea(hwnd, ref edge);
    }

    /// <summary>The frame's border follows the palette: a dark rim on paper looks like a mistake.</summary>
    public static void SetDark(Window window, bool dark)
    {
        IntPtr hwnd = new WindowInteropHelper(window).Handle;
        if (hwnd != IntPtr.Zero) Set(hwnd, DwmwaUseImmersiveDarkMode, dark ? 1 : 0);
    }

    private static int Set(IntPtr hwnd, int attribute, int value) =>
        DwmSetWindowAttribute(hwnd, attribute, ref value, sizeof(int));
}
