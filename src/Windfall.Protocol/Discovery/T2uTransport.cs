using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO.Pipes;
using System.Net;
using System.Runtime.CompilerServices;
using System.Security.Principal;
using System.Text;
using System.Text.Json;
using System.Threading.Channels;
using Windfall.Protocol.Dns;

namespace Windfall.Protocol.Discovery;

/// <summary>Dedicated USB AWDL link. No IP sockets on the Windows LAN, driver setup or elevation.</summary>
public sealed class T2uTransport : IAirDropTransport
{
    public string Name => "Archer T2U";
    public string InstanceId { get; } = Convert.ToHexString(
        System.Security.Cryptography.RandomNumberGenerator.GetBytes(6)).ToLowerInvariant();
    public bool CanReachAppleDevices => _mode == "--t2u";
    public bool RadioStopped => _pump is { IsCompleted: true } || (_started && _child.HasExited);
    private readonly string _mode;
    private readonly Process _child;
    private readonly SemaphoreSlim _start = new(1), _send = new(1);
    private readonly SemaphoreSlim _refresh = new(0, 1);
    private readonly CancellationTokenSource _stop = new();
    private readonly Channel<(ServiceAssembler Search, AirDropPeer Peer)> _peers =
        Channel.CreateBounded<(ServiceAssembler, AirDropPeer)>(128);
    private readonly Channel<string> _incoming = Channel.CreateBounded<string>(12);
    private readonly ConcurrentDictionary<long, TaskCompletionSource<string>> _pending = new();
    public event Action? Synchronized;
    private volatile AirDropServiceRecord? _ad;
    private long _id;
    private bool _started;
    private Task? _pump;
    private TaskCompletionSource<string>? _simulationFault;
    private volatile bool _replyExpired;
    internal bool SimulatedChannelRevoked =>
        Volatile.Read(ref _simulationFault)?.Task is { IsCompletedSuccessfully: true, Result: "channel-revoked" };
    internal bool SimulatedRenewalFailed { get; private set; }
    private AwdlLink _link = null!;
    private volatile ServiceAssembler _assembler = null!;

    public T2uTransport() : this(Path.Combine(AppContext.BaseDirectory, "windfall-t2u.exe"), false) { }
    internal T2uTransport(string helper, bool simulate, bool interop = false)
    {
        if (interop && !simulate) throw new ArgumentException("Interop is a simulation only.");
        _mode = interop ? "--interop" : simulate ? "--simulate" : "--t2u";
        var utf8 = new UTF8Encoding(false);
        _child = new Process { StartInfo = new ProcessStartInfo(Path.GetFullPath(helper), _mode)
        {
            UseShellExecute = false, CreateNoWindow = true, RedirectStandardInput = true,
            RedirectStandardOutput = true, StandardInputEncoding = utf8, StandardOutputEncoding = utf8
        }};
    }

    private async Task<JsonElement> NextAsync(CancellationToken ct)
    {
        string line = await _child.StandardOutput.ReadLineAsync(ct) ?? throw new IOException("USB radio stopped.");
        var msg = JsonSerializer.Deserialize<JsonElement>(line);
        if (msg.GetProperty("event").GetString() == "error") throw new IOException(msg.GetProperty("message").GetString());
        return msg;
    }

    // A cold Archer can return three inconsistent IQ samples. Only this
    // specific pre-ready failure may start a fresh, fully checked calibration.
    // The failed helper must release USB first. Never restart a live session.
    internal static async Task<JsonElement> StartCalibratedAsync(
        Func<CancellationToken, Task<JsonElement>> start, Func<CancellationToken, Task> waitForExit,
        CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        try { return await start(ct); }
        catch (IOException e) when (e.Message.StartsWith(
            "timeout: Archer IQ calibration did not converge (", StringComparison.Ordinal))
        {
            await waitForExit(ct);
            ct.ThrowIfCancellationRequested();
            return await start(ct);
        }
    }

    private async Task StartAsync(CancellationToken ct)
    {
        await _start.WaitAsync(ct);
        try
        {
            _stop.Token.ThrowIfCancellationRequested();
            if (_pump is not null) return;
            if (_started) throw new IOException("Restart Windfall to reconnect the USB radio.");
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct, _stop.Token);
            timeout.CancelAfter(TimeSpan.FromSeconds(25));
            Task<JsonElement> Launch(CancellationToken token)
            {
                token.ThrowIfCancellationRequested();
                if (!_child.Start()) throw new IOException("Could not start the USB radio.");
                _started = true;
                return NextAsync(token);
            }
            async Task Release(CancellationToken token)
            {
                await _child.WaitForExitAsync(token);
                _started = false;
                _child.StandardInput.Dispose();
                _child.StandardOutput.Dispose();
                _child.Close();
                await Task.Delay(500, token);
            }
            var msg = CanReachAppleDevices
                ? await StartCalibratedAsync(Launch, Release, timeout.Token)
                : await Launch(timeout.Token);
            if (!msg.TryGetProperty("protocol", out var version) || version.GetInt32() != 2)
                throw new IOException("Use the matching windfall-t2u.exe from this Windfall build.");
            if (msg.GetProperty("event").GetString() != "ready" ||
                msg.GetProperty("mode").GetString() != _mode ||
                !IPAddress.TryParse(msg.GetProperty("address").GetString(), out var ip) || !ip.IsIPv6LinkLocal)
                throw new IOException("Invalid USB radio response.");
            _link = new(Name, 0, ip);
            _assembler = new(Name, _link);
            _pump = Task.Run(PumpAsync);
        }
        finally { _start.Release(); }
    }

    private async Task WriteAsync(object value, CancellationToken ct)
    {
        await _send.WaitAsync(ct);
        try { await _child.StandardInput.WriteLineAsync(JsonSerializer.Serialize(value).AsMemory(), ct); }
        finally { _send.Release(); }
    }

    // At most one fault per isolated helper. No radio or interop commands.
    internal Task RevokeSimulatedChannelAsync(CancellationToken ct)
        => InjectAsync("revoke-channel", "channel-revoked", ct);

    internal Task LoseSimulatedReplyAsync(CancellationToken ct)
        => InjectAsync("lose-reply", "reply-loss-armed", ct);

    internal Task RejectSimulatedRenewalAsync(CancellationToken ct)
        => InjectAsync("reject-renewal", "renewal-fault-armed", ct);

    private async Task InjectAsync(string op, string expected, CancellationToken ct)
    {
        if (_mode != "--simulate" || _pump is null || RadioStopped)
            throw new InvalidOperationException("Expected a running loopback simulator.");
        ct.ThrowIfCancellationRequested();
        var ack = new TaskCompletionSource<string>(TaskCreationOptions.RunContinuationsAsynchronously);
        if (Interlocked.CompareExchange(ref _simulationFault, ack, null) is not null)
            throw new InvalidOperationException("A simulator fault was already requested.");
        await WriteAsync(new { op }, ct);
        await Task.WhenAny(ack.Task, _pump).WaitAsync(TimeSpan.FromSeconds(5), ct);
        if (!ack.Task.IsCompletedSuccessfully || await ack.Task != expected)
            throw new IOException("Simulator did not confirm the requested fault.");
    }

    internal async Task<bool> ConfirmReplyExpiryAsync(CancellationToken ct)
    {
        if (_mode != "--simulate" || _pump is null) return false;
        // The data pipe may close before the final control event is read.
        try { await _pump.WaitAsync(TimeSpan.FromSeconds(2), ct); }
        catch (TimeoutException) { return false; }
        return _replyExpired;
    }

    private async Task PumpAsync()
    {
        var ct = _stop.Token;
        Exception? failure = null;
        try
        {
            while (!ct.IsCancellationRequested)
            {
                var e = await NextAsync(ct);
                string? kind = e.GetProperty("event").GetString();
                if (_mode == "--simulate" && kind is ("channel-revoked" or "reply-loss-armed" or "renewal-fault-armed") &&
                    Volatile.Read(ref _simulationFault)?.TrySetResult(kind) == true) continue;
                if (_mode == "--simulate" && kind == "renewal-failed" &&
                    Volatile.Read(ref _simulationFault)?.Task is { IsCompletedSuccessfully: true, Result: "renewal-fault-armed" })
                {
                    SimulatedRenewalFailed = true;
                    throw new IOException("The simulated AX211 rejected the replacement queue.");
                }
                if (_mode == "--simulate" && kind == "reply-expired")
                {
                    _replyExpired = true;
                    throw new IOException("Simulated AX211 transmit reply expired.");
                }
                if (kind == "synced")
                {
                    RefreshBrowse();
                    Synchronized?.Invoke();
                    continue;
                }
                if (kind == "mdns")
                {
                    DnsMessage msg;
                    try { msg = DnsMessage.Parse(e.GetProperty("data").GetBytesFromBase64()); }
                    catch (DnsFormatException) { continue; }
                    var search = _assembler;
                    foreach (var peer in search.Absorb(msg, 0)) _peers.Writer.TryWrite((search, peer));
                    continue;
                }
                long id = e.GetProperty("id").GetInt64();
                if (kind == "failed")
                {
                    if (_pending.TryGetValue(id, out var failed))
                    {
                        var reason = e.TryGetProperty("reason", out var code) && code.ValueKind == JsonValueKind.String
                            ? code.GetString() : null;
                        failed.TrySetException(ConnectionFailure(reason));
                    }
                    continue;
                }
                if (kind != "stream") throw new IOException("Unknown radio event.");
                var name = e.GetProperty("name").GetString()!;
                if (!name.StartsWith("windfall-", StringComparison.Ordinal) || name.Length != 41 ||
                    !name[9..].All(char.IsAsciiHexDigit)) throw new IOException("Invalid radio pipe.");
                if (id == 0 && _ad is not null) _incoming.Writer.TryWrite(name);
                else if (_pending.TryGetValue(id, out var request)) request.TrySetResult(name);
            }
        }
        catch (Exception ex) { if (!ct.IsCancellationRequested) failure = ex; }
        finally
        {
            _incoming.Writer.TryComplete(failure);
            _peers.Writer.TryComplete(failure);
            foreach (var task in _pending.Values) task.TrySetException(failure ?? new IOException("Radio stopped."));
        }
    }

    internal sealed class ConnectionRefused() : IOException(
        "The AirDrop receiver is not ready. Press F5 and choose it again.");

    internal static IOException ConnectionFailure(string? reason) =>
        reason == "refused" ? new ConnectionRefused() : new IOException(FailureMessage(reason));

    internal static string FailureMessage(string? reason) => reason switch
    {
        "capacity" => "All AirDrop connections are busy. Wait a few seconds and try again.",
        "timeout" => "AirDrop connection timed out. Check that the phone is awake and visible, then refresh discovery.",
        "unavailable" => "The Archer radio is unavailable. Close and reopen Windfall.",
        "pipe" => "Windfall lost contact with its local radio helper. Reopen Windfall.",
        _ => "Could not connect to the AirDrop receiver. Refresh discovery and try again."
    };

    public async Task<IAsyncDisposable> AdvertiseAsync(AirDropServiceRecord record, CancellationToken ct = default)
    {
        CheckPort(record.Port);
        await StartAsync(ct);
        _assembler.OwnInstance = record.InstanceName;
        _ad = record;
        // Let the helper answer on the original source endpoint, including
        // unicast queries. No host-network socket is opened by Windfall.
        await WriteAsync(new { op = "advertise", name = record.InstanceName, flags = (int)record.Flags }, ct);
        return new Advertisement(this, record);
    }

    private sealed class Advertisement(T2uTransport owner, AirDropServiceRecord record) : IAsyncDisposable
    {
        public async ValueTask DisposeAsync()
        {
            if (!ReferenceEquals(Interlocked.CompareExchange(ref owner._ad, null, record), record)
                || owner._stop.IsCancellationRequested) return;
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(2));
            try { await owner.WriteAsync(new { op = "withdraw" }, timeout.Token); }
            catch (Exception ex) when (ex is IOException or ObjectDisposedException or OperationCanceledException) { }
        }
    }

    /// <summary>Forget old endpoints for an explicit search without touching active streams.</summary>
    public void RestartBrowse()
    {
        if (_ad is not { } ad) return;
        _assembler = new ServiceAssembler(Name, _link) { OwnInstance = ad.InstanceName };
        RefreshBrowse();
    }

    /// <summary>Coalesce an AWDL sync or Bluetooth wake with the next service query.</summary>
    public void RefreshBrowse()
    {
        try { _refresh.Release(); }
        catch (SemaphoreFullException) { /* A refresh is already pending. */ }
    }

    public async IAsyncEnumerable<AirDropPeer> BrowseAsync([EnumeratorCancellation] CancellationToken ct = default)
    {
        await StartAsync(ct);
        using var lifetime = CancellationTokenSource.CreateLinkedTokenSource(ct, _stop.Token);
        var token = lifetime.Token;
        async Task QueryAsync()
        {
            try
            {
                while (!token.IsCancellationRequested)
                {
                    await WriteAsync(new { op = "browse" }, token);
                    await _refresh.WaitAsync(TimeSpan.FromSeconds(3), token);
                }
            }
            catch (OperationCanceledException) when (token.IsCancellationRequested) { }
            catch (Exception e) { _peers.Writer.TryComplete(e); }
        }
        Task query = QueryAsync();
        try
        {
            await foreach (var (search, peer) in _peers.Reader.ReadAllAsync(token))
                if (ReferenceEquals(search, _assembler)) yield return peer;
        }
        finally { lifetime.Cancel(); await query; }
    }

    private static void CheckPort(int port)
    {
        if (port != AirDropServiceRecord.DefaultPort)
            throw new ArgumentException("The Archer receiver uses port 8770.");
    }

    private static async Task<Stream> OpenAsync(string name, CancellationToken ct)
    {
        var pipe = new NamedPipeClientStream(".", name, PipeDirection.InOut, PipeOptions.Asynchronous,
            TokenImpersonationLevel.Identification);
        try { await pipe.ConnectAsync(6000, ct); return pipe; }
        catch { pipe.Dispose(); throw; }
    }

    public async IAsyncEnumerable<Stream> AcceptAsync(int port, [EnumeratorCancellation] CancellationToken ct = default)
    {
        CheckPort(port);
        await StartAsync(ct);
        await foreach (var name in _incoming.Reader.ReadAllAsync(ct))
        {
            Stream connection;
            try { connection = await OpenAsync(name, ct); }
            catch (TimeoutException) { continue; }
            catch (IOException) { continue; }
            yield return connection;
        }
    }

    public async Task<Stream> ConnectAsync(AirDropPeer peer, CancellationToken ct = default)
    {
        await StartAsync(ct);
        if (!_link.Accepts(peer.EndPoint.Address, 0) || peer.EndPoint.Port == 0)
            throw new ArgumentException("Expected a remote link-local IPv6 address on the Archer.");
        return await ConnectWhenReadyAsync(token => ConnectOnceAsync(peer, token), RefreshBrowse, ct);
    }

    // A peer can advertise before it is listening. Only retry a refused TCP
    // handshake, always with the same endpoint. No TLS or HTTP has started yet.
    internal static async Task<Stream> ConnectWhenReadyAsync(Func<CancellationToken, Task<Stream>> connect,
        Action refresh, CancellationToken ct, TimeProvider? clock = null)
    {
        clock ??= TimeProvider.System;
        long started = clock.GetTimestamp();
        for (int attempt = 0; ; attempt++)
        {
            ct.ThrowIfCancellationRequested();
            try { return await connect(ct); }
            catch (ConnectionRefused) when (attempt < 7 && clock.GetElapsedTime(started) < TimeSpan.FromSeconds(7))
            {
                if (attempt % 3 == 0) refresh();
                await Task.Delay(TimeSpan.FromMilliseconds(Math.Min(1200, 400 * (attempt + 1))), clock, ct);
            }
        }
    }

    private async Task<Stream> ConnectOnceAsync(AirDropPeer peer, CancellationToken ct)
    {
        long id = Interlocked.Increment(ref _id);
        var request = new TaskCompletionSource<string>(TaskCreationOptions.RunContinuationsAsynchronously);
        _pending[id] = request;
        try
        {
            await WriteAsync(new { op = "connect", id, address = peer.EndPoint.Address.ToString(), port = peer.EndPoint.Port }, ct);
            string name = await request.Task.WaitAsync(TimeSpan.FromSeconds(18), ct);
            return await OpenAsync(name, ct);
        }
        finally { _pending.TryRemove(id, out _); }
    }

    public async ValueTask DisposeAsync()
    {
        if (_stop.IsCancellationRequested) return;
        _stop.Cancel();
        await _start.WaitAsync();
        try
        {
            if (!_started) return;
            try { _child.StandardInput.Close(); } catch (IOException) { }
            try { await _child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(4)); }
            catch (TimeoutException)
            {
                if (!_child.HasExited) _child.Kill();
                await _child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(4));
            }
            if (_pump is not null) await _pump;
        }
        finally { _child.Dispose(); _start.Release(); }
    }
}
