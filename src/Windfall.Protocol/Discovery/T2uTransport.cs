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
    private readonly string _mode;
    private readonly Process _child;
    private readonly SemaphoreSlim _start = new(1), _send = new(1);
    private readonly SemaphoreSlim _refresh = new(0, 1);
    private readonly CancellationTokenSource _stop = new();
    private readonly Channel<AirDropPeer> _peers = Channel.CreateBounded<AirDropPeer>(128);
    private readonly Channel<string> _incoming = Channel.CreateBounded<string>(12);
    private readonly ConcurrentDictionary<long, TaskCompletionSource<string>> _pending = new();
    public event Action? Synchronized;
    private volatile AirDropServiceRecord? _ad;
    private long _id;
    private bool _started;
    private Task? _pump;
    private AwdlLink _link = null!;
    private ServiceAssembler _assembler = null!;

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

    private async Task StartAsync(CancellationToken ct)
    {
        await _start.WaitAsync(ct);
        try
        {
            _stop.Token.ThrowIfCancellationRequested();
            if (_pump is not null) return;
            if (_started || !_child.Start()) throw new IOException("Restart Windfall to reconnect the USB radio.");
            _started = true;
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct, _stop.Token);
            timeout.CancelAfter(TimeSpan.FromSeconds(25));
            var msg = await NextAsync(timeout.Token);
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
                    foreach (var peer in _assembler.Absorb(msg, 0)) _peers.Writer.TryWrite(peer);
                    continue;
                }
                long id = e.GetProperty("id").GetInt64();
                if (kind == "failed")
                {
                    if (_pending.TryGetValue(id, out var failed)) failed.TrySetException(new IOException("USB connection failed."));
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
        try { await foreach (var peer in _peers.Reader.ReadAllAsync(token)) yield return peer; }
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
            catch (TimeoutException) { if (!_child.HasExited) _child.Kill(); }
            if (_pump is not null) await _pump;
        }
        finally { _child.Dispose(); _start.Release(); }
    }
}
