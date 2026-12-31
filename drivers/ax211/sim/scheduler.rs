// SPDX-License-Identifier: GPL-2.0-only
//! Independent scheduler for the RAM device. The driver proposes REMOVE
//! and ADD. Only Rust knows which commands were actually submitted and
//! which outcomes the provider has consumed.
use super::session::{QUEUE, START};
use radio_phy::PhyError;
use std::{ffi::c_void, io::Write, ptr::NonNull};

const SPAN: u64 = 1 << 16;
const ISSUE: u32 = 2;
const DONE: u32 = 3;
const FAILED: u32 = 4;
// WfSimCheckRenewTx only. The Windows endpoint cannot reuse its first ID.
const MAPPED_EXHAUSTED: u32 = 0x100;

#[repr(C)]
#[derive(Clone, Copy, Default, PartialEq)]
struct Owner {
    scheduler: u64,
    epoch: u64,
    boundary: u64,
    operation: u32,
    previous: u32,
    position: u32,
    index: u32,
}

#[repr(C)]
struct Command {
    owner: Owner,
    header: [u8; 8],
    body: [u8; 36],
}

#[repr(C)]
#[derive(Default)]
struct Reply {
    owner: Owner,
    producer: u64,
    consumer: u64,
    stopped: u32,
    fenced: u32,
    bytes: u32,
    response: [u8; 16],
}

const _: () = assert!(
    size_of::<Owner>() == 40
        && size_of::<Command>() == 88
        && std::mem::offset_of!(Command, body) == 48
        && size_of::<Reply>() == 88
        && std::mem::offset_of!(Reply, response) == 68
);

unsafe extern "C" {
    fn WfSimScheduler(state: *mut c_void, epoch: u64, first: u64) -> i32;
    fn WfSimCheckRenewTx(
        state: *mut c_void,
        epoch: u64,
        frame: *const u8,
        len: usize,
        channel: u32,
    ) -> u32;
    fn WfSimRenew(
        state: *mut c_void,
        epoch: u64,
        now_ms: u64,
        reply: *const Reply,
        out: *mut Command,
    ) -> u32;
    fn WfSimPoll(state: *mut c_void, epoch: u64, now_ms: u64) -> i32;
}

#[derive(Default)]
pub(super) struct Scheduler {
    endpoint: u8,
    epoch: u64,
    first: u64,
    issued: u64,
    retired: u64,
    queue: u8,
    serial: u8,
    repeat_id: bool,
    rejected: bool,
}

impl Scheduler {
    pub(super) fn start(
        state: NonNull<c_void>,
        epoch: u64,
        first: u64,
        endpoint: u8,
    ) -> Option<Self> {
        // SAFETY: Session owns the live allocation. The C call retains no
        // pointers. It checks the same full ticket and active epoch.
        (unsafe { WfSimScheduler(state.as_ptr(), epoch, first) } == 1).then_some(Self {
            endpoint,
            epoch,
            first,
            issued: first,
            retired: first,
            queue: QUEUE,
            serial: epoch as u8,
            repeat_id: false,
            rejected: false,
        })
    }

    // Isolated loopback fault. Make the allocation return the same
    // queue after a successful stop. The C driver must reject it.
    pub(super) fn reject_next(&mut self) -> bool {
        if self.epoch == 0 || self.repeat_id {
            return false;
        }
        self.repeat_id = true;
        true
    }

    pub(super) fn rejected(&self) -> bool {
        self.rejected
    }

    pub(super) fn fault_armed(&self) -> bool {
        self.repeat_id
    }

    pub(super) fn submitted(&mut self, ticket: u64) -> Result<(), PhyError> {
        if self.issued != ticket {
            return Err(PhyError::NotReady);
        }
        self.issued = ticket.checked_add(1).ok_or(PhyError::NotReady)?;
        Ok(())
    }

    pub(super) fn retire(&mut self, ticket: u64) -> bool {
        if ticket != self.retired || ticket >= self.issued {
            return false;
        }
        self.retired += 1;
        true
    }

    pub(super) fn prepare(
        &mut self,
        state: NonNull<c_void>,
        ticket: u64,
        now: u64,
        frame: &[u8],
        channel: u8,
    ) -> Result<(u8, u16), PhyError> {
        if self.epoch == 0 || ticket != self.issued || ticket < self.first {
            return Err(PhyError::NotReady);
        }
        if ticket - self.first == SPAN {
            if self.retired != ticket {
                // SAFETY: the link lock still owns this Session. Backpressure
                // must never hide an expired command or restart its deadline.
                if unsafe { WfSimPoll(state.as_ptr(), self.epoch, now) } != 1 {
                    return Err(PhyError::NotReady);
                }
                return Err(PhyError::Busy);
            }
            // SAFETY: the link lock owns the state and frame for the
            // duration of the call. The check retains no reference.
            let kind = unsafe {
                WfSimCheckRenewTx(
                    state.as_ptr(),
                    self.epoch,
                    frame.as_ptr(),
                    frame.len(),
                    channel.into(),
                )
            };
            match kind {
                2 | 3 => self.renew(state, now)?,
                MAPPED_EXHAUSTED => {
                    // Report a terminal scheduler failure only after an
                    // independently confirmed full lap and closed session.
                    // SAFETY: the caller still holds the link lock.
                    self.rejected = ticket == SPAN * 31
                        && self.endpoint == 0
                        && unsafe { WfSimPoll(state.as_ptr(), self.epoch, now) } == 0;
                    return Err(PhyError::NotReady);
                }
                4 => return Err(PhyError::NotReady),
                _ => return Err(PhyError::InvalidFrame(frame.len())),
            }
        }
        Ok((self.queue, START.wrapping_add((ticket - self.first) as u16)))
    }

    fn renew(&mut self, state: NonNull<c_void>, now: u64) -> Result<(), PhyError> {
        let mut command = Command {
            owner: Owner::default(),
            header: [0; 8],
            body: [0; 36],
        };
        // SAFETY: disjoint inputs and full command output, exclusively
        // owned for these synchronous calls. No pointer survives a call.
        let exchange = |reply: Option<&Reply>, command: &mut Command| unsafe {
            WfSimRenew(
                state.as_ptr(),
                self.epoch,
                now,
                reply.map_or(std::ptr::null(), std::ptr::from_ref),
                command,
            )
        };
        let next = self.queue % 31 + 1;
        let mut status = exchange(None, &mut command);
        for op in [1u8, 2] {
            let index = self.serial.wrapping_add(op);
            let expected = Owner {
                scheduler: self.epoch,
                epoch: self.epoch,
                boundary: self.issued,
                operation: u32::from(op),
                previous: u32::from(self.queue),
                position: u32::from(START),
                index: u32::from(index),
            };
            if status != ISSUE
                || command.owner != expected
                || command.header != [0x17, 5, index, 0, 36, 0, 0, 3]
            {
                return Err(PhyError::Transport("AX211 renewal owner mismatch".into()));
            }
            let mut body = [0u8; 36];
            body[4] = 8; // station 3, TID 0
            let mut reply = Reply {
                owner: command.owner,
                ..Reply::default()
            };
            if op == 1 {
                body[0] = 1;
                reply.producer = self.issued;
                reply.consumer = self.retired;
                // The device is RAM under the link mutex. No asynchronous
                // DMA exists in this model. These bits are never sent to KMDF.
                reply.stopped = 1;
                reply.fenced = 1;
            } else {
                body[16] = 4;
                body[20..28].copy_from_slice(&0x1040_0000u64.to_le_bytes());
                body[28..36].copy_from_slice(&0x1040_1000u64.to_le_bytes());
                reply.bytes = 16;
                reply.response[0] = 12;
                reply.response[4..8].copy_from_slice(&command.header[..4]);
                reply.response[8] = if self.repeat_id { self.queue } else { next };
                reply.response[12..14].copy_from_slice(&START.to_le_bytes());
            }
            if command.body != body {
                return Err(PhyError::Transport("AX211 renewal layout mismatch".into()));
            }
            status = exchange(Some(&reply), &mut command);
        }
        if self.repeat_id {
            // SAFETY: same exclusively owned allocation as exchange.
            self.rejected =
                status == FAILED && unsafe { WfSimPoll(state.as_ptr(), self.epoch, now) } == 0;
            return Err(PhyError::NotReady);
        }
        if status != DONE {
            return Err(PhyError::NotReady);
        }
        let _ = writeln!(
            std::io::stderr(),
            "AX211 renewal endpoint={} epoch={} ticket={} old={} new={}",
            self.endpoint,
            self.epoch,
            self.issued,
            self.queue,
            next
        );
        self.first = self.issued;
        self.queue = next;
        self.serial = self.serial.wrapping_add(2);
        Ok(())
    }
}
