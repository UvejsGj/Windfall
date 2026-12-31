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
    private enum Step { Withdraw, RejectRenewal, SendToLimit, LoseReply, LoseConfirmation, Decline, Deliver }
    private const AirDropReceiverFlags Flags =
        AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;

    public static async Task RunAsync(string helper, string mode, CancellationToken ct)
    {
        var folder = Directory.CreateTempSubdirectory("windfall-interruption-");
        try
        {
            var inbox = folder.CreateSubdirectory("inbox");
            var files = new[] { "first.bin", "second.bin" }
                .Select(name => new AirDropOutgoingFile(Path.Combine(folder.FullName, name), name))
                .ToArray();
            await File.WriteAllBytesAsync(files[0].LocalPath, RandomNumberGenerator.GetBytes(65537), ct);
            bool rejectRenewal = mode == "--reject-renewal";
            bool sendToLimit = mode == "--mapped-limit";
            // Cross the real sequence boundary with synthetic payloads.
            // Never move a live queue pointer just to trigger the fault.
            int sizeMiB = sendToLimit ? 384 : rejectRenewal ? 160 : 4;
            if ((rejectRenewal || sendToLimit) && new DriveInfo(folder.FullName).AvailableFreeSpace < 6L * sizeMiB * 1024 * 1024)
                throw new IOException("Insufficient temporary space for the queue renewal check.");
            await using (var content = File.Create(files[1].LocalPath))
            {
                var block = new byte[1 << 20];
                for (int i = 0; i < sizeMiB; ++i)
                {
                    RandomNumberGenerator.Fill(block);
                    await content.WriteAsync(block, ct);
                }
            }
            var ad = new AirDropServiceRecord("Test-PC", 8770, Flags);
            if (mode == "--recovery")
            {
                async Task InterruptAsync(T2uTransport radio, AirDropPeer peer, CancellationToken token)
                {
                    bool cleaned = false;
                    try
                    {
                        await TransferAsync(radio, peer, files, inbox, Step.LoseReply, () => cleaned = true, token);
                    }
                    catch (Exception e) when (!cleaned && !token.IsCancellationRequested)
                    {
                        throw new InvalidOperationException("Upload cleanup was not verified.", e);
                    }
                }
                await RecoveryCheck.RunAsync(helper, ad, InterruptAsync,
                    (radio, peer, token) => TransferAsync(radio, peer, files, inbox, Step.Decline,
                        () => { }, token), ct);
                if (inbox.EnumerateFileSystemInfos().Any()) throw new IOException("Recovery retained files.");
                return;
            }
            await using var session = new Ax211Simulation(helper, ad);
            int attempts = 0;
            int completed = 0;
            bool verifiedInterruption = false;
            string? original = null;
            Task<Ax211Simulation.Outcome> OfferAsync(Ax211Simulation owner, Step step) =>
                owner.RunAsync((radio, peer, token) =>
                {
                    attempts++;
                    if (step == Step.SendToLimit && attempts == 1) radio.WatchSimulatedSendLimit();
                    original ??= radio.InstanceId;
                    return TransferAsync(radio, peer, files, inbox, step, () => verifiedInterruption = true, token);
                }, ct);

            async Task CheckFilesAsync()
            {
                if (inbox.EnumerateFileSystemInfos().Count() != files.Length)
                    throw new IOException("Unexpected delivery count.");
                foreach (var file in files)
                {
                    await using var src = File.OpenRead(file.LocalPath);
                    await using var dst = File.OpenRead(Path.Combine(inbox.FullName, file.FileName));
                    if (src.Length != dst.Length ||
                        !(await SHA256.HashDataAsync(src, ct)).SequenceEqual(await SHA256.HashDataAsync(dst, ct)))
                        throw new IOException("Delivery changed bytes.");
                }
            }
            bool afterCommit = mode == "--lose-confirmation";
            if (mode == "--lose-reply" || afterCommit)
            {
                var outcome = await OfferAsync(session, afterCommit ? Step.LoseConfirmation : Step.LoseReply);
                int saved = afterCommit ? files.Length : 0;
                if (!verifiedInterruption || outcome != Ax211Simulation.Outcome.InterruptedAndRediscovered || attempts != 1 ||
                    session.InstanceId is not { } fresh || fresh == original || inbox.EnumerateFileSystemInfos().Count() != saved)
                    throw new IOException("Unexpected interrupted offer, saved file count or recovery.");
                Console.WriteLine(afterCommit
                    ? "PASS: Final confirmation lost after commit. Sender unconfirmed, automatic rediscovery and no replay."
                    : "PASS: TX reply expired during upload. Clean inbox, automatic rediscovery and no replay.");
                if (await OfferAsync(session, Step.Decline) != Ax211Simulation.Outcome.Completed ||
                    attempts != 2 || session.InstanceId != fresh || inbox.EnumerateFileSystemInfos().Count() != saved)
                    throw new IOException("Recovered session ignored a decline or reused stale consent.");
                if (!afterCommit) Console.WriteLine("PASS: New offer declined on the recovered link. No files retained.");
            }
            else
            {
                // Neither channel withdrawal nor a failed scheduler
                // handoff may trigger automatic discovery or replay.
                await using var revoked = new Ax211Simulation(helper, ad);
                try
                {
                    if (sendToLimit)
                    {
                        // Twelve 384 MiB uploads exceed even the maximum payload
                        // of 31 * 65536 frames. Reach the limit with actual sends.
                        while (completed < 12)
                        {
                            if (await OfferAsync(revoked, Step.SendToLimit) != Ax211Simulation.Outcome.Completed ||
                                attempts != completed + 1 || original is null || revoked.InstanceId != original)
                                throw new IOException("Unexpected restart before the mapped limit.");
                            await CheckFilesAsync();
                            foreach (var file in files) File.Delete(Path.Combine(inbox.FullName, file.FileName));
                            Console.WriteLine($"PASS: Mapped delivery {++completed}. Both files matched on the original link.");
                            await File.WriteAllBytesAsync(files[0].LocalPath, RandomNumberGenerator.GetBytes(65537), ct);
                        }
                    }
                    else await OfferAsync(revoked, rejectRenewal ? Step.RejectRenewal : Step.Withdraw);
                    throw new InvalidOperationException("The retired session was treated as recoverable.");
                }
                catch (Exception ex) when (verifiedInterruption && ex is IOException or AirDropHttpException) { }
                try
                {
                    await OfferAsync(revoked, Step.Deliver);
                    throw new IOException("A revoked session opened another link.");
                }
                catch (InvalidOperationException) when (attempts == completed + 1) { }
                if (attempts != completed + 1 || (sendToLimit && completed == 0) ||
                    revoked.InstanceId is not null || inbox.EnumerateFileSystemInfos().Any())
                    throw new IOException("Unexpected files or automatic restart after retirement.");
                Console.WriteLine(sendToLimit
                    ? "PASS: Mapped send limit interrupted upload. Clean inbox, no rediscovery and no replay."
                    : rejectRenewal
                    ? "PASS: Queue renewal rejected during upload. Clean inbox, no rediscovery and no replay."
                    : "PASS: Confirmed channel withdrawal during upload. No files retained.");
                if ((rejectRenewal || sendToLimit) && (await OfferAsync(session, Step.Decline) != Ax211Simulation.Outcome.Completed ||
                    session.InstanceId is null || session.InstanceId == original || attempts != completed + 2 || inbox.EnumerateFileSystemInfos().Any()))
                    throw new IOException("Fresh queue reused consent after a rejected handoff.");
                if (sendToLimit) Console.WriteLine("PASS: Fresh mapped session declined the first offer. No files retained.");
            }
            if (!afterCommit && (await OfferAsync(session, Step.Deliver) != Ax211Simulation.Outcome.Completed ||
                attempts != completed + (mode == "--lose-reply" || rejectRenewal || sendToLimit ? 3 : 2)))
                throw new IOException("Fresh transfer did not finish.");
            await CheckFilesAsync();
            Console.WriteLine(afterCommit
                ? "PASS: New offer declined. Exactly one copy of each committed file, both hashes matched."
                : "PASS: Fresh discovery and consent. Both original names and hashes matched.");
        }
        finally { folder.Delete(recursive: true); }
    }

    private static async Task TransferAsync(T2uTransport radio, AirDropPeer peer, AirDropOutgoingFile[] files,
        DirectoryInfo inbox, Step step, Action verifiedInterruption, CancellationToken ct)
    {
        bool interrupt = step is Step.LoseReply or Step.Withdraw or Step.RejectRenewal or Step.SendToLimit;
        if (radio.CanReachAppleDevices) throw new InvalidOperationException("Expected isolation.");
        using var client = AirDropCertificate.CreateSelfSigned("Test-Sender");
        using var server = AirDropCertificate.CreateSelfSigned("Test-Receiver");
        int asks = 0;
        bool confirmed = false;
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
            // The final reply is the first server write after extraction
            // moves both members out of staging. Let the actual TLS write run.
            Stream response = step == Step.LoseConfirmation
                ? new PausedStream(tls, () => files.All(f => File.Exists(Path.Combine(inbox.FullName, f.FileName))),
                    async () => { await radio.LoseSimulatedReplyAsync(ct); confirmed = true; })
                : tls;
            try { return await receiver.HandleConnectionAsync(response, ct); }
            catch (Exception e) when (interrupt && e is IOException or AirDropHttpException
                                      or CpioFormatException or InvalidDataException)
            {
                return null;
            }
        }

        await using var prepared = await AwdlUpload.PrepareAsync(files, peer, ct);
        var receiving = ReceiveAsync();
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
            else if (step == Step.RejectRenewal) await radio.RejectSimulatedRenewalAsync(ct);
            else if (step == Step.Withdraw) await radio.RevokeSimulatedChannelAsync(ct);
            // SendToLimit only observes staging. It never injects a fault.
            confirmed = true;
        }
        // A receiver can wait for another offer after a decline. Release
        // the sender's stream before waiting for the receiver to finish.
        async Task SendAsync()
        {
            await using var connection = await radio.ConnectAsync(peer, ct);
            await using var stream = await AirDropTls.AuthenticateAsClientAsync(connection, client, ct);
            Stream transport = interrupt
                ? new PausedStream(stream, () => prepared.BodyBytesWritten >= 1 << 20, InterruptAsync) : stream;
            await using var session = new AirDropSenderSession(transport, Flags, prepared: prepared);
            bool accepted = await session.AskAsync(new("Test", "Windows", "1234", AirDropAskRequest.FinderBundleId,
                files.Select(f => f.ToEntry()).ToArray()), ct);
            if (accepted == (step == Step.Decline)) throw new InvalidOperationException("Unexpected consent.");
            if (accepted) await session.UploadAsync(files, null, ct);
        }
        try
        {
            await SendAsync();
            if (step == Step.SendToLimit && (!confirmed || prepared.BodyBytesWritten != prepared.Length))
                throw new InvalidOperationException("Incomplete upload before reaching the send limit.");
            if ((interrupt && step != Step.SendToLimit) || step == Step.LoseConfirmation)
                throw new InvalidOperationException("Interrupted transfer reported success.");
        }
        catch (Exception ex) when (step == Step.LoseConfirmation && ex is IOException or AirDropHttpException)
        {
            var saved = await receiving.WaitAsync(ct);
            if (!confirmed || asks != 1 || saved?.Files.Count != files.Length ||
                !prepared.RequestWritten || !prepared.ConfirmationMissing)
                throw new InvalidOperationException("Expected saved files and missing final confirmation.", ex);
            verifiedInterruption();
            throw;
        }
        catch (Exception ex) when (interrupt && confirmed && ex is IOException or AirDropHttpException)
        {
            if (prepared.RequestWritten || prepared.ConfirmationMissing || prepared.BodyBytesWritten is 0 ||
                prepared.BodyBytesWritten >= prepared.Length)
                throw new InvalidOperationException("Expected a partially written upload.", ex);
            if (await receiving.WaitAsync(ct) is not null || asks != 1 || inbox.EnumerateFileSystemInfos().Any())
                throw new InvalidOperationException("Receiver kept an interrupted transfer.");
            if ((step is Step.RejectRenewal or Step.SendToLimit) &&
                (await radio.ConfirmReplyExpiryAsync(ct) || !radio.SimulatedRenewalFailed))
                throw new InvalidOperationException("Missing queue rejection or unexpected TX timeout.", ex);
            verifiedInterruption();
            throw;
        }
        var result = await receiving.WaitAsync(ct);
        if (asks != 1 || prepared.ConfirmationMissing || (result is null) != (step == Step.Decline) ||
            (step == Step.Decline && prepared.BodyBytesWritten != 0))
            throw new InvalidOperationException("Unexpected consent or delivery status.");
    }

    // The caller owns the TLS stream. Pause once at a verified HTTP write.
    private sealed class PausedStream(Stream inner, Func<bool> ready, Func<Task> pause) : Stream
    {
        private bool _paused;
        public override async ValueTask WriteAsync(ReadOnlyMemory<byte> buffer, CancellationToken ct = default)
        {
            if (!_paused && ready())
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
