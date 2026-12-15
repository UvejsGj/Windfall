using Windows.Devices.Bluetooth;
using Xunit;
using Status = Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementPublisherStatus;

namespace Windfall.App.Tests;

public sealed class BluetoothWakeTests
{
    // Run only the requested timer immediately. The other timers remain real,
    // so the service queue timeout and the broadcast duration are independent.
    private sealed class FastClock(int seconds) : TimeProvider
    {
        public override ITimer CreateTimer(TimerCallback callback, object? state,
            TimeSpan dueTime, TimeSpan period) =>
            new Timer(callback, state, dueTime.TotalSeconds == seconds ? TimeSpan.Zero : dueTime, period);
    }

    private sealed class Radio(params BluetoothReadiness[] states) : IWakeRadio, IDisposable
    {
        public int Checks, Published, Stopped, Queries;
        public readonly TaskCompletionSource FirstQuery = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public readonly List<string> Notices = [];
        public Action<Status, BluetoothError>? Signal;
        public Action? OnStart;
        public Task<BluetoothReadiness> CheckAsync(CancellationToken ct) =>
            Task.FromResult(states[Math.Min(Checks++, states.Length - 1)]);
        public IDisposable Advertise(Action<Status, BluetoothError> changed)
        {
            Published++;
            Signal = changed;
            OnStart?.Invoke();
            return this;
        }
        public void Report(Status status, BluetoothError error = BluetoothError.Success) =>
            Signal!(status, error);
        public Task Search(CancellationToken ct = default, int fast = 0) =>
            BluetoothWake.RunAsync(this, (h,d) => Notices.Add($"{h} {d}"),
                () => { Queries++; FirstQuery.TrySetResult(); }, ct,
                fast == 0 ? null : new FastClock(fast));
        public void Dispose() { Signal = null; Stopped++; }
    }

    [Theory]
    [InlineData("Missing", "No Bluetooth adapter")]
    [InlineData("Unsupported", "Low Energy unavailable")]
    [InlineData("Disabled", "Bluetooth is disabled")]
    public async Task Unavailable_radio_explains_the_problem_without_transmitting(string state, string text)
    {
        var radio = new Radio(Enum.Parse<BluetoothReadiness>(state));
        await radio.Search();
        Assert.Contains(text, radio.Notices.Last());
        Assert.Equal(0, radio.Published);
    }

    [Fact]
    public async Task Turning_on_Bluetooth_resumes_search_once_without_reselecting_files()
    {
        using var stop = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        var radio = new Radio(BluetoothReadiness.Off, BluetoothReadiness.Ready);
        radio.OnStart = () => radio.Report(Status.Started);
        var search = radio.Search(stop.Token, 2);
        await radio.FirstQuery.Task.WaitAsync(stop.Token);
        stop.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => search);
        Assert.Contains(radio.Notices, item => item.Contains("Bluetooth is off"));
        Assert.Equal((2,1,1,1), (radio.Checks,radio.Published,radio.Queries,radio.Stopped));
    }

    [Fact]
    public async Task A_powered_off_radio_has_a_deadline()
    {
        var radio = new Radio(BluetoothReadiness.Off);
        await radio.Search(fast: 60);
        Assert.Contains("timed out", radio.Notices.Last());
        Assert.Equal(0, radio.Published);
    }

    [Fact]
    public async Task Cancellation_while_off_never_starts_a_late_advertisement()
    {
        using var stop = new CancellationTokenSource();
        var radio = new Radio(BluetoothReadiness.Off, BluetoothReadiness.Ready);
        var search = radio.Search(stop.Token);
        stop.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => search);
        Assert.Equal(0, radio.Published);
    }

    [Fact]
    public async Task Waiting_is_not_broadcasting()
    {
        var radio = new Radio(BluetoothReadiness.Ready);
        radio.OnStart = () => radio.Report(Status.Waiting);
        await radio.Search(fast: 8);
        Assert.Contains("busy", radio.Notices.Last());
        Assert.Equal((0,1), (radio.Queries, radio.Stopped));
    }

    [Fact]
    public async Task A_queued_request_can_start_and_browse_then_fail()
    {
        var radio = new Radio(BluetoothReadiness.Ready);
        var search = radio.Search();
        radio.Report(Status.Waiting);
        Assert.Equal(0, radio.Queries);
        radio.Report(Status.Started);
        await radio.FirstQuery.Task.WaitAsync(TimeSpan.FromSeconds(3));
        radio.Report(Status.Aborted, BluetoothError.RadioNotAvailable);
        await search;
        Assert.Contains("RadioNotAvailable", radio.Notices.Last());
        Assert.Equal((1,1), (radio.Queries, radio.Stopped));
        Assert.Null(radio.Signal);
    }

    [Fact]
    public async Task Immediate_abort_keeps_the_Windows_error_and_stops_the_publisher()
    {
        var radio = new Radio(BluetoothReadiness.Ready);
        radio.OnStart = () => radio.Report(Status.Aborted, BluetoothError.ResourceInUse);
        await radio.Search();
        Assert.Contains("ResourceInUse", radio.Notices.Last());
        Assert.Equal((0,1), (radio.Queries,radio.Stopped));
    }

    [Fact]
    public async Task Timed_pulse_reports_only_the_signal_and_disposes_the_publisher()
    {
        var radio = new Radio(BluetoothReadiness.Ready);
        radio.OnStart = () => radio.Report(Status.Started);
        await radio.Search(fast: 8);
        Assert.Contains("signal sent", radio.Notices.Last());
        Assert.Equal((1,1), (radio.Queries,radio.Stopped));
    }
}
