// SPDX-License-Identifier: GPL-2.0-only
use super::*;
use firmware::{Event, FIXTURE};
use radio_phy::conformance::assert_driver_conformance;

const RATE: TxRate = TxRate::Ofdm6M;

fn frame(index: usize) -> [u8; 32] {
    let mut data = [0; 32];
    data[0] = 8;
    data[24..].copy_from_slice(&(index as u64).to_le_bytes());
    data
}

#[test]
fn backend_obeys_the_shared_radio_contract() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    assert_driver_conformance(&mut a);
    assert_driver_conformance(&mut b);
}

#[test]
fn fifo_wraparound_backpressure_and_retry_without_duplicates() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    for cycle in 0..16 {
        let base = cycle * (2 * DEPTH + 1);
        for i in 0..2 * DEPTH {
            a.tx(&frame(base + i), RATE).unwrap();
        }
        let retry = frame(base + 2 * DEPTH);
        assert!(matches!(a.tx(&retry, RATE), Err(PhyError::Busy)));
        // A blocked sender must not block replies.
        b.tx(&retry, RATE).unwrap();
        assert_eq!(a.rx().unwrap().unwrap().payload, retry);
        assert_eq!(b.rx().unwrap().unwrap().payload, frame(base));
        a.tx(&retry, RATE).unwrap();
        for i in 1..=2 * DEPTH {
            assert_eq!(b.rx().unwrap().unwrap().payload, frame(base + i));
        }
        assert!(b.rx().unwrap().is_none());
    }
    let link = a.active().unwrap();
    assert_eq!(link.ports[0].busy, 16);
    assert_eq!(link.ports[0].submitted, link.ports[1].received);
}

#[test]
fn validates_length_and_owns_an_immutable_copy_until_delivery() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    for data in [&[0; 23][..], &[0; MAX_FRAME + 1]] {
        assert!(matches!(a.tx(data, RATE), Err(PhyError::InvalidFrame(_))));
    }
    let mut payload = [0; MAX_FRAME];
    a.tx(&payload, RATE).unwrap();
    payload.fill(255);
    assert_eq!(b.rx().unwrap().unwrap().payload, [0; MAX_FRAME]);
    assert!(b.rx().unwrap().is_none());
}

#[test]
fn missed_windows_do_not_replay_after_dual_band_retune() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    assert!(a.capabilities().supports_5ghz);
    for (i, channel) in [44, 149, 6].into_iter().cycle().take(60).enumerate() {
        a.set_channel(channel).unwrap();
        a.tx(&frame(0), RATE).unwrap();
        b.tx(&frame(1), RATE).unwrap();
        b.set_channel(channel).unwrap();
        a.tx(&frame(i + 2), RATE).unwrap();
        b.tx(&frame(i + 3), RATE).unwrap();
        assert_eq!(b.rx().unwrap().unwrap().payload, frame(i + 2));
        assert_eq!(a.rx().unwrap().unwrap().payload, frame(i + 3));
        assert!(a.rx().unwrap().is_none() && b.rx().unwrap().is_none());
    }
    assert!(a.diag_summary().unwrap().contains("missed=60"));
    assert!(b.diag_summary().unwrap().contains("missed=60"));
}

#[test]
fn wide_frames_need_both_radios_tuned_and_invalid_retunes_are_atomic() {
    use ChannelWidth::{Bw20, Bw40, Bw80};
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let wide = TxRate::Mcs {
        mcs: 0,
        width: Bw40,
        short_gi: false,
    };
    a.set_channel_width(44, Bw40).unwrap();
    b.set_channel(44).unwrap();
    a.tx(&frame(1), wide).unwrap();
    assert!(b.rx().unwrap().is_none());
    assert!(matches!(b.tx(&frame(2), wide), Err(PhyError::Unsupported)));
    b.tx(&frame(3), RATE).unwrap();
    assert_eq!(a.rx().unwrap().unwrap().payload, frame(3));
    b.set_channel_width(44, Bw40).unwrap();
    for (channel, width) in [(165, Bw40), (37, Bw20), (44, Bw80)] {
        assert!(matches!(
            b.set_channel_width(channel, width),
            Err(PhyError::InvalidChannel(..))
        ));
    }
    a.tx(&frame(4), wide).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, frame(4));
}

#[test]
fn channel_at_submission_and_timestamp_wrap() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    a.active().unwrap().clock_us = u32::MAX as u64;
    a.tx(&frame(1), RATE).unwrap();
    b.set_channel(11).unwrap();
    a.tx(&frame(2), RATE).unwrap();
    let first = b.rx().unwrap().unwrap();
    assert_eq!(first.channel, AWDL_CHANNEL);
    assert_eq!(first.tsf_us, u32::MAX);
    assert!(b.rx().unwrap().is_none());
    a.set_channel(11).unwrap();
    b.set_rx_rssi(false).unwrap();
    a.tx(&frame(3), RATE).unwrap();
    let next = b.rx().unwrap().unwrap();
    assert_eq!((next.channel, next.tsf_us, next.rssi_dbm), (11, 0, 0));
    assert!(next.host_us > first.host_us);
}

#[test]
fn interrupted_boot_and_sleep_clear_both_directions() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    for i in 0..=DEPTH {
        a.tx(&frame(i), RATE).unwrap();
        b.tx(&frame(i), RATE).unwrap();
    }
    {
        let mut link = a.link.lock().unwrap();
        link.stop(0);
        let fw = &mut link.ports[0].firmware;
        let id = fw.begin(FIXTURE).unwrap();
        fw.step(id, 1, Some(Event::Alive(FIXTURE.api))).unwrap();
    }
    assert!(matches!(a.tx(&frame(0), RATE), Err(PhyError::NotReady)));
    assert!(matches!(b.rx(), Err(PhyError::NotReady)));
    {
        let mut link = b.link.lock().unwrap();
        link.stop(0);
        link.ports[0].firmware.boot().unwrap();
    }
    assert!(a.rx().unwrap().is_none());
    assert!(b.rx().unwrap().is_none());
    a.tx(&frame(999), RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, frame(999));
    drop(a);
    assert!(matches!(b.health_check(), Err(PhyError::NotReady)));
    assert!(matches!(b.tx(&frame(1), RATE), Err(PhyError::NotReady)));
}
