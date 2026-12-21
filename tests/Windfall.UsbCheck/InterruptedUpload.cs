using System.Security.Cryptography;
using Windfall.Protocol;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;
using Windfall.Protocol.Tls;

// Uses the real .NET sender, archive writer, consent handler and extraction
// code over two isolated radios. Only the simulator accepts these faults.
internal static class InterruptedUpload
{
    private enum Step { Withdraw, LoseReply, Decline, Deliver }
    private const AirDropReceiverFlags Flags =
        AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;

    public static async Task RunAsync(string helper, bool loseReply, CancellationToken ct)
    {
        var folder = Directory.CreateTempSubdirectory("windfall-interruption-");
        try
        {
            var inbox = folder.CreateSubdirectory("inbox");
            var files = new[] { "first.bin", "second.bin" }
                .Select(name => new AirDropOutgoingFile(Path.Combine(folder.FullName, name), name))
                .ToArray();
            await File.WriteAllBytesAsync(files[0].LocalPath, RandomNumberGenerator.GetBytes(65537), ct);
            await File.WriteAllBytesAsync(files[1].LocalPath, RandomNumberGenerator.GetBytes(4 << 20), ct);
            var ad = new AirDropServiceRecord("Test-PC", 8770, Flags);
            await using var session = new Ax211Simulation(helper, ad);
            int attempts = 0;
            bool verifiedInterruption = false;
            string? original = null;
            Task<Ax211Simulation.Outcome> OfferAsync(Ax211Simulation owner, Step step) =>
                owner.RunAsync((radio, peer, token) =>
                {
                    attempts++;
                    original ??= radio.InstanceId;
                    return TransferAsync(radio, peer, files, inbox, step, () => verifiedInterruption = true, token);
                }, ct);

            if (loseReply)
            {
                var outcome = await OfferAsync(session, Step.LoseReply);
                if (!verifiedInterruption || outcome != Ax211Simulation.Outcome.InterruptedAndRediscovered || attempts != 1 ||
                    session.InstanceId is not { } fresh || fresh == original || inbox.EnumerateFileSystemInfos().Any())
                    throw new IOException("Expected one interrupted offer, clean inbox and fresh discovery.");
                Console.WriteLine("PASS: TX reply expired during upload. Clean inbox, automatic rediscovery and no replay.");
                if (await OfferAsync(session, Step.Decline) != Ax211Simulation.Outcome.Completed ||
                    attempts != 2 || session.InstanceId != fresh || inbox.EnumerateFileSystemInfos().Any())
                    throw new IOException("Recovered session ignored a decline or reused stale consent.");
                Console.WriteLine("PASS: New offer declined on the recovered link. No files retained.");
            }
            else
            {
                // Channel withdrawal must never cause an automatic restart.
                await using var revoked = new Ax211Simulation(helper, ad);
                try
                {
                    await OfferAsync(revoked, Step.Withdraw);
                    throw new InvalidOperationException("Channel withdrawal was treated as recoverable.");
                }
                catch (Exception ex) when (verifiedInterruption && ex is IOException or AirDropHttpException) { }
                if (attempts != 1 || revoked.InstanceId != original || inbox.EnumerateFileSystemInfos().Any())
                    throw new IOException("Unexpected files or automatic restart after withdrawal.");
                Console.WriteLine("PASS: Confirmed channel withdrawal during upload. No files retained.");
            }
            if (await OfferAsync(session, Step.Deliver) != Ax211Simulation.Outcome.Completed ||
                attempts != (loseReply ? 3 : 2)) throw new IOException("Fresh transfer did not finish.");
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

    private static async Task TransferAsync(T2uTransport radio, AirDropPeer peer, AirDropOutgoingFile[] files,
        DirectoryInfo inbox, Step step, Action verifiedInterruption, CancellationToken ct)
    {
        bool interrupt = step is Step.LoseReply or Step.Withdraw;
        if (radio.CanReachAppleDevices) throw new InvalidOperationException("Expected isolation.");
        using var client = AirDropCertificate.CreateSelfSigned("Test-Sender");
        using var server = AirDropCertificate.CreateSelfSigned("Test-Receiver");
        int asks = 0;
        var receiver = new AirDropReceiver(new AirDropReceiverOptions
        {
            DownloadDirectory = inbox.FullName,
            Flags = Flags,
            EarlyAskReply = false,
            ConsentHandler = (ask, _) => Task.FromResult(++asks == 1 && step != Step.Decline &&
                ask.Files.Select(f => f.FileName).SequenceEqual(files.Select(f => f.FileName)))
        });
        async Task<AirDropTransferResult?> ReceiveAsync()
        {
            await using var listener = radio.AcceptAsync(8770, ct).GetAsyncEnumerator();
            if (!await listener.MoveNextAsync()) throw new IOException("No receiver stream.");
            await using var raw = listener.Current;
            await using var tls = await AirDropTls.AuthenticateAsServerAsync(raw, server, ct);
            try { return await receiver.HandleConnectionAsync(tls, ct); }
            catch (Exception e) when (interrupt && e is IOException or AirDropHttpException
                                      or CpioFormatException or InvalidDataException)
            {
                return null;
            }
        }

        await using var prepared = await AwdlUpload.PrepareAsync(files, peer, ct);
        var receiving = ReceiveAsync();
        bool confirmed = false;
        async Task InterruptAsync()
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
                    throw new InvalidOperationException("Receiver exited before interruption.");
                }
                await Task.Delay(10, wait.Token);
            }
            if (step == Step.LoseReply) await radio.LoseSimulatedReplyAsync(ct);
            else await radio.RevokeSimulatedChannelAsync(ct);
            confirmed = true;
        }
        // A receiver can wait for another offer after a decline. Release
        // the sender's stream before waiting for the receiver to finish.
        async Task SendAsync()
        {
            await using var connection = await radio.ConnectAsync(peer, ct);
            await using var stream = await AirDropTls.AuthenticateAsClientAsync(connection, client, ct);
            Stream transport = interrupt ? new PausedStream(stream, prepared, InterruptAsync) : stream;
            await using var session = new AirDropSenderSession(transport, Flags, prepared: prepared);
            bool accepted = await session.AskAsync(new("Test", "Windows", "1234", AirDropAskRequest.FinderBundleId,
                files.Select(f => f.ToEntry()).ToArray()), ct);
            if (accepted == (step == Step.Decline)) throw new InvalidOperationException("Unexpected consent.");
            if (accepted) await session.UploadAsync(files, null, ct);
        }
        try
        {
            await SendAsync();
            if (interrupt) throw new InvalidOperationException("Interrupted transfer reported success.");
        }
        catch (Exception ex) when (interrupt && confirmed && ex is IOException or AirDropHttpException)
        {
            if (prepared.RequestWritten || prepared.BodyBytesWritten is 0 ||
                prepared.BodyBytesWritten >= prepared.Length)
                throw new InvalidOperationException("Expected a partially written upload.", ex);
            if (await receiving.WaitAsync(ct) is not null || asks != 1 || inbox.EnumerateFileSystemInfos().Any())
                throw new InvalidOperationException("Receiver kept an interrupted transfer.");
            verifiedInterruption();
            throw;
        }
        var result = await receiving.WaitAsync(ct);
        if (asks != 1 || (result is null) != (step == Step.Decline) ||
            (step == Step.Decline && prepared.BodyBytesWritten != 0))
            throw new InvalidOperationException("Unexpected consent or delivery status.");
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
