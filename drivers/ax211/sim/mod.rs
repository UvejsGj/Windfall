// SPDX-License-Identifier: GPL-2.0-only
//! Software-only RadioPhy backend with TX plans and synthetic RX notifications.
//! The shared driver queues use invented DMA addresses backed by private RAM.
mod decoder;
mod firmware;
mod scheduler;
mod session;
#[cfg(test)]
mod tests;
mod transmit;

use awdl_core::{AWDL_CHANNEL, frame::min_mac_header_len};
use firmware::Firmware;
use radio_phy::{
    ChannelWidth, PhyError, RadioCapabilities, RadioPhy, RxFrame, TxRate, validate_channel_width,
};
use session::{ChannelFixture, Session, TxRequest};
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};

const DEPTH: usize = 128;
const MAX_FRAME: usize = 2346;
pub const LOCAL: [u8; 6] = [2, 5, 4, 3, 2, 1];
pub const PEER: [u8; 6] = [2, 6, 7, 8, 9, 1];

// The Rust ticket independently checks the driver's resolved result.
struct Pending {
    ticket: u64,
    request: TxRequest,
    #[cfg(test)]
    raw: bool,
    frame: RxFrame,
}

struct Incoming {
    token: u64,
    frame: RxFrame,
}

struct Port {
    firmware: Firmware,
    lose_reply: bool,
    #[cfg(test)]
    replace_next_payload: Option<Vec<u8>>,
    session: Session,
    tx: VecDeque<Pending>,
    rx: VecDeque<Incoming>,
    channel: u8,
    width: ChannelWidth,
    missed: u64,
    rssi: bool,
    submitted: u64,
    #[cfg(test)]
    raw_submitted: u64,
    cancelled: u64,
    failed: u64,
    received: u64,
    filtered: u64,
    busy: u64,
}

impl Port {
    fn new() -> Result<Self, String> {
        Ok(Self {
            #[cfg(test)]
            replace_next_payload: None,
            session: Session::new()?,
            firmware: Firmware::default(),
            lose_reply: false,
            tx: VecDeque::with_capacity(DEPTH),
            rx: VecDeque::with_capacity(DEPTH),
            channel: AWDL_CHANNEL,
            width: ChannelWidth::Bw20,
            missed: 0,
            rssi: true,
            submitted: 0,
            #[cfg(test)]
            raw_submitted: 0,
            cancelled: 0,
            failed: 0,
            received: 0,
            filtered: 0,
            busy: 0,
        })
    }
}

struct Link {
    ports: [Port; 2],
    reply_timeout: Arc<AtomicBool>,
    renewal_failure: Arc<AtomicBool>,
    clock_us: u64,
    started: std::time::Instant,
    sampled_ms: u64,
}

impl Link {
    // Sample once per locked operation, before either RX queue can change.
    // Use the same clock for the periodic watchdog and deferred dispatch.
    fn sample_clock(&mut self) -> Result<(), PhyError> {
        let now_ms = self.started.elapsed().as_millis() as u64;
        let elapsed_ms = now_ms - self.sampled_ms;
        self.sampled_ms = now_ms;
        self.advance(elapsed_ms)
    }

    fn advance(&mut self, elapsed_ms: u64) -> Result<(), PhyError> {
        for side in 0..2 {
            // A full peer withholds completions. Pause only this direction
            // and exclude the blocked interval even after capacity returns.
            if self.ports[1 - side].rx.len() < DEPTH
                && !self.ports[side].session.advance(elapsed_ms)
            {
                self.stop(side);
                return Err(PhyError::NotReady);
            }
        }
        Ok(())
    }

    fn poll(&mut self) -> Result<(), PhyError> {
        self.check()?;
        for side in 0..2 {
            if self.ports[1 - side].rx.len() < DEPTH && !self.ports[side].session.poll() {
                self.stop(side);
                return Err(PhyError::NotReady);
            }
        }
        Ok(())
    }

    fn check(&self) -> Result<(), PhyError> {
        if self
            .ports
            .iter()
            .all(|port| port.firmware.ready() && port.session.epoch != 0)
        {
            Ok(())
        } else {
            Err(PhyError::NotReady)
        }
    }

    fn open_sessions(&mut self) -> Result<(), String> {
        self.open_channels([ChannelFixture::channel_6(), ChannelFixture::channel_6()])
    }

    fn open_channels(&mut self, channels: [ChannelFixture; 2]) -> Result<(), String> {
        if self
            .ports
            .iter()
            .any(|p| !p.firmware.ready() || p.session.epoch != 0)
        {
            return Err("Expected two idle simulated endpoints".into());
        }
        self.reply_timeout = Arc::default();
        self.renewal_failure = Arc::default();
        self.sampled_ms = self.started.elapsed().as_millis() as u64;
        for (side, sender) in [LOCAL, PEER].into_iter().enumerate() {
            let port = &mut self.ports[side];
            let first = port.submitted;
            // Radio contract tests also send arbitrary bytes that never
            // entered the driver. They cannot advance its queue on resume.
            #[cfg(test)]
            let first = first - port.raw_submitted;
            if let Err(error) = port
                .session
                .start_with_channel(&sender, first, &channels[side])
            {
                // Both endpoints must boot again, even if the first already
                // has a configured queue and posted receive pages.
                self.stop(side);
                self.ports[1 - side].firmware.stop();
                return Err(error);
            }
        }
        Ok(())
    }

    fn stop(&mut self, side: usize) {
        let expired = self.ports[side].session.reply_expired();
        let rejected = self.ports[side].session.scheduler.rejected();
        self.ports[side].firmware.stop();
        // Both directions belong to the same session. Nothing queued before
        // a disconnect may surface in a later transfer.
        for port in &mut self.ports {
            port.session.stop();
            port.lose_reply = false;
            #[cfg(test)]
            {
                port.replace_next_payload = None;
            }
            port.cancelled += port.tx.len() as u64;
            port.tx.clear();
            port.rx.clear();
        }
        if rejected {
            self.renewal_failure.store(true, Ordering::Release);
        } else if expired {
            self.reply_timeout.store(true, Ordering::Release);
        }
    }

    // Select a TCP data segment even when the only application bytes
    // left to send are the short encrypted HTTP confirmation.
    fn carries_tcp_data(frame: &[u8]) -> bool {
        let Ok(data) = awdl_core::frame::DataFrame::parse(frame) else {
            return false;
        };
        let ip = data.ipv6;
        if ip.len() < 60 || ip[6] != 6 {
            return false;
        }
        let header = usize::from(ip[52] >> 4) * 4;
        header >= 20 && ip.len() > 40 + header
    }

    fn complete(&mut self, sender: usize, ticket: u64, delivered: bool) -> bool {
        let receiver = 1 - sender;
        if self.ports[sender].tx.front().map(|p| p.ticket) != Some(ticket)
            || (delivered && self.ports[receiver].rx.len() == DEPTH)
        {
            return false;
        }
        #[cfg(test)]
        let raw = self.ports[sender].tx.front().unwrap().raw;
        #[cfg(not(test))]
        let raw = false;
        let front = self.ports[sender].tx.front().unwrap();
        let request = front.request;
        // Inject only on application data, never a sync or empty TCP ACK.
        // Leave room for the peer so flow control cannot pause the clock.
        let lose = self.ports[sender].lose_reply
            && delivered
            && !raw
            && self.ports[receiver].rx.len() + 1 < DEPTH
            && Self::carries_tcp_data(&front.frame.payload);
        if !raw && !lose && self.ports[sender].session.complete(request, delivered) != Some(ticket)
        {
            // All ordering and capacity checks already passed. The shared
            // ring disagrees with our ownership, so don't try this slot again.
            self.stop(sender);
            return false;
        }
        let pending = self.ports[sender].tx.pop_front().unwrap();
        if delivered {
            let frame = pending.frame;
            #[cfg(test)]
            let frame = {
                let mut frame = frame;
                if let Some(bytes) = self.ports[receiver].replace_next_payload.take() {
                    frame.payload = bytes;
                }
                frame
            };
            let token = if raw {
                0
            } else if let Some(id) = self.ports[receiver].session.take_rx() {
                if !decoder::enqueue(&mut self.ports[receiver].session, id, &frame) {
                    self.stop(receiver);
                    return false;
                }
                id
            } else {
                self.stop(receiver);
                return false;
            };
            self.ports[receiver].rx.push_back(Incoming { token, frame });
            if lose {
                // The real frame reached the receive queue. Withhold only
                // its firmware reply. The C watchdog must close the link.
                self.ports[sender].lose_reply = false;
                if self.poll().is_ok() && self.advance(5000).is_ok() && self.poll().is_ok() {
                    // No confirmed timeout. Fail closed without signalling recovery.
                    self.stop(sender);
                }
                return false;
            }
        } else {
            self.ports[sender].failed += 1;
        }
        true
    }

    fn pump(&mut self, sender: usize) {
        while let Some(pending) = self.ports[sender].tx.front() {
            if !self.complete(sender, pending.ticket, true) {
                break;
            }
        }
    }
}

pub struct SimRadio {
    link: Arc<Mutex<Link>>,
    side: usize,
    address: [u8; 6],
    #[cfg(test)]
    raw: bool,
}

// A simulation control handle is valid only for the session that issued
// it. It cannot keep the link alive or affect a new session after restart.
pub struct SimulationControl {
    link: std::sync::Weak<Mutex<Link>>,
    side: usize,
    epoch: u64,
    reply_timeout: Arc<AtomicBool>,
    renewal_failure: Arc<AtomicBool>,
}

impl SimulationControl {
    pub fn lose_reply(&self) -> Result<(), String> {
        let link = self.link.upgrade().ok_or("Simulated link dropped")?;
        let mut link = link.lock().map_err(|_| "Simulated link unavailable")?;
        let port = &mut link.ports[self.side];
        if port.session.epoch != self.epoch
            || port.lose_reply
            || port.session.scheduler.fault_armed()
        {
            return Err("Stale or repeated AX211 reply loss".into());
        }
        port.lose_reply = true;
        Ok(())
    }

    pub fn reply_timed_out(&self) -> bool {
        self.reply_timeout.load(Ordering::Acquire)
    }

    pub fn reject_renewal(&self) -> Result<(), String> {
        let link = self.link.upgrade().ok_or("Simulated link dropped")?;
        let mut link = link.lock().map_err(|_| "Simulated link unavailable")?;
        let port = &mut link.ports[self.side];
        if port.session.epoch != self.epoch
            || port.lose_reply
            || !port.session.scheduler.reject_next()
        {
            return Err("Stale or repeated AX211 renewal fault".into());
        }
        Ok(())
    }

    pub fn renewal_failed(&self) -> bool {
        self.renewal_failure.load(Ordering::Acquire)
    }

    pub fn revoke(&self) -> Result<(), String> {
        let mut inactive = ChannelFixture::channel_6();
        inactive.mcc[40] &= !8;
        if self.refresh_channel(&inactive)? {
            return Err("Inactive channel was retained".into());
        }
        Ok(())
    }

    fn refresh_channel(&self, channel: &ChannelFixture) -> Result<bool, String> {
        let link = self.link.upgrade().ok_or("Simulated link dropped")?;
        let mut link = link.lock().map_err(|_| "Simulated link unavailable")?;
        match link.ports[self.side]
            .session
            .refresh_channel(self.epoch, channel)
        {
            Some(true) => Ok(true),
            Some(false) => {
                link.stop(self.side);
                Ok(false)
            }
            None => Err("Stale AX211 channel refresh".into()),
        }
    }
}

impl SimRadio {
    pub fn control(&self) -> Result<SimulationControl, String> {
        let link = self.active().map_err(|_| "Simulated link unavailable")?;
        Ok(SimulationControl {
            link: Arc::downgrade(&self.link),
            reply_timeout: link.reply_timeout.clone(),
            renewal_failure: link.renewal_failure.clone(),
            side: self.side,
            epoch: link.ports[self.side].session.epoch,
        })
    }

    pub fn pair() -> Result<(Self, Self), String> {
        let mut link = Link {
            ports: [Port::new()?, Port::new()?],
            reply_timeout: Arc::default(),
            renewal_failure: Arc::default(),
            clock_us: 0,
            started: std::time::Instant::now(),
            sampled_ms: 0,
        };
        let [left, right] = &mut link.ports;
        Firmware::boot_pair(&mut left.firmware, &mut right.firmware)?;
        link.open_sessions()?;
        let link = Arc::new(Mutex::new(link));
        Ok((
            Self {
                link: link.clone(),
                side: 0,
                address: LOCAL,
                #[cfg(test)]
                raw: false,
            },
            Self {
                link,
                side: 1,
                address: PEER,
                #[cfg(test)]
                raw: false,
            },
        ))
    }

    fn active(&self) -> Result<MutexGuard<'_, Link>, PhyError> {
        let link = self.link.lock().map_err(|_| PhyError::NotReady)?;
        link.check()?;
        Ok(link)
    }

    fn prepare(
        &self,
        session: &mut Session,
        frame: &[u8],
        channel: u8,
        ticket: u64,
    ) -> Result<(Vec<u8>, TxRequest), PhyError> {
        #[cfg(test)]
        if self.raw {
            return Ok((frame.to_vec(), TxRequest::default()));
        }
        transmit::prepare(session, frame, channel, ticket)
    }

    // Radio contract tests intentionally submit non-AWDL frames.
    #[cfg(test)]
    fn raw_pair() -> Result<(Self, Self), String> {
        let (mut a, mut b) = Self::pair()?;
        a.raw = true;
        b.raw = true;
        Ok((a, b))
    }
}

impl Drop for SimRadio {
    fn drop(&mut self) {
        if let Ok(mut link) = self.link.lock() {
            link.stop(self.side);
        }
    }
}

impl RadioPhy for SimRadio {
    fn capabilities(&self) -> RadioCapabilities {
        // The shared AWDL decoder accepts channel 6 only. Advertising 5 GHz
        // makes the engine start on 149 and leave 6 during discovery.
        #[cfg(test)]
        if self.raw {
            return RadioCapabilities {
                supports_5ghz: true,
                max_width: ChannelWidth::Bw40,
                ..Default::default()
            };
        }
        RadioCapabilities::default()
    }

    fn health_check(&mut self) -> Result<(), PhyError> {
        let mut link = self.active()?;
        link.sample_clock()?;
        link.poll()
    }

    fn mac_addr(&self) -> [u8; 6] {
        self.address
    }

    fn set_mac_addr(&mut self, address: [u8; 6]) -> Result<(), PhyError> {
        self.health_check()?;
        if address == [0; 6] || address[0] & 1 != 0 {
            return Err(PhyError::Unsupported);
        }
        #[cfg(test)]
        if self.raw {
            self.address = address;
        }
        if self.address != address {
            return Err(PhyError::Unsupported);
        }
        Ok(())
    }

    fn set_rx_rssi(&mut self, enabled: bool) -> Result<(), PhyError> {
        self.active()?.ports[self.side].rssi = enabled;
        Ok(())
    }

    fn set_channel(&mut self, channel: u8) -> Result<(), PhyError> {
        self.set_channel_width(channel, ChannelWidth::Bw20)
    }

    fn set_channel_width(&mut self, channel: u8, width: ChannelWidth) -> Result<(), PhyError> {
        validate_channel_width(channel, width)?;
        if width == ChannelWidth::Bw80
            || (!self.capabilities().supports_5ghz
                && (channel != AWDL_CHANNEL || width != ChannelWidth::Bw20))
        {
            return Err(PhyError::InvalidChannel(channel, width));
        }
        let mut link = self.active()?;
        let port = &mut link.ports[self.side];
        port.channel = channel;
        port.width = width;
        Ok(())
    }

    fn tx(&mut self, frame: &[u8], rate: TxRate) -> Result<(), PhyError> {
        if !(min_mac_header_len(frame)..=MAX_FRAME).contains(&frame.len()) {
            return Err(PhyError::InvalidFrame(frame.len()));
        }
        let mut link = self.active()?;
        link.sample_clock()?;
        let peer = 1 - self.side;
        let channel = link.ports[self.side].channel;
        // Legacy and 20 MHz traffic uses the primary even on a wider tuning.
        let width = match rate {
            TxRate::Mcs { width, .. } => width,
            _ => ChannelWidth::Bw20,
        };
        if width != ChannelWidth::Bw20 && width != link.ports[self.side].width {
            return Err(PhyError::Unsupported);
        }
        if link.ports[peer].channel != channel
            || (width != ChannelWidth::Bw20 && link.ports[peer].width != width)
        {
            link.ports[self.side].missed += 1;
            return Ok(());
        }
        if link.ports[self.side].tx.len() == DEPTH {
            link.ports[self.side].busy += 1;
            return Err(PhyError::Busy);
        }
        // Only accepted submissions consume a command index or a clock tick.
        let ticket = link.ports[self.side].submitted;
        let next = ticket.checked_add(1).ok_or(PhyError::NotReady)?;
        let (payload, request) =
            match self.prepare(&mut link.ports[self.side].session, frame, channel, ticket) {
                Ok(prepared) => prepared,
                Err(e @ (PhyError::NotReady | PhyError::Transport(_))) => {
                    link.stop(self.side);
                    return Err(e);
                }
                Err(e) => return Err(e),
            };
        let host_us = link.clock_us;
        link.clock_us = host_us.saturating_add(1);
        let rssi_dbm = if link.ports[peer].rssi { -40 } else { 0 };
        let port = &mut link.ports[self.side];
        port.tx.push_back(Pending {
            ticket,
            request,
            #[cfg(test)]
            raw: self.raw,
            frame: RxFrame {
                payload,
                tsf_us: host_us as u32,
                host_us,
                rssi_dbm,
                channel,
                rx_rate: None,
            },
        });
        port.submitted = next;
        #[cfg(test)]
        if self.raw {
            port.raw_submitted += 1;
        }
        link.pump(self.side);
        link.check()
    }

    fn rx(&mut self) -> Result<Option<RxFrame>, PhyError> {
        let mut link = self.active()?;
        link.sample_clock()?;
        let Some(incoming) = link.ports[self.side].rx.pop_front() else {
            return Ok(None);
        };
        #[cfg(test)]
        if self.raw {
            link.pump(1 - self.side);
            link.ports[self.side].received += 1;
            return Ok(Some(incoming.frame));
        }
        let result = decoder::receive(
            &mut link.ports[self.side].session,
            incoming.token,
            incoming.frame,
        );
        if matches!(result, Err(PhyError::NotReady | PhyError::Transport(_))) {
            link.stop(self.side);
            return result;
        }
        // The receive page must be free before pumping another delivery.
        link.pump(1 - self.side);
        link.check()?;
        let decoded = result?;
        if decoded.is_some() {
            link.ports[self.side].received += 1;
        } else {
            link.ports[self.side].filtered += 1;
        }
        Ok(decoded)
    }

    fn diag_summary(&mut self) -> Option<String> {
        let link = self.active().ok()?;
        let port = &link.ports[self.side];
        Some(format!(
            "AX211 simulation tx={} rx={} busy={} pending={}/{} channel={}/{:?} missed={} filtered={} cancelled={} failed={}",
            port.submitted,
            port.received,
            port.busy,
            port.tx.len(),
            port.rx.len(),
            port.channel,
            port.width,
            port.missed,
            port.filtered,
            port.cancelled,
            port.failed
        ))
    }
}
