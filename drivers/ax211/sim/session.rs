// SPDX-License-Identifier: GPL-2.0-only
//! Own one in-memory instance of the driver's packet lifecycle per endpoint.
use std::{ffi::c_void, ptr::NonNull};

// A non-default queue and a starting offset near wrap exercise both
// 8-bit command indices and 16-bit scheduler positions on short runs.
pub(super) const QUEUE: u8 = 7;
const START: u16 = 0xfff0;

// Capture the exact short header at issue time. The two software counters
// never enter the Intel record. They survive delivery delays and restart.
#[derive(Clone, Copy, Default)]
pub(super) struct TxRequest {
    pub epoch: u64,
    pub generation: u64,
    pub header: [u8; 4],
    pub next: u16,
}

unsafe extern "C" {
    fn WfSimCreate() -> *mut c_void;
    fn WfSimBoot(state: *mut c_void, sender: *const u8, plan: *mut u8) -> u64;
    fn WfSimConfigure(state: *mut c_void, epoch: u64, reply: *const u8, bytes: usize) -> i32;
    fn WfSimComplete(
        state: *mut c_void,
        epoch: u64,
        generation: u64,
        reply: *const u8,
        bytes: usize,
        resolved: *mut u64,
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
        let mut plan = [0u8; 76];
        // SAFETY: the shim copies the six bytes and fills a disjoint 76-byte plan.
        let epoch = unsafe { WfSimBoot(self.ptr.as_ptr(), sender.as_ptr(), plan.as_mut_ptr()) };
        if epoch == 0 {
            return Err("AX211 packet session refused".into());
        }
        let mut expected = [0u8; 76];
        expected[4] = 1; // ADD context 0
        expected[8] = 6;
        expected[12] = 1; // 2.4 GHz
        expected[32..40].copy_from_slice(&[0x17, 5, epoch as u8, 0, 36, 0, 0, 3]);
        expected[44] = 1; // station mask
        expected[56] = (super::DEPTH.ilog2() - 3) as u8;
        let mut reply = [0u8; 16];
        reply[0] = 12;
        reply[4..8].copy_from_slice(&plan[32..36]);
        reply[8] = QUEUE;
        reply[12..14].copy_from_slice(&START.to_le_bytes());
        // SAFETY: only the sixteen bytes of this local response are read.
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

    pub(super) fn complete(&mut self, request: TxRequest, delivered: bool) -> Option<u64> {
        let mut reply = [0u8; 56];
        reply[0] = 52;
        reply[4..8].copy_from_slice(&request.header);
        let body = &mut reply[8..];
        body[0] = 1;
        body[36] = QUEUE;
        body[40] = if delivered { 1 } else { 0x82 };
        body[42..44].copy_from_slice(&request.header[2..]);
        body[44..46].copy_from_slice(&request.next.to_le_bytes());
        let mut resolved = u64::MAX;
        // SAFETY: the response and disjoint output live for this synchronous call.
        let result = unsafe {
            WfSimComplete(
                self.ptr.as_ptr(),
                request.epoch,
                request.generation,
                reply.as_ptr(),
                reply.len(),
                &mut resolved,
            )
        };
        let expected = if delivered { 1 } else { 2 };
        (result == expected && resolved != u64::MAX).then_some(resolved)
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
