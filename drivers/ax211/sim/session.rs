// SPDX-License-Identifier: GPL-2.0-only
//! Own one in-memory instance of the driver's packet lifecycle per endpoint.
use std::{ffi::c_void, ptr::NonNull};

// A non-default queue and a starting offset near wrap exercise both
// 8-bit command indices and 16-bit scheduler positions on short runs.
pub(super) const QUEUE: u8 = 7;
const START: u16 = 0xfff0;

unsafe extern "C" {
    fn WfSimCreate() -> *mut c_void;
    fn WfSimBoot(state: *mut c_void, sender: *const u8, plan: *mut u8) -> u64;
    fn WfSimConfigure(state: *mut c_void, epoch: u64, reply: *const u8, bytes: usize) -> i32;
    fn WfSimComplete(
        state: *mut c_void,
        epoch: u64,
        ticket: u64,
        reply: *const u8,
        bytes: usize,
    ) -> u32;
    fn WfSimStop(state: *mut c_void);
    fn WfSimPoll(state: *mut c_void, epoch: u64, now_ms: u64) -> i32;
    fn WfSimDestroy(state: *mut c_void);
}

pub(super) struct Session {
    pub(super) ptr: NonNull<c_void>,
    pub(super) epoch: u64,
    first: u64,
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
            first: 0,
        })
    }

    pub(super) fn start(&mut self, sender: &[u8; 6], first: u64) -> Result<(), String> {
        let mut plan = [0u8; 68];
        // SAFETY: the shim copies the six bytes and fills a disjoint 68-byte plan.
        let epoch = unsafe { WfSimBoot(self.ptr.as_ptr(), sender.as_ptr(), plan.as_mut_ptr()) };
        if epoch == 0 {
            return Err("AX211 packet session refused".into());
        }
        let mut expected = [0u8; 68];
        expected[4] = 1; // ADD context 0
        expected[8] = 6;
        expected[12] = 1; // 2.4 GHz
        expected[36] = 1; // station mask
        expected[48] = (super::DEPTH.ilog2() - 3) as u8;
        let mut reply = [QUEUE, 0, 0, 0, 0, 0, 0, 0];
        reply[4..6].copy_from_slice(&START.to_le_bytes());
        // SAFETY: only the eight bytes of this local response are read.
        if plan != expected
            || unsafe { WfSimConfigure(self.ptr.as_ptr(), epoch, reply.as_ptr(), reply.len()) } != 1
        {
            self.stop();
            return Err("AX211 simulated channel or queue configuration refused".into());
        }
        self.first = first;
        self.epoch = epoch;
        Ok(())
    }

    pub(super) fn position(&self, ticket: u64) -> u16 {
        START.wrapping_add(ticket.wrapping_sub(self.first) as u16)
    }

    pub(super) fn complete(&mut self, ticket: u64, delivered: bool) -> bool {
        let pos = self.position(ticket);
        let mut reply = [0u8; 48];
        reply[0] = 1;
        reply[36] = QUEUE;
        reply[40] = if delivered { 1 } else { 0x82 };
        reply[42] = pos as u8;
        reply[43] = QUEUE;
        reply[44..46].copy_from_slice(&pos.wrapping_add(1).to_le_bytes());
        // SAFETY: the response remains live for this synchronous call.
        let result = unsafe {
            WfSimComplete(
                self.ptr.as_ptr(),
                self.epoch,
                ticket,
                reply.as_ptr(),
                reply.len(),
            )
        };
        result == if delivered { 1 } else { 2 }
    }

    pub(super) fn stop(&mut self) {
        // SAFETY: stopping is idempotent and retains the allocation.
        unsafe { WfSimStop(self.ptr.as_ptr()) };
        self.epoch = 0;
    }

    pub(super) fn poll(&mut self, now_ms: u64) -> bool {
        // SAFETY: the allocation remains live under the link mutex.
        unsafe { WfSimPoll(self.ptr.as_ptr(), self.epoch, now_ms) == 1 }
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        // SAFETY: the matching create call succeeded and no references escape.
        unsafe { WfSimDestroy(self.ptr.as_ptr()) };
    }
}
