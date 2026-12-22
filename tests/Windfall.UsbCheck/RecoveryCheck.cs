using System.Diagnostics;
using System.IO.Pipes;
using System.Text.Json;
using Windfall.Protocol.Discovery;

internal static class RecoveryCheck
{
    private enum Fault { Missing, BeforeReady, Exit, Cancel, Close, Connect, Timeout }
    private const string BeforeReady = "WINDFALL_USBCHECK_WAIT_FOR_EOF";

    // The first and third helpers are real loopback simulators. Only the
    // replacement is a test process. It can stall before readiness, during
    // discovery or during connect. A test pipe controls each phase without
    // timing assumptions or a test command in the production radio protocol.
    internal static async Task<int> RunChildAsync()
    {
        if (!Console.IsInputRedirected || !Console.IsOutputRedirected) return 2;
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(35));
        var ct = timeout.Token;
        if (!Guid.TryParseExact(Environment.GetEnvironmentVariable(BeforeReady), "N", out var instance))
        {
            Console.WriteLine("""{"event":"ready","protocol":2,"mode":"--simulate","address":"fe80::1"}""");
            var ad = JsonSerializer.Deserialize<JsonElement>(await Console.In.ReadLineAsync(ct) ?? "{}");
            if (ad.GetProperty("op").GetString() != "advertise" ||
                !Guid.TryParseExact(ad.GetProperty("name").GetString(), "N", out instance)) return 2;
            var browse = JsonSerializer.Deserialize<JsonElement>(await Console.In.ReadLineAsync(ct) ?? "{}");
            if (browse.GetProperty("op").GetString() != "browse") return 2;
        }
        using var signal = new NamedPipeClientStream(".", $"windfall-check-{instance:N}",
            PipeDirection.InOut, PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly,
            System.Security.Principal.TokenImpersonationLevel.Identification);
        await signal.ConnectAsync(5000, ct);
        await signal.WriteAsync(BitConverter.GetBytes(Environment.ProcessId), ct);
        byte[] command = new byte[1];
        await signal.ReadExactlyAsync(command, ct);
        if (command[0] == 1) return 1;
        if (command[0] == 2)
        {
            var announcement = AirDropRecords.BuildAnnouncement(
                new("Simulated-AX211", 8770, AirDropReceiverFlags.SupportsDvZip),
                "test.local", [System.Net.IPAddress.Parse("fe80::2")]);
            Console.WriteLine(JsonSerializer.Serialize(new { @event = "mdns", data = announcement.ToBytes() }));
            while (true)
            {
                var line = await Console.In.ReadLineAsync(ct);
                if (line is null) return 2;
                if (JsonSerializer.Deserialize<JsonElement>(line).GetProperty("op").GetString() == "connect") break;
            }
            await signal.WriteAsync(command, ct);
        }
        while (await Console.In.ReadLineAsync(ct) is not null) { }
        return 0;
    }

    internal static async Task RunAsync(string helper, AirDropServiceRecord ad,
        Func<T2uTransport, AirDropPeer, CancellationToken, Task> interrupt,
        Func<T2uTransport, AirDropPeer, CancellationToken, Task> decline, CancellationToken ct)
    {
        foreach (var fault in Enum.GetValues<Fault>())
        {
            var instance = Guid.NewGuid().ToString("N");
            using var signal = new NamedPipeServerStream($"windfall-check-{instance}", PipeDirection.InOut,
                1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous);
            using var stop = CancellationTokenSource.CreateLinkedTokenSource(ct);
            int launches = 0, offers = 0;
            string Launch() => ++launches switch
            {
                1 or 3 => helper,
                2 when fault == Fault.Missing => Path.Combine(AppContext.BaseDirectory, instance, "missing.exe"),
                2 => Path.Combine(AppContext.BaseDirectory, "Windfall.UsbCheck.exe"),
                _ => throw new IOException("Unexpected helper restart.")
            };
            await using var session = new Ax211Simulation(Launch, ad with { InstanceName = instance });
            async Task<Ax211Simulation.Outcome> OfferAsync()
            {
                // Set only in this single-purpose test process and its children.
                var previous = Environment.GetEnvironmentVariable(BeforeReady);
                try
                {
                    Environment.SetEnvironmentVariable(BeforeReady, fault == Fault.BeforeReady ? instance : null);
                    return await session.RunAsync((radio, peer, token) =>
                    {
                        if (++offers != 1) throw new IOException("Offer replayed.");
                        return interrupt(radio, peer, token);
                    }, stop.Token);
                }
                finally { Environment.SetEnvironmentVariable(BeforeReady, previous); }
            }
            var offer = OfferAsync();

            if (fault == Fault.Missing)
            {
                await ExpectAsync<System.ComponentModel.Win32Exception>(offer);
            }
            else
            {
                var connected = signal.WaitForConnectionAsync(ct);
                if (await Task.WhenAny(connected, offer) == offer)
                {
                    await offer;
                    throw new IOException("Unexpected successful discovery.");
                }
                await connected;
                byte[] pid = new byte[4];
                await signal.ReadExactlyAsync(pid, ct);
                using var child = Process.GetProcessById(BitConverter.ToInt32(pid));
                if (session.InstanceId is not null || child.HasExited)
                    throw new IOException("Incomplete replacement published or stopped early.");
                await ExpectAsync<InvalidOperationException>(session.RunAsync(decline, ct));
                byte[] command = [fault switch { Fault.Exit => 1, Fault.Connect => 2, _ => 0 }];
                await signal.WriteAsync(command, ct);
                switch (fault)
                {
                    case Fault.Connect:
                        if (await offer != Ax211Simulation.Outcome.InterruptedAndRediscovered)
                            throw new IOException("Replacement did not discover the test peer.");
                        var pending = session.RunAsync(async (radio, peer, token) =>
                        {
                            await using var stream = await radio.ConnectAsync(peer, token);
                            throw new IOException("Unexpected connection.");
                        }, stop.Token);
                        await signal.ReadExactlyAsync(command, ct);
                        if (command[0] != 2 || pending.IsCompleted) throw new IOException("Expected pending connect.");
                        stop.Cancel();
                        await ExpectAsync<OperationCanceledException>(pending.WaitAsync(TimeSpan.FromSeconds(8)));
                        break;
                    case Fault.Exit:
                        await ExpectAsync<IOException>(offer);
                        break;
                    case Fault.BeforeReady:
                    case Fault.Cancel:
                        stop.Cancel();
                        await ExpectAsync<OperationCanceledException>(offer.WaitAsync(TimeSpan.FromSeconds(8)));
                        break;
                    case Fault.Close:
                        await Task.WhenAll(session.DisposeAsync().AsTask(), session.DisposeAsync().AsTask())
                            .WaitAsync(TimeSpan.FromSeconds(8), ct);
                        await ExpectAsync<OperationCanceledException>(offer);
                        break;
                    case Fault.Timeout:
                        await ExpectAsync<TimeoutException>(offer);
                        break;
                }
                if (!child.HasExited)
                    throw new IOException("Replacement helper was still running after cleanup.");
            }
            ct.ThrowIfCancellationRequested();
            if (offers != 1 || launches != 2 || session.InstanceId is not null)
                throw new IOException("Recovery retained a stale link or repeated an offer.");
            if (fault == Fault.Close)
                await ExpectAsync<ObjectDisposedException>(session.RunAsync(decline, ct));
            else if (await session.RunAsync(decline, ct) != Ax211Simulation.Outcome.Completed ||
                     launches != 3 || session.InstanceId is null)
                throw new IOException("Expected a new link and a fresh decline.");
            Console.WriteLine($"PASS: Replacement {fault}. No stale link, helper or replay.");
        }
    }

    private static async Task ExpectAsync<T>(Task task) where T : Exception
    {
        try { await task; }
        catch (T) { return; }
        throw new IOException($"Expected {typeof(T).Name}.");
    }
}
