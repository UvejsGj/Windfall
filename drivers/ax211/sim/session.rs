// SPDX-License-Identifier: GPL-2.0-only
//! Own one in-memory instance of the driver's packet lifecycle per endpoint.
use std::{ffi::c_void, ptr::NonNull};

unsafe extern "C" {
    fn WfSimCreate() -> *mut c_void;
    fn WfSimBoot(state: *mut c_void, sender: *const u8) -> u64;
    fn WfSimRetire(state: *mut c_void, epoch: u64, ticket: u64) -> i32;
    fn WfSimStop(state: *mut c_void);
    fn WfSimDestroy(state: *mut c_void);
}

pub(super) struct Session {
    pub(super) ptr: NonNull<c_void>,
    pub(super) epoch: u64,
}

// SAFETY: the allocation is exclusively owned, has no thread-affine resources,
// and is only mutated under the link mutex once shared.
unsafe impl Send for Session {}

impl Session {
    pub(super) fn new() -> Result<Self, String> {
        // SAFETY: a non-null result transfers sole ownership until Drop.
        let ptr = NonNull::new(unsafe { WfSimCreate() }).ok_or("AX211 packet allocation failed")?;
        Ok(Self { ptr, epoch: 0 })
    }

    pub(super) fn start(&mut self, sender: &[u8; 6]) -> Result<(), String> {
        // SAFETY: the shim copies the six bytes during this call.
        let epoch = unsafe { WfSimBoot(self.ptr.as_ptr(), sender.as_ptr()) };
        if epoch == 0 {
            return Err("AX211 packet session refused".into());
        }
        self.epoch = epoch;
        Ok(())
    }

    pub(super) fn retire(&mut self, ticket: u64) -> bool {
        // SAFETY: the allocation remains live and exclusively borrowed.
        unsafe { WfSimRetire(self.ptr.as_ptr(), self.epoch, ticket) != 0 }
    }

    pub(super) fn stop(&mut self) {
        // SAFETY: stopping is idempotent and retains the allocation.
        unsafe { WfSimStop(self.ptr.as_ptr()) };
        self.epoch = 0;
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        // SAFETY: the matching create call succeeded and no references escape.
        unsafe { WfSimDestroy(self.ptr.as_ptr()) };
    }
}
