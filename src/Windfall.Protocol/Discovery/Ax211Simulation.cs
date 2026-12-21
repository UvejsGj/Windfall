using Windfall.Protocol.Http;

namespace Windfall.Protocol.Discovery;

// One isolated loopback session. Recovery restores discovery only. The
// caller must make a separate offer and get consent before sending again.
internal sealed class Ax211Simulation(string helper, AirDropServiceRecord service) : IAsyncDisposable
{
    internal enum Outcome { Completed, InterruptedAndRediscovered }

    private readonly SemaphoreSlim _gate = new(1);
    private T2uTransport? _radio;
    private IAsyncDisposable? _advertisement;
    private AirDropPeer? _peer;
    private bool _closed;

    internal string? InstanceId => _radio?.InstanceId;

    internal async Task<Outcome> RunAsync(
        Func<T2uTransport, AirDropPeer, CancellationToken, Task> transfer, CancellationToken ct)
    {
        // An offer queued against the previous peer must not start on a
        // replacement connection. Require a new call after recovery.
        if (!await _gate.WaitAsync(0, ct))
            throw new InvalidOperationException("Another simulated offer is in progress.");
        try
        {
            ObjectDisposedException.ThrowIf(_closed, this);
            if (_radio is null) await DiscoverAsync(ct);
            var radio = _radio!;
            try
            {
                await transfer(radio, _peer!, ct);
                return Outcome.Completed;
            }
            catch (Exception ex) when (ex is IOException or AirDropHttpException)
            {
                // A disconnect or ambiguous HTTP result alone is insufficient.
                // Do not replay the delegate, even for a confirmed timeout.
                if (!await radio.ConfirmReplyExpiryAsync(ct)) throw;
                await CloseLinkAsync();
                ct.ThrowIfCancellationRequested();
                await DiscoverAsync(ct);
                return Outcome.InterruptedAndRediscovered;
            }
        }
        finally { _gate.Release(); }
    }

    private async Task DiscoverAsync(CancellationToken ct)
    {
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeout.CancelAfter(TimeSpan.FromSeconds(20));
        _radio = new T2uTransport(helper, simulate: true);
        try
        {
            _advertisement = await _radio.AdvertiseAsync(service, timeout.Token);
            await using var browser = _radio.BrowseAsync(timeout.Token).GetAsyncEnumerator();
            if (!await browser.MoveNextAsync() || browser.Current.InstanceName != "Simulated-AX211")
                throw new IOException("Missing simulated AX211 peer.");
            _peer = browser.Current;
        }
        catch
        {
            await CloseLinkAsync();
            throw;
        }
    }

    private async ValueTask CloseLinkAsync()
    {
        var (ad, radio) = (_advertisement, _radio);
        _advertisement = null;
        _radio = null;
        _peer = null;
        try { if (ad is not null) await ad.DisposeAsync(); }
        finally { if (radio is not null) await radio.DisposeAsync(); }
    }

    public async ValueTask DisposeAsync()
    {
        await _gate.WaitAsync();
        try
        {
            _closed = true;
            await CloseLinkAsync();
        }
        finally { _gate.Release(); }
    }
}
