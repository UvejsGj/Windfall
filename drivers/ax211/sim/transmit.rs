// SPDX-License-Identifier: GPL-2.0-only
//! Validate the host C command layout before delivering a frame in memory.
//! The virtual link has no firmware queue, physical addresses or radio.
use super::MAX_FRAME;
use radio_phy::PhyError;

#[repr(C)]
struct TxPlan {
    span: [u32; 3],
    bytes: [u8; 32 + MAX_FRAME + 2],
}

const _: () = assert!(size_of::<TxPlan>() == 2392 && std::mem::offset_of!(TxPlan, bytes) == 12);

unsafe extern "C" {
    fn WfSimPrepareTx(
        frame: *const u8,
        length: usize,
        sender: *const u8,
        channel: u32,
        index: u32,
        out: *mut TxPlan,
    ) -> u32;
}

pub(super) fn prepare(
    frame: &[u8],
    sender: &[u8; 6],
    channel: u8,
    index: u8,
) -> Result<Vec<u8>, PhyError> {
    let len = frame.len();
    if !(24..=MAX_FRAME).contains(&len) {
        return Err(PhyError::InvalidFrame(len));
    }
    let mut storage = std::mem::MaybeUninit::<TxPlan>::uninit();
    // SAFETY: both inputs are live for this call and disjoint from the output.
    // The host shim checks the same layout and retains no references.
    let kind = unsafe {
        WfSimPrepareTx(
            frame.as_ptr(),
            len,
            sender.as_ptr(),
            channel.into(),
            index.into(),
            storage.as_mut_ptr(),
        )
    };
    if !matches!(kind, 2 | 3) {
        return Err(PhyError::InvalidFrame(len));
    }
    // SAFETY: on success the C function has initialized the whole output.
    let plan = unsafe { storage.assume_init() };
    let bytes = &plan.bytes;
    let (header, aligned, flags) = if frame[0] == 0x88 {
        (26, 28, 0x2d00u32)
    } else {
        (24, 24, 0x0c00u32)
    };
    // Treat all return values as untrusted. Only index using local bounds.
    if len < header
        || kind != if frame[0] == 0xd0 { 2 } else { 3 }
        || plan.span != [20, (12 + aligned) as u32, (len - header) as u32]
        || bytes[..4] != [0x1c, 0, index, 1]
        || bytes[4..6] != (len as u16).to_le_bytes()
        || bytes[6..8] != [2, 0]
        || bytes[8..12] != flags.to_le_bytes()
        || bytes[12..32] != [0; 20]
        || bytes[32 + header..32 + aligned].iter().any(|&b| b != 0)
    {
        return Err(PhyError::Transport("AX211 command layout mismatch".into()));
    }

    let mut payload = Vec::with_capacity(len);
    payload.extend_from_slice(&bytes[32..32 + header]);
    let body = 32 + aligned;
    payload.extend_from_slice(&bytes[body..body + len - header]);
    if payload != frame {
        return Err(PhyError::Transport("AX211 transmit mismatch".into()));
    }
    Ok(payload)
}
