using System.IO.Pipes;
using System.Runtime.Versioning;
using System.Security.Principal;
using System.Text;
using System.Text.Json;
using System.Threading.Channels;

namespace Windfall.Protocol.Discovery;

// Interoperability with the local NekoDrop service, when separately provisioned.
// The radio is the only dependency. Files, peer identities and TLS stay in Windfall.
internal readonly record struct RadioState(string Mode, string Effective, string Radio, bool Changing,
    bool StationRetained = false, bool Deaf = false, bool Trial = false, string? HardwareId = null)
{
    public bool OnDemand => Mode == "ondemand" && Effective == "ondemand";
    public bool Controllable => OnDemand && !Changing && !StationRetained && !Trial &&
        Radio is "off" or "starting" or "on" or "error";
    public bool Idle => Controllable && !Deaf && Radio == "off";

    internal static RadioState? Parse(string line)
    {
        using var doc = JsonDocument.Parse(line);
        var item = doc.RootElement;
        if (item.GetProperty("event").GetString() != "state") return null;
        var keys = new HashSet<string>(StringComparer.Ordinal);
        foreach (var property in item.EnumerateObject())
            if (!keys.Add(property.Name)) throw new JsonException("Duplicate radio status field.");
        return new RadioState(item.GetProperty("mode").GetString() ?? "",
            item.GetProperty("effectiveMode").GetString() ?? "",
            item.GetProperty("radio").GetString() ?? "",
            item.GetProperty("modeChanging").GetBoolean(),
            item.TryGetProperty("stationRetained", out var retained) && retained.GetBoolean(),
            item.TryGetProperty("deaf", out var deaf) && deaf.GetBoolean(),
            item.TryGetProperty("radioTrial", out var trial) && trial.ValueKind != JsonValueKind.Null,
            item.TryGetProperty("hardwareId", out var id) ? id.GetString() : null);
    }

    internal static async IAsyncEnumerable<RadioState> ReadSnapshotsAsync(Stream stream)
    {
        // The service can include network lists and unrelated notifications.
        // Bound each record even if the provider never sends a newline.
        const int limit = 256 * 1024;
        using var reader = new StreamReader(stream, new UTF8Encoding(false, true),
            detectEncodingFromByteOrderMarks: false, leaveOpen: true);
        var buffer = new char[4096];
        var line = new StringBuilder();
        int count;
        while ((count = await reader.ReadAsync(buffer.AsMemory()).ConfigureAwait(false)) != 0)
        {
            int start = 0;
            while (start < count)
            {
                int end = Array.IndexOf(buffer, '\n', start, count - start);
                int length = (end < 0 ? count : end) - start;
                if (line.Length + length > limit) throw new InvalidDataException("Oversized radio message.");
                line.Append(buffer, start, length);
                if (end < 0) break;
                if (Parse(line.ToString()) is { } state) yield return state;
                line.Clear();
                start = end + 1;
            }
        }
        if (line.Length != 0) throw new InvalidDataException("Incomplete radio message.");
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
            await foreach (var state in RadioState.ReadSnapshotsAsync(_pipe).ConfigureAwait(false))
                _states.Writer.TryWrite(state);
            _states.Writer.TryComplete(new IOException("The radio service disconnected."));
        }
        catch (Exception) { _states.Writer.TryComplete(new IOException("Cannot read the radio service status.")); }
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

// Only fixed local messages may be surfaced in the desktop status.
public sealed class RadioSessionException : IOException
{
    internal RadioSessionException(string message) : base(message) { }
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
    private string? _hardwareId;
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
        await _gate.WaitAsync(token);
        try
        {
            ObjectDisposedException.ThrowIf(_disposed, this);
            await WakeAsync(linkReady, token);
        }
        finally { _gate.Release(); }
    }

    private async Task WakeAsync(Func<bool> linkReady, CancellationToken token)
    {
        if (_requested || linkReady())
            throw new InvalidOperationException("An AWDL link is already active. Use --awdl to attach without changing it.");
        var state = await _control.ReadAsync(token);
        if (!state.Idle)
            throw new InvalidOperationException("Requires an idle On-Demand radio without a retained station or radio trial.");
        _hardwareId = state.HardwareId;
        // Even a partial write may have reached the service. Dispose also runs after failed startup.
        _requested = true;
        await _control.SendAsync("wake", token);
        while (true)
        {
            await Task.Delay(_poll, token);
            state = await _control.ReadAsync(token);
            CheckSession(state);
            if (state.Radio == "on" && linkReady()) return;
        }
    }

    private void CheckSession(RadioState state)
    {
        // Some providers identify the adapter only after wake. Once known,
        // losing or switching it invalidates our authority to touch or stop.
        _hardwareId ??= state.HardwareId;
        if (!state.Controllable || !string.Equals(state.HardwareId, _hardwareId, StringComparison.OrdinalIgnoreCase))
        {
            _requested = false;
            throw new RadioSessionException("The radio provider changed session or adapter. Check its status before continuing.");
        }
        if (state.Deaf) throw new RadioSessionException("The radio stopped receiving. Check the provider before retrying.");
        if (state.Radio == "error") throw new RadioSessionException("The radio provider reported an error.");
    }

    public async Task MaintainAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            await Task.Delay(TimeSpan.FromSeconds(4), ct);
            using var deadline = CancellationTokenSource.CreateLinkedTokenSource(ct);
            deadline.CancelAfter(TimeSpan.FromSeconds(3));
            if (!await KeepAliveAsync(deadline.Token)) return;
        }
    }

    internal async Task<bool> KeepAliveAsync(CancellationToken token)
    {
        await _gate.WaitAsync(token);
        try
        {
            if (!_requested || _disposed) return false;
            var state = await _control.ReadAsync(token);
            CheckSession(state);
            if (state.Radio != "on")
            {
                _requested = false;
                throw new RadioSessionException("The radio session ended. Restart Windfall.");
            }
            await _control.SendAsync("touch", token);
            return true;
        }
        finally { _gate.Release(); }
    }

    // Used by the independent recovery command after explicit user confirmation.
    public async Task ReleaseAsync()
    {
        await _gate.WaitAsync();
        try
        {
            ObjectDisposedException.ThrowIf(_disposed, this);
            await StopAsync();
        }
        finally { _gate.Release(); }
    }

    private async Task StopAsync()
    {
        using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        var token = deadline.Token;
        var state = await _control.ReadAsync(token);
        if (!state.Controllable || (_requested && _hardwareId != null &&
            !string.Equals(state.HardwareId, _hardwareId, StringComparison.OrdinalIgnoreCase)))
            throw new InvalidOperationException("Cannot safely stop this radio session. Use the provider's recovery tool.");
        // A wake may still be pending while the provider reports "off".
        // Cancel our request even then, but never stop an idle provider
        // from the separate recovery command.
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
            try { if (_requested) await StopAsync(); }
            finally { _control.Dispose(); }
        }
        finally { _gate.Release(); }
    }
}
