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
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
    assert_driver_conformance(&mut a);
    assert_driver_conformance(&mut b);
}

#[test]
fn fifo_wraparound_backpressure_and_retry_without_duplicates() {
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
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
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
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
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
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
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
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
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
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
    let (mut a, mut b) = SimRadio::raw_pair().unwrap();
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
        assert!(link.check().is_err());
        link.open_sessions().unwrap();
    }
    assert!(a.rx().unwrap().is_none());
    assert!(b.rx().unwrap().is_none());
    a.tx(&frame(999), RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, frame(999));
    drop(a);
    assert!(matches!(b.health_check(), Err(PhyError::NotReady)));
    assert!(matches!(b.tx(&frame(1), RATE), Err(PhyError::NotReady)));
}

fn awdl_data() -> Vec<u8> {
    awdl_payload(0, b"Windfall")
}

fn awdl_payload(protocol: u8, payload: &[u8]) -> Vec<u8> {
    let mut ethernet = vec![0u8; 54 + payload.len()];
    ethernet[..6].copy_from_slice(&PEER);
    ethernet[6..12].copy_from_slice(&LOCAL);
    ethernet[12..15].copy_from_slice(&[0x86, 0xdd, 0x60]);
    ethernet[18..20].copy_from_slice(&(payload.len() as u16).to_be_bytes());
    ethernet[20] = protocol;
    ethernet[54..].copy_from_slice(payload);
    awdl_core::frame::encapsulate_ethernet(&ethernet, 1, 42).unwrap()
}

#[test]
fn decoder_pair_advertises_only_its_supported_tuning() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    assert!(!a.capabilities().supports_5ghz);
    assert_eq!(a.capabilities().max_width, ChannelWidth::Bw20);
    for channel in [1, 11, 44, 149] {
        assert!(a.set_channel(channel).is_err());
    }
    assert!(a.set_channel_width(6, ChannelWidth::Bw40).is_err());
    a.set_channel(6).unwrap();
    let bytes = awdl_data();
    a.tx(&bytes, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, bytes);
}

#[test]
fn engine_frames_survive_c_decoder_padding_fcs_and_clock_wrap() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    a.active().unwrap().clock_us = u32::MAX as u64;
    for qos in [false, true] {
        let mut bytes = awdl_data();
        if qos {
            bytes[0] = 0x88;
            bytes.splice(24..24, [0, 0]);
            b.set_rx_rssi(false).unwrap();
        }
        a.tx(&bytes, RATE).unwrap();
        let rx = b.rx().unwrap().unwrap();
        assert_eq!(rx.payload, bytes);
        assert_eq!(rx.rssi_dbm, if qos { 0 } else { -40 });
        assert_eq!(rx.tsf_us, if qos { 0 } else { u32::MAX });
        let data = awdl_core::frame::DataFrame::parse(&rx.payload).unwrap();
        assert_eq!(&data.ipv6[40..], b"Windfall");
    }
}

#[test]
fn receiver_does_not_bypass_filters_or_replay_a_rejected_frame() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    for (offset, bit) in [(1, 0x40), (4, 4), (10, 2), (16, 1), (24, 1)] {
        // Simulate damage in transit, after the TX command was checked.
        let mut damaged = good.clone();
        damaged[offset] ^= bit;
        b.active().unwrap().ports[1].replace_next_payload = Some(damaged);
        a.tx(&good, RATE).unwrap();
        assert!(b.rx().unwrap().is_none());
    }
    b.active().unwrap().ports[1].replace_next_payload = Some(good[..good.len() - 1].to_vec());
    a.tx(&good, RATE).unwrap();
    assert!(matches!(b.rx(), Err(PhyError::InvalidFrame(_))));
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
    assert!(b.rx().unwrap().is_none());
    assert_eq!(b.active().unwrap().ports[1].filtered, 5);
}

#[test]
fn invalid_receive_length_releases_a_page_but_duplicate_ownership_stops_the_link() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    b.active().unwrap().ports[1].replace_next_payload = Some(Vec::new());
    for _ in 0..DEPTH {
        a.tx(&good, RATE).unwrap();
    }
    assert!(matches!(b.rx(), Err(PhyError::InvalidFrame(0))));
    a.tx(&good, RATE).unwrap();
    for _ in 0..DEPTH {
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
    }
    a.tx(&good, RATE).unwrap();
    b.active().unwrap().ports[1].rx[0].token -= DEPTH as u64;
    assert!(matches!(b.rx(), Err(PhyError::NotReady)));
    assert!(a.health_check().is_err() && b.health_check().is_err());
}

#[test]
fn unrelated_records_do_not_steal_frames_or_completions() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    {
        let mut link = a.active().unwrap();
        for port in &mut link.ports {
            let origin = session::Origin::new(port.session.epoch);
            let unknown = [4, 0, 0, 0, 0x45, 0, 0, 0x80];
            let mut stale = [0u8; 16];
            stale[0] = 12;
            stale[4] = 0x17;
            stale[5] = 5;
            assert!(port.session.enqueue(&origin, &stale));
            for _ in 1..DEPTH {
                assert!(port.session.enqueue(&origin, &unknown));
            }
        }
    }
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
    assert!(b.rx().unwrap().is_none());
    assert!(a.health_check().is_ok() && b.health_check().is_ok());
}

#[test]
fn sleep_clears_both_deferred_and_queued_frames() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    let mut back = good.clone();
    back[4..10].copy_from_slice(&LOCAL);
    back[10..16].copy_from_slice(&PEER);
    a.tx(&good, RATE).unwrap();
    b.tx(&back, RATE).unwrap(); // Decodes the first incoming frame while waiting for TX.
    a.tx(&good, RATE).unwrap();
    {
        let mut link = a.active().unwrap();
        link.stop(0);
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
    }
    assert!(a.rx().unwrap().is_none() && b.rx().unwrap().is_none());
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
    assert!(b.rx().unwrap().is_none());
}

#[test]
fn reply_behind_a_full_receive_window_preserves_every_frame_in_order() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let mut good = awdl_data();
    let mut back = good.clone();
    back[4..10].copy_from_slice(&LOCAL);
    back[10..16].copy_from_slice(&PEER);
    // Each peer must process TX replies while it still owes frames to the app.
    for i in 0..DEPTH {
        *good.last_mut().unwrap() = i as u8;
        a.tx(&good, RATE).unwrap();
    }
    b.tx(&back, RATE).unwrap();
    assert_eq!(a.rx().unwrap().unwrap().payload, back);
    for i in 0..DEPTH {
        *good.last_mut().unwrap() = i as u8;
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
    }
    assert!(b.rx().unwrap().is_none());
    for _ in 0..3 {
        for i in 0..DEPTH {
            *good.last_mut().unwrap() = i as u8;
            *back.last_mut().unwrap() = !i as u8;
            a.tx(&good, RATE).unwrap();
            b.tx(&back, RATE).unwrap();
        }
        for i in 0..DEPTH {
            assert_eq!(a.rx().unwrap().unwrap().payload.last(), Some(&(!i as u8)));
            assert_eq!(b.rx().unwrap().unwrap().payload.last(), Some(&(i as u8)));
        }
    }
}

#[test]
fn lost_completion_expires_and_cannot_cross_a_new_session() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    {
        let mut link = a.active().unwrap();
        let port = &mut link.ports[0];
        // Admit the command but deliberately lose the simulated reply.
        let (_, lost) = transmit::prepare(&mut port.session, &good, 6, 0).unwrap();
        port.submitted = 1;
        link.poll().unwrap();
        link.advance(4999).unwrap();
        link.poll().unwrap();
        link.advance(1).unwrap();
        assert!(matches!(link.poll(), Err(PhyError::NotReady)));
        assert_eq!(link.ports[0].session.complete(lost, true), None);
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
        assert_eq!(link.ports[0].session.complete(lost, true), None);
    }
    assert!(b.rx().unwrap().is_none());
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
}

#[test]
fn lost_data_reply_clears_both_directions_and_leaves_old_control_stale() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let control = a.control().unwrap();
    control.lose_reply().unwrap();
    assert!(control.lose_reply().is_err());
    let mut back = awdl_data();
    back[4..10].copy_from_slice(&LOCAL);
    back[10..16].copy_from_slice(&PEER);
    b.tx(&back, RATE).unwrap();
    a.tx(&awdl_data(), RATE).unwrap();
    assert!(!control.reply_timed_out());
    let mut tcp = [0u8; 21];
    tcp[12] = 5 << 4;
    a.tx(&awdl_payload(6, &tcp[..20]), RATE).unwrap();
    assert!(!control.reply_timed_out());
    let data = awdl_payload(6, &tcp);
    assert!(matches!(a.tx(&data, RATE), Err(PhyError::NotReady)));
    assert!(control.reply_timed_out());
    assert!(a.health_check().is_err() && b.rx().is_err());
    {
        let mut link = a.link.lock().unwrap();
        for port in &link.ports {
            assert!(port.rx.is_empty() && port.tx.is_empty());
            assert_eq!(port.session.credits(), (0, 0));
            assert_eq!(port.session.pending(), (0, 0));
        }
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
    }
    assert!(control.lose_reply().is_err());
    assert!(!a.control().unwrap().reply_timed_out());
    assert!(a.rx().unwrap().is_none() && b.rx().unwrap().is_none());
    a.tx(&data, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, data);
}

#[test]
fn reply_loss_targets_only_tcp_payload_after_the_full_header() {
    let mut tcp = [0u8; 61];
    for words in 0..=15 {
        tcp[12] = words << 4;
        for len in 0..=tcp.len() {
            let frame = awdl_payload(6, &tcp[..len]);
            assert_eq!(
                Link::carries_tcp_data(&frame),
                words >= 5 && len > usize::from(words) * 4
            );
        }
    }
    assert!(!Link::carries_tcp_data(&awdl_payload(17, &tcp)));
    assert!(!Link::carries_tcp_data(&[]));
}

#[test]
fn channel_withdrawal_does_not_report_a_missing_reply() {
    let (a, _b) = SimRadio::pair().unwrap();
    let control = a.control().unwrap();
    control.lose_reply().unwrap();
    control.revoke().unwrap();
    assert!(!control.reply_timed_out());
}

#[test]
fn second_submission_cannot_hide_an_expired_reply() {
    let good = awdl_data();
    let mut session = Session::new().unwrap();
    session.start(&LOCAL, 0).unwrap();
    assert!(session.advance(9000)); // An idle session has no deadline.
    let (_, first) = transmit::prepare(&mut session, &good, 6, 0).unwrap();
    assert!(session.advance(4999));
    transmit::prepare(&mut session, &good, 6, 1).unwrap();
    assert!(session.advance(1));
    assert!(matches!(
        transmit::prepare(&mut session, &good, 6, 2),
        Err(PhyError::NotReady)
    ));
    assert!(session.reply_expired());
    assert_eq!(session.complete(first, true), None);
    session.stop();
    session.start(&LOCAL, 2).unwrap();
    let (_, fresh) = transmit::prepare(&mut session, &good, 6, 2).unwrap();
    assert_eq!(session.complete(fresh, true), Some(2));
}

#[test]
fn deferred_reply_observes_deadline_without_any_health_poll() {
    let good = awdl_data();
    for delay in [4999, 5000, 5001] {
        let mut session = Session::new().unwrap();
        session.start(&LOCAL, 0).unwrap();
        let (_, request) = transmit::prepare(&mut session, &good, 6, 0).unwrap();
        assert!(session.advance(delay));
        assert_eq!(session.complete(request, true), (delay < 5000).then_some(0));
        assert_eq!(session.poll(), delay < 5000);
        assert_eq!(session.reply_expired(), delay >= 5000);
        session.stop();
        assert!(!session.reply_expired());
        session.start(&LOCAL, 1).unwrap();
        let (_, fresh) = transmit::prepare(&mut session, &good, 6, 1).unwrap();
        assert_eq!(fresh.header, request.header);
        assert_eq!(session.complete(request, true), None);
        assert_eq!(session.complete(fresh, true), Some(1));
    }
}

#[test]
fn confirmed_sends_survive_a_slow_reader_and_deferred_frames() {
    let (a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    let mut back = good.clone();
    back[4..10].copy_from_slice(&LOCAL);
    back[10..16].copy_from_slice(&PEER);
    for seq in 0..40 {
        *back.last_mut().unwrap() = seq;
        b.tx(&back, RATE).unwrap();
    }
    let mut link = a.active().unwrap();
    let session = &mut link.ports[0].session;
    let (_, first) = transmit::prepare(session, &good, 6, 0).unwrap();
    let (_, second) = transmit::prepare(session, &good, 6, 1).unwrap();
    assert!(session.advance(4999));
    assert!(session.queue_reply(first, true));
    assert!(session.advance(4999) && session.poll());
    assert!(session.queue_reply(second, false));
    assert!(session.advance(6000) && session.poll());
    assert_eq!(session.read_reply(true), Some(0));
    assert_eq!(session.read_reply(false), Some(1));
    for seq in 0..40 {
        assert_eq!(session.receive(seq).unwrap().0, session::DATA);
    }
    assert!(!session.reply_expired());
}

#[test]
fn reading_a_saved_confirmation_does_not_extend_the_next_deadline() {
    let mut session = Session::new().unwrap();
    session.start(&LOCAL, 0).unwrap();
    let good = awdl_data();
    let (_, first) = transmit::prepare(&mut session, &good, 6, 0).unwrap();
    let (_, second) = transmit::prepare(&mut session, &good, 6, 1).unwrap();
    assert!(session.queue_reply(first, true));
    assert!(session.advance(4999));
    assert_eq!(session.read_reply(true), Some(0));
    assert!(session.queue_reply(first, true)); // replay never counts as progress
    assert!(session.advance(1));
    assert!(!session.queue_reply(second, true));
    assert!(session.reply_expired());
}

#[test]
fn driver_resolves_replies_after_slot_index_and_scheduler_reuse() {
    let mut session = Session::new().unwrap();
    session.start(&LOCAL, 0).unwrap();
    let good = awdl_data();
    let (_, first) = transmit::prepare(&mut session, &good, 6, 0).unwrap();
    let (_, second) = transmit::prepare(&mut session, &good, 6, 1).unwrap();
    assert_eq!(session.complete(second, true), None);
    assert_eq!(session.complete(first, false), Some(0));
    assert_eq!(session.complete(first, true), None);
    assert_eq!(session.complete(second, true), Some(1));
    for ticket in 2..=65536 {
        let (_, request) = transmit::prepare(&mut session, &good, 6, ticket).unwrap();
        if ticket == 128 || ticket == 256 || ticket == 65536 {
            assert_eq!(session.complete(first, true), None);
        }
        if ticket == 65536 {
            assert_eq!(&request.header[..3], &first.header[..3]);
            assert_ne!(request.header[3], first.header[3]);
            assert_eq!(request.next, first.next);
            assert_ne!(request.generation, first.generation);
            // Even with the new queue ID, stale metadata cannot complete it.
            let wrong = TxRequest {
                header: request.header,
                ..first
            };
            assert_eq!(session.complete(wrong, true), None);
        }
        assert_eq!(session.complete(request, true), Some(ticket));
    }
    session.stop();
    session.start(&LOCAL, 65537).unwrap();
    let (_, fresh) = transmit::prepare(&mut session, &good, 6, 65537).unwrap();
    // Even identical on-wire replies and generation cannot cross a restart.
    let old = TxRequest {
        epoch: first.epoch,
        ..fresh
    };
    assert_eq!(session.complete(old, true), None);
    assert_eq!(session.complete(fresh, true), Some(65537));
}

#[test]
fn control_index_zero_is_valid_for_remove_add_and_fresh_setup() {
    // A session starts its control index at the low byte of its epoch.
    // Use actual restarts so ADD wraps on epoch 254 and REMOVE on 255.
    // Neither queue begins on an aligned 64K software ticket.
    let mut session = Session::new().unwrap();
    let good = awdl_data();
    let mut ticket = 0;
    for epoch in 1..=257 {
        session.start(&LOCAL, ticket).unwrap();
        assert_eq!(session.epoch, epoch);
        let count = match epoch {
            1 => 17,
            254 | 255 => 65537,
            256 | 257 => 1,
            _ => 0,
        };
        for offset in 0..count {
            let (_, request) = transmit::prepare(&mut session, &good, 6, ticket).unwrap();
            assert_eq!(request.header[3], if offset == 65536 { 8 } else { 7 });
            assert_eq!(request.generation, ticket >> 16);
            if offset == 65536 || epoch == 257 {
                let stale = TxRequest {
                    epoch: 1,
                    ..request
                };
                assert_eq!(session.complete(stale, true), None);
            }
            assert_eq!(session.complete(request, true), Some(ticket));
            ticket += 1;
        }
        session.stop();
    }
    assert_eq!(ticket, 131093);
}

#[test]
fn invalid_frames_at_a_boundary_cannot_consume_a_queue() {
    let mut session = Session::new().unwrap();
    let good = awdl_data();
    session.start(&LOCAL, 0).unwrap();
    for ticket in 0..65536 {
        let (_, request) = transmit::prepare(&mut session, &good, 6, ticket).unwrap();
        assert_eq!(session.complete(request, true), Some(ticket));
    }
    // Arm a refusal. Only the next eligible frame should trigger it.
    assert!(session.scheduler.reject_next());
    for (byte, channel) in [(9, 6), (15, 6), (16, 6), (0, 44)] {
        let mut frame = good.clone();
        if channel == 6 {
            frame[byte] ^= 1;
        }
        assert!(matches!(
            transmit::prepare(&mut session, &frame, channel, 65536),
            Err(PhyError::InvalidFrame(_))
        ));
        assert!(session.scheduler.fault_armed() && !session.scheduler.rejected());
    }
    assert!(matches!(
        transmit::prepare(&mut session, &good, 6, 65536),
        Err(PhyError::NotReady)
    ));
    assert!(session.scheduler.rejected() && !session.reply_expired());
}

#[test]
fn rejected_queue_stops_both_radios_without_signalling_a_reply_timeout() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let control = a.control().unwrap();
    control.reject_renewal().unwrap();
    assert!(control.reject_renewal().is_err() && control.lose_reply().is_err());
    let good = awdl_data();
    for _ in 0..65536 {
        a.tx(&good, RATE).unwrap();
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
    }
    assert!(!control.renewal_failed());
    assert!(matches!(a.tx(&good, RATE), Err(PhyError::NotReady)));
    assert!(control.renewal_failed() && !control.reply_timed_out());
    assert!(a.health_check().is_err() && b.health_check().is_err());
    {
        let mut link = a.link.lock().unwrap();
        assert!(
            link.ports
                .iter()
                .all(|p| p.rx.is_empty() && p.tx.is_empty())
        );
        assert_eq!(link.ports[0].submitted, 65536);
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
    }
    assert!(control.reject_renewal().is_err());
    assert!(!a.control().unwrap().renewal_failed());
    assert!(b.rx().unwrap().is_none());
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
}

#[test]
fn a_full_cycle_of_queue_ids_still_rejects_identical_old_replies() {
    let mut session = Session::new().unwrap();
    session.start(&LOCAL, 0).unwrap();
    let good = awdl_data();
    let (_, first) = transmit::prepare(&mut session, &good, 6, 0).unwrap();
    assert_eq!(session.complete(first, true), Some(0));
    let mut seen = 1u32 << first.header[3];
    for ticket in 1..=31 * 65536 {
        let (_, request) = transmit::prepare(&mut session, &good, 6, ticket).unwrap();
        if ticket % 65536 == 0 {
            let bit = 1u32 << request.header[3];
            if ticket == 31 * 65536 {
                assert_eq!(seen, !1);
                assert_eq!(request.header, first.header);
                assert_eq!(request.next, first.next);
                assert_ne!(request.generation, first.generation);
                assert_eq!(session.complete(first, false), None);
            } else {
                assert_eq!(seen & bit, 0);
                seen |= bit;
            }
        }
        assert_eq!(session.complete(request, true), Some(ticket));
    }
}

#[test]
fn renewal_waits_for_consumer_progress_without_hiding_timeouts() {
    let good = awdl_data();
    let mut session = Session::new().unwrap();
    for pass in 0..2 {
        let base = pass * 65536;
        session.start(&LOCAL, base).unwrap();
        for ticket in base..base + 65535 {
            let (_, request) = transmit::prepare(&mut session, &good, 6, ticket).unwrap();
            assert_eq!(session.complete(request, true), Some(ticket));
        }
        let end = base + 65536;
        let (_, last) = transmit::prepare(&mut session, &good, 6, end - 1).unwrap();
        assert!(session.advance(4999));
        assert!(matches!(
            transmit::prepare(&mut session, &good, 6, end),
            Err(PhyError::Busy)
        ));
        if pass == 0 {
            assert!(session.advance(1));
            assert!(matches!(
                transmit::prepare(&mut session, &good, 6, end),
                Err(PhyError::NotReady)
            ));
            assert!(session.reply_expired());
        } else {
            assert!(session.queue_reply(last, false));
            assert!(session.advance(5001));
            assert!(matches!(
                transmit::prepare(&mut session, &good, 6, end),
                Err(PhyError::Busy)
            ));
            assert_eq!(session.read_reply(false), Some(end - 1));
            let (_, fresh) = transmit::prepare(&mut session, &good, 6, end).unwrap();
            assert_ne!(fresh.header[3], last.header[3]);
            assert_eq!(session.complete(fresh, true), Some(end));
        }
        session.stop();
    }
}

#[test]
fn full_receiver_defers_the_watchdog_until_capacity_returns() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    for _ in 0..DEPTH + 2 {
        a.tx(&good, RATE).unwrap();
    }
    // Free one slot. The first queued send completes and the second
    // inherits a fresh deadline, but the receiver is full again.
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
    {
        let mut link = a.active().unwrap();
        assert_eq!(link.ports[0].tx.len(), 1);
        assert_eq!(link.ports[1].rx.len(), DEPTH);
        link.poll().unwrap();
        link.advance(60000).unwrap();
        link.poll().unwrap();
    }
    for _ in 0..=DEPTH {
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
    }
    a.health_check().unwrap();
}

#[test]
fn backpressure_does_not_pause_a_lost_reply_in_the_other_direction() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let mut frame = awdl_data();
    for _ in 0..DEPTH {
        a.tx(&frame, RATE).unwrap();
    }
    frame[4..10].copy_from_slice(&LOCAL);
    frame[10..16].copy_from_slice(&PEER);
    {
        let mut link = b.active().unwrap();
        let port = &mut link.ports[1];
        transmit::prepare(&mut port.session, &frame, 6, 0).unwrap();
        port.submitted = 1;
        link.poll().unwrap();
        link.advance(5000).unwrap();
        assert!(matches!(link.poll(), Err(PhyError::NotReady)));
    }
    assert!(a.health_check().is_err() && b.rx().is_err());
}

#[test]
fn receive_credits_refill_in_groups_and_do_not_survive_reboot() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let state = a.link.clone();
    let credits = || state.lock().unwrap().ports[1].session.credits();
    assert_eq!(credits(), (0, 16));
    let good = awdl_data();
    for i in 1..=273u64 {
        a.tx(&good, RATE).unwrap();
        assert_eq!(credits(), (i, i.div_ceil(16) * 16));
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
    }
    a.control().unwrap().revoke().unwrap();
    assert_eq!(credits(), (0, 0));
    {
        let mut link = a.link.lock().unwrap();
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
    }
    assert_eq!(credits(), (0, 16));
    assert!(b.rx().unwrap().is_none());
}

#[test]
fn bad_channel_at_either_endpoint_rolls_back_both_before_retry() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let old = b.control().unwrap();
    let good = awdl_data();
    let mut link = a.active().unwrap();
    assert!(link.open_sessions().is_err());
    link.check().unwrap(); // A duplicate open cannot replace a live link.
    link.stop(0);
    link.ports[1].firmware.stop();
    for bad_side in 0..2 {
        for offset in [8, 12, 16, 20, 24, 48, 49, 467, 468, 481, 484, 508, 509, 511] {
            for port in &mut link.ports {
                port.firmware.boot().unwrap();
            }
            let mut channels = [ChannelFixture::channel_6(), ChannelFixture::channel_6()];
            let changed = &mut channels[bad_side];
            if offset < changed.nvm.len() {
                changed.nvm[offset] ^= 1;
            } else {
                changed.mcc[offset - changed.nvm.len()] ^= 1;
            }
            assert!(link.open_channels(channels).is_err());
            for port in &link.ports {
                assert!(!port.firmware.ready());
                assert_eq!(port.session.epoch, 0);
                assert_eq!(port.session.credits(), (0, 0));
                assert_eq!(port.session.pending(), (0, 0));
            }
        }
    }
    for port in &mut link.ports {
        port.firmware.boot().unwrap();
    }
    link.open_sessions().unwrap();
    drop(link);
    assert!(old.revoke().is_err());
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
}

#[test]
fn channel_refresh_preserves_queued_data_or_stops_both_sides_permanently() {
    for side in 0..2 {
        let (mut a, mut b) = SimRadio::pair().unwrap();
        let control = if side == 0 { a.control() } else { b.control() }.unwrap();
        let mut snapshot = ChannelFixture::channel_6();
        let good = awdl_data();
        a.tx(&good, RATE).unwrap();
        assert!(control.refresh_channel(&snapshot).unwrap());
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
        a.tx(&good, RATE).unwrap();
        if side == 0 {
            snapshot.nvm[48] |= 0x10;
        } else {
            snapshot.mcc[16] = 5;
        }
        assert!(!control.refresh_channel(&snapshot).unwrap());
        assert!(
            control
                .refresh_channel(&ChannelFixture::channel_6())
                .is_err()
        );
        assert!(!control.reply_timed_out());
        assert!(a.health_check().is_err() && b.rx().is_err());
    }
}

#[test]
fn withdrawal_cancels_full_queues_and_cannot_follow_a_restart() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let revoke = a.control().unwrap();
    let good = awdl_data();
    for _ in 0..=DEPTH {
        a.tx(&good, RATE).unwrap();
    }
    revoke.revoke().unwrap();
    assert!(a.health_check().is_err() && b.rx().is_err());
    {
        let mut link = a.link.lock().unwrap();
        assert_eq!(link.ports[0].cancelled, 1);
        for port in &link.ports {
            assert!(port.tx.is_empty() && port.rx.is_empty());
            assert_eq!(port.session.pending(), (0, 0));
        }
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
    }
    assert!(revoke.revoke().is_err());
    assert!(b.rx().unwrap().is_none());
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
}

#[test]
fn invalid_transmit_never_claims_a_slot_or_reaches_the_peer() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    for (offset, bit) in [(1, 0x40), (4, 4), (10, 2), (16, 1), (24, 1), (44, 1)] {
        let mut invalid = awdl_data();
        invalid[offset] ^= bit;
        assert!(matches!(
            a.tx(&invalid, RATE),
            Err(PhyError::InvalidFrame(_))
        ));
    }
    assert!(b.rx().unwrap().is_none());
    assert_eq!(a.active().unwrap().ports[0].submitted, 0);
    assert_eq!(a.active().unwrap().clock_us, 0);
    a.tx(&awdl_data(), RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, awdl_data());
}

#[test]
fn old_or_failed_completion_cannot_deliver_a_newer_frame() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let good = awdl_data();
    // Saturate both queues, then cancel all outstanding work at sleep.
    for _ in 0..2 * DEPTH {
        a.tx(&good, RATE).unwrap();
    }
    let old = {
        let mut link = a.active().unwrap();
        let ticket = link.ports[0].tx.front().unwrap().ticket;
        link.stop(0);
        assert_eq!(link.ports[0].cancelled, DEPTH as u64);
        assert!(!link.complete(0, ticket, true));
        link.ports[0].firmware.boot().unwrap();
        link.open_sessions().unwrap();
        ticket
    };
    assert!(b.rx().unwrap().is_none());
    for _ in 0..DEPTH + 2 {
        a.tx(&good, RATE).unwrap();
    }
    {
        let mut link = a.active().unwrap();
        let new = link.ports[0].tx.front().unwrap().ticket;
        assert_eq!(new, old + 256);
        assert!(!link.complete(0, old, false));
        assert!(!link.complete(0, new + 1, false));
        assert!(!link.complete(0, new, true)); // receiver still full
        assert!(link.complete(0, new, false));
        assert!(!link.complete(0, new, false));
        assert_eq!(link.ports[0].failed, 1);
        assert_eq!(link.ports[0].tx.len(), 1);
    }
    for _ in 0..DEPTH + 1 {
        assert_eq!(b.rx().unwrap().unwrap().payload, good);
    }
    assert!(b.rx().unwrap().is_none());
    assert!(a.active().unwrap().ports[0].tx.is_empty());
}

#[test]
fn command_wrap_and_full_queue_retry_preserve_frame_order() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    for cycle in 0..3 {
        let base = cycle * (2 * DEPTH + 1);
        let mut bytes = awdl_data();
        for n in base..base + 2 * DEPTH {
            bytes[34..36].copy_from_slice(&(n as u16).to_le_bytes());
            a.tx(&bytes, RATE).unwrap();
        }
        let retry = base + 2 * DEPTH;
        bytes[34..36].copy_from_slice(&(retry as u16).to_le_bytes());
        assert!(matches!(a.tx(&bytes, RATE), Err(PhyError::Busy)));
        assert_eq!(a.active().unwrap().ports[0].submitted, retry as u64);
        for n in base..=retry {
            let frame = b.rx().unwrap().unwrap().payload;
            assert_eq!(frame[34..36], (n as u16).to_le_bytes());
            if n == base {
                a.tx(&bytes, RATE).unwrap();
                bytes.fill(0);
            }
        }
        assert!(b.rx().unwrap().is_none());
    }
}

#[test]
fn one_wake_prefetches_a_bounded_burst_and_stop_discards_it() {
    let (mut a, mut b) = SimRadio::pair().unwrap();
    let mut good = awdl_data();
    for i in 0..40 {
        *good.last_mut().unwrap() = i;
        a.tx(&good, RATE).unwrap();
    }
    {
        let link = b.active().unwrap();
        let (pages, ready) = link.ports[1].session.pending();
        assert!((2..40).contains(&pages));
        assert_eq!(ready, 0);
    }
    for i in 0..17 {
        assert_eq!(b.rx().unwrap().unwrap().payload.last(), Some(&i));
        let link = b.active().unwrap();
        assert_eq!(link.ports[1].session.pending().1, 15 - (i as usize % 16));
    }
    {
        let mut link = b.active().unwrap();
        link.stop(1);
        assert_eq!(link.ports[1].session.pending(), (0, 0));
        link.ports[1].firmware.boot().unwrap();
        link.open_sessions().unwrap();
    }
    assert!(b.rx().unwrap().is_none());
    a.tx(&good, RATE).unwrap();
    assert_eq!(b.rx().unwrap().unwrap().payload, good);
}
