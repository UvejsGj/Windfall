// SPDX-License-Identifier: GPL-2.0-only
//! Logical startup model. No device instructions, registers, firmware files or wall clock.
//! The phases and tick budget are test assumptions. The synthetic calibration
//! completion uses the same record decoder as the offline checker.

const COMPLETION: [u8; 12] = [8, 0, 0, 0, 0xfe, 0x0c, 0, 0x80, 0, 0, 0, 0];

unsafe extern "C" {
    fn WfSimCalibration(record: *const u8, bytes: usize) -> i32;
}

fn calibration_ok(record: &[u8; 12]) -> bool {
    // SAFETY: the C decoder reads only this record and retains no pointer.
    unsafe { WfSimCalibration(record.as_ptr(), record.len()) == 1 }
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

#[derive(Debug, Default, PartialEq, Eq)]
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
    Profile([u32; 3]),
    Calibration([u8; 12]),
    QueuesReady,
}

#[derive(Default)]
pub(super) struct Firmware {
    phase: Phase,
    generation: u64,
    tick: u32,
}

impl Firmware {
    const DEADLINE: u32 = 10;

    pub fn ready(&self) -> bool {
        self.phase == Phase::Ready
    }

    pub fn stop(&mut self) {
        self.phase = Phase::Off;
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
        if tick < self.tick || tick >= Self::DEADLINE {
            self.phase = Phase::Failed;
            return Err("startup clock invalid or timed out");
        }
        self.tick = tick;
        self.phase = match (&self.phase, event) {
            (_, None) => return Ok(()),
            (Phase::AwaitAlive, Some(Event::Alive(api))) if api == FIXTURE.api => {
                Phase::AwaitProfile
            }
            (Phase::AwaitProfile, Some(Event::Profile(sku))) if sku == FIXTURE.sku => {
                Phase::AwaitCalibration
            }
            (Phase::AwaitCalibration, Some(Event::Calibration(record)))
                if calibration_ok(&record) =>
            {
                Phase::AwaitQueues
            }
            (Phase::AwaitQueues, Some(Event::QueuesReady)) => Phase::Ready,
            _ => {
                self.phase = Phase::Failed;
                return Err("unexpected startup acknowledgement");
            }
        };
        Ok(())
    }

    pub fn boot(&mut self) -> Result<(), &'static str> {
        let generation = self.begin(FIXTURE)?;
        self.step(generation, 1, Some(Event::Alive(FIXTURE.api)))?;
        self.step(generation, 2, Some(Event::Profile(FIXTURE.sku)))?;
        self.step(generation, 3, Some(Event::Calibration(COMPLETION)))?;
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
            for event in [
                Event::Alive(89),
                Event::Profile(FIXTURE.sku),
                Event::Calibration(COMPLETION),
            ]
            .into_iter()
            .take(count)
            {
                fw.step(id, 1, Some(event)).unwrap();
            }
            fw.step(id, 9, None).unwrap();
            assert!(fw.step(id, 10, None).is_err());
            assert!(fw.step(id, 11, Some(Event::QueuesReady)).is_err());
            assert!(!fw.ready());
            assert!(fw.boot().is_err());
        }
    }

    #[test]
    fn calibration_requires_a_current_well_formed_zero_status_before_queue_setup() {
        for offset in [0, 2, 4, 5, 8, 9, 10, 11] {
            let mut fw = Firmware::default();
            let id = fw.begin(FIXTURE).unwrap();
            fw.step(id, 1, Some(Event::Alive(89))).unwrap();
            fw.step(id, 2, Some(Event::Profile(FIXTURE.sku))).unwrap();
            let mut invalid = COMPLETION;
            invalid[offset] ^= 1;
            assert!(fw.step(id, 3, Some(Event::Calibration(invalid))).is_err());
            assert!(fw.step(id, 4, Some(Event::QueuesReady)).is_err());
            assert!(!fw.ready());
            fw.stop();
            let fresh = fw.begin(FIXTURE).unwrap();
            fw.step(fresh, 1, Some(Event::Alive(89))).unwrap();
            fw.step(fresh, 2, Some(Event::Profile(FIXTURE.sku)))
                .unwrap();
            assert!(
                fw.step(id, 3, Some(Event::Calibration(COMPLETION)))
                    .is_err()
            );
            fw.step(fresh, 3, Some(Event::Calibration(COMPLETION)))
                .unwrap();
            assert!(!fw.ready());
            fw.step(fresh, 4, Some(Event::QueuesReady)).unwrap();
            assert!(fw.ready());
        }
    }

    #[test]
    fn rejects_stale_reordered_and_incompatible_completions() {
        let mut fw = Firmware::default();
        let old = fw.begin(FIXTURE).unwrap();
        for (time, event) in [
            (2, Event::Alive(89)),
            (2, Event::Profile([0, 0, 0])),
            (2, Event::QueuesReady),
            (0, Event::Profile(FIXTURE.sku)),
        ] {
            fw.stop();
            let id = fw.begin(FIXTURE).unwrap();
            assert!(fw.step(old, 1, Some(Event::Alive(89))).is_err());
            fw.step(id, 1, Some(Event::Alive(89))).unwrap();
            assert!(fw.step(id, time, Some(event)).is_err());
            assert!(!fw.ready());
        }
        fw.stop();
        let id = fw.begin(FIXTURE).unwrap();
        assert!(fw.step(id, 1, Some(Event::Alive(88))).is_err());
        assert!(!fw.ready());
    }
}
