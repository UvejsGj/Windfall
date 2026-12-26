using System.Net;
using System.Net.Sockets;
using System.Net.NetworkInformation;
using Windfall.Protocol.Discovery;
using Windfall.Protocol.Dns;

namespace Windfall.Protocol.Tests;

public sealed class WindowsAwdlTests
{
    private static readonly AwdlLink Link = AwdlLink.Select("tunnel", 27,
        [IPAddress.Parse("fe80::12:34ff:fe56:7890")]);
    private static readonly AirDropServiceRecord Service = new("Windfall-test", 8770, AirDropReceiverFlags.SupportsDvZip);

    [Theory]
    [InlineData(false, false)]
    [InlineData(true, true)]
    [InlineData(true, false)]
    public async Task Faults_cannot_start_a_radio_or_target_a_non_loopback_transport(bool simulate, bool interop)
    {
        await using var transport = new T2uTransport("unused-test-helper.exe", simulate, interop);
        await Assert.ThrowsAsync<InvalidOperationException>(() => transport.RevokeSimulatedChannelAsync(default));
        await Assert.ThrowsAsync<InvalidOperationException>(() => transport.LoseSimulatedReplyAsync(default));
        await Assert.ThrowsAsync<InvalidOperationException>(() => transport.RejectSimulatedRenewalAsync(default));
        Assert.False(transport.SimulatedSessionRetired);
        Assert.False(transport.SimulatedRenewalFailed);
        Assert.False(await transport.ConfirmReplyExpiryAsync(default));
        Assert.False(transport.RadioStopped);
    }

    [Fact]
    public async Task Cancelled_or_closed_simulation_never_starts_a_helper_or_runs_an_offer()
    {
        var simulation = new Ax211Simulation("unused-test-helper.exe", Service);
        int calls = 0;
        Task Offer(T2uTransport _, AirDropPeer peer, CancellationToken ct)
        {
            calls++;
            return Task.CompletedTask;
        }
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() =>
            simulation.RunAsync(Offer, new CancellationToken(canceled: true)));
        await simulation.DisposeAsync();
        await Assert.ThrowsAsync<ObjectDisposedException>(() => simulation.RunAsync(Offer, default));
        Assert.Null(simulation.InstanceId);
        Assert.Equal(0, calls);
    }

    [Fact]
    public async Task Missing_simulator_never_publishes_a_link_or_reuses_a_pending_offer()
    {
        int launches = 0;
        string MissingHelper()
        {
            launches++;
            return Path.Combine(Path.GetTempPath(), Guid.NewGuid().ToString("N"), "missing.exe");
        }
        await using var simulation = new Ax211Simulation(MissingHelper, Service);
        for (int i = 1; i <= 2; i++)
        {
            await Assert.ThrowsAsync<System.ComponentModel.Win32Exception>(() => simulation.RunAsync(
                (_, _, _) => throw new InvalidOperationException("Unexpected offer."), default));
            Assert.Null(simulation.InstanceId);
            Assert.Equal(i, launches);
        }
    }

    [Fact]
    public void Radio_failure_messages_distinguish_capacity_from_timeouts_and_ignore_unknown_codes()
    {
        Assert.Contains("busy", T2uTransport.FailureMessage("capacity"));
        Assert.Contains("timed out", T2uTransport.FailureMessage("timeout"));
        Assert.Equal(T2uTransport.FailureMessage(null), T2uTransport.FailureMessage("unexpected"));
        Assert.DoesNotContain("USB", T2uTransport.FailureMessage(null));
    }

    private const string UnstableIq = "timeout: Archer IQ calibration did not converge (TX [], RX [])";

    [Fact]
    public async Task Retry_calibration_only_after_the_first_process_has_exited()
    {
        int calls = 0;
        bool exited = false;
        Task<System.Text.Json.JsonElement> Start(CancellationToken ct)
        {
            if (++calls == 1) throw new IOException(UnstableIq);
            Assert.True(exited);
            return Task.FromResult(System.Text.Json.JsonSerializer.SerializeToElement("ready"));
        }
        var result = await T2uTransport.StartCalibratedAsync(Start,
            _ => { exited = true; return Task.CompletedTask; }, default);
        Assert.Equal("ready", result.GetString());
        Assert.Equal(2, calls);
    }

    [Theory]
    [InlineData(UnstableIq, 2)]
    [InlineData("USB radio stopped.", 1)]
    [InlineData("timeout: firmware IQ calibration completion", 1)]
    public async Task No_loop_or_retry_of_unrelated_startup_errors(string failure, int attempts)
    {
        int calls = 0;
        await Assert.ThrowsAsync<IOException>(() => T2uTransport.StartCalibratedAsync(
            _ => { calls++; throw new IOException(failure); }, _ => Task.CompletedTask, default));
        Assert.Equal(attempts, calls);
    }

    [Fact]
    public async Task Stop_during_calibration_recovery_prevents_a_second_launch()
    {
        using var stop = new CancellationTokenSource();
        int calls = 0;
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => T2uTransport.StartCalibratedAsync(
            _ => { calls++; throw new IOException(UnstableIq); },
            _ => { stop.Cancel(); return Task.CompletedTask; }, stop.Token));
        Assert.Equal(1, calls);
    }

    private sealed class FastClock : TimeProvider
    {
        public override ITimer CreateTimer(TimerCallback callback, object? state, TimeSpan due, TimeSpan period)
            => new Timer(callback, state, TimeSpan.Zero, period);
    }

    [Fact]
    public async Task Receiver_can_start_listening_after_the_first_two_tcp_attempts()
    {
        int calls = 0, queries = 0;
        using var expected = new MemoryStream();
        Task<Stream> Open(CancellationToken ct) => ++calls < 3
            ? Task.FromException<Stream>(T2uTransport.ConnectionFailure("refused"))
            : Task.FromResult<Stream>(expected);
        var result = await T2uTransport.ConnectWhenReadyAsync(Open, () => queries++, default, new FastClock());
        Assert.Same(expected, result);
        Assert.Equal(3, calls);
        Assert.Equal(1, queries);
    }

    [Theory]
    [InlineData("refused", 8)]
    [InlineData("pipe", 1)]
    [InlineData("capacity", 1)]
    [InlineData("timeout", 1)]
    [InlineData(null, 1)]
    public async Task Only_a_refused_tcp_handshake_is_retried_and_attempts_are_limited(string? code, int expected)
    {
        int calls = 0;
        Task<Stream> Open(CancellationToken ct)
        {
            calls++;
            throw T2uTransport.ConnectionFailure(code);
        }
        await Assert.ThrowsAnyAsync<IOException>(() =>
            T2uTransport.ConnectWhenReadyAsync(Open, () => { }, default, new FastClock()));
        Assert.Equal(expected, calls);
    }

    [Fact]
    public async Task Cancellation_during_recovery_stops_before_a_second_connection()
    {
        using var stop = new CancellationTokenSource();
        int calls = 0;
        Task<Stream> Open(CancellationToken ct)
        {
            calls++;
            throw T2uTransport.ConnectionFailure("refused");
        }
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() =>
            T2uTransport.ConnectWhenReadyAsync(Open, stop.Cancel, stop.Token));
        Assert.Equal(1, calls);
    }

    [Fact]
    public void A_new_AWDL_endpoint_replaces_the_old_one_without_repeating_duplicates()
    {
        var assembler = new ServiceAssembler("Archer", Link);
        DnsMessage Announcement(string host, int port) => AirDropRecords.BuildAnnouncement(
            Service with { Port = port }, "phone.local", [IPAddress.Parse(host)]);
        var first = Announcement("fe80::44", 8770);
        var original = Assert.Single(assembler.Absorb(first, 27));
        Assert.Empty(assembler.Absorb(first, 27));
        var changed = Announcement("fe80::54", 8771);
        Assert.Empty(assembler.Absorb(changed, 28));
        var replacement = Assert.Single(assembler.Absorb(changed, 27));
        Assert.Equal(IPAddress.Parse("fe80::54%27"), replacement.EndPoint.Address);
        Assert.Equal(8771, replacement.EndPoint.Port);
        Assert.Equal(8770, original.EndPoint.Port);
        Assert.Empty(assembler.Absorb(changed, 27));
        Assert.Equal(8772, Assert.Single(assembler.Absorb(Announcement("fe80::54", 8772), 27)).EndPoint.Port);
        Assert.Empty(assembler.Absorb(AirDropRecords.BuildGoodbye(Service, "phone.local"), 27));
        Assert.Single(assembler.Absorb(changed, 27));
    }

    [Fact]
    public async Task Only_the_tunnel_address_goes_into_the_announcement()
    {
        var selected = AwdlLink.Select("tunnel", 27,
            [IPAddress.Parse("192.0.2.1"), IPAddress.Parse("fe80::5%14"), IPAddress.Parse("fe80::72"), Link.Address]);
        Assert.Equal(Link, selected);
        await using var transport = new InfraWifiTransport(selected);
        var message = DnsMessage.Parse(transport.Announcement(Service).ToBytes());
        var address = Assert.IsType<AddressRecord>(Assert.Single(message.Additionals));
        Assert.Equal(Link.Address.GetAddressBytes(), address.Address.GetAddressBytes());
        Assert.Equal("awdl0", transport.Name);
        Assert.Equal("ff02::fb%27", Link.MulticastEndpoint.Address.ToString());
        Assert.Equal(5353, Link.MulticastEndpoint.Port);
    }

    [Fact]
    public void No_address_or_ambiguous_address_does_not_select_a_different_adapter()
    {
        Assert.Throws<InvalidOperationException>(() => AwdlLink.Select("t", 0, [IPAddress.Parse("fe80::1")]));
        Assert.Throws<InvalidOperationException>(() => AwdlLink.Select("t", 2,
            [IPAddress.Loopback, IPAddress.IPv6Loopback, IPAddress.Parse("fe80::1%3")]));
        Assert.Throws<InvalidOperationException>(() => AwdlLink.Select("t", 2,
            [IPAddress.Parse("fe80::1"), IPAddress.Parse("fe80::2")]));
    }

    [Theory]
    [InlineData("127.0.0.1")]
    [InlineData("192.0.2.3")]
    [InlineData("::1")]
    [InlineData("2001:db8::1")]
    [InlineData("fe80::101%3")]
    [InlineData("fe80::12:34ff:fe56:7890")]
    public void Outbound_connections_reject_off_link_and_self_addresses(string destination)
    {
        Assert.Throws<ArgumentException>(() => Link.PeerEndpoint(new IPEndPoint(IPAddress.Parse(destination), 8770)));
    }

    [Fact]
    public void Packet_interface_and_address_must_both_match()
    {
        var source = IPAddress.Parse("fe80::87");
        Assert.False(Link.Accepts(source, 29));
        Assert.False(Link.Accepts(IPAddress.Parse("fe80::87%29"), 27));
        Assert.True(Link.Accepts(source, 27));
        Assert.Equal(27, Link.PeerEndpoint(new IPEndPoint(source, 8770)).Address.ScopeId);
    }

    [Fact]
    public void Discovery_handles_AAAA_before_SRV_and_rejects_other_links()
    {
        var assembler = new ServiceAssembler("awdl0", Link);
        var message = AirDropRecords.BuildAnnouncement(Service, "phone.local", [IPAddress.Parse("192.0.2.8")]);
        message.Answers.Insert(0, new AddressRecord("phone.local", IPAddress.Parse("fe80::44")));
        var packet = DnsMessage.Parse(message.ToBytes());
        Assert.Empty(assembler.Absorb(packet, 111));
        var peer = Assert.Single(assembler.Absorb(packet, 27));
        Assert.Equal(IPAddress.Parse("fe80::44%27"), peer.EndPoint.Address);
        Assert.Equal(Service.Port, peer.EndPoint.Port);
        Assert.True(peer.SupportsDvZip);
    }

    [Fact]
    public void Split_address_before_service_is_retained_only_on_the_correct_link()
    {
        var assembler = new ServiceAssembler("awdl0", Link);
        var endpoint = IPAddress.Parse("fe80::52");
        var early = new DnsMessage { IsResponse = true, Answers = { new AddressRecord("Phone.local", endpoint) } };
        var service = AirDropRecords.BuildAnnouncement(Service, "phone.local", []);
        Assert.Empty(assembler.Absorb(early, 28));
        Assert.Empty(assembler.Absorb(service, 27));
        assembler = new ServiceAssembler("awdl0", Link);
        Assert.Empty(assembler.Absorb(early, 27));
        var peer = Assert.Single(assembler.Absorb(service, 27));
        Assert.Equal(IPAddress.Parse("fe80::52%27"), peer.EndPoint.Address);
        Assert.True(peer.SupportsDvZip);
        Assert.Empty(assembler.Absorb(service, 27));
    }

    private sealed class TestClock : TimeProvider
    {
        public int Seconds { get; set; }
        public override DateTimeOffset GetUtcNow() => DateTimeOffset.UnixEpoch.AddSeconds(Seconds);
    }

    [Theory]
    [InlineData(1, 2)]
    [InlineData(120, 6)]
    public void Early_address_expires_even_if_the_service_is_delayed(uint ttl, int seconds)
    {
        var clock = new TestClock();
        var assembler = new ServiceAssembler("awdl0", Link, clock);
        var early = new DnsMessage { IsResponse = true,
            Answers = { new AddressRecord("phone.local", IPAddress.Parse("fe80::44"), ttl) } };
        Assert.Empty(assembler.Absorb(early, 27));
        clock.Seconds = seconds;
        Assert.Empty(assembler.Absorb(AirDropRecords.BuildAnnouncement(Service, "phone.local", []), 27));
    }

    [Fact]
    public void Address_in_the_current_announcement_beats_a_cached_address()
    {
        var assembler = new ServiceAssembler("awdl0", Link);
        var early = new DnsMessage { IsResponse = true,
            Answers = { new AddressRecord("phone.local", IPAddress.Parse("fe80::44")) } };
        Assert.Empty(assembler.Absorb(early, 27));
        var service = AirDropRecords.BuildAnnouncement(Service, "phone.local", [IPAddress.Parse("fe80::91")]);
        var peer = Assert.Single(assembler.Absorb(service, 27));
        Assert.Equal(IPAddress.Parse("fe80::91%27"), peer.EndPoint.Address);
    }

    [Fact]
    public void Withdrawn_service_cannot_be_completed_by_a_delayed_address()
    {
        var assembler = new ServiceAssembler("awdl0", Link);
        Assert.Empty(assembler.Absorb(AirDropRecords.BuildAnnouncement(Service, "phone.local", []), 27));
        Assert.Empty(assembler.Absorb(AirDropRecords.BuildGoodbye(Service, "phone.local"), 27));
        var late = new DnsMessage { IsResponse = true,
            Answers = { new AddressRecord("phone.local", IPAddress.Parse("fe80::44")) } };
        Assert.Empty(assembler.Absorb(late, 27));
    }

    [Fact]
    public void Self_and_foreign_addresses_cannot_hide_an_incoming_peer()
    {
        var assembler = new ServiceAssembler("awdl0", Link);
        Assert.Empty(assembler.Absorb(AirDropRecords.BuildAnnouncement(Service, "phone.local",
            [IPAddress.Loopback, Link.Address, IPAddress.Parse("fe80::1%22")]), 27));
        var reply = new DnsMessage { IsResponse = true };
        reply.Answers.Add(new AddressRecord("phone.local", IPAddress.Parse("fe80::44")));
        Assert.Single(assembler.Absorb(reply, 27));
    }

    [Fact]
    public void A_goodbye_followed_by_an_address_does_not_create_a_peer()
    {
        var assembler = new ServiceAssembler("awdl0", Link);
        var message = AirDropRecords.BuildGoodbye(Service, "phone.local");
        message.Additionals.Add(new AddressRecord("phone.local", IPAddress.Parse("fe80::7")));
        Assert.Empty(assembler.Absorb(message, 27));
    }

    [Fact]
    public async Task Windows_can_join_scoped_IPv6_multicast_on_loopback_without_publishing()
    {
        if (!OperatingSystem.IsWindows() || !Socket.OSSupportsIPv6) return;
        int loopback = NetworkInterface.IPv6LoopbackInterfaceIndex;
        await using var mdns = new MulticastDns();
        mdns.Start(new AwdlLink("test", loopback, IPAddress.IPv6Loopback));
        Assert.Equal(loopback, Assert.Single(mdns.Interfaces));
        Assert.Equal("awdl0/IPv6", Assert.Single(mdns.InterfaceNames));
    }

    [Fact]
    public async Task The_scoped_listener_is_IPv6_only_and_accepts_a_real_loopback_connection()
    {
        // Exercise the socket options on a real OS socket without opening a LAN listener.
        var local = new AwdlLink("test", 1, IPAddress.IPv6Loopback);
        await using var transport = new InfraWifiTransport(local);
        using var listener = transport.OpenListener(0);
        Assert.False(listener.Server.DualMode);
        var endpoint = Assert.IsType<IPEndPoint>(listener.LocalEndpoint);
        Assert.Equal(IPAddress.IPv6Loopback, endpoint.Address);
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        using var client = new TcpClient(AddressFamily.InterNetworkV6);
        await client.ConnectAsync(endpoint, timeout.Token);
        using var incoming = await listener.AcceptTcpClientAsync(timeout.Token);
        var data = new byte[64 * 1024];
        new Random(42).NextBytes(data);
        await client.GetStream().WriteAsync(data, timeout.Token);
        var received = new byte[data.Length];
        await incoming.GetStream().ReadExactlyAsync(received, timeout.Token);
        Assert.Equal(data, received);
    }

    [Fact]
    public void Discovery_wake_includes_no_personal_contact_data()
    {
        var record = Assert.Single(ContinuityParser.Parse(ContinuityParser.CreatePublicWake(), out var tail));
        Assert.Empty(tail);
        Assert.Equal((byte)ContinuityType.AirDrop, record.Type);
        var beacon = ContinuityParser.DecodeAirDrop(record.Payload);
        Assert.True(beacon.MatchedExpectedLayout);
        Assert.Equal(3, beacon.Version);
        Assert.All(beacon.ContactHashes, hash => Assert.Equal(0, hash));
    }
}

public sealed class RadioLifecycleTests
{
    private static readonly RadioState Off = new("ondemand", "ondemand", "off", false);
    private static readonly RadioState On = Off with { Radio = "on" };

    private sealed class Control(params RadioState[] replies) : IRadioControl
    {
        private readonly Queue<RadioState> _replies = new(replies);
        public List<string> Commands { get; } = [];
        public bool Closed { get; private set; }
        public bool FailWake { get; init; }
        public Task<RadioState> ReadAsync(CancellationToken ct)
        {
            ct.ThrowIfCancellationRequested();
            return Task.FromResult(_replies.Dequeue());
        }
        public Task SendAsync(string command, CancellationToken ct)
        {
            Commands.Add(command);
            if (command == "wake" && FailWake) throw new IOException("Disconnected");
            return Task.CompletedTask;
        }
        public void Dispose() => Closed = true;
    }

    [Fact]
    public void Snapshot_uses_the_providers_configured_and_actual_modes()
    {
        Assert.Equal(Off, RadioState.Parse("""{"event":"state","mode":"ondemand","effectiveMode":"ondemand","radio":"off","modeChanging":false}"""));
        Assert.Null(RadioState.Parse("""{"event":"log"}"""));
        Assert.Throws<KeyNotFoundException>(() => RadioState.Parse("""{"event":"state","mode":"ondemand"}"""));
    }

    [Fact]
    public async Task Snapshot_reader_handles_fragmentation_and_ignores_non_state_messages()
    {
        string msg = """
            {"event":"state","mode":"ondemand","effectiveMode":"ondemand","radio":"on","modeChanging":false}
            """;
        string wire = "{\"event\":\"log\"}\n" + new string(' ', 4090) + msg + "\r\n" + msg + "\n";
        using var stream = new MemoryStream(System.Text.Encoding.UTF8.GetBytes(wire));
        var replies = new List<RadioState>();
        await foreach (var state in RadioState.ReadSnapshotsAsync(stream)) replies.Add(state);
        Assert.Equal([On, On], replies);
    }

    [Fact]
    public async Task Snapshot_reader_rejects_unterminated_or_oversized_messages()
    {
        foreach (string wire in new[] { "{\"event\":\"log\"}", new string(' ', 256 * 1024 + 1) + "\n" })
        {
            using var stream = new MemoryStream(System.Text.Encoding.UTF8.GetBytes(wire));
            await Assert.ThrowsAsync<InvalidDataException>(async () =>
            {
                await foreach (var _ in RadioState.ReadSnapshotsAsync(stream)) Assert.Fail("Unexpected snapshot");
            });
        }
        Assert.Throws<System.Text.Json.JsonException>(() =>
            RadioState.Parse("""{"event":"state","radio":"on","radio":"off"}"""));
    }

    [Fact]
    public void Snapshot_reads_health_and_ignores_network_names()
    {
        var state = RadioState.Parse("""
            {"event":"state","mode":"ondemand","effectiveMode":"ondemand","radio":"on",
             "modeChanging":false,"stationRetained":false,"deaf":true,"hardwareId":"8086:7A70",
             "radioTrial":null,"ssid":"private","known":["private"]}
            """);
        Assert.Equal(On with { Deaf = true, HardwareId = "8086:7A70" }, state);
        Assert.DoesNotContain("private", state.ToString());
        Assert.Throws<InvalidOperationException>(() => RadioState.Parse("""
            {"event":"state","mode":"ondemand","effectiveMode":"ondemand","radio":"off",
             "modeChanging":false,"deaf":"false"}
            """));
    }

    [Theory]
    [InlineData("stationRetained", "true")]
    [InlineData("radioTrial", "{}")]
    [InlineData("deaf", "true")]
    public async Task Unsafe_idle_snapshots_block_wake(string field, string value)
    {
        var state = RadioState.Parse($$"""
            {"event":"state","mode":"ondemand","effectiveMode":"ondemand","radio":"off",
             "modeChanging":false,"{{field}}":{{value}}}
            """);
        var pipe = new Control(state!.Value);
        await using var radio = new WindowsRadio(pipe, TimeSpan.Zero);
        await Assert.ThrowsAsync<InvalidOperationException>(() => radio.StartAsync(() => false, default));
        Assert.Empty(pipe.Commands);
    }

    [Fact]
    public async Task Health_failure_stops_our_session_without_renewing_it()
    {
        var failed = On with { Deaf = true };
        var pipe = new Control(Off, On, On, failed, failed, Off);
        await using (var radio = new WindowsRadio(pipe, TimeSpan.Zero))
        {
            int checks = 0;
            await radio.StartAsync(() => ++checks > 1, default);
            Assert.True(await radio.KeepAliveAsync(default));
            var error = await Assert.ThrowsAsync<RadioSessionException>(() => radio.KeepAliveAsync(default));
            Assert.Contains("stopped receiving", error.Message);
        }
        Assert.Equal(["wake", "touch", "stop"], pipe.Commands);
    }

    [Fact]
    public async Task Never_touch_or_auto_stop_after_an_adapter_or_session_change()
    {
        var pinned = On with { HardwareId = "card-a" };
        foreach (var changed in new[] { On, On with { HardwareId = "card-b" },
            pinned with { StationRetained = true }, pinned with { Trial = true },
            pinned with { Changing = true }, pinned with { Radio = "off" } })
        {
            var pipe = new Control(Off, pinned, changed);
            await using (var radio = new WindowsRadio(pipe, TimeSpan.Zero))
            {
                int checks = 0;
                await radio.StartAsync(() => ++checks > 1, default);
                await Assert.ThrowsAsync<RadioSessionException>(() => radio.KeepAliveAsync(default));
            }
            Assert.Equal(["wake"], pipe.Commands);
        }
    }

    [Fact]
    public async Task Reject_a_different_adapter_during_wake()
    {
        var pipe = new Control(Off with { HardwareId = "card-a" }, On with { HardwareId = "card-b" });
        await using (var radio = new WindowsRadio(pipe, TimeSpan.Zero))
            await Assert.ThrowsAsync<RadioSessionException>(() => radio.StartAsync(() => false, default));
        Assert.Equal(["wake"], pipe.Commands);
    }

    [Fact]
    public async Task Auto_stop_rechecks_identity_even_without_a_keepalive()
    {
        var pipe = new Control(Off, On with { HardwareId = "card-a" }, On with { HardwareId = "card-b" });
        var radio = new WindowsRadio(pipe, TimeSpan.Zero);
        int checks = 0;
        await radio.StartAsync(() => ++checks > 1, default);
        await Assert.ThrowsAsync<InvalidOperationException>(() => radio.DisposeAsync().AsTask());
        Assert.True(pipe.Closed);
        Assert.Equal(["wake"], pipe.Commands);
    }

    [Fact]
    public async Task A_session_we_start_is_released_exactly_once()
    {
        var pipe = new Control(Off, On with { Radio = "starting" }, On, On, On with { Changing = true }, Off);
        var session = new WindowsRadio(pipe, TimeSpan.Zero);
        int checks = 0;
        await session.StartAsync(() => ++checks > 1, CancellationToken.None);
        Assert.Equal(["wake"], pipe.Commands);
        await session.DisposeAsync();
        await session.DisposeAsync();
        Assert.True(pipe.Closed);
        Assert.Equal(["wake", "stop"], pipe.Commands);
    }

    [Theory]
    [InlineData("concurrent", "concurrent", "on", false)]
    [InlineData("concurrent", "ondemand", "off", false)]
    [InlineData("ondemand", "ondemand", "starting", true)]
    [InlineData("ondemand", "ondemand", "on", false)]
    [InlineData("ondemand", "ondemand", "unknown", false)]
    [InlineData("ondemand", "ondemand", "off", true)]
    [InlineData("off", "off", "off", false)]
    public async Task No_control_commands_when_busy_or_mode_is_wrong(string mode, string effective, string value, bool changing)
    {
        var pipe = new Control(new RadioState(mode, effective, value, changing));
        await using (var session = new WindowsRadio(pipe, TimeSpan.Zero))
            await Assert.ThrowsAsync<InvalidOperationException>(() => session.StartAsync(() => false, CancellationToken.None));
        Assert.Empty(pipe.Commands);
    }

    [Fact]
    public async Task Does_not_take_over_an_existing_tunnel()
    {
        var pipe = new Control();
        await using (var session = new WindowsRadio(pipe, TimeSpan.Zero))
            await Assert.ThrowsAsync<InvalidOperationException>(() => session.StartAsync(() => true, CancellationToken.None));
        Assert.Empty(pipe.Commands);
    }

    [Fact]
    public async Task Failing_to_write_wake_still_attempts_release()
    {
        var pipe = new Control(Off, On, Off) { FailWake = true };
        await using (var session = new WindowsRadio(pipe, TimeSpan.Zero))
            await Assert.ThrowsAsync<IOException>(() => session.StartAsync(() => false, CancellationToken.None));
        Assert.Equal(["wake", "stop"], pipe.Commands);
    }

    [Fact]
    public async Task Failed_wake_is_cancelled_even_if_the_provider_still_reports_off()
    {
        var pipe = new Control(Off, Off, Off) { FailWake = true };
        await using (var session = new WindowsRadio(pipe, TimeSpan.Zero))
            await Assert.ThrowsAsync<IOException>(() => session.StartAsync(() => false, default));
        Assert.Equal(["wake", "stop"], pipe.Commands);
    }

    [Fact]
    public async Task Cancellation_while_waiting_for_a_link_does_not_cancel_recovery()
    {
        var pipe = new Control(Off, On, Off);
        using var cancel = new CancellationTokenSource();
        await using (var session = new WindowsRadio(pipe, TimeSpan.FromSeconds(5)))
        {
            Task startup = session.StartAsync(() => false, cancel.Token);
            cancel.Cancel();
            await Assert.ThrowsAnyAsync<OperationCanceledException>(() => startup);
        }
        Assert.Equal(["wake", "stop"], pipe.Commands);
    }

    [Fact]
    public async Task Shutdown_does_not_stop_someone_elses_concurrent_session()
    {
        var pipe = new Control(Off, On, new RadioState("concurrent", "concurrent", "on", false));
        var session = new WindowsRadio(pipe, TimeSpan.Zero);
        bool active = false;
        await session.StartAsync(() => { bool previous = active; active = true; return previous; }, CancellationToken.None);
        await Assert.ThrowsAsync<InvalidOperationException>(() => session.DisposeAsync().AsTask());
        Assert.True(pipe.Closed);
        Assert.Equal(["wake"], pipe.Commands);
    }

    [Fact]
    public async Task Recovery_on_an_idle_radio_is_a_no_op()
    {
        var pipe = new Control(Off);
        await using var session = new WindowsRadio(pipe, TimeSpan.Zero);
        await session.ReleaseAsync();
        Assert.Empty(pipe.Commands);
    }
}
