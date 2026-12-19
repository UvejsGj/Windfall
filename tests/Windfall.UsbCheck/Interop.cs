using System.Diagnostics;
using System.Security.Cryptography;
using System.Threading.Channels;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Tls;

// Separate Rust and .NET endpoints. Only the test helper accepts files automatically.
// Both radios are in memory, there is no route to the host network or USB.
internal static class Interop
{
    public static async Task RunAsync(string helper, int rounds, int[]? sizesMiB, CancellationToken ct)
    {
        var folder = Directory.CreateTempSubdirectory("windfall-independent-");
        try
        {
            using var certificate = AirDropCertificate.CreateSelfSigned("Windows-Test");
            await using var radio = new T2uTransport(helper, simulate: true, interop: true);
            if (radio.CanReachAppleDevices) throw new Exception("Expected an isolated test.");
            string id = radio.InstanceId;
            var flags = AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;
            await using var ad = await radio.AdvertiseAsync(new(id, 8770, flags), ct);
            Console.WriteLine("Independent Rust peer started.");
            using var stop = CancellationTokenSource.CreateLinkedTokenSource(ct);
            var results = Channel.CreateUnbounded<AirDropTransferResult>();
            int requests = 0;
            bool ExpectedOffer(AirDropAskRequest ask)
            {
                int n = Interlocked.Increment(ref requests);
                return n <= rounds && ask.Files.Count == 2
                    && ask.Files.Any(f => f.FileName == $"picture-{n}.bin")
                    && ask.Files.Any(f => f.FileName == $"notes-{n}.txt");
            }
            var receiver = new AirDropReceiver(new AirDropReceiverOptions
            {
                DownloadDirectory = Path.Combine(folder.FullName, "inbox"),
                ComputerName = "Windows-Test",
                ConsentHandler = (ask, _) => Task.FromResult(ExpectedOffer(ask)),
                Flags = flags,
                EarlyAskReply = false,
                Log = Console.WriteLine
            });
            var handlers = new List<Task>();
            async Task ServeAsync(Stream connection)
            {
                try
                {
                    await using var raw = connection;
                    await using var ssl = await AirDropTls.AuthenticateAsServerAsync(raw, certificate, stop.Token);
                    if (await receiver.HandleConnectionAsync(ssl, stop.Token) is { } files)
                        results.Writer.TryWrite(files);
                }
                catch (OperationCanceledException) when (stop.IsCancellationRequested) { }
                catch (Exception ex) { results.Writer.TryComplete(ex); }
            }
            async Task ListenAsync()
            {
                try
                {
                    await foreach (var stream in radio.AcceptAsync(8770, stop.Token)) handlers.Add(ServeAsync(stream));
                }
                catch (OperationCanceledException) when (stop.IsCancellationRequested) { }
                catch (Exception e) { results.Writer.TryComplete(e); }
            }
            var listening = ListenAsync();
            try
            {
                await using var browser = radio.BrowseAsync(ct).GetAsyncEnumerator();
                if (!await browser.MoveNextAsync() || browser.Current.InstanceName != "020607080901")
                    throw new IOException("Rust peer was not discovered.");
                var peer = browser.Current;
                Console.WriteLine($"Discovered {peer.InstanceName} at {peer.EndPoint} on the simulated link.");
                // Reuse the advertisement, browser, certificate and both radios.
                // A new name and fresh random bytes distinguish delayed returns.
                for (int n = 1; n <= rounds; n++)
                {
                    var clock = Stopwatch.StartNew();
                    Console.WriteLine($"Round {n}/{rounds}");
                    if (n > 1)
                    {
                        // Match a new file selection in the Windows app. A stale
                        // item queued before the refresh must not satisfy this.
                        radio.RestartBrowse();
                        if (!await browser.MoveNextAsync() || browser.Current.InstanceName != peer.InstanceName
                            || ReferenceEquals(browser.Current, peer))
                            throw new IOException("The simulated radio did not rediscover the receiver.");
                        peer = browser.Current;
                    }
                    await RoundTripAsync(n, peer);
                    Console.WriteLine($"Round {n} completed in {clock.ElapsedMilliseconds} ms.");
                }
            }
            finally
            {
                stop.Cancel();
                await listening;
                await Task.WhenAll(handlers);
            }

            async Task RoundTripAsync(int n, AirDropPeer peer)
            {
                int bytes = sizesMiB is not null ? checked(sizesMiB[n - 1] * 1024 * 1024)
                    : 3 * 1024 * 1024 + 19;
                Console.WriteLine($"Generating {bytes:N0} random bytes and a companion file.");
                var sizes = new Dictionary<string, int>
                {
                    [$"picture-{n}.bin"] = bytes,
                    [$"notes-{n}.txt"] = 200001,
                };
                var source = new Dictionary<string, byte[]>();
                var outgoing = new List<AirDropOutgoingFile>();
                var buffer = new byte[256 * 1024];
                foreach (var (name, size) in sizes)
                {
                    string path = Path.Combine(folder.FullName, name);
                    using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
                    await using (var file = File.Create(path))
                    {
                        if (name.EndsWith(".txt", StringComparison.Ordinal)) Array.Clear(buffer);
                        for (int left = size; left > 0;)
                        {
                            int count = Math.Min(left, buffer.Length);
                            if (name.EndsWith(".bin", StringComparison.Ordinal))
                                RandomNumberGenerator.Fill(buffer.AsSpan(0, count));
                            hash.AppendData(buffer, 0, count);
                            await file.WriteAsync(buffer.AsMemory(0, count), ct);
                            left -= count;
                        }
                    }
                    source.Add(name, hash.GetHashAndReset());
                    outgoing.Add(AirDropOutgoingFile.FromPath(path));
                }
                long preparing = Stopwatch.GetTimestamp();
                await using var prepared = await AwdlUpload.PrepareAsync(outgoing, peer, ct);
                Console.WriteLine($"Prepared {prepared.FileBytes:N0} bytes in {Stopwatch.GetElapsedTime(preparing).TotalMilliseconds:F1} ms.");
                await using (var session = await AirDropSenderSession.OpenAsync(radio, peer, certificate,
                    prepared, identity => Task.FromResult(identity?.ComputerName == "Rust-Peer"), ct))
                {
                    if (session is null) throw new IOException("Independent receiver identity did not match.");
                    var ask = new AirDropAskRequest("Windows-Test", "Windows", id, AirDropAskRequest.FinderBundleId,
                        outgoing.Select(f => f.ToEntry()).ToList());
                    if (!await session.AskAsync(ask, ct)) throw new IOException("Independent receiver declined.");
                    long started = Stopwatch.GetTimestamp();
                    await session.UploadAsync(outgoing, null, ct);
                    var elapsed = Stopwatch.GetElapsedTime(started);
                    if (prepared.BodyBytesWritten != prepared.Length) throw new IOException("Short upload.");
                    Console.WriteLine($"Simulated upload: {prepared.FileBytes} file bytes, {prepared.Length} encoded, {elapsed.TotalMilliseconds:F1} ms.");
                    Console.WriteLine("Rust accepted the upload. Waiting for a separate transfer back.");
                }
                var received = await results.Reader.ReadAsync(ct);
                if (requests != n || received.Files.Count != source.Count) throw new IOException("Unexpected transfer count.");
                foreach (var path in received.Files)
                {
                    await using var returned = File.OpenRead(path);
                    if (!source.Remove(Path.GetFileName(path), out var data)
                        || !data.SequenceEqual(await SHA256.HashDataAsync(returned, ct))) throw new IOException("Round trip mismatch.");
                }
                if (source.Count != 0 || received.TotalBytes != prepared.FileBytes)
                    throw new IOException("Returned selection is incomplete.");
                Console.WriteLine($"PASS: Rust and .NET transferred {received.TotalBytes} bytes across two files in both directions. SHA-256 matched.");
                foreach (var path in received.Files) File.Delete(path);
                foreach (var file in outgoing) File.Delete(file.LocalPath);
            }
        }
        finally { folder.Delete(recursive: true); }
    }
}
