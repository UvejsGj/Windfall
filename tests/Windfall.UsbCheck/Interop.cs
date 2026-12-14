using System.Security.Cryptography;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Tls;

// Separate Rust and .NET endpoints. Only the test helper accepts files automatically.
// Both radios are in memory, there is no route to the host network or USB.
internal static class Interop
{
    public static async Task RunAsync(string helper, CancellationToken ct)
    {
        var folder = Directory.CreateTempSubdirectory("windfall-independent-");
        try
        {
            using var certificate = AirDropCertificate.CreateSelfSigned("Windows-Test");
            await using var radio = new T2uTransport(helper, simulate: true, interop: true);
            if (radio.CanReachAppleDevices) throw new Exception("Expected an isolated test.");
            string id = radio.InstanceId;
            var flags = AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;
            var source = new Dictionary<string, byte[]>
            {
                ["picture.bin"] = RandomNumberGenerator.GetBytes(3 * 1024 * 1024 + 19),
                ["notes.txt"] = new byte[200001],
            };
            var outgoing = new List<AirDropOutgoingFile>();
            foreach (var (name, bytes) in source)
            {
                string path = Path.Combine(folder.FullName, name);
                await File.WriteAllBytesAsync(path, bytes, ct);
                outgoing.Add(AirDropOutgoingFile.FromPath(path));
            }
            await using var ad = await radio.AdvertiseAsync(new(id, 8770, flags), ct);
            Console.WriteLine("Independent Rust peer started.");
            using var stop = CancellationTokenSource.CreateLinkedTokenSource(ct);
            var result = new TaskCompletionSource<AirDropTransferResult>(TaskCreationOptions.RunContinuationsAsynchronously);
            int requests = 0;
            var receiver = new AirDropReceiver(new AirDropReceiverOptions
            {
                DownloadDirectory = Path.Combine(folder.FullName, "inbox"),
                ComputerName = "Windows-Test",
                ConsentHandler = (ask, _) => Task.FromResult(Interlocked.Increment(ref requests) == 1
                    && ask.Files.Count == source.Count && ask.Files.All(f => source.ContainsKey(f.FileName))),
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
                    if (await receiver.HandleConnectionAsync(ssl, stop.Token) is { } files) result.TrySetResult(files);
                }
                catch (OperationCanceledException) when (stop.IsCancellationRequested) { }
                catch (Exception ex) { result.TrySetException(ex); }
            }
            async Task ListenAsync()
            {
                try
                {
                    await foreach (var stream in radio.AcceptAsync(8770, stop.Token)) handlers.Add(ServeAsync(stream));
                }
                catch (OperationCanceledException) when (stop.IsCancellationRequested) { }
                catch (Exception e) { result.TrySetException(e); }
            }
            var listening = ListenAsync();
            try
            {
                await using var browser = radio.BrowseAsync(ct).GetAsyncEnumerator();
                if (!await browser.MoveNextAsync() || browser.Current.InstanceName != "020607080901")
                    throw new IOException("Rust peer was not discovered.");
                var peer = browser.Current;
                Console.WriteLine($"Discovered {peer}.");
                await using var prepared = await AwdlUpload.PrepareAsync(outgoing, peer, ct);
                await using (var raw = await radio.ConnectAsync(peer, ct))
                await using (var tls = await AirDropTls.AuthenticateAsClientAsync(raw, certificate, ct))
                await using (var session = new AirDropSenderSession(tls, peer.Flags, prepared: prepared))
                {
                    if ((await session.DiscoverAsync(ct))?.ComputerName != "Rust-Peer")
                        throw new IOException("Independent receiver identity did not match.");
                    var ask = new AirDropAskRequest("Windows-Test", "Windows", id, AirDropAskRequest.FinderBundleId,
                        outgoing.Select(f => f.ToEntry()).ToList());
                    if (!await session.AskAsync(ask, ct)) throw new IOException("Independent receiver declined.");
                    await session.UploadAsync(outgoing, null, ct);
                    Console.WriteLine("Rust accepted the upload. Waiting for a separate transfer back.");
                }
                var received = await result.Task.WaitAsync(ct);
                if (requests != 1 || received.Files.Count != source.Count) throw new IOException("Unexpected transfer count.");
                foreach (var path in received.Files)
                    if (!source.Remove(Path.GetFileName(path), out var data)
                        || !data.SequenceEqual(await File.ReadAllBytesAsync(path, ct))) throw new IOException("Round trip mismatch.");
                Console.WriteLine($"PASS: Rust and .NET transferred {received.TotalBytes} bytes across two files in both directions.");
            }
            finally
            {
                stop.Cancel();
                await listening;
                await Task.WhenAll(handlers);
            }
        }
        finally { folder.Delete(recursive: true); }
    }
}
