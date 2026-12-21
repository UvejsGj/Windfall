using System.Collections.ObjectModel;
using System.Diagnostics;
using System.IO;
using System.Security.Cryptography.X509Certificates;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Animation;
using Microsoft.Win32;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Tls;

namespace Windfall.App;

public partial class MainWindow : Window
{
    private const double SelectionPreviewBox = 50;
    private const double ConsentPreviewBox = 120;

    // The radar's centre in window coordinates. See the layer notes in MainWindow.xaml.
    private const double RadarX = 220;
    private const double RadarY = 316;
    private const double PeerOrbit = 150;

    // The tile is 120 wide, with the centre of its disc 38 down from its top.
    private const double TileHalfWidth = 60;
    private const double TileDiscCentre = 38;

    private static readonly IEasingFunction Ease = new CubicEase { EasingMode = EasingMode.EaseOut };
    private static readonly IEasingFunction EaseIn = new CubicEase { EasingMode = EasingMode.EaseIn };

    // Top of the orbit first, then spreading down both sides, so the first few people land
    // where the eye already is and nobody sits on top of this device's own label.
    private static readonly double[] PeerAngles = [-90, -142, -38, 180, 0, 142, 38];

    private readonly ObservableCollection<PeerViewModel> _peers = [];
    private readonly CancellationTokenSource _shutdown = new();
    private readonly List<string> _files = [];

    // One sheet, so one prompt at a time even when transfers overlap.
    private readonly SemaphoreSlim _consentGate = new(1, 1);

    private IAirDropTransport? _transport;
    private IAsyncDisposable? _advertisement;
    private Task _startup = Task.CompletedTask;
    private bool _closing;
    private bool _canClose;
    private CancellationTokenSource? _wake;
    private Task _wakeTask = Task.CompletedTask;
    private const string AirDropHint = "On iPhone, open Share → AirDrop to send. To receive, choose Everyone for 10 Minutes.";
    private WindowsRadio? _radio;
    private Task? _stopping;
    private X509Certificate2? _certificate;
    private TaskCompletionSource<bool>? _pendingConsent;
    private string _downloadDirectory = "";
    private StreamWriter? _measurements;

    // Bumped on every new selection. Previews are slow and arrive late; one that belongs
    // to a selection the user has already replaced is dropped rather than shown.
    private int _selection;
    private int? _unconfirmedSelection;
    private Task<byte[]?> _fileIcon = Task.FromResult<byte[]?>(null);

    // Read from the consent path, which is not on the UI thread, so it is cached here
    // rather than asked of the visual tree at the time.
    private double _dpiScale = 1;

    private CancellationTokenSource? _toastTimer;

    public MainWindow()
    {
        InitializeComponent();

        PeerList.ItemsSource = _peers;
        LocalName.Text = Environment.MachineName;

        _peers.CollectionChanged += (_, _) =>
        {
            EmptyState.Visibility = _peers.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
            LayoutPeers();
        };

        // The HWND does not exist until SourceInitialized.
        SourceInitialized += (_, _) =>
        {
            WindowBackdrop.Apply(this, App.IsDark);
            _dpiScale = VisualTreeHelper.GetDpi(this).DpiScaleX;
        };

        Action onTheme = () => WindowBackdrop.SetDark(this, App.IsDark);
        App.ThemeChanged += onTheme;

        Closed += (_, _) => App.ThemeChanged -= onTheme;
        Closed += (_, _) => { _measurements?.Dispose(); _measurements = null; };
        Loaded += (_, _) => _startup = StartAsync();
        Closing += OnClosingWindow;
    }

    protected override void OnDpiChanged(DpiScale oldDpi, DpiScale newDpi)
    {
        base.OnDpiChanged(oldDpi, newDpi);
        _dpiScale = newDpi.DpiScaleX;
    }

    private int PixelsFor(double box) => (int)Math.Ceiling(box * _dpiScale);

    private async void OnClosingWindow(object? sender, System.ComponentModel.CancelEventArgs e)
    {
        if (_canClose) return;
        e.Cancel = true;
        if (_closing) return;
        _closing = true;
        _shutdown.Cancel();
        SetDiscoverable(false, "Stopping…");
        await Task.Yield();
        try
        {
            await _startup;
            await StopNetworkAsync();
        }
        finally
        {
            _canClose = true;
            Close();
        }
    }

    private Task StopNetworkAsync() => _stopping ??= StopCoreAsync();

    private async Task StopCoreAsync()
    {
        _shutdown.Cancel();
        await _wakeTask;
        var advertisement = Interlocked.Exchange(ref _advertisement, null);
        var transport = Interlocked.Exchange(ref _transport, null);
        try
        {
            try { if (advertisement is not null) await advertisement.DisposeAsync(); }
            finally { if (transport is not null) await transport.DisposeAsync(); }
        }
        catch (Exception ex) { SetStatus($"Network shutdown error — {ex.Message}"); }
        finally
        {
            _certificate?.Dispose();
            _certificate = null;
            if (_radio is not null)
            {
                try { await _radio.DisposeAsync(); }
                catch (Exception)
                {
                    MessageBox.Show(this, "Could not confirm radio shutdown. Check Wi-Fi and use the radio provider’s recovery tool if needed.",
                        "Check your connection", MessageBoxButton.OK, MessageBoxImage.Warning);
                }
            }
        }
    }

    private async Task StartAsync()
    {
        StartSceneMotion();

        _downloadDirectory = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads", "Windfall");

        string[] launched = Environment.GetCommandLineArgs().Skip(1).ToArray();
        bool startRadio = launched.FirstOrDefault()?.Equals("--radio", StringComparison.OrdinalIgnoreCase) == true;
        bool usb = launched.FirstOrDefault()?.Equals("--t2u", StringComparison.OrdinalIgnoreCase) == true;
        bool awdl = usb || startRadio || launched.FirstOrDefault()?.Equals("--awdl", StringComparison.OrdinalIgnoreCase) == true;
        if (awdl) launched = launched[1..];
        bool measure = usb && launched.FirstOrDefault() == "--measure";
        if (measure) launched = launched[1..];
        if (launched.Length > 0) SetFiles(launched);

        try
        {
            if (measure) _measurements = TransferSpeed.CreateLog();
            if (startRadio)
            {
                if (MessageBox.Show(this,
                        "Start a temporary AirDrop session using an installed NekoDrop service? " +
                        "On-Demand mode can disconnect Wi-Fi for as long as Windfall stays open. " +
                        "Close Windfall to request Wi-Fi back. Save any online work first.",
                        "Start the AirDrop radio?", MessageBoxButton.YesNo, MessageBoxImage.Warning,
                        MessageBoxResult.No) != MessageBoxResult.Yes)
                {
                    Close();
                    return;
                }
                DiscoverabilityText.Text = "Waiting for the AirDrop radio…";
                _radio = new WindowsRadio();
                await _radio.StartAsync(_shutdown.Token);
            }
            _transport = usb ? new T2uTransport() : awdl ? InfraWifiTransport.OnAwdl() : new InfraWifiTransport();
            if (_transport is T2uTransport archer)
            {
                archer.Synchronized += () => Dispatcher.InvokeAsync(() =>
                {
                    if (!_shutdown.IsCancellationRequested)
                        DiscoverabilityText.Text = "Archer · AWDL sync detected";
                });
            }
            Directory.CreateDirectory(_downloadDirectory);
            _certificate = AirDropCertificate.CreateSelfSigned(Environment.MachineName);

            var flags = AirDropReceiverFlags.SupportsDvZip | AirDropReceiverFlags.SupportsMixedTypes;
            string instance = (_transport as T2uTransport)?.InstanceId
                ?? $"{Environment.MachineName}-{Guid.NewGuid().ToString("N")[..6]}";
            var record = new AirDropServiceRecord(instance, AirDropServiceRecord.DefaultPort, flags);

            _advertisement = await _transport.AdvertiseAsync(record, _shutdown.Token);

            if (_shutdown.IsCancellationRequested) return;
            SetDiscoverable(true, usb ? "Archer · listening" : awdl ? "AirDrop · awdl0" : "Local network only");
            if (awdl)
            {
                RefreshDiscovery();
            }
            _ = ReceiveLoopAsync(record, flags, _shutdown.Token);
            if (!_shutdown.IsCancellationRequested) _ = BrowseLoopAsync(_shutdown.Token);
            if (_radio is not null && !_shutdown.IsCancellationRequested) _ = WatchRadioAsync(_radio);
        }
        catch (OperationCanceledException) when (_shutdown.IsCancellationRequested) { }
        catch (OperationCanceledException) { await NetworkFailedAsync(new IOException("Radio startup timed out.")); }
        catch (Exception ex)
        {
            await NetworkFailedAsync(ex);
        }

    }

    private async Task WatchRadioAsync(WindowsRadio radio)
    {
        try { await radio.MaintainAsync(_shutdown.Token); }
        catch (OperationCanceledException) when (_shutdown.IsCancellationRequested) { }
        catch (RadioSessionException ex) { await NetworkFailedAsync(ex); }
        catch (Exception) { await NetworkFailedAsync(new IOException("Lost the Windows radio service.")); }
    }

    private async Task NetworkFailedAsync(Exception ex)
    {
        if (_shutdown.IsCancellationRequested) return;
        _peers.Clear();
        SetDiscoverable(false, "Not discoverable");
        DiscoveryHeading.Text = "Discovery stopped";
        DiscoveryHint.Text = PeerText.Printable(ex.Message);
        await StopNetworkAsync();
    }

    // File changes, retries and shutdown must never leave two publishers running.
    private void RefreshDiscovery(bool newSearch = false)
    {
        _wake?.Cancel();
        if (_shutdown.IsCancellationRequested || _advertisement is null
            || _transport?.CanReachAppleDevices != true) return;

        DiscoveryHeading.Text = "Looking for people nearby";
        DiscoveryHint.Text = AirDropHint;
        if (newSearch && _transport is T2uTransport usb)
        {
            usb.RestartBrowse();
            for (int i = _peers.Count - 1; i >= 0; i--)
                if (_peers[i].State != PeerState.Sending) _peers.RemoveAt(i);
        }
        if (_files.Count == 0) return;
        _wake = CancellationTokenSource.CreateLinkedTokenSource(_shutdown.Token);
        _wakeTask = WakeNearbyAsync(_wake, _wakeTask);
    }

    private async Task WakeNearbyAsync(CancellationTokenSource source, Task previous)
    {
        void Show(string title, string detail)
        {
            if (source.IsCancellationRequested) return;
            DiscoveryHeading.Text = title;
            DiscoveryHint.Text = detail;
            if (_peers.Count > 0 && !_peers.Any(p => p.State == PeerState.Sending)) SetStatus(title);
        }

        try
        {
            await previous;
            source.Token.ThrowIfCancellationRequested();
            await BluetoothWake.RunAsync(new WindowsBluetooth(), Show, () =>
            {
                if (_transport is T2uTransport usb) usb.RefreshBrowse();
            }, source.Token);
        }
        catch (OperationCanceledException) when (source.IsCancellationRequested) { }
        catch (Exception ex)
        {
            Show("Bluetooth discovery failed", $"Windows error 0x{ex.HResult:X8}. Check Bluetooth and press F5.");
        }
        finally
        {
            if (ReferenceEquals(_wake, source)) _wake = null;
            source.Dispose();
        }
    }

    // ---- scene -------------------------------------------------------------

    /// <summary>
    /// The window's one entrance: the apple falls into the middle of the radar and settles,
    /// which is the name of the thing. After that, only what is live moves: rings leaving
    /// the apple while Windfall looks for people, and the dot that says it can be found.
    /// </summary>
    private void StartSceneMotion()
    {
        var fall = TimeSpan.FromMilliseconds(620);

        AppleDrop.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(-56, 0, fall)
        {
            BeginTime = TimeSpan.FromMilliseconds(120),
            EasingFunction = new BounceEase { Bounces = 1, Bounciness = 5, EasingMode = EasingMode.EaseOut },
        });
        AppleTilt.BeginAnimation(RotateTransform.AngleProperty, new DoubleAnimation(-14, 0, fall)
        {
            BeginTime = TimeSpan.FromMilliseconds(120),
            EasingFunction = Ease,
        });
        CentreApple.BeginAnimation(OpacityProperty, new DoubleAnimation(0, 1, TimeSpan.FromMilliseconds(200))
        {
            BeginTime = TimeSpan.FromMilliseconds(120),
        });

        var pulses = new[] { PulseA, PulseB };
        var period = TimeSpan.FromSeconds(6);

        for (int i = 0; i < pulses.Length; i++)
        {
            var scale = new ScaleTransform(0.2, 0.2);
            pulses[i].RenderTransform = scale;

            var begin = TimeSpan.FromSeconds(1 + i * 3);

            var grow = new DoubleAnimation(0.2, 1.0, period)
            {
                BeginTime = begin,
                RepeatBehavior = RepeatBehavior.Forever,
                EasingFunction = Ease,
            };

            scale.BeginAnimation(ScaleTransform.ScaleXProperty, grow);
            scale.BeginAnimation(ScaleTransform.ScaleYProperty, grow);

            pulses[i].BeginAnimation(OpacityProperty, new DoubleAnimation(0.9, 0, period)
            {
                BeginTime = begin,
                RepeatBehavior = RepeatBehavior.Forever,
            });
        }
    }

    private void SetDiscoverable(bool visible, string text)
    {
        DiscoverabilityText.Text = text;
        LiveDot.SetResourceReference(System.Windows.Shapes.Shape.FillProperty, visible ? "Leaf" : "Accent");

        if (!visible)
        {
            LiveHalo.BeginAnimation(OpacityProperty, null);
            LiveHalo.Opacity = 0;
            return;
        }

        var breath = TimeSpan.FromSeconds(2.4);
        var grow = new DoubleAnimation(0.5, 1, breath) { RepeatBehavior = RepeatBehavior.Forever, EasingFunction = Ease };

        LiveHaloScale.BeginAnimation(ScaleTransform.ScaleXProperty, grow);
        LiveHaloScale.BeginAnimation(ScaleTransform.ScaleYProperty, grow);
        LiveHalo.BeginAnimation(OpacityProperty, new DoubleAnimation(0.45, 0, breath) { RepeatBehavior = RepeatBehavior.Forever });
    }

    private void LayoutPeers()
    {
        for (int i = 0; i < _peers.Count; i++)
        {
            bool firstOrbit = i < PeerAngles.Length;
            double radius = firstOrbit ? PeerOrbit : PeerOrbit + 50;
            double angle = (PeerAngles[i % PeerAngles.Length] + (firstOrbit ? 0 : 22)) * Math.PI / 180;

            _peers[i].X = RadarX + radius * Math.Cos(angle) - TileHalfWidth;
            _peers[i].Y = RadarY + radius * Math.Sin(angle) - TileDiscCentre;
        }
    }

    // ---- discovery ---------------------------------------------------------

    private async Task BrowseLoopAsync(CancellationToken ct)
    {
        try
        {
            await foreach (AirDropPeer peer in _transport!.BrowseAsync(ct))
            {
                // The loop resumes on the dispatcher. Do not queue a stale
                // announcement behind a later F5 or file selection.
                var existing = _peers.FirstOrDefault(p => string.Equals(p.Peer.InstanceName,
                    peer.InstanceName, StringComparison.OrdinalIgnoreCase));
                if (existing is null) _peers.Add(new PeerViewModel(peer));
                else if (_transport is T2uTransport && existing.State != PeerState.Sending
                    && !existing.Peer.EndPoint.Equals(peer.EndPoint))
                    _peers[_peers.IndexOf(existing)] = new PeerViewModel(peer);
            }
        }
        catch (OperationCanceledException) { }
        catch (Exception ex)
        {
            await NetworkFailedAsync(ex);
        }
    }

    // ---- receiving ---------------------------------------------------------

    private async Task ReceiveLoopAsync(AirDropServiceRecord record, AirDropReceiverFlags flags, CancellationToken ct)
    {
        var receiver = new AirDropReceiver(new AirDropReceiverOptions
        {
            ComputerName = Environment.MachineName,
            DownloadDirectory = _downloadDirectory,
            Flags = flags,
            ConsentHandler = (request, token) =>
                Dispatcher.InvokeAsync(() => AskUserAsync(request, token)).Task.Unwrap(),
            ReceiveFailed = _measurements is null ? null : LogInterruptedReceive,
        });

        try
        {
            await foreach (Stream raw in _transport!.AcceptAsync(record.Port, ct))
            {
                // Each connection gets its own task. Transfers can overlap; only the
                // consent prompt is serialised, since there is one sheet to show it in.
                // Keep TLS, decompression and disk writes independent of UI rendering.
                // ServeAsync owns raw even when shutdown races this scheduled task.
                _ = Task.Run(() => ServeAsync(receiver, raw, ct));
            }
        }
        catch (OperationCanceledException) { }
        catch (Exception ex) { await NetworkFailedAsync(ex); }
    }

    private void LogInterruptedReceive(AirDropReceiveFailure failure)
    {
        // Use the same dispatcher as the send and success rows. Only the
        // anonymous counters go to disk, even if an exception contains a name.
        _ = Dispatcher.InvokeAsync(() =>
        {
            try { _measurements?.WriteLine(TransferSpeed.InterruptedReceiveRow(failure)); }
            catch (IOException) { /* Preserve the transfer error. */ }
        });
    }

    private async Task ServeAsync(AirDropReceiver receiver, Stream raw, CancellationToken ct)
    {
        try
        {
            await using var ssl = await AirDropTls.AuthenticateAsServerAsync(raw, _certificate!, ct);
            AirDropTransferResult? result = await receiver.HandleConnectionAsync(ssl, ct);

            if (result is not null)
            {
                await Dispatcher.InvokeAsync(() => ShowTransfer(
                    $"Saved {Items(result.Files.Count)} to Downloads › Windfall",
                    new(false, result.Files.Count, result.TotalBytes, result.BodyBytes,
                        result.ReadDuration, result.ConsentWaitDuringUpload)));
            }
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            await Dispatcher.InvokeAsync(() => SetStatus($"Transfer failed: {PeerText.Printable(ex.Message)}"));
        }
        finally
        {
            await raw.DisposeAsync();
        }
    }

    /// <summary>
    /// Bridges the protocol's consent callback to the UI. This is the security boundary
    /// of the whole protocol — TLS authenticates nobody — so it blocks the transfer until
    /// a person actually answers, rather than defaulting either way on a timeout.
    /// </summary>
    private Task<bool> AskUserAsync(AirDropAskRequest request, CancellationToken ct)
    {
        // Every name here is the sender's choice. WPF acts on no escape sequences, but it
        // does honour direction overrides, which would let "photo", U+202E, "gpj.exe" sit on
        // this sheet reading as "photoexe.jpg".
        string names = string.Join(", ", request.Files.Select(f => PeerText.Printable(f.FileName)));

        string detail = request.Files.Count == 1
            ? $"wants to share “{names}”"
            : $"wants to share {request.Files.Count} items · {names}";

        return AskAsync(PeerText.Printable(request.SenderComputerName), detail, () => PreviewForAskAsync(request), ct);
    }

    private async Task<bool> AskAsync(string title, string detail, Func<Task<FilePreview?>> previewFor, CancellationToken ct)
    {
        await _consentGate.WaitAsync(ct);

        try
        {
            var completion = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);

            // Ready before the sheet opens, so the prompt appears whole instead of an image
            // popping in once the user has started reading. Every step is time-boxed, so a
            // slow or hostile preview can hold the prompt back by seconds, not indefinitely.
            FilePreview? preview = await previewFor();

            await Dispatcher.InvokeAsync(() =>
            {
                _pendingConsent = completion;

                ConsentTitle.Text = title;
                ConsentDetail.Text = detail;

                ConsentPreview.ItemsSource = preview is null ? null : PreviewItem.Stack([preview], ConsentPreviewBox);
                ConsentPreview.Visibility = preview is null ? Visibility.Collapsed : Visibility.Visible;

                ShowConsentSheet();
            });

            await using (ct.Register(() => completion.TrySetResult(false)))
                return await completion.Task;
        }
        finally
        {
            _consentGate.Release();
        }
    }

    /// <summary>
    /// The sender's own preview when there is one we are willing to decode, otherwise the
    /// Windows icon for the first item's type. One image either way: the protocol carries
    /// a single preview for the whole request.
    /// </summary>
    private async Task<FilePreview?> PreviewForAskAsync(AirDropAskRequest request)
    {
        int pixels = PixelsFor(ConsentPreviewBox);

        if (request.FileIcon is { } icon && await FileIconCodec.DecodeAsync(icon, pixels) is { } decoded)
            return decoded;

        // Either no icon was sent, or it was one we decline. For opendrop and for iPhones
        // that is every icon: both send JPEG 2000.
        if (request.Files.Count == 0) return null;

        AirDropFileEntry first = request.Files[0];
        return await WithinAsync(ShellPreview.ForTypeAsync(first.FileName, first.IsDirectory), seconds: 3);
    }

    private void OnAccept(object sender, RoutedEventArgs e) => ResolveConsent(true);

    private void OnDecline(object sender, RoutedEventArgs e) => ResolveConsent(false);

    private void ResolveConsent(bool accepted)
    {
        _pendingConsent?.TrySetResult(accepted);
        _pendingConsent = null;

        HideConsentSheet();
        SetStatus(accepted ? "Receiving…" : "Declined");
    }

    private void ShowConsentSheet() =>
        ShowSheet(ConsentSheet, ConsentScrim, ConsentCard, ConsentSlide);

    private void HideConsentSheet() =>
        HideSheet(ConsentScrim, ConsentCard, ConsentSlide, () =>
        {
            // Another request may have opened the sheet again while this one slid away.
            if (_pendingConsent is not null) return;

            ConsentSheet.Visibility = Visibility.Collapsed;
            ConsentPreview.ItemsSource = null;
        });

    /// <summary>A sheet rises a short way into place as the paper behind it dims.</summary>
    private static void ShowSheet(UIElement sheet, UIElement scrim, UIElement card, TranslateTransform slide)
    {
        sheet.Visibility = Visibility.Visible;

        var enter = TimeSpan.FromMilliseconds(280);

        scrim.BeginAnimation(OpacityProperty, new DoubleAnimation(0, 1, TimeSpan.FromMilliseconds(200)));
        card.BeginAnimation(OpacityProperty, new DoubleAnimation(0, 1, enter) { EasingFunction = Ease });
        slide.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(32, 0, enter) { EasingFunction = Ease });
    }

    private static void HideSheet(UIElement scrim, UIElement card, TranslateTransform slide, Action hidden)
    {
        var leave = TimeSpan.FromMilliseconds(180);

        var fade = new DoubleAnimation(0, leave) { EasingFunction = EaseIn };
        fade.Completed += (_, _) => hidden();

        card.BeginAnimation(OpacityProperty, fade);
        slide.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(24, leave) { EasingFunction = EaseIn });
        scrim.BeginAnimation(OpacityProperty, new DoubleAnimation(0, leave));
    }

    // ---- sending -----------------------------------------------------------

    private async void OnPeerClicked(object sender, MouseButtonEventArgs e)
    {
        if (sender is not FrameworkElement { DataContext: PeerViewModel peer }) return;
        if (peer.State == PeerState.Sending) return;

        // Clicking someone with nothing chosen means "send them something": ask what, then
        // send it, rather than explaining that files come first.
        if (_files.Count == 0 && !ChooseFiles($"Choose files to send to {peer.DisplayName}")) return;
        if (_files.Count == 0) return;

        await SendToAsync(peer);
    }

    private async Task SendToAsync(PeerViewModel peer)
    {
        // Snapshot the selection, icon included, before the first await: the user is free
        // to pick different files while this one is still in flight.
        string[] selection = _files.ToArray();
        int selectionId = _selection;
        bool unconfirmed = false;
        Task<byte[]?> fileIcon = _fileIcon;
        peer.State = PeerState.Sending;
        peer.Progress = 0;
        peer.Status = "Connecting";

        _routeOwner = peer;
        SetRoute(peer, RouteStep.Discover);

        bool connectingToArcherPeer = false;
        try
        {
            var outgoing = selection.Select(AirDropOutgoingFile.FromPath).ToList();
            var transport = _transport ?? throw new IOException("The radio is offline.");
            var usb = transport as T2uTransport;
            if (usb is not null)
            {
                peer.Status = "Preparing…";
                if (_wake is null) RefreshDiscovery();
                usb.RefreshBrowse();
            }
            await using var prepared = usb is null ? null : await Task.Run(
                () => AwdlUpload.PrepareAsync(outgoing, peer.Peer, _shutdown.Token), _shutdown.Token);
            long total = prepared?.Length ?? outgoing.Sum(f => f.TotalBytes);
            peer.Status = "Connecting…";
            Task<bool> Confirm(AirDropReceiverIdentity? identity)
            {
                if (usb is null) return Task.FromResult(true);
                string name = PeerText.Printable(identity!.ComputerName);
                string caution = _unconfirmedSelection == selectionId
                    ? "An earlier send of this selection may have arrived. Check the receiving device to avoid duplicates.\n\n"
                    : "";
                bool approved = MessageBox.Show(this, $"{caution}Send {outgoing.Count} item(s) to {name}?\n\nThis name is supplied by the nearby device. Verify it before sending.",
                    "Confirm AirDrop receiver", MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.No) == MessageBoxResult.Yes;
                if (approved)
                {
                    peer.Status = "Reconnecting";
                    if (_wake is null) RefreshDiscovery();
                    usb.RefreshBrowse();
                }
                return Task.FromResult(approved);
            }
            connectingToArcherPeer = usb is not null;
            await using var session = await AirDropSenderSession.OpenAsync(transport, peer.Peer,
                _certificate!, prepared, Confirm, _shutdown.Token);
            if (session is null)
            {
                peer.State = PeerState.Declined;
                peer.Status = "Cancelled";
                SetRoute(peer, RouteStep.Discover, failed: true);
                return;
            }
            peer.Status = "Waiting";
            SetRoute(peer, RouteStep.Ask);

            var ask = new AirDropAskRequest(
                Environment.MachineName,
                "Windows",
                usb?.InstanceId ?? Guid.NewGuid().ToString(),
                AirDropAskRequest.FinderBundleId,
                outgoing.Select(f => f.ToEntry()).ToList(),
                FileIcon: usb is null ? await fileIcon : null);

            if (!await session.AskAsync(ask, _shutdown.Token))
            {
                peer.State = PeerState.Declined;
                peer.Status = "Declined";
                peer.Progress = 0;
                SetRoute(peer, RouteStep.Ask, failed: true);
                return;
            }

            peer.Status = "0%";
            SetRoute(peer, RouteStep.Upload);

            var progress = new Progress<long>(sent =>
            {
                if (total <= 0 || peer.State != PeerState.Sending) return;
                peer.Progress = Math.Min(1.0, (double)sent / total);
                peer.Status = sent >= total ? "Confirming" : $"{Math.Min(99, peer.Progress * 100):0}%";
            });

            long started = Stopwatch.GetTimestamp();
            try
            {
                await session.UploadAsync(outgoing, progress, _shutdown.Token);
            }
            catch (Exception error) when (prepared is not null && usb is not null && !_shutdown.IsCancellationRequested)
            {
                unconfirmed = prepared.ConfirmationMissing;
                if (unconfirmed && _selection == selectionId) _unconfirmedSelection = selectionId;
                var attempt = new TransferSpeed(true, selection.Length, prepared.FileBytes, prepared.Length,
                    Stopwatch.GetElapsedTime(started), TimeSpan.Zero, prepared.MaxWriteGap);
                var failure = attempt.Interrupted(prepared.BodyBytesWritten, error, usb.RadioStopped,
                    prepared.RequestWritten);
                try { _measurements?.WriteLine(failure.Row); }
                catch (IOException) { /* Keep the original failure visible. */ }
                throw new IOException(unconfirmed
                    ? "Windfall sent the file data but received no confirmation. The files may already be saved. Check the receiving device before sending again."
                    : failure.Message, error);
            }
            var elapsed = Stopwatch.GetElapsedTime(started);

            peer.Progress = 1;
            peer.State = PeerState.Sent;
            peer.Status = "Sent";
            SetRoute(peer, RouteStep.Done);
            if (prepared is not null)
                ShowTransfer("Sent", new(true, selection.Length, prepared.FileBytes, prepared.Length,
                    elapsed, TimeSpan.Zero, prepared.MaxWriteGap));
        }
        catch (Exception ex)
        {
            RouteStep reached = _route;
            peer.State = unconfirmed ? PeerState.Unconfirmed : PeerState.Failed;
            peer.Status = unconfirmed ? "Unconfirmed" : "Failed";
            peer.Progress = 0;
            SetRoute(peer, reached, failed: true);
            string error = PeerText.Printable(ex.Message);
            string title = unconfirmed ? "AirDrop delivery unconfirmed" : "AirDrop send failed";
            SetStatus($"{title}. {error}");
            if (_transport is T2uTransport && !_shutdown.IsCancellationRequested)
            {
                // A connection can die while the phone changes its advertised
                // endpoint. Forget old addresses, never repeat the offer or data.
                if (connectingToArcherPeer && _transport is T2uTransport { RadioStopped: false }
                    && ex is IOException or TimeoutException or Windfall.Protocol.Http.AirDropHttpException)
                    RefreshDiscovery(newSearch: true);
                MessageBox.Show(this, error, title, MessageBoxButton.OK, MessageBoxImage.Information);
            }
        }
    }

    // ---- the route of a send ------------------------------------------------

    private enum RouteStep { Discover, Ask, Upload, Done }

    // The strip follows the most recent send; an older one still finishing does not take it back.
    private PeerViewModel? _routeOwner;
    private RouteStep _route;
    private int _routeVersion;

    private void SetRoute(PeerViewModel peer, RouteStep step, bool failed = false)
    {
        if (!ReferenceEquals(peer, _routeOwner)) return;

        _route = step;
        int version = ++_routeVersion;

        var stations = new[] { (StationDiscover, LabelDiscover), (StationAsk, LabelAsk), (StationUpload, LabelUpload) };

        for (int i = 0; i < stations.Length; i++)
        {
            var (dot, label) = stations[i];

            // Passed stations are filled ink, the current one red, the rest hollow.
            // A finished route turns leaf green end to end.
            string stroke, fill, text;

            if (step == RouteStep.Done)
                (stroke, fill, text) = ("Leaf", "Leaf", "Leaf");
            else if (i < (int)step)
                (stroke, fill, text) = ("Label", "Label", "SecondaryLabel");
            else if (i == (int)step)
                (stroke, fill, text) = ("Accent", failed ? "Paper" : "Accent", failed ? "Accent" : "Label");
            else
                (stroke, fill, text) = ("Rule", "Paper", "TertiaryLabel");

            dot.SetResourceReference(System.Windows.Shapes.Shape.StrokeProperty, stroke);
            dot.SetResourceReference(System.Windows.Shapes.Shape.FillProperty, fill);
            label.SetResourceReference(TextBlock.ForegroundProperty, text);
        }

        if (RouteStrip.Opacity < 1 || step == RouteStep.Discover)
        {
            RouteStrip.BeginAnimation(OpacityProperty, new DoubleAnimation(1, TimeSpan.FromMilliseconds(200)));
            RouteSlide.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(6, 0, TimeSpan.FromMilliseconds(280)) { EasingFunction = Ease });
        }

        if (step == RouteStep.Done || failed)
            _ = HideRouteAsync(version);
    }

    private async Task HideRouteAsync(int version)
    {
        await Task.Delay(TimeSpan.FromSeconds(2.4));

        // A new send started in the meantime; the strip is its now.
        if (version != _routeVersion) return;

        RouteStrip.BeginAnimation(OpacityProperty, new DoubleAnimation(0, TimeSpan.FromMilliseconds(240)));
        _routeOwner = null;
    }

    // ---- file selection ----------------------------------------------------

    private void OnChooseFiles(object sender, RoutedEventArgs e) => ChooseFiles("Choose files to share");

    private bool ChooseFiles(string title)
    {
        var dialog = new OpenFileDialog { Multiselect = true, Title = title };
        if (dialog.ShowDialog(this) != true) return false;

        SetFiles(dialog.FileNames);
        return true;
    }

    private void OnClearFiles(object sender, RoutedEventArgs e) => SetFiles([]);

    private void OnDragOver(object sender, DragEventArgs e)
    {
        e.Effects = e.Data.GetDataPresent(DataFormats.FileDrop) ? DragDropEffects.Copy : DragDropEffects.None;
        e.Handled = true;
    }

    private void OnDragEnter(object sender, DragEventArgs e)
    {
        if (e.Data.GetDataPresent(DataFormats.FileDrop)) SetDropTargetActive(true);
    }

    private void OnDragLeave(object sender, DragEventArgs e)
    {
        // DragLeave also fires every time the pointer crosses from one child element into
        // another. Only a pointer that has actually left the window ends the highlight.
        Point p = e.GetPosition(this);
        if (p.X > 0 && p.Y > 0 && p.X < ActualWidth && p.Y < ActualHeight) return;

        SetDropTargetActive(false);
    }

    private void OnFilesDropped(object sender, DragEventArgs e)
    {
        SetDropTargetActive(false);

        if (e.Data.GetData(DataFormats.FileDrop) is string[] paths)
            SetFiles(paths);
    }

    /// <summary>Files held over the window: the tray's dashed edge turns red and says what letting go does.</summary>
    private void SetDropTargetActive(bool active)
    {
        var duration = TimeSpan.FromMilliseconds(active ? 120 : 200);
        double on = active ? 1 : 0;

        TrayActive.BeginAnimation(OpacityProperty, new DoubleAnimation(on, duration));
        TrayEdgeActive.BeginAnimation(OpacityProperty, new DoubleAnimation(on, duration));
        DropHint.BeginAnimation(OpacityProperty, new DoubleAnimation(on, duration));
        TrayContent.BeginAnimation(OpacityProperty, new DoubleAnimation(1 - on, duration));
    }

    private void SetFiles(IEnumerable<string> paths)
    {
        string[] files = paths.Where(p => File.Exists(p) || Directory.Exists(p)).ToArray();
        int missing = paths.Count() - files.Length;

        _files.Clear();
        _files.AddRange(files);
        RefreshDiscovery(newSearch: true);

        int selection = ++_selection;
        _unconfirmedSelection = null;

        PreviewStack.ItemsSource = null;
        PreviewStack.Visibility = Visibility.Collapsed;
        TrayPlaceholder.Visibility = Visibility.Visible;

        foreach (PeerViewModel peer in _peers)
        {
            if (peer.State == PeerState.Sending) continue;
            peer.State = PeerState.Idle;
            peer.Progress = 0;
            peer.Status = "";
        }

        if (_files.Count == 0)
        {
            _fileIcon = Task.FromResult<byte[]?>(null);
            ChooseButton.Content = "Choose";
            ClearButton.Visibility = Visibility.Collapsed;
            FilesHeadline.Text = "Drop files to share";
            FilesDetail.Text = "or choose them from this PC";
            return;
        }

        ChooseButton.Content = "Change";
        ClearButton.Visibility = Visibility.Visible;

        // The protocol carries one preview for the whole request, taken from the first
        // item — the same choice opendrop makes. Started now rather than at send time, so
        // it is ready by the time someone taps a peer.
        _fileIcon = _transport is not T2uTransport && File.Exists(_files[0])
            ? FileIconCodec.CreateAsync(_files[0])
            : Task.FromResult<byte[]?>(null);

        _ = ShowSelectionPreviewAsync(selection, _files.Take(3).ToList());

        long bytes = _files.Sum(f => AirDropOutgoingFile.FromPath(f).TotalBytes);

        FilesHeadline.Text = _files.Count == 1
            ? Path.GetFileName(_files[0].TrimEnd(Path.DirectorySeparatorChar))
            : $"{_files.Count} items";

        FilesDetail.Text = missing > 0
            ? $"{FormatSize(bytes)} · {missing} missing"
            : $"{FormatSize(bytes)} · pick someone above";
    }

    private async Task ShowSelectionPreviewAsync(int selection, IReadOnlyList<string> paths)
    {
        int pixels = PixelsFor(SelectionPreviewBox);

        FilePreview?[] loaded = await Task.WhenAll(
            paths.Select(p => WithinAsync(ShellPreview.ForPathAsync(p, pixels), seconds: 10)));

        if (selection != _selection) return;

        var previews = loaded.OfType<FilePreview>().ToList();
        if (previews.Count == 0) return;

        PreviewStack.ItemsSource = PreviewItem.Stack(previews, SelectionPreviewBox);
        PreviewStack.Visibility = Visibility.Visible;
        TrayPlaceholder.Visibility = Visibility.Collapsed;
    }

    /// <summary>A preview is decoration: late or broken means none, never an error.</summary>
    private static async Task<FilePreview?> WithinAsync(Task<FilePreview?> preview, double seconds)
    {
        try
        {
            return await preview.WaitAsync(TimeSpan.FromSeconds(seconds));
        }
        catch (Exception)
        {
            return null;
        }
    }

    private static string Items(int count) => count == 1 ? "1 item" : $"{count} items";

    private static string FormatSize(long bytes) => bytes switch
    {
        < 1024 => $"{bytes} bytes",
        < 1024 * 1024 => $"{bytes / 1024.0:0.#} KB",
        < 1024L * 1024 * 1024 => $"{bytes / (1024.0 * 1024):0.#} MB",
        _ => $"{bytes / (1024.0 * 1024 * 1024):0.##} GB",
    };

    // ---- chrome ------------------------------------------------------------

    private void OnTitleBarDrag(object sender, MouseButtonEventArgs e)
    {
        if (e.ButtonState == MouseButtonState.Pressed) DragMove();
    }

    private void OnMinimize(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

    private void OnClose(object sender, RoutedEventArgs e) => Close();

    /// <summary>
    /// Esc declines an incoming share. Nothing on the keyboard accepts one: saving a
    /// stranger's files takes a deliberate click.
    /// </summary>
    private void OnKeyDown(object sender, KeyEventArgs e)
    {
        if (e.Key == Key.F5 && _pendingConsent is null && _files.Count > 0
            && _transport?.CanReachAppleDevices == true)
        {
            if (!e.IsRepeat) RefreshDiscovery(newSearch: true);
            e.Handled = true;
            return;
        }
        if (e.Key != Key.Escape) return;

        if (ConsentSheet.Visibility != Visibility.Visible || _pendingConsent is null) return;

        ResolveConsent(false);
        e.Handled = true;
    }

    private void ShowTransfer(string message, TransferSpeed speed)
    {
        string status = message + speed.Summary;
        try { _measurements?.WriteLine(speed.Row); }
        catch (IOException) { status += " · Timing log unavailable"; }
        SetStatus(status);
    }

    /// <summary>Shows a short message under the header that drops in a few pixels and fades away.</summary>
    private void SetStatus(string text)
    {
        ToastText.Text = text;

        Toast.BeginAnimation(OpacityProperty, new DoubleAnimation(1, TimeSpan.FromMilliseconds(200)));
        ToastSlide.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(-8, 0, TimeSpan.FromMilliseconds(280))
        {
            EasingFunction = Ease,
        });

        _toastTimer?.Cancel();
        var timer = new CancellationTokenSource();
        _toastTimer = timer;

        _ = HideToastAsync(timer.Token);
    }

    private async Task HideToastAsync(CancellationToken ct)
    {
        try
        {
            await Task.Delay(TimeSpan.FromSeconds(4), ct);
        }
        catch (TaskCanceledException)
        {
            return;
        }

        Toast.BeginAnimation(OpacityProperty, new DoubleAnimation(0, TimeSpan.FromMilliseconds(360)));
    }
}
