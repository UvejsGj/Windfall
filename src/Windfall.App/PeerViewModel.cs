using System.ComponentModel;
using System.Runtime.CompilerServices;
using Windfall.Protocol;
using Windfall.Protocol.Discovery;

namespace Windfall.App;

public enum PeerState { Idle, Sending, Sent, Failed, Declined, Unconfirmed }

/// <summary>
/// One peer tile: a disc with initials, the name beneath, and during a transfer a ring
/// that fills around the disc. Colours for each state live in the tile's XAML triggers,
/// so they follow the light or dark palette.
/// </summary>
public sealed class PeerViewModel : INotifyPropertyChanged
{
    private PeerState _state = PeerState.Idle;
    private double _progress;
    private string _status = "";
    private double _x;
    private double _y;

    public PeerViewModel(AirDropPeer peer)
    {
        Peer = peer;
        // Whatever the peer advertised; cleaned so a name cannot reorder itself into another's.
        DisplayName = Prettify(PeerText.Printable(peer.InstanceName));
        Initials = InitialsFor(DisplayName);
    }

    public AirDropPeer Peer { get; }
    public string DisplayName { get; }
    public string Initials { get; }

    public string Detail => $"{Peer.EndPoint.Address}";

    /// <summary>Where the tile sits on the radar, in window coordinates. Set by the window.</summary>
    public double X
    {
        get => _x;
        set { if (_x == value) return; _x = value; Notify(); }
    }

    public double Y
    {
        get => _y;
        set { if (_y == value) return; _y = value; Notify(); }
    }

    public PeerState State
    {
        get => _state;
        set
        {
            if (_state == value) return;
            _state = value;
            Notify();
            Notify(nameof(ShowRing));
            Notify(nameof(IsWaiting));
            Notify(nameof(Hint));
        }
    }

    /// <summary>0..1. Drives the arc around the avatar.</summary>
    public double Progress
    {
        get => _progress;
        set
        {
            if (Math.Abs(_progress - value) < 0.0005) return;
            bool waited = IsWaiting;
            _progress = value;
            Notify();
            if (waited != IsWaiting) Notify(nameof(IsWaiting));
        }
    }

    public string Status
    {
        get => _status;
        set { _status = value; Notify(); }
    }

    public bool ShowRing => State is PeerState.Sending or PeerState.Sent;

    /// <summary>Sending, but nothing has moved yet: the other side has not answered.</summary>
    public bool IsWaiting => State == PeerState.Sending && _progress <= 0;

    /// <summary>What a click on the tile will do, shown on hover.</summary>
    public string Hint => State switch
    {
        PeerState.Sending => $"Sending to {DisplayName}",
        PeerState.Unconfirmed => "Check the receiving device before sending again.",
        _ => $"Send to {DisplayName}",
    };

    /// <summary>
    /// Instance names carry a disambiguating suffix that is noise to a human reader —
    /// ours is "MACHINE-a0ddaf". Strip it for display but keep the original for matching.
    /// </summary>
    private static string Prettify(string instanceName)
    {
        int dash = instanceName.LastIndexOf('-');

        if (dash > 0 && instanceName.Length - dash - 1 is >= 4 and <= 8)
            return instanceName[..dash];

        return instanceName;
    }

    private static string InitialsFor(string name)
    {
        string[] parts = name.Split([' ', '-', '_', '.'], StringSplitOptions.RemoveEmptyEntries);

        return parts.Length switch
        {
            0 => "?",
            1 => parts[0][..Math.Min(2, parts[0].Length)].ToUpperInvariant(),
            _ => $"{parts[0][0]}{parts[1][0]}".ToUpperInvariant(),
        };
    }

    public event PropertyChangedEventHandler? PropertyChanged;

    private void Notify([CallerMemberName] string? name = null) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}
