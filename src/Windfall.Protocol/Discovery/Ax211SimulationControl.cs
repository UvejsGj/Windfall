namespace Windfall.Protocol.Discovery;

// One loopback helper, one optional fault request. Commands and control
// events arrive on different threads. A late timeout cannot turn a rejected
// scheduler handoff into permission to start another helper.
internal sealed class Ax211SimulationControl
{
    private enum Phase
    {
        Idle, AwaitWithdrawal, AwaitLoss, AwaitRejection,
        LossArmed, RejectionArmed, WatchingLimit, Withdrawn, Expired, Rejected, Invalid
    }

    private readonly object _gate = new();
    private readonly TaskCompletionSource _ack = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private volatile Phase _phase;

    internal bool ReplyExpired => _phase == Phase.Expired;
    internal bool RenewalFailed => _phase == Phase.Rejected;

    // If the pipe closes before confirmation, retire conservatively.
    // The test still requires a positive rejection to claim a verified fault.
    internal bool Retired => _phase is Phase.AwaitWithdrawal or Phase.Withdrawn or Phase.AwaitRejection
        or Phase.RejectionArmed or Phase.Rejected or Phase.Invalid;

    // Passive opt-in for the bounded Windows simulator. No command or
    // acknowledgement is sent. The harness verifies the actual ticket
    // and all queue changes separately from this terminal notification.
    internal void WatchSendLimit()
    {
        lock (_gate)
        {
            if (_phase != Phase.Idle)
                throw new InvalidOperationException("Expected a fresh simulated session.");
            _phase = Phase.WatchingLimit;
        }
    }

    internal Task Request(string operation)
    {
        lock (_gate)
        {
            if (_phase != Phase.Idle)
                throw new InvalidOperationException("A simulator fault was already requested or the radio stopped.");
            _phase = operation switch
            {
                "revoke-channel" => Phase.AwaitWithdrawal,
                "lose-reply" => Phase.AwaitLoss,
                "reject-renewal" => Phase.AwaitRejection,
                _ => throw new ArgumentOutOfRangeException(nameof(operation))
            };
            return _ack.Task;
        }
    }

    // Return false for ordinary radio traffic. A terminal failure stops
    // the event pump, which closes every pending connection on this link.
    internal bool Handle(string? kind)
    {
        if (kind is not ("channel-revoked" or "reply-loss-armed" or "renewal-fault-armed"
            or "reply-expired" or "renewal-failed")) return false;
        lock (_gate)
        {
            _phase = (_phase, kind) switch
            {
                (Phase.AwaitWithdrawal, "channel-revoked") => Phase.Withdrawn,
                (Phase.AwaitLoss, "reply-loss-armed") => Phase.LossArmed,
                (Phase.AwaitRejection, "renewal-fault-armed") => Phase.RejectionArmed,
                (Phase.RejectionArmed or Phase.WatchingLimit, "renewal-failed") => Phase.Rejected,
                (Phase.Idle or Phase.LossArmed, "reply-expired") => Phase.Expired,
                _ => Phase.Invalid
            };
            switch (_phase)
            {
                case Phase.Expired: throw new IOException("Simulated AX211 transmit reply expired.");
                case Phase.Rejected: throw new IOException("The simulated AX211 rejected the replacement queue.");
                case Phase.Invalid: throw new IOException("Unexpected simulator control event.");
            }
            _ack.SetResult();
            return true;
        }
    }
}
