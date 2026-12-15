using System.Windows;
using Microsoft.Win32;

namespace Windfall.App;

public partial class App : Application
{
    private ResourceDictionary? _theme;

    /// <summary>True while the dark palette is in use. Read by the window for its DWM frame.</summary>
    public static bool IsDark { get; private set; }

    /// <summary>Raised on the UI thread after the palette has been swapped.</summary>
    public static event Action? ThemeChanged;

    protected override void OnStartup(StartupEventArgs e)
    {
        // Before base.OnStartup, which is what opens the StartupUri window: the first frame
        // should already be in the right palette, not flash the other one.
        ApplyTheme(PrefersDark());

        SystemEvents.UserPreferenceChanged += OnUserPreferenceChanged;
        base.OnStartup(e);
    }

    protected override void OnExit(ExitEventArgs e)
    {
        SystemEvents.UserPreferenceChanged -= OnUserPreferenceChanged;
        base.OnExit(e);
    }

    private void OnUserPreferenceChanged(object sender, UserPreferenceChangedEventArgs e)
    {
        if (e.Category != UserPreferenceCategory.General) return;

        Dispatcher.InvokeAsync(() =>
        {
            bool dark = PrefersDark();
            if (dark == IsDark) return;

            ApplyTheme(dark);
            ThemeChanged?.Invoke();
        });
    }

    private void ApplyTheme(bool dark)
    {
        var theme = new ResourceDictionary
        {
            Source = new Uri(dark ? "Themes/Dark.xaml" : "Themes/Light.xaml", UriKind.Relative),
        };

        if (_theme is not null) Resources.MergedDictionaries.Remove(_theme);
        Resources.MergedDictionaries.Add(theme);

        _theme = theme;
        IsDark = dark;
    }

    /// <summary>
    /// Windows' "app mode". Missing on old builds and on some managed machines; light is
    /// the logo's own default, so that is the answer when the setting cannot be read.
    /// </summary>
    private static bool PrefersDark()
    {
        // WINDFALL_THEME=light or dark pins the palette, for checking one without changing Windows.
        switch (Environment.GetEnvironmentVariable("WINDFALL_THEME")?.ToLowerInvariant())
        {
            case "light": return false;
            case "dark": return true;
        }

        try
        {
            using RegistryKey? key = Registry.CurrentUser.OpenSubKey(
                @"Software\Microsoft\Windows\CurrentVersion\Themes\Personalize");

            return key?.GetValue("AppsUseLightTheme") is int light && light == 0;
        }
        catch (Exception)
        {
            return false;
        }
    }
}
