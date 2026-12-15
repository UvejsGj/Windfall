using System.Globalization;
using Xunit;

namespace Windfall.App.Tests;

public class TransferSpeedTests
{
    [Fact]
    public void Measures_the_original_file_and_keeps_consent_wait_separate()
    {
        var sample = new TransferSpeed(false, 2, 5_000_000, 3_000_000,
            TimeSpan.FromSeconds(2.5), TimeSpan.FromSeconds(7));
        Assert.Equal(2, sample.MegabytesPerSecond);
        Assert.Contains("2.00 MB/s", sample.Summary);
        Assert.Equal("receive,2,5000000,3000000,2500.000,7000.000,completed,", sample.Row);
    }

    [Fact]
    public void Speed_log_keeps_decimal_points_and_uses_no_file_or_peer_names()
    {
        var original = CultureInfo.CurrentCulture;
        try
        {
            var comma = (CultureInfo)CultureInfo.InvariantCulture.Clone();
            comma.NumberFormat.NumberDecimalSeparator = ",";
            CultureInfo.CurrentCulture = comma;
            var sample = new TransferSpeed(true, 1, 500_000, 300_000,
                TimeSpan.FromMilliseconds(250.5), TimeSpan.Zero);
            Assert.Equal("send,1,500000,300000,250.500,0.000,completed,300000", sample.Row);
            Assert.Equal(TransferSpeed.Header.Split(',').Length, sample.Row.Split(',').Length);
        }
        finally { CultureInfo.CurrentCulture = original; }
    }

    [Fact]
    public void Broken_pipe_reports_only_local_progress_and_omits_private_details()
    {
        var sample = new TransferSpeed(true, 1, 800_000, 400_000, TimeSpan.FromSeconds(12), TimeSpan.Zero);
        var failure = sample.Interrupted(100_000, new IOException("private-phone-name"), false);
        Assert.Equal("send,1,800000,400000,12000.000,0.000,io,100000", failure.Row);
        Assert.Contains("25%", failure.Message);
        Assert.DoesNotContain("private", failure.Message);
        var pending = sample.Interrupted(400_000, new TimeoutException(), false);
        Assert.Contains("confirmation", pending.Message);
        Assert.Contains(",idle,", pending.Row);
        Assert.Contains(",radio_stopped,", sample.Interrupted(0, new IOException(), true).Row);
    }

    [Fact]
    public void Very_short_transfers_do_not_show_misleading_speeds()
    {
        var sample = new TransferSpeed(true, 1, 1_000_000, 300, TimeSpan.Zero, TimeSpan.Zero);
        Assert.Equal(0, sample.MegabytesPerSecond);
        Assert.Empty(sample.Summary);
        Assert.Empty((sample with { Elapsed = TimeSpan.FromMilliseconds(50) }).Summary);
    }
}
