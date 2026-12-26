using Windfall.Protocol.Http;

namespace Windfall.Protocol.Discovery;

// One isolated loopback session. Recovery restores discovery only. The
// caller must make a separate offer and get consent before sending again.
internal sealed class Ax211Simulation(Func<string> helperPath, AirDropServiceRecord service) : IAsyncDisposable
{
    internal Ax211Simulation(string helper, AirDropServiceRecord service) : this(() => helper, service) { }

    internal enum Outcome { Completed, InterruptedAndRediscovered }

    private sealed record Link(T2uTransport Radio, IAsyncDisposable Advertisement, AirDropPeer Peer);
    private readonly SemaphoreSlim _gate = new(1);
    private readonly CancellationTokenSource _shutdown = new();
    private volatile Link? _link;
    private bool _retired;

    internal string? InstanceId => _link?.Radio.InstanceId;

    internal async Task<Outcome> RunAsync(
        Func<T2uTransport, AirDropPeer, CancellationToken, Task> transfer, CancellationToken ct)
    {
        // An offer queued against the previous peer must not start on a
        // replacement connection. Require a new call after recovery.
        if (!await _gate.WaitAsync(0, ct))
            throw new InvalidOperationException("Another simulated offer is in progress.");
        try
        {
            ObjectDisposedException.ThrowIf(_shutdown.IsCancellationRequested, this);
            if (_retired) throw new InvalidOperationException("The simulated radio session was retired.");
            using var lifetime = CancellationTokenSource.CreateLinkedTokenSource(ct, _shutdown.Token);
            var token = lifetime.Token;
            var link = _link ?? await DiscoverAsync(token);
            try
            {
                token.ThrowIfCancellationRequested();
                await transfer(link.Radio, link.Peer, token);
                return Outcome.Completed;
            }
            catch (Exception ex) when (ex is IOException or AirDropHttpException)
            {
                // A disconnect or ambiguous HTTP result alone is insufficient.
                // Do not replay the delegate, even for a confirmed timeout.
                if (!await link.Radio.ConfirmReplyExpiryAsync(token)) throw;
                await CloseLinkAsync();
                await DiscoverAsync(token);
                return Outcome.InterruptedAndRediscovered;
            }
        }
        catch
        {
            // Also covers cancellation while checking the expiry event.
            await CloseLinkAsync();
            throw;
        }
        finally { _gate.Release(); }
    }

    private async Task<Link> DiscoverAsync(CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeout.CancelAfter(TimeSpan.FromSeconds(20));
        var radio = new T2uTransport(helperPath(), simulate: true);
        IAsyncDisposable? ad = null;
        try
        {
            ad = await radio.AdvertiseAsync(service, timeout.Token);
            AirDropPeer peer;
            await using (var browser = radio.BrowseAsync(timeout.Token).GetAsyncEnumerator())
            {
                if (!await browser.MoveNextAsync() || browser.Current.InstanceName != "Simulated-AX211")
                    throw new IOException("Missing simulated AX211 peer.");
                peer = browser.Current;
            }
            timeout.Token.ThrowIfCancellationRequested();
            if (radio.RadioStopped) throw new IOException("Simulator stopped during discovery.");
            return _link = new Link(radio, ad, peer);
        }
        catch (OperationCanceledException ex) when (timeout.IsCancellationRequested && !ct.IsCancellationRequested)
        {
            throw new TimeoutException("Simulated AX211 discovery timed out.", ex);
        }
        finally
        {
            // A half-started helper must never be visible as a usable link.
            if (_link is null) await ReleaseAsync(ad, radio);
        }
    }

    private async ValueTask CloseLinkAsync()
    {
        if (_link is not { } link) return;
        _link = null;
        _retired |= link.Radio.SimulatedChannelRevoked || link.Radio.SimulatedRenewalFailed;
        await ReleaseAsync(link.Advertisement, link.Radio);
    }

    private static async ValueTask ReleaseAsync(IAsyncDisposable? ad, T2uTransport radio)
    {
        try { if (ad is not null) await ad.DisposeAsync(); }
        finally { await radio.DisposeAsync(); }
    }

    public async ValueTask DisposeAsync()
    {
        // Interrupt a blocked browse or transfer before waiting on its gate.
        await _shutdown.CancelAsync();
        await _gate.WaitAsync();
        try { await CloseLinkAsync(); }
        finally { _gate.Release(); }
    }
}
