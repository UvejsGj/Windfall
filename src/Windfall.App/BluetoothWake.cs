using Windows.Devices.Bluetooth.Advertisement;
using Windows.Storage.Streams;
using Windfall.Protocol.Discovery;

namespace Windfall.App;

/// <summary>One short discovery pulse after choosing a file. No contact identifiers.</summary>
internal static class BluetoothWake
{
    public static async Task PulseAsync(CancellationToken ct)
    {
        var publisher = new BluetoothLEAdvertisementPublisher();
        using var writer = new DataWriter();
        writer.WriteBytes(ContinuityParser.CreatePublicWake());
        publisher.Advertisement.ManufacturerData.Add(
            new BluetoothLEManufacturerData(ContinuityParser.AppleCompanyId, writer.DetachBuffer()));
        try
        {
            publisher.Start();
            await Task.Delay(TimeSpan.FromSeconds(5), ct);
            if (publisher.Status != BluetoothLEAdvertisementPublisherStatus.Started)
                throw new InvalidOperationException("Windows could not advertise over Bluetooth.");
        }
        finally { publisher.Stop(); }
    }
}
