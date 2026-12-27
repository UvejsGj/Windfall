// SPDX-License-Identifier: GPL-2.0-only
//! Own one in-memory instance of the driver's packet lifecycle per endpoint.
use super::decoder::Packet;
use super::scheduler::Scheduler;
use std::{collections::VecDeque, ffi::c_void, ptr::NonNull};

// Matches WF_STREAM_CONTEXT. There is no caller-selected record type.
#[repr(C)]
pub(super) struct Origin {
    pub epoch: u64,
    pub generation: u64,
    pub rx_ticket: u64,
    pub cd: [u8; 32],
    pub phy_accepted: u32,
    reserved: u32,
}

impl Origin {
    pub(super) fn new(epoch: u64) -> Self {
        Self {
            epoch,
            generation: u64::MAX,
            rx_ticket: u64::MAX,
            cd: [0; 32],
            phy_accepted: 0,
            reserved: 0,
        }
    }
}

const _: () = assert!(size_of::<Origin>() == 64 && std::mem::offset_of!(Origin, cd) == 24);

// WF_STREAM_RESULT is returned as an integer, never as an unchecked enum.
const QUEUED: u32 = 1;
const FULL: u32 = 2;
const IGNORED: u32 = 5;
const CONFIGURED: u32 = 6;
const SENT: u32 = 7;
const DROPPED: u32 = 8;
pub(super) const ACTION: u32 = 9;
pub(super) const DATA: u32 = 10;
pub(super) const FILTERED: u32 = 11;
pub(super) const BAD_FRAME: u32 = 12;

const BUDGET: usize = 16;
const REFILL: usize = 16;

#[repr(C)]
struct Event {
    kind: u32,
    ticket: u64,
    packet: Packet,
}

const _: () = assert!(
    size_of::<Event>() == 2384
        && std::mem::offset_of!(Event, ticket) == 8
        && std::mem::offset_of!(Event, packet) == 16
);

impl Event {
    fn is_receive(&self) -> bool {
        matches!(self.kind, ACTION | DATA | FILTERED | BAD_FRAME)
    }
}

// A non-default queue and a starting offset near wrap exercise both
// 8-bit command indices and 16-bit scheduler positions on short runs.
pub(super) const QUEUE: u8 = 7;
pub(super) const START: u16 = 0xfff0;

// Capture the exact short header at issue time. The two software counters
// never enter the Intel record. They survive delivery delays and restart.
#[derive(Clone, Copy, Default)]
pub(super) struct TxRequest {
    pub epoch: u64,
    pub generation: u64,
    pub header: [u8; 4],
    pub next: u16,
}

// Fixed inputs to the in-memory pair. No live regulatory data or grant.
#[repr(C)]
#[derive(Clone)]
pub(super) struct ChannelFixture {
    pub nvm: [u8; 468],
    pub mcc: [u8; 44],
}

const _: () =
    assert!(size_of::<ChannelFixture>() == 512 && std::mem::offset_of!(ChannelFixture, mcc) == 468);

impl ChannelFixture {
    pub fn channel_6() -> Self {
        let mut nvm = [0; 468];
        let mut mcc = [0; 44];
        for offset in [8, 12, 16, 20] {
            nvm[offset] = 1;
        }
        nvm[24] = 6;
        // Synthetic reply only. Never passed to a device or used to select a country.
        mcc[4..6].copy_from_slice(b"SU");
        mcc[12] = 5;
        mcc[16] = 6;
        nvm[48..52].copy_from_slice(&267u32.to_le_bytes());
        mcc[40..44].copy_from_slice(&265u32.to_le_bytes());
        Self { nvm, mcc }
    }
}

unsafe extern "C" {
    fn WfSimCreate() -> *mut c_void;
    fn WfSimBoot(
        state: *mut c_void,
        sender: *const u8,
        peer: *const u8,
        station: *const u8,
        channel: *const ChannelFixture,
        plan: *mut u8,
    ) -> u64;
    fn WfSimRefreshChannel(state: *mut c_void, epoch: u64, channel: *const ChannelFixture) -> i32;
    fn WfSimRefill(
        state: *mut c_void,
        epoch: u64,
        first: u64,
        posts: *mut [u8; 16],
        capacity: u32,
        written: *mut u32,
    ) -> u32;
    fn WfSimEnqueue(
        state: *mut c_void,
        origin: *const Origin,
        wire: *const u8,
        bytes: usize,
        now_ms: u64,
    ) -> u32;
    fn WfSimService(
        state: *mut c_void,
        epoch: u64,
        now_ms: u64,
        out: *mut Event,
        budget: u32,
    ) -> u32;
    #[cfg(test)]
    fn WfSimPages(state: *mut c_void) -> u32;
    fn WfSimStop(state: *mut c_void);
    fn WfSimPoll(state: *mut c_void, epoch: u64, now_ms: u64) -> i32;
    fn WfSimReplyExpired(state: *const c_void, epoch: u64) -> i32;
    fn WfSimDestroy(state: *mut c_void);
}

pub(super) struct Session {
    pub(super) ptr: NonNull<c_void>,
    pub(super) epoch: u64,
    active_ms: u64,
    pub(super) scheduler: Scheduler,
    rx_taken: u64,
    rx_posted: u64,
    // Decoded frames that preceded a reply and still await RadioPhy::rx.
    received: VecDeque<Event>,
    // One passive service pass, reversed once for FIFO pop without shifting.
    ready: Vec<Event>,
}

// SAFETY: the allocation is exclusively owned, has no thread-affine resources,
// and is only mutated under the link mutex once shared.
unsafe impl Send for Session {}

impl Session {
    pub(super) fn new() -> Result<Self, String> {
        // SAFETY: a non-null result transfers sole ownership until Drop.
        let ptr = NonNull::new(unsafe { WfSimCreate() }).ok_or("AX211 packet allocation failed")?;
        Ok(Self {
            ptr,
            epoch: 0,
            active_ms: 0,
            scheduler: Scheduler::default(),
            rx_taken: 0,
            rx_posted: 0,
            received: VecDeque::new(),
            ready: Vec::with_capacity(BUDGET),
        })
    }

    #[cfg(test)]
    pub(super) fn start(&mut self, sender: &[u8; 6], first: u64) -> Result<(), String> {
        self.start_with_channel(sender, first, &ChannelFixture::channel_6())
    }

    pub(super) fn start_with_channel(
        &mut self,
        sender: &[u8; 6],
        first: u64,
        channel: &ChannelFixture,
    ) -> Result<(), String> {
        let mut plan = [0u8; 76];
        let peer = match *sender {
            super::LOCAL => super::PEER,
            super::PEER => super::LOCAL,
            _ => return Err("Unknown simulated AX211 endpoint".into()),
        };
        // An explicit v1 fixture. The actual API 89 image omits this version.
        let mut station = [0u8; 96];
        station[0] = 3;
        station[4] = 2;
        station[8..14].copy_from_slice(&peer);
        station[16..22].copy_from_slice(&peer);
        // SAFETY: two six-byte addresses, 96-byte station, 512-byte channel
        // fixture and disjoint 76-byte output. No pointers are retained.
        let epoch = unsafe {
            WfSimBoot(
                self.ptr.as_ptr(),
                sender.as_ptr(),
                peer.as_ptr(),
                station.as_ptr(),
                channel,
                plan.as_mut_ptr(),
            )
        };
        if epoch == 0 {
            self.stop();
            return Err("AX211 packet session refused".into());
        }
        let mut expected = [0u8; 76];
        expected[4] = 1; // ADD context 0
        expected[8] = 6;
        expected[12] = 1; // 2.4 GHz
        expected[32..40].copy_from_slice(&[0x17, 5, epoch as u8, 0, 36, 0, 0, 3]);
        expected[44] = 1 << 3; // station mask, independent of link ID
        expected[56] = (super::DEPTH.ilog2() - 3) as u8;
        // Independent check of the private IOVA layout in the RAM device.
        expected[60..68].copy_from_slice(&0x1040_0000u64.to_le_bytes());
        expected[68..76].copy_from_slice(&0x1040_1000u64.to_le_bytes());
        let mut reply = [0u8; 16];
        reply[0] = 12;
        reply[4..8].copy_from_slice(&plan[32..36]);
        reply[8] = QUEUE;
        reply[12..14].copy_from_slice(&START.to_le_bytes());
        self.epoch = epoch;
        let mut origin = Origin::new(epoch);
        origin.phy_accepted = 1;
        if plan != expected
            || !self.enqueue(&origin, &reply)
            || self.next().map(|e| e.kind) != Some(CONFIGURED)
            || !self.refill()
        {
            self.stop();
            return Err("AX211 simulated channel or queue configuration refused".into());
        }
        let endpoint = u8::from(*sender == super::PEER);
        let Some(scheduler) = Scheduler::start(self.ptr, epoch, first, endpoint) else {
            self.stop();
            return Err("AX211 simulated scheduler refused the initial queue".into());
        };
        self.scheduler = scheduler;
        Ok(())
    }

    fn refill(&mut self) -> bool {
        if self.epoch == 0 || self.rx_taken != self.rx_posted {
            return false;
        }
        let mut posts = [[0u8; 16]; REFILL];
        let mut written = 0;
        // SAFETY: C receives the exact capacity of a disjoint array of
        // 16-byte transfer records and a separate count output.
        let kind = unsafe {
            WfSimRefill(
                self.ptr.as_ptr(),
                self.epoch,
                self.rx_posted,
                posts.as_mut_ptr(),
                REFILL as u32,
                &mut written,
            )
        };
        if kind != 6 || written == 0 || written as usize > REFILL {
            return false;
        }
        let Some(end) = self.rx_posted.checked_add(u64::from(written)) else {
            return false;
        };
        for (ticket, post) in (self.rx_posted..end).zip(posts) {
            let slot = ticket % super::DEPTH as u64;
            let mut expected = [0u8; 16];
            expected[0] = (slot + 1) as u8;
            expected[8..].copy_from_slice(&(slot * 4096).to_le_bytes());
            if post != expected {
                return false;
            }
        }
        self.rx_posted = end;
        true
    }

    pub(super) fn take_rx(&mut self) -> Option<u64> {
        if self.rx_taken == self.rx_posted && !self.refill() {
            return None;
        }
        let ticket = self.rx_taken;
        self.rx_taken += 1;
        Some(ticket)
    }

    #[cfg(test)]
    pub(super) fn credits(&self) -> (u64, u64) {
        (self.rx_taken, self.rx_posted)
    }

    pub(super) fn enqueue(&mut self, origin: &Origin, wire: &[u8]) -> bool {
        // A full queue hasn't consumed the record. Make room without
        // dropping an earlier frame or attempting another transmission.
        // Up to one prefetched budget can precede the full stream.
        for _ in 0..BUDGET + 3 {
            // SAFETY: C copies both inputs synchronously and retains no pointers.
            let result = unsafe {
                WfSimEnqueue(
                    self.ptr.as_ptr(),
                    origin,
                    wire.as_ptr(),
                    wire.len(),
                    self.active_ms,
                )
            };
            if result != FULL {
                return result == QUEUED;
            }
            let Some(event) = self.next() else {
                return false;
            };
            if !self.defer(event) {
                return false;
            }
        }
        false
    }

    fn defer(&mut self, event: Event) -> bool {
        if event.kind == IGNORED {
            return true;
        }
        if !event.is_receive() || self.received.len() == super::DEPTH {
            return false;
        }
        self.received.push_back(event);
        true
    }

    #[cfg(test)]
    pub(super) fn pending(&self) -> (u32, usize) {
        // SAFETY: the test holds the same exclusive link lock as the producer.
        (unsafe { WfSimPages(self.ptr.as_ptr()) }, self.ready.len())
    }

    fn next(&mut self) -> Option<Event> {
        if self.ready.is_empty() {
            // SAFETY: the allocation holds BUDGET disjoint Event slots. The
            // shim initializes exactly the returned prefix. Both sides check
            // offsets and sizes. All field bit patterns are valid integers.
            unsafe {
                let n = WfSimService(
                    self.ptr.as_ptr(),
                    self.epoch,
                    self.active_ms,
                    self.ready.as_mut_ptr(),
                    BUDGET as u32,
                ) as usize;
                assert!(n <= BUDGET);
                self.ready.set_len(n);
            }
            self.ready.reverse();
        }
        self.ready.pop()
    }

    pub(super) fn receive(&mut self, ticket: u64) -> Option<(u32, Packet)> {
        for _ in 0..=super::DEPTH {
            let event = self.received.pop_front().or_else(|| self.next())?;
            if event.kind != IGNORED {
                return (event.is_receive() && event.ticket == ticket)
                    .then_some((event.kind, event.packet));
            }
        }
        None
    }

    pub(super) fn queue_reply(&mut self, request: TxRequest, delivered: bool) -> bool {
        let mut reply = [0u8; 56];
        reply[0] = 52;
        reply[4..8].copy_from_slice(&request.header);
        let body = &mut reply[8..];
        body[0] = 1;
        body[36] = request.header[3];
        body[40] = if delivered { 1 } else { 0x82 };
        body[42..44].copy_from_slice(&request.header[2..]);
        body[44..46].copy_from_slice(&request.next.to_le_bytes());
        let mut origin = Origin::new(request.epoch);
        origin.generation = request.generation;
        self.enqueue(&origin, &reply)
    }

    pub(super) fn complete(&mut self, request: TxRequest, delivered: bool) -> Option<u64> {
        self.queue_reply(request, delivered)
            .then(|| self.read_reply(delivered))?
    }

    pub(super) fn read_reply(&mut self, delivered: bool) -> Option<u64> {
        let expected = if delivered { SENT } else { DROPPED };
        // The peer may have sent frames before our local TX completed.
        // Route them in FIFO order, without consuming them on behalf of the app.
        for _ in 0..=super::DEPTH {
            let event = self.next()?;
            if event.kind == expected {
                return self.scheduler.retire(event.ticket).then_some(event.ticket);
            }
            if !self.defer(event) {
                return None;
            }
        }
        None
    }

    pub(super) fn refresh_channel(&mut self, epoch: u64, channel: &ChannelFixture) -> Option<bool> {
        // SAFETY: the caller owns the live session and the C shim copies
        // no references to the temporary fixture.
        match unsafe { WfSimRefreshChannel(self.ptr.as_ptr(), epoch, channel) } {
            1 => Some(true),
            -1 => {
                self.clear_session();
                Some(false)
            }
            _ => None,
        }
    }

    fn clear_session(&mut self) {
        self.ready.clear();
        self.received.clear();
        self.rx_taken = 0;
        self.rx_posted = 0;
        self.scheduler = Scheduler::default();
        self.active_ms = 0;
        self.epoch = 0;
    }

    pub(super) fn stop(&mut self) {
        // SAFETY: stopping is idempotent and retains the allocation.
        unsafe { WfSimStop(self.ptr.as_ptr()) };
        self.clear_session();
    }

    pub(super) fn advance(&mut self, elapsed_ms: u64) -> bool {
        let Some(now) = self.active_ms.checked_add(elapsed_ms) else {
            return false;
        };
        self.active_ms = now;
        true
    }

    pub(super) fn active_ms(&self) -> u64 {
        self.active_ms
    }

    pub(super) fn poll(&mut self) -> bool {
        // SAFETY: the allocation remains live under the link mutex.
        unsafe { WfSimPoll(self.ptr.as_ptr(), self.epoch, self.active_ms) == 1 }
    }

    pub(super) fn reply_expired(&self) -> bool {
        // SAFETY: read the same live allocation before stop clears the epoch.
        unsafe { WfSimReplyExpired(self.ptr.as_ptr(), self.epoch) == 1 }
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        // SAFETY: the matching create call succeeded and no references escape.
        unsafe { WfSimDestroy(self.ptr.as_ptr()) };
    }
}
