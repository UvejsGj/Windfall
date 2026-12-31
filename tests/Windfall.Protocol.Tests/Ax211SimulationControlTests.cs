using Windfall.Protocol.Discovery;

namespace Windfall.Protocol.Tests;

public sealed class Ax211SimulationControlTests
{
    [Fact]
    public void Watching_the_send_limit_never_injects_a_rejection_or_allows_a_restart()
    {
        var control = new Ax211SimulationControl();
        control.WatchSendLimit();
        Assert.False(control.Retired);
        Assert.False(control.RenewalFailed);
        Assert.False(control.Handle("mdns"));
        Assert.Throws<InvalidOperationException>(() => control.WatchSendLimit());
        Assert.Throws<InvalidOperationException>(() => { _ = control.Request("reject-renewal"); });
        Assert.Throws<IOException>(() => control.Handle("renewal-failed"));
        Assert.True(control.Retired);
        Assert.True(control.RenewalFailed);
        Assert.False(control.ReplyExpired);
    }

    [Theory]
    [InlineData("reply-expired")]
    [InlineData("reply-loss-armed")]
    [InlineData("renewal-fault-armed")]
    [InlineData("channel-revoked")]
    public void Watching_the_limit_rejects_unrelated_control_events(string kind)
    {
        var control = new Ax211SimulationControl();
        control.WatchSendLimit();
        Assert.Throws<IOException>(() => control.Handle(kind));
        Assert.True(control.Retired);
        Assert.False(control.RenewalFailed);
        Assert.False(control.ReplyExpired);
    }

    [Fact]
    public void Rejection_requires_both_events_and_retires_even_if_the_pipe_breaks()
    {
        var control = new Ax211SimulationControl();
        Task ack = control.Request("reject-renewal");
        Assert.False(ack.IsCompleted);
        Assert.True(control.Retired);
        Assert.False(control.RenewalFailed);
        Assert.False(control.Handle("mdns"));
        Assert.True(control.Handle("renewal-fault-armed"));
        Assert.True(ack.IsCompletedSuccessfully);
        Assert.True(control.Retired);
        Assert.False(control.RenewalFailed);
        Assert.False(control.Handle("stream"));
        Assert.Throws<IOException>(() => control.Handle("renewal-failed"));
        Assert.True(control.Retired);
        Assert.True(control.RenewalFailed);
        Assert.False(control.ReplyExpired);
    }

    [Theory]
    [InlineData(null, null, "renewal-failed")]
    [InlineData(null, null, "renewal-fault-armed")]
    [InlineData(null, null, "channel-revoked")]
    [InlineData(null, null, "reply-loss-armed")]
    [InlineData("reject-renewal", null, "renewal-failed")]
    [InlineData("reject-renewal", null, "reply-loss-armed")]
    [InlineData("reject-renewal", null, "reply-expired")]
    [InlineData("reject-renewal", null, "channel-revoked")]
    [InlineData("reject-renewal", "renewal-fault-armed", "renewal-fault-armed")]
    [InlineData("reject-renewal", "renewal-fault-armed", "reply-expired")]
    [InlineData("reject-renewal", "renewal-fault-armed", "reply-loss-armed")]
    [InlineData("reject-renewal", "renewal-fault-armed", "channel-revoked")]
    [InlineData("lose-reply", null, "reply-expired")]
    [InlineData("lose-reply", null, "renewal-fault-armed")]
    [InlineData("lose-reply", "reply-loss-armed", "renewal-failed")]
    [InlineData("lose-reply", "reply-loss-armed", "reply-loss-armed")]
    [InlineData("revoke-channel", null, "renewal-fault-armed")]
    [InlineData("revoke-channel", "channel-revoked", "reply-expired")]
    public void Unexpected_events_cannot_confirm_a_fault_or_trigger_rediscovery(
        string? operation, string? arm, string unexpected)
    {
        var control = new Ax211SimulationControl();
        Task? ack = operation is null ? null : control.Request(operation);
        if (arm is not null) Assert.True(control.Handle(arm));
        Assert.Throws<IOException>(() => control.Handle(unexpected));
        Assert.Equal(arm is not null, ack?.IsCompletedSuccessfully == true);
        Assert.True(control.Retired);
        Assert.False(control.RenewalFailed);
        Assert.False(control.ReplyExpired);
        Assert.Throws<IOException>(() => control.Handle("reply-expired"));
        Assert.False(control.ReplyExpired);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void Genuine_expiry_can_still_trigger_rediscovery(bool injected)
    {
        var control = new Ax211SimulationControl();
        if (injected)
        {
            Task ack = control.Request("lose-reply");
            Assert.True(control.Handle("reply-loss-armed"));
            Assert.True(ack.IsCompletedSuccessfully);
        }
        Assert.Throws<IOException>(() => control.Handle("reply-expired"));
        Assert.True(control.ReplyExpired);
        Assert.False(control.RenewalFailed);
        Assert.False(control.Retired);
    }

    [Fact]
    public async Task Only_one_concurrent_request_can_own_the_next_acknowledgement()
    {
        var control = new Ax211SimulationControl();
        var gate = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        async Task<Task?> RequestAsync(string operation)
        {
            await gate.Task;
            try { return control.Request(operation); }
            catch (InvalidOperationException) { return null; }
        }
        var rejection = RequestAsync("reject-renewal");
        var loss = RequestAsync("lose-reply");
        gate.SetResult();
        Task?[] combined = await Task.WhenAll(rejection, loss);
        var winner = Assert.Single(combined.OfType<Task>());
        bool reject = combined[0] is not null;
        Assert.True(control.Handle(reject ? "renewal-fault-armed" : "reply-loss-armed"));
        Assert.True(winner.IsCompletedSuccessfully);
        Assert.Throws<IOException>(() => control.Handle(reject ? "renewal-failed" : "reply-expired"));
        Assert.Equal(reject, control.Retired);
        Assert.Equal(reject, control.RenewalFailed);
        Assert.Equal(!reject, control.ReplyExpired);
    }
}
