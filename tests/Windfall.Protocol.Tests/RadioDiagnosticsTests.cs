using Windfall.Cli;

namespace Windfall.Protocol.Tests;

public sealed class RadioDiagnosticsTests
{
    [Theory]
    [InlineData(true, true, false)]
    [InlineData(false, true, false)]
    [InlineData(null, null, null)]
    public void Registration_is_insufficient_for_attach(bool? service, bool? tunnel, bool? link)
    {
        var report = new RadioDiagnostics(true, true, service, tunnel, link);
        using var writer = new StringWriter();
        Assert.Equal(1, report.Print(writer));
        Assert.DoesNotContain("--awdl", writer.ToString());
        Assert.Contains("Wintun alone", writer.ToString());
    }

    [Fact]
    public void Link_can_be_supplied_by_another_provider()
    {
        using var writer = new StringWriter();
        Assert.Equal(0, new RadioDiagnostics(true, false, false, false, true).Print(writer));
        Assert.Contains("--awdl", writer.ToString());
        Assert.Contains("cannot verify", writer.ToString());
    }

    [Fact]
    public void Unreadable_settings_are_unknown_and_do_not_disclose_exception_details()
    {
        var denied = RadioDiagnostics.Probe(() => throw new UnauthorizedAccessException("private"));
        Assert.Null(denied);
        using var writer = new StringWriter();
        new RadioDiagnostics(denied, true, false, false, false).Print(writer);
        Assert.Contains("unknown", writer.ToString());
        Assert.DoesNotContain("private", writer.ToString());
    }
}
