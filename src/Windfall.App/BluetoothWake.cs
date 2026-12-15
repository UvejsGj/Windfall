using Windows.Devices.Bluetooth;
using Windows.Devices.Bluetooth.Advertisement;
using Windows.Devices.Radios;
using Windows.Storage.Streams;
using Windfall.Protocol.Discovery;
using PublisherStatus = Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementPublisherStatus;

namespace Windfall.App;

internal enum BluetoothReadiness { Ready, Off, Disabled, Missing, Unsupported }

internal interface IWakeRadio
{
    Task<BluetoothReadiness> CheckAsync(CancellationToken ct);
    IDisposable Advertise(Action<PublisherStatus, BluetoothError> changed);
}

internal sealed class WindowsBluetooth : IWakeRadio
{
    public async Task<BluetoothReadiness> CheckAsync(CancellationToken ct)
    {
        var adapter = await BluetoothAdapter.GetDefaultAsync().AsTask(ct);
        if (adapter is null) return BluetoothReadiness.Missing;
        if (!adapter.IsLowEnergySupported) return BluetoothReadiness.Unsupported;
        var radio = await adapter.GetRadioAsync().AsTask(ct);
        // Some Windows drivers expose no radio state. Let the publisher report
        // its own result in that case. Never request a change to the system radio.
        return radio?.State switch
        {
            RadioState.Off => BluetoothReadiness.Off,
            RadioState.Disabled => BluetoothReadiness.Disabled,
            _ => BluetoothReadiness.Ready
        };
    }

    public IDisposable Advertise(Action<PublisherStatus, BluetoothError> changed)
    {
        var publisher = new BluetoothLEAdvertisementPublisher();
        using var writer = new DataWriter();
        writer.WriteBytes(ContinuityParser.CreatePublicWake());
        publisher.Advertisement.ManufacturerData.Add(
            new BluetoothLEManufacturerData(ContinuityParser.AppleCompanyId, writer.DetachBuffer()));
        var lease = new Advertisement(publisher, changed);
        publisher.StatusChanged += lease.OnStatus;
        try { publisher.Start(); return lease; }
        catch { lease.Dispose(); throw; }
    }

    private sealed class Advertisement(BluetoothLEAdvertisementPublisher publisher,
        Action<PublisherStatus, BluetoothError> changed) : IDisposable
    {
        public void OnStatus(BluetoothLEAdvertisementPublisher sender,
            BluetoothLEAdvertisementPublisherStatusChangedEventArgs status) =>
            changed(status.Status, status.Error);

        public void Dispose()
        {
            publisher.StatusChanged -= OnStatus;
            publisher.Stop();
        }
    }
}

/// <summary>One bounded, contact-free wake per file selection or manual retry.</summary>
internal static class BluetoothWake
{
    private const string Retry = "Check Bluetooth on this PC and press F5 to retry.";
    private const string Visibility = "Unlock your iPhone and choose AirDrop → Everyone for 10 Minutes.";

    public static async Task RunAsync(IWakeRadio radio, Action<string, string> show,
        Action browse, CancellationToken ct, TimeProvider? clock = null)
    {
        clock ??= TimeProvider.System;
        ct.ThrowIfCancellationRequested();
        show("Checking Bluetooth", Visibility);
        using var deadline = new CancellationTokenSource(TimeSpan.FromMinutes(1), clock);
        using var ready = CancellationTokenSource.CreateLinkedTokenSource(ct, deadline.Token);
        bool waitingForPower = false;
        try
        {
            while (true)
            {
                var state = await radio.CheckAsync(ready.Token).WaitAsync(TimeSpan.FromSeconds(6), clock, ready.Token);
                switch (state)
                {
                    case BluetoothReadiness.Missing:
                        show("No Bluetooth adapter found", Retry);
                        return;
                    case BluetoothReadiness.Unsupported:
                        show("Bluetooth Low Energy unavailable", "Use a Bluetooth Low Energy adapter and press F5.");
                        return;
                    case BluetoothReadiness.Disabled:
                        show("Bluetooth is disabled", "Check airplane mode and Windows settings, then press F5.");
                        return;
                    case BluetoothReadiness.Off:
                        if (!waitingForPower)
                            show("PC Bluetooth is off", "Turn it on in Windows. Windfall will retry for one minute.");
                        waitingForPower = true;
                        await Task.Delay(TimeSpan.FromSeconds(2), clock, ready.Token);
                        continue;
                }
                break;
            }
            ct.ThrowIfCancellationRequested();
            await PulseAsync(radio, show, browse, ct, clock);
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested && deadline.IsCancellationRequested)
        {
            show("Bluetooth check timed out", Retry);
        }
        catch (UnauthorizedAccessException)
        {
            show("Windows blocked Bluetooth access", "Check the Bluetooth permissions for this PC, then press F5.");
        }
        catch (TimeoutException)
        {
            show("Bluetooth didn’t respond", Retry);
        }
    }

    private static async Task PulseAsync(IWakeRadio radio, Action<string, string> show,
        Action browse, CancellationToken ct, TimeProvider clock)
    {
        // Publisher callbacks may arrive off the UI thread, including during Start().
        var started = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var stopped = new TaskCompletionSource<BluetoothError>(TaskCreationOptions.RunContinuationsAsynchronously);
        show("Starting Bluetooth discovery", Visibility);
        using var pulse = radio.Advertise((status, error) =>
        {
            if (status == PublisherStatus.Started) started.TrySetResult();
            if (status is PublisherStatus.Aborted or PublisherStatus.Stopped)
                stopped.TrySetResult(error);
        });
        Task first;
        try
        {
            first = await Task.WhenAny(started.Task, stopped.Task)
                .WaitAsync(TimeSpan.FromSeconds(8), clock, ct);
        }
        catch (TimeoutException)
        {
            show("Bluetooth is busy", "Windows didn’t start the signal. Press F5 to retry.");
            return;
        }
        ct.ThrowIfCancellationRequested();
        if (first == started.Task && !stopped.Task.IsCompleted)
        {
            show("Looking for nearby devices", Visibility);
            browse();
            try { await stopped.Task.WaitAsync(TimeSpan.FromSeconds(8), clock, ct); }
            catch (TimeoutException)
            {
                // The eight seconds count from Started, never from a queued request.
                show("Bluetooth signal sent", "Keep AirDrop open on your iPhone. Press F5 to search again.");
                return;
            }
        }
        var reason = await stopped.Task;
        show("Bluetooth discovery stopped", reason == BluetoothError.Success ? Retry :
            $"Windows reported {reason}. {Retry}");
    }
}
