// SPDX-License-Identifier: GPL-2.0-only
//! Logical startup model. No device instructions, registers, firmware files or wall clock.
//! The phases and tick budget are test assumptions. The synthetic calibration
//! completion uses the same record decoder as the offline checker.

use std::collections::VecDeque;
use std::sync::Mutex;

const COMPLETION: [u8; 12] = [8, 0, 0, 0, 0xfe, 0x0c, 0, 0x80, 0, 0, 0, 0];

// Boot numbers are local to each endpoint. Never reuse an operation
// number within this process, even after replacing a simulated radio.
static LAST_REQUEST: Mutex<u64> = Mutex::new(0);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) struct Request(u64);

fn reserve(counter: &Mutex<u64>) -> Option<Request> {
    let mut last = counter.lock().ok()?;
    *last = last.checked_add(1)?;
    Some(Request(*last))
}

#[repr(C)]
#[derive(Default)]
struct Wait {
    boot: u64,
    request: u64,
    sample: u32,
    deadline: u32,
    phase: u32,
    record: [u8; 12],
}

const _: () = assert!(
    size_of::<Wait>() == 40
        && std::mem::offset_of!(Wait, request) == 8
        && std::mem::offset_of!(Wait, record) == 28
);

unsafe extern "C" {
    fn WfSimArm(wait: *mut Wait, boot: u64, request: u64, tick: u32, deadline: u32) -> i32;
    fn WfSimCapture(
        wait: *mut Wait,
        request: u64,
        tick: u32,
        record: *const u8,
        bytes: usize,
    ) -> i32;
    fn WfSimDispatch(wait: *mut Wait, request: u64, tick: u32) -> i32;
    fn WfSimCancelCalibration(wait: *mut Wait);
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct Identity {
    pub mac_type: u16,
    pub rf_type: u16,
    pub api: u32,
    pub sku: [u32; 3],
}

// Match the file types in firmware.h, but use invented SKU words only.
pub(super) const FIXTURE: Identity = Identity {
    mac_type: 0x037,
    rf_type: 0x10d,
    api: 89,
    sku: [0x53494d, 2, 7],
};

#[derive(Debug, Default, PartialEq, Eq, Clone, Copy)]
enum Phase {
    #[default]
    Off,
    AwaitAlive,
    AwaitProfile,
    AwaitCalibration,
    AwaitQueues,
    Ready,
    Failed,
}

#[derive(Clone, Copy, Debug)]
pub(super) enum Event {
    Alive(u32),
    Calibration(Request),
    QueuesReady,
}

// Single serialized FIFO for synthetic queue-zero calibration notifications.
// Missing ownership and wrong lengths stay explicit until delivery.
struct Reply {
    owner: Option<Request>,
    record: Option<[u8; 12]>,
}

#[derive(Default)]
pub(super) struct Firmware {
    phase: Phase,
    generation: u64,
    tick: u32,
    wait: Wait,
    inbox: VecDeque<Reply>,
    before_issue: usize,
}

impl Firmware {
    const DEADLINE: u32 = 10;

    pub fn ready(&self) -> bool {
        self.phase == Phase::Ready
    }

    pub fn stop(&mut self) {
        self.cancel();
        self.phase = Phase::Off;
    }

    fn cancel(&mut self) {
        // SAFETY: exclusive access to the checked layout. C retains no pointer.
        unsafe { WfSimCancelCalibration(&mut self.wait) };
        self.clear_inbox();
        self.phase = Phase::Failed;
    }

    fn issue(
        &mut self,
        generation: u64,
        tick: u32,
        sku: [u32; 3],
    ) -> Result<Request, &'static str> {
        self.step(generation, tick, None)?;
        if self.phase != Phase::AwaitProfile || sku != FIXTURE.sku {
            self.cancel();
            return Err("unexpected calibration profile");
        }
        if let Some(Request(id)) = reserve(&LAST_REQUEST) {
            // SAFETY: the wait belongs exclusively to this endpoint.
            if unsafe { WfSimArm(&mut self.wait, generation, id, tick, Self::DEADLINE) == 1 } {
                // Exclusive access makes this snapshot atomic with issue.
                // No delivery can overtake an earlier entry in the FIFO.
                self.before_issue = self.inbox.len();
                self.phase = Phase::AwaitCalibration;
                return Ok(Request(id));
            }
        }
        self.cancel();
        Err("calibration request unavailable")
    }

    const INBOX_LIMIT: usize = 8;

    fn clear_inbox(&mut self) {
        self.inbox.clear();
        self.before_issue = 0;
    }

    fn enqueue(&mut self, owner: Option<Request>, record: &[u8]) -> Result<(), &'static str> {
        if !matches!(self.phase, Phase::AwaitProfile | Phase::AwaitCalibration) {
            return Err("calibration inbox closed");
        }
        if self.inbox.len() >= Self::INBOX_LIMIT {
            self.cancel();
            return Err("calibration inbox full");
        }
        self.inbox.push_back(Reply {
            owner,
            record: record.try_into().ok(),
        });
        Ok(())
    }

    fn receive(&mut self, tick: u32) -> Result<Event, &'static str> {
        if self.phase != Phase::AwaitCalibration {
            return Err("no pending calibration");
        }
        while let Some(reply) = self.inbox.pop_front() {
            if self.before_issue > 0 {
                self.before_issue -= 1;
                continue;
            }
            let Some(owner) = reply.owner else { continue };
            if owner.0 != self.wait.request {
                continue;
            }
            let record = reply.record.as_ref().map_or(&[][..], |bytes| &bytes[..]);
            return self.capture(owner, tick, record);
        }
        Err("no matching calibration reply")
    }

    // The producer carries the original request through any delay.
    // The consumer receives a wakeup, never a borrowed record.
    fn capture(
        &mut self,
        request: Request,
        tick: u32,
        record: &[u8],
    ) -> Result<Event, &'static str> {
        // SAFETY: the input slice stays live and disjoint during the copy.
        let result = unsafe {
            WfSimCapture(
                &mut self.wait,
                request.0,
                tick,
                record.as_ptr(),
                record.len(),
            )
        };
        match result {
            1 if tick >= self.tick => {
                self.tick = tick;
                Ok(Event::Calibration(request))
            }
            0 => Err("stale calibration capture"),
            _ => {
                self.cancel();
                Err("invalid calibration capture")
            }
        }
    }

    pub fn begin(&mut self, id: Identity) -> Result<u64, &'static str> {
        if self.phase != Phase::Off {
            return Err("stop before starting another boot");
        }
        self.phase = Phase::Failed;
        if id != FIXTURE {
            return Err("unknown simulated device, image or profile");
        }
        self.generation = self
            .generation
            .checked_add(1)
            .ok_or("boot counter exhausted")?;
        self.tick = 0;
        self.phase = Phase::AwaitAlive;
        Ok(self.generation)
    }

    // None advances virtual time even if firmware never acknowledges a command.
    pub fn step(
        &mut self,
        generation: u64,
        tick: u32,
        event: Option<Event>,
    ) -> Result<(), &'static str> {
        if generation != self.generation
            || matches!(self.phase, Phase::Off | Phase::Ready | Phase::Failed)
        {
            return Err("no corresponding startup in progress");
        }
        if let Some(Event::Calibration(request)) = event {
            if self.phase != Phase::AwaitCalibration || request.0 != self.wait.request {
                return Err("stale calibration wake");
            }
        }
        if tick < self.tick || tick >= Self::DEADLINE {
            self.cancel();
            return Err("startup clock invalid or timed out");
        }
        self.tick = tick;
        self.phase = match (self.phase, event) {
            (_, None) => return Ok(()),
            (Phase::AwaitAlive, Some(Event::Alive(api))) if api == FIXTURE.api => {
                Phase::AwaitProfile
            }
            (Phase::AwaitCalibration, Some(Event::Calibration(request))) => {
                // SAFETY: dispatch reads the bounded copy under exclusive access.
                match unsafe { WfSimDispatch(&mut self.wait, request.0, tick) } {
                    2 => {
                        self.clear_inbox();
                        Phase::AwaitQueues
                    }
                    0 => return Err("no captured calibration reply"),
                    _ => {
                        self.cancel();
                        return Err("calibration reply rejected");
                    }
                }
            }
            (Phase::AwaitQueues, Some(Event::QueuesReady)) => Phase::Ready,
            _ => {
                self.cancel();
                return Err("unexpected startup acknowledgement");
            }
        };
        Ok(())
    }

    fn start_profile(&mut self) -> Result<(u64, Request), &'static str> {
        let generation = self.begin(FIXTURE)?;
        self.step(generation, 1, Some(Event::Alive(FIXTURE.api)))?;
        let request = self.issue(generation, 2, FIXTURE.sku)?;
        Ok((generation, request))
    }

    pub(super) fn boot_pair(left: &mut Self, right: &mut Self) -> Result<(), &'static str> {
        Self::boot_with_replies(left, right, [&COMPLETION, &COMPLETION])
    }

    fn boot_with_replies(
        left: &mut Self,
        right: &mut Self,
        replies: [&[u8]; 2],
    ) -> Result<(), &'static str> {
        if left.phase != Phase::Off || right.phase != Phase::Off {
            return Err("stop both radios before starting the pair");
        }
        // Both requests are outstanding before either reply arrives.
        // Dispatch in reverse issue order. Neither endpoint may advance to
        // queue setup while the other still has an unchecked reply.
        let result = (|| {
            let (a, first) = left.start_profile()?;
            let (b, second) = right.start_profile()?;
            left.enqueue(Some(first), replies[0])?;
            right.enqueue(Some(second), replies[1])?;
            let first_wake = left.receive(3)?;
            let second_wake = right.receive(3)?;
            right.step(b, 4, Some(second_wake))?;
            left.step(a, 4, Some(first_wake))?;
            left.step(a, 5, Some(Event::QueuesReady))?;
            right.step(b, 5, Some(Event::QueuesReady))
        })();
        if result.is_err() {
            left.cancel();
            right.cancel();
        }
        result
    }

    #[cfg(test)]
    pub fn boot(&mut self) -> Result<(), &'static str> {
        let (generation, request) = self.start_profile()?;
        self.enqueue(Some(request), &COMPLETION)?;
        let wake = self.receive(3)?;
        self.step(generation, 3, Some(wake))?;
        self.step(generation, 4, Some(Event::QueuesReady))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn identity_requires_both_types_api_and_all_sku_words() {
        for id in [
            Identity {
                mac_type: 0,
                ..FIXTURE
            },
            Identity {
                rf_type: 0x10e,
                ..FIXTURE
            },
            Identity { api: 88, ..FIXTURE },
            Identity {
                sku: [1, 2, 7],
                ..FIXTURE
            },
            Identity {
                sku: [0x53494d, 3, 7],
                ..FIXTURE
            },
            Identity {
                sku: [0x53494d, 2, 8],
                ..FIXTURE
            },
        ] {
            let mut fw = Firmware::default();
            assert!(fw.begin(id).is_err());
            assert!(!fw.ready());
            assert!(fw.boot().is_err());
            fw.stop();
            fw.boot().unwrap();
        }
    }

    #[test]
    fn timeout_in_each_phase_needs_an_explicit_reset() {
        for count in 0..4 {
            let mut fw = Firmware::default();
            let id = fw.begin(FIXTURE).unwrap();
            if count >= 1 {
                fw.step(id, 1, Some(Event::Alive(89))).unwrap();
            }
            if count >= 2 {
                let req = fw.issue(id, 2, FIXTURE.sku).unwrap();
                if count == 3 {
                    let wake = fw.capture(req, 3, &COMPLETION).unwrap();
                    fw.step(id, 3, Some(wake)).unwrap();
                }
            }
            fw.step(id, 9, None).unwrap();
            assert!(fw.step(id, 10, None).is_err());
            assert!(fw.step(id, 11, Some(Event::QueuesReady)).is_err());
            assert!(!fw.ready());
            assert!(fw.boot().is_err());
        }
    }

    fn waiting(fw: &mut Firmware) -> (u64, Request) {
        fw.start_profile().unwrap()
    }

    #[test]
    fn either_bad_reply_cancels_both_endpoints_until_explicit_stop() {
        let mut failed = COMPLETION;
        failed[8] = 1;
        for side in 0..2 {
            for bad in [&failed[..], &COMPLETION[..11], &[]] {
                let (mut left, mut right) = (Firmware::default(), Firmware::default());
                let mut replies = [&COMPLETION[..]; 2];
                replies[side] = bad;
                assert!(Firmware::boot_with_replies(&mut left, &mut right, replies).is_err());
                assert!(Firmware::boot_pair(&mut left, &mut right).is_err());
                for fw in [&mut left, &mut right] {
                    assert_eq!(fw.phase, Phase::Failed);
                    assert_eq!(fw.wait.record, [0; 12]);
                    assert_eq!(fw.wait.phase, 0);
                    fw.stop();
                }
                Firmware::boot_pair(&mut left, &mut right).unwrap();
                assert!(Firmware::boot_pair(&mut left, &mut right).is_err());
                assert!(left.ready() && right.ready());
            }
        }
    }

    #[test]
    fn backlog_is_never_eligible_even_with_a_misassigned_owner() {
        let mut fw = Firmware::default();
        for depth in 1..Firmware::INBOX_LIMIT {
            let generation = fw.begin(FIXTURE).unwrap();
            fw.step(generation, 1, Some(Event::Alive(FIXTURE.api)))
                .unwrap();
            for _ in 0..depth {
                fw.enqueue(None, &COMPLETION).unwrap();
            }
            let current = fw.issue(generation, 2, FIXTURE.sku).unwrap();
            // Fault injection: even labeling every preexisting slot with
            // the new owner at read time cannot make any of them valid.
            for stale in &mut fw.inbox {
                stale.owner = Some(current);
            }
            assert!(fw.receive(u32::MAX).is_err());
            assert_eq!((fw.before_issue, fw.tick), (0, 2));
            assert!(fw.inbox.is_empty());
            fw.enqueue(None, &COMPLETION).unwrap();
            let mut bytes = COMPLETION;
            fw.enqueue(Some(current), &bytes).unwrap();
            bytes.fill(0xff);
            fw.enqueue(Some(current), &bytes).unwrap();
            let wake = fw.receive(3).unwrap();
            fw.step(generation, 4, Some(wake)).unwrap();
            assert!(fw.inbox.is_empty());
            assert!(fw.enqueue(Some(current), &COMPLETION).is_err());
            fw.step(generation, 5, Some(Event::QueuesReady)).unwrap();
            fw.stop();
        }
    }

    #[test]
    fn full_inbox_or_missing_owner_never_authorizes_startup() {
        let mut fw = Firmware::default();
        let (generation, request) = waiting(&mut fw);
        fw.enqueue(None, &COMPLETION).unwrap();
        assert!(fw.receive(3).is_err());
        assert!(fw.step(generation, 10, None).is_err());
        assert!(fw.enqueue(Some(request), &COMPLETION).is_err());
        fw.stop();
        let (_, current) = waiting(&mut fw);
        for _ in 0..Firmware::INBOX_LIMIT {
            fw.enqueue(Some(request), &COMPLETION).unwrap();
        }
        assert!(fw.enqueue(Some(current), &COMPLETION).is_err());
        assert!(fw.inbox.is_empty());
        assert_eq!(fw.phase, Phase::Failed);
        fw.stop();
        let (_, next) = waiting(&mut fw);
        fw.enqueue(Some(next), &COMPLETION).unwrap();
        fw.stop();
        assert!(fw.inbox.is_empty());
        fw.boot().unwrap();
    }

    #[test]
    fn delayed_producer_cannot_attach_its_reply_to_a_restarted_endpoint() {
        use std::sync::mpsc::sync_channel;
        let mut fw = Firmware::default();
        for _ in 0..32 {
            let (_, old) = waiting(&mut fw);
            let (release, wait) = sync_channel(0);
            let producer = std::thread::spawn(move || {
                wait.recv().unwrap();
                (old, COMPLETION)
            });
            fw.stop();
            let (generation, current) = waiting(&mut fw);
            release.send(()).unwrap();
            let (stale, data) = producer.join().unwrap();
            fw.enqueue(Some(stale), &data).unwrap();
            assert!(fw.receive(10).is_err());
            fw.enqueue(Some(current), &COMPLETION).unwrap();
            let wake = fw.receive(3).unwrap();
            fw.step(generation, 4, Some(wake)).unwrap();
            fw.step(generation, 5, Some(Event::QueuesReady)).unwrap();
            assert!(fw.ready());
            fw.stop();
        }
    }

    #[test]
    fn exhausted_counter_never_reissues_a_request() {
        let counter = Mutex::new(u64::MAX - 1);
        assert_eq!(reserve(&counter), Some(Request(u64::MAX)));
        assert_eq!(reserve(&counter), None);
        assert_eq!(reserve(&counter), None);
    }

    #[test]
    fn identical_boot_numbers_do_not_share_replies_or_wakes() {
        let mut a = Firmware::default();
        let mut b = Firmware::default();
        let (id, left) = waiting(&mut a);
        let (other, right) = waiting(&mut b);
        assert_eq!(id, other);
        assert_ne!(left, right);
        let wake = a.capture(left, 3, &COMPLETION).unwrap();
        assert!(b.capture(left, u32::MAX, &COMPLETION).is_err());
        let own = b.capture(right, 3, &COMPLETION).unwrap();
        assert!(b.step(id, u32::MAX, Some(wake)).is_err());
        assert_eq!(b.tick, 3);
        b.step(id, 4, Some(own)).unwrap();
        assert!(b.step(id, 5, Some(own)).is_err());
        b.step(id, 6, Some(Event::QueuesReady)).unwrap();
        assert!(b.ready() && !a.ready());
    }

    #[test]
    fn captured_copy_survives_source_reuse_but_not_restart() {
        let mut fw = Firmware::default();
        let (old, first) = waiting(&mut fw);
        let delayed = fw.capture(first, 3, &COMPLETION).unwrap();
        fw.stop();
        assert_eq!(fw.wait.record, [0; 12]);
        let (fresh, current) = waiting(&mut fw);
        assert!(fw.capture(first, 0, &COMPLETION).is_err());
        let mut buffer = COMPLETION;
        let wake = fw.capture(current, 3, &buffer).unwrap();
        buffer.fill(0xff);
        assert!(fw.capture(current, 4, &buffer).is_err());
        assert!(fw.step(old, 3, Some(delayed)).is_err());
        assert!(fw.step(fresh, 10, Some(delayed)).is_err());
        fw.step(fresh, 9, Some(wake)).unwrap();
        assert_eq!(fw.wait.record, [0; 12]);
        fw.step(fresh, 9, Some(Event::QueuesReady)).unwrap();
        assert!(fw.ready());
    }

    #[test]
    fn capture_and_dispatch_share_one_deadline() {
        for (capture, dispatch) in [(1, 3), (10, 10), (3, 2), (3, 10), (9, 11)] {
            let mut fw = Firmware::default();
            let (id, request) = waiting(&mut fw);
            if let Ok(wake) = fw.capture(request, capture, &COMPLETION) {
                assert!(fw.step(id, dispatch, Some(wake)).is_err());
            }
            assert_eq!(fw.phase, Phase::Failed);
            assert_eq!(fw.wait.record, [0; 12]);
            fw.stop();
            fw.boot().unwrap();
        }
    }

    #[test]
    fn calibration_rejects_malformed_and_nonzero_replies() {
        for offset in [0, 2, 4, 5, 8, 9, 10, 11] {
            let mut fw = Firmware::default();
            let (id, req) = waiting(&mut fw);
            let mut invalid = COMPLETION;
            invalid[offset] ^= 1;
            let wake = fw.capture(req, 3, &invalid).unwrap();
            assert!(fw.capture(req, 3, &COMPLETION).is_err());
            assert!(fw.step(id, 3, Some(wake)).is_err());
            assert!(fw.step(id, 4, Some(Event::QueuesReady)).is_err());
            assert!(!fw.ready());
            fw.stop();
            fw.boot().unwrap();
        }
    }

    #[test]
    fn rejects_stale_reordered_and_incompatible_completions() {
        let mut fw = Firmware::default();
        let old = fw.begin(FIXTURE).unwrap();
        for event in [Event::Alive(89), Event::QueuesReady] {
            fw.stop();
            let id = fw.begin(FIXTURE).unwrap();
            assert!(fw.step(old, 1, Some(Event::Alive(89))).is_err());
            fw.step(id, 1, Some(Event::Alive(89))).unwrap();
            assert!(fw.step(id, 2, Some(event)).is_err());
            assert!(!fw.ready());
        }
        for (time, sku) in [(0, FIXTURE.sku), (2, [0, 0, 0])] {
            fw.stop();
            let id = fw.begin(FIXTURE).unwrap();
            fw.step(id, 1, Some(Event::Alive(89))).unwrap();
            assert!(fw.issue(id, time, sku).is_err());
        }
        fw.stop();
        let id = fw.begin(FIXTURE).unwrap();
        assert!(fw.step(id, 1, Some(Event::Alive(88))).is_err());
        assert!(!fw.ready());
    }
}
