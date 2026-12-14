using System.IO.Pipes;
using System.Runtime.Versioning;
using System.Security.Principal;
using System.Text;
using System.Text.Json;
using System.Threading.Channels;

namespace Windfall.Protocol.Discovery;

// Interoperability with the local NekoDrop service, when separately provisioned.
// The radio is the only dependency. Files, peer identities and TLS stay in Windfall.
internal readonly record struct RadioState(string Mode, string Effective, string Radio, bool Changing)
{
    public bool OnDemand => Mode == "ondemand" && Effective == "ondemand";
    public bool Idle => OnDemand && !Changing && Radio == "off";

    internal static RadioState? Parse(string line)
    {
        using var doc = JsonDocument.Parse(line);
        var item = doc.RootElement;
        if (item.GetProperty("event").GetString() != "state") return null;
        return new RadioState(item.GetProperty("mode").GetString() ?? "",
            item.GetProperty("effectiveMode").GetString() ?? "",
            item.GetProperty("radio").GetString() ?? "",
            item.GetProperty("modeChanging").GetBoolean());
    }
}

internal interface IRadioControl : IDisposable
{
    Task<RadioState> ReadAsync(CancellationToken ct);
    Task SendAsync(string command, CancellationToken ct);
}

[SupportedOSPlatform("windows")]
internal sealed class RadioPipe : IRadioControl
{
    private readonly NamedPipeClientStream _pipe = new(".", "nekodrop",
        PipeDirection.InOut, PipeOptions.Asynchronous, TokenImpersonationLevel.Identification);
    private readonly Channel<RadioState> _states = Channel.CreateBounded<RadioState>(
        new BoundedChannelOptions(1) { FullMode = BoundedChannelFullMode.DropOldest });
    private Task? _pump;

    public async Task<RadioState> ReadAsync(CancellationToken ct)
    {
        if (_pump is null)
        {
            try { await _pipe.ConnectAsync(1500, ct); }
            catch (TimeoutException e) { throw new IOException("No running NekoDrop service. The radio was left alone.", e); }
            var owner = _pipe.GetAccessControl().GetOwner(typeof(SecurityIdentifier)) as SecurityIdentifier;
            if (owner?.IsWellKnown(WellKnownSidType.LocalSystemSid) != true)
                throw new IOException("Cannot verify the local radio service owner.");
            _pump = PumpAsync();
        }
        else
        {
            _states.Reader.TryRead(out _);
            await SendAsync("status", ct);
        }
        return await _states.Reader.ReadAsync(ct);
    }

    private async Task PumpAsync()
    {
        // State changes are also broadcast without a request. Drain these even if
        // the window is idle so an old "off" cannot accumulate in a reader queue.
        try
        {
            using var reader = new StreamReader(_pipe, Encoding.UTF8, leaveOpen: true);
            while (await reader.ReadLineAsync().ConfigureAwait(false) is { } line)
                if (RadioState.Parse(line) is { } state) _states.Writer.TryWrite(state);
            _states.Writer.TryComplete(new IOException("The radio service disconnected."));
        }
        catch (Exception ex) { _states.Writer.TryComplete(ex); }
    }

    public Task SendAsync(string command, CancellationToken ct)
    {
        if (command is not ("status" or "wake" or "touch" or "stop"))
            throw new ArgumentOutOfRangeException(nameof(command));
        byte[] packet = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(new { @do = command }) + "\n");
        return _pipe.WriteAsync(packet, ct).AsTask();
    }

    public void Dispose()
    {
        _pipe.Dispose();
    }
}

/// <summary>
/// A provider wake can temporarily rebind the Wi-Fi adapter. Windfall does not
/// install anything, configure profiles or change the provider's persistent mode.
/// </summary>
public sealed class WindowsRadio : IAsyncDisposable
{
    private readonly IRadioControl _control;
    private readonly TimeSpan _poll;
    private bool _requested;
    private bool _disposed;
    private readonly SemaphoreSlim _gate = new(1, 1);

    internal WindowsRadio(IRadioControl control, TimeSpan poll) => (_control, _poll) = (control, poll);

    [SupportedOSPlatform("windows")]
    public WindowsRadio() : this(new RadioPipe(), TimeSpan.FromMilliseconds(350)) { }

    public Task StartAsync(CancellationToken ct) => StartAsync(() =>
    {
        try { AwdlLink.Find(); return true; }
        catch (InvalidOperationException) { return false; }
    }, ct);

    internal async Task StartAsync(Func<bool> linkReady, CancellationToken ct)
    {
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(ct);
        deadline.CancelAfter(TimeSpan.FromSeconds(35));
        var token = deadline.Token;
        if (_requested || linkReady())
            throw new InvalidOperationException("An AWDL link is already active. Use --awdl to attach without changing it.");
        var state = await _control.ReadAsync(token);
        if (!state.Idle)
            throw new InvalidOperationException("Requires an idle provider in On-Demand mode. Existing session left alone.");
        // Even a partial write may have reached the service. Dispose also runs after failed startup.
        _requested = true;
        await _control.SendAsync("wake", token);
        while (true)
        {
            await Task.Delay(_poll, token);
            state = await _control.ReadAsync(token);
            if (!state.OnDemand || state.Radio == "error")
                throw new IOException("Radio startup failed or the provider mode changed.");
            if (state.Radio == "on" && !state.Changing && linkReady()) return;
        }
    }

    public async Task MaintainAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            await Task.Delay(TimeSpan.FromSeconds(4), ct);
            using var deadline = CancellationTokenSource.CreateLinkedTokenSource(ct);
            deadline.CancelAfter(TimeSpan.FromSeconds(3));
            await _gate.WaitAsync(deadline.Token);
            try
            {
                if (!_requested || _disposed) return;
                var state = await _control.ReadAsync(deadline.Token);
                if (!state.OnDemand || state.Radio != "on" || state.Changing)
                    throw new IOException("The radio session changed. Restart Windfall.");
                await _control.SendAsync("touch", deadline.Token);
            }
            finally { _gate.Release(); }
        }
    }

    // Used by the independent recovery command after explicit user confirmation.
    public async Task ReleaseAsync()
    {
        using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        var token = deadline.Token;
        var state = await _control.ReadAsync(token);
        if (!state.OnDemand)
            throw new InvalidOperationException("The provider is not in On-Demand mode. Use its own recovery tool.");
        if (state.Idle && !_requested) return;
        await _control.SendAsync("stop", token);
        do
        {
            await Task.Delay(_poll, token);
            state = await _control.ReadAsync(token);
            if (!state.OnDemand) throw new IOException("Provider mode changed during radio shutdown.");
        } while (!state.Idle);
        _requested = false;
    }

    public async ValueTask DisposeAsync()
    {
        await _gate.WaitAsync();
        try
        {
            if (_disposed) return;
            _disposed = true;
            try { if (_requested) await ReleaseAsync(); }
            finally { _control.Dispose(); }
        }
        finally { _gate.Release(); }
    }
}
