using System.Diagnostics;
using System.Globalization;
using Windfall.Protocol.Archive;
using Windfall.Protocol.Compression;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Http;

namespace Windfall.Protocol;

/// <summary>One immutable selection for the Archer. Know the compressed length before
/// establishing a connection, then use one transfer ID for the offer and body.</summary>
public sealed class AwdlUpload : IAsyncDisposable
{
    private readonly FileStream _spool;
    private readonly AirDropOutgoingFile[] _selection;
    private readonly string _host;
    private int _started;
    private readonly string _transferId = Guid.NewGuid().ToString("D").ToUpperInvariant();
    public long Length { get; }
    public long FileBytes { get; private init; }
    /// <summary>Encoded bytes written locally. Only the final response confirms receipt.</summary>
    public long BodyBytesWritten { get; private set; }
    /// <summary>The terminating HTTP chunk and flush also finished locally.</summary>
    public bool RequestWritten { get; private set; }
    internal bool ResponseReceived { get; set; }
    /// <summary>All archive bytes were written locally but no complete response was received.
    /// The receiver may have saved the files even if the closing chunk failed.</summary>
    public bool ConfirmationMissing => !ResponseReceived && BodyBytesWritten > 0 && BodyBytesWritten == Length;
    /// <summary>Longest wait between local writes, excluding the receiver's reply.</summary>
    public TimeSpan MaxWriteGap { get; private set; }

    private AwdlUpload(FileStream spool, AirDropOutgoingFile[] files, AirDropPeer peer)
    {
        _spool = spool;
        Length = spool.Length;
        _selection = files;
        _host = $"[{new System.Net.IPAddress(peer.EndPoint.Address.GetAddressBytes())}]:{peer.EndPoint.Port}";
    }

    public static async Task<AwdlUpload> PrepareAsync(IReadOnlyList<AirDropOutgoingFile> files,
        AirDropPeer peer, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        if (!peer.EndPoint.Address.IsIPv6LinkLocal || peer.EndPoint.Port == 0)
            throw new ArgumentException("Expected an AWDL peer.", nameof(peer));
        var selected = files.ToArray();
        if (selected.Length == 0 || selected.Select(f => f.FileName).Distinct(StringComparer.OrdinalIgnoreCase).Count() != selected.Length)
            throw new ArgumentException("Select files with distinct names.");
        string path = Path.Combine(Path.GetTempPath(), $"windfall-{Guid.NewGuid():N}.tmp");
        var spool = new FileStream(path, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None,
            131072, FileOptions.Asynchronous | FileOptions.DeleteOnClose | FileOptions.SequentialScan);
        try
        {
            // Keep the existing 128 KiB wire format, with at most four
            // independent blocks in progress (about 1 MiB including output).
            await using var encoder = new DvZipWriteStream(spool, 128 * 1024,
                Math.Min(4, Environment.ProcessorCount));
            var archive = new CpioWriter(encoder, odc: true);
            long fileBytes = 0;
            await archive.WriteDirectoryAsync(".", ct);
            foreach (var selection in selected)
            {
                if ((File.GetAttributes(selection.LocalPath) & FileAttributes.ReparsePoint) != 0)
                    throw new IOException("Choose the actual file or folder instead of a link.");
                foreach (var member in selection.EnumerateMembers())
                {
                    ct.ThrowIfCancellationRequested();
                    if (member.IsDirectory)
                    {
                        await archive.WriteDirectoryAsync(member.BomPath, ct);
                        continue;
                    }
                    await using var source = File.OpenRead(member.LocalPath!);
                    fileBytes += source.Length;
                    await archive.WriteFileAsync(member.BomPath, source, source.Length,
                        modified: File.GetLastWriteTimeUtc(member.LocalPath!), ct: ct);
                }
            }
            await archive.CompleteAsync(ct);
            await encoder.CompleteAsync(ct);
            spool.Position = 0;
            return new AwdlUpload(spool, selected, peer) { FileBytes = fileBytes };
        }
        catch
        {
            await spool.DisposeAsync();
            throw;
        }
    }

    internal Dictionary<string, object?> Offer(AirDropAskRequest request)
    {
        if (!request.Files.Select(f => f.FileName).SequenceEqual(_selection.Select(f => f.FileName)))
            throw new InvalidOperationException("Offer does not match the prepared files.");
        // Use the text-only form for USB transfers. Windows shell thumbnails
        // can be JPEGs, while the native file offer expects JPEG 2000.
        var body = (request with { FileIcon = null }).ToPlist();
        body["Files"] = request.Files.Select(f =>
        {
            var item = f.ToPlist();
            item["ConvertMediaFormats"] = f.ConvertMediaFormats;
            if (f.FileType == AirDropFileEntry.DefaultFileType && !f.IsDirectory)
                item["FileType"] = Path.GetExtension(f.FileName).ToLowerInvariant() switch
                {
                    ".txt" or ".md" or ".log" => "public.plain-text",
                    ".pdf" => "com.adobe.pdf",
                    ".jpg" or ".jpeg" => "public.jpeg",
                    ".png" => "public.png",
                    ".heic" => "public.heic",
                    ".mp4" => "public.mpeg-4",
                    ".mov" => "com.apple.quicktime-movie",
                    ".zip" => "public.zip-archive",
                    _ => f.FileType
                };
            return (object?)item;
        }).ToList();
        body["TransferID"] = new Dictionary<string, object?> { ["id"] = _transferId };
        body["TransferType"] = new Dictionary<string, object?> { ["files"] = new Dictionary<string, object?>() };
        return body;
    }

    internal HttpHeaders Headers() => new HttpHeaders().Set("Host", _host).Set("User-Agent", "AirDrop/1.0")
        .Set("Accept", "*/*").Set("Accept-Encoding", "identity").Set("Connection", "keep-alive");

    internal async Task SendAsync(HttpConnection connection, IReadOnlyList<AirDropOutgoingFile> files,
        IProgress<long>? progress, CancellationToken ct)
    {
        if (!_selection.SequenceEqual(files) || Interlocked.Exchange(ref _started, 1) != 0)
            throw new InvalidOperationException("This upload must use the original selection exactly once.");
        var headers = Headers().Set("TransferID", _transferId)
            .Set("TotalBytes", Length.ToString(CultureInfo.InvariantCulture)).Set("Content-Type", "application/x-dvzip");
        long previous = Stopwatch.GetTimestamp();
        void RecordGap()
        {
            long now = Stopwatch.GetTimestamp();
            var gap = Stopwatch.GetElapsedTime(previous, now);
            if (gap > MaxWriteGap) MaxWriteGap = gap;
            previous = now;
        }
        try
        {
            await connection.WriteChunkedRequestAsync("POST", "/Upload", headers, (body, token) =>
                body.CopyFromAsync(_spool, count =>
                {
                    RecordGap();
                    BodyBytesWritten += count;
                    progress?.Report(BodyBytesWritten);
                }, token), ct).ConfigureAwait(false);
            RequestWritten = true;
        }
        finally { RecordGap(); } // Include a stalled write or the closing chunk and flush.
    }

    public ValueTask DisposeAsync() => _spool.DisposeAsync();
}
