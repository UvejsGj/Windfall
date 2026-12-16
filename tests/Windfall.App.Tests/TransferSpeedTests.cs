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
        Assert.Equal("receive,2,5000000,3000000,2500.000,7000.000,completed,,,", sample.Row);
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
                TimeSpan.FromMilliseconds(250.5), TimeSpan.Zero, TimeSpan.FromMilliseconds(25.5));
            Assert.Equal("send,1,500000,300000,250.500,0.000,completed,300000,25.500,1", sample.Row);
            Assert.Equal(TransferSpeed.Header.Split(',').Length, sample.Row.Split(',').Length);
        }
        finally { CultureInfo.CurrentCulture = original; }
    }

    [Fact]
    public void Broken_pipe_reports_only_local_progress_and_omits_private_details()
    {
        var sample = new TransferSpeed(true, 1, 800_000, 400_000, TimeSpan.FromSeconds(12), TimeSpan.Zero);
        var failure = sample.Interrupted(100_000, new IOException("private-phone-name"), false, false);
        Assert.Equal("send,1,800000,400000,12000.000,0.000,io,100000,,0", failure.Row);
        Assert.Contains("25%", failure.Message);
        Assert.DoesNotContain("private", failure.Message);
        var pending = sample.Interrupted(400_000, new TimeoutException(), false, true);
        Assert.Contains("confirmation", pending.Message);
        Assert.Contains(",idle,", pending.Row);
        Assert.Contains(",radio_stopped,", sample.Interrupted(0, new IOException(), true, false).Row);
    }

    [Fact]
    public void Closing_pipe_and_missing_final_reply_are_distinct()
    {
        var sample = new TransferSpeed(true, 1, 900_000, 400_000, TimeSpan.FromSeconds(8), TimeSpan.Zero);
        var pipe = new IOException("private details", unchecked((int)0x8007006D));
        var lastChunk = sample.Interrupted(400_000, new IOException("TLS", pipe), false, false);
        Assert.Contains(",pipe_closed,", lastChunk.Row);
        Assert.Contains("Finishing", lastChunk.Message);
        Assert.DoesNotContain("private", lastChunk.Message + lastChunk.Row);
        var reply = sample.Interrupted(400_000, pipe, false, true);
        Assert.Contains("confirmation", reply.Message);
        Assert.EndsWith(",1", reply.Row);
        Assert.EndsWith(",0", lastChunk.Row);
        Assert.Contains(",radio_stopped,", sample.Interrupted(1, pipe, true, false).Row);
    }

    [Fact]
    public void Interrupted_receive_records_only_bytes_read_and_archive_stage()
    {
        var failure = new Windfall.Protocol.AirDropReceiveFailure(123456, TimeSpan.FromSeconds(4),
            TimeSpan.FromSeconds(1), false);
        string row = TransferSpeed.InterruptedReceiveRow(failure);
        Assert.Equal("receive,0,0,123456,4000.000,1000.000,receive_incomplete,,,", row);
        Assert.Equal(TransferSpeed.Header.Split(',').Length, row.Split(',').Length);
        Assert.Contains(",receive_after_trailer,", TransferSpeed.InterruptedReceiveRow(failure with { TrailerReached = true }));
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
