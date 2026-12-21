using System.Security.Cryptography;
using Windfall.Protocol;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Tls;

// Uses the real .NET sender, archive writer, consent handler and extraction
// code over two isolated radios. Only the simulator can revoke a channel.
internal static class ChannelWithdrawal
{
    public static async Task RunAsync(string helper, CancellationToken ct)
    {
        var folder = Directory.CreateTempSubdirectory("windfall-channel-check-");
        try
        {
            var inbox = folder.CreateSubdirectory("inbox");
            var files = new[] { "first.bin", "second.bin" }
                .Select(name => new AirDropOutgoingFile(Path.Combine(folder.FullName, name), name))
                .ToArray();
            await File.WriteAllBytesAsync(files[0].LocalPath, RandomNumberGenerator.GetBytes(65537), ct);
            await File.WriteAllBytesAsync(files[1].LocalPath, RandomNumberGenerator.GetBytes(4 << 20), ct);
            await TransferAsync(helper, files, inbox, true, ct);
            if (inbox.EnumerateFileSystemInfos().Any())
                throw new IOException("A partial file or staging folder survived withdrawal.");
            Console.WriteLine("PASS: Confirmed channel withdrawal during upload. No files retained.");
            // A separate simulator process must discover and ask again.
            await TransferAsync(helper, files, inbox, false, ct);
            if (inbox.EnumerateFileSystemInfos().Count() != files.Length)
                throw new IOException("Unexpected retry output.");
            foreach (var file in files)
            {
                await using var src = File.OpenRead(file.LocalPath);
                await using var dst = File.OpenRead(Path.Combine(inbox.FullName, file.FileName));
                if (!(await SHA256.HashDataAsync(src, ct)).SequenceEqual(await SHA256.HashDataAsync(dst, ct)))
                    throw new IOException("Recovered transfer changed bytes.");
            }
            Console.WriteLine("PASS: Fresh discovery and consent. Both original names and hashes matched.");
        }
        finally { folder.Delete(recursive: true); }
    }

    private static async Task TransferAsync(string helper, AirDropOutgoingFile[] files,
        DirectoryInfo inbox, bool withdraw, CancellationToken ct)
    {
        await using var radio = new T2uTransport(helper, simulate: true);
        if (radio.CanReachAppleDevices) throw new InvalidOperationException("Expected isolation.");
        using var client = AirDropCertificate.CreateSelfSigned("Test-Sender");
        using var server = AirDropCertificate.CreateSelfSigned("Test-Receiver");
        var flags = AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;
        await using var ad = await radio.AdvertiseAsync(new("Test-PC", 8770, flags), ct);
        await using var browser = radio.BrowseAsync(ct).GetAsyncEnumerator();
        if (!await browser.MoveNextAsync() || browser.Current.InstanceName != "Simulated-AX211")
            throw new IOException("Missing simulated AX211 peer.");
        var peer = browser.Current;
        int asks = 0;
        var receiver = new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = inbox.FullName,
            Flags = flags,
            EarlyAskReply = false,
            ConsentHandler = (ask, _) => Task.FromResult(++asks == 1 &&
                ask.Files.Select(f => f.FileName).SequenceEqual(files.Select(f => f.FileName)))
        });
        async Task<AirDropTransferResult?> ReceiveAsync()
        {
            await using var listener = radio.AcceptAsync(8770, ct).GetAsyncEnumerator();
            if (!await listener.MoveNextAsync()) throw new IOException("No receiver stream.");
            await using var raw = listener.Current;
            await using var tls = await AirDropTls.AuthenticateAsServerAsync(raw, server, ct);
            try { return await receiver.HandleConnectionAsync(tls, ct); }
            catch (Exception e) when (withdraw && e is IOException or AirDropHttpException
                                      or CpioFormatException or InvalidDataException)
            {
                return null;
            }
        }

        await using var prepared = await AwdlUpload.PrepareAsync(files, peer, ct);
        var receiving = ReceiveAsync();
        await using var connection = await radio.ConnectAsync(peer, ct);
        await using var stream = await AirDropTls.AuthenticateAsClientAsync(connection, client, ct);
        bool confirmed = false;
        async Task WithdrawAsync()
        {
            // Pause the next write until one member has been staged and
            // extraction of the other has started. Never fake an I/O error.
            using var wait = CancellationTokenSource.CreateLinkedTokenSource(ct);
            wait.CancelAfter(TimeSpan.FromSeconds(8));
            while (true)
            {
                var staged = inbox.EnumerateDirectories(".windfall-incoming-*")
                    .SelectMany(d => d.EnumerateFiles()).ToArray();
                // An open Windows file may report a stale length. Check the
                // first closed member and the existence of the second.
                if (staged.Length == 2)
                {
                    var first = staged.Single(f => f.Name == "0");
                    if (!File.ReadAllBytes(first.FullName).SequenceEqual(File.ReadAllBytes(files[0].LocalPath)))
                        throw new InvalidDataException("First staged member mismatch.");
                    break;
                }
                if (receiving.IsCompleted)
                {
                    await receiving;
                    throw new InvalidOperationException("Receiver exited before withdrawal.");
                }
                await Task.Delay(10, wait.Token);
            }
            await radio.RevokeSimulatedChannelAsync(ct);
            confirmed = true;
        }
        Stream transport = withdraw ? new PausedStream(stream, prepared, WithdrawAsync) : stream;
        await using var session = new AirDropSenderSession(transport, flags, prepared: prepared);
        if (!await session.AskAsync(new("Test", "Windows", "1234", AirDropAskRequest.FinderBundleId,
            files.Select(f => f.ToEntry()).ToArray()), ct)) throw new IOException("Offer declined.");
        try
        {
            await session.UploadAsync(files, null, ct);
            if (withdraw) throw new InvalidOperationException("Revoked transfer reported success.");
        }
        catch (Exception ex) when (withdraw && confirmed && ex is IOException or AirDropHttpException)
        {
            if (prepared.RequestWritten || prepared.BodyBytesWritten is 0 ||
                prepared.BodyBytesWritten >= prepared.Length)
                throw new IOException("Expected a partially written upload.", ex);
        }
        var result = await receiving.WaitAsync(ct);
        if (asks != 1 || withdraw != confirmed || (result is null) != withdraw)
            throw new IOException("Unexpected consent, withdrawal or delivery status.");
    }

    // The caller owns the underlying TLS stream. Pause once at the next
    // HTTP write after the sender accounts for its first MiB of body data.
    private sealed class PausedStream(Stream inner, AwdlUpload upload, Func<Task> pause) : Stream
    {
        private bool _paused;
        public override async ValueTask WriteAsync(ReadOnlyMemory<byte> buffer, CancellationToken ct = default)
        {
            if (!_paused && upload.BodyBytesWritten >= 1 << 20)
            {
                _paused = true;
                await pause();
            }
            await inner.WriteAsync(buffer, ct);
        }

        public override ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken ct = default)
            => inner.ReadAsync(buffer, ct);
        public override Task FlushAsync(CancellationToken ct) => inner.FlushAsync(ct);
        public override bool CanRead => true;
        public override bool CanWrite => true;
        public override bool CanSeek => false;
        public override void Flush() => inner.Flush();
        public override int Read(byte[] b, int offset, int count) => inner.Read(b, offset, count);
        public override void Write(byte[] b, int offset, int count) => inner.Write(b, offset, count);
        public override long Length => throw new NotSupportedException();
        public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
    }
}
