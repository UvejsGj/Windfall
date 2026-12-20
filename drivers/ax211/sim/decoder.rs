// SPDX-License-Identifier: GPL-2.0-only
//! Give the host-compiled AX211 decoder a simulated RX_MPDU notification.
//! The descriptor is synthetic. The frame comes from the actual AWDL engine.
use super::{MAX_FRAME, Session};
use radio_phy::{PhyError, RxFrame};

#[repr(C)]
struct Packet {
    length: u32,
    channel: u32,
    device_time: u32,
    rate_flags: u32,
    rssi_dbm: i32,
    payload: [u8; MAX_FRAME],
}

const _: () = assert!(size_of::<Packet>() == 2368 && std::mem::offset_of!(Packet, payload) == 20);

unsafe extern "C" {
    fn WfSimPostRx(
        state: *mut std::ffi::c_void,
        epoch: u64,
        ticket: *mut u64,
        post: *mut u8,
    ) -> u32;
    fn WfSimDecode(
        state: *mut std::ffi::c_void,
        epoch: u64,
        ticket: u64,
        cd: *const u8,
        cd_bytes: usize,
        wire: *const u8,
        size: usize,
        packet: *mut Packet,
    ) -> u32;
}

pub(super) fn post(session: &mut Session) -> Option<u64> {
    let mut ticket = u64::MAX;
    let mut td = [0u8; 16];
    // SAFETY: both outputs are disjoint and match the C record sizes.
    let kind = unsafe {
        WfSimPostRx(
            session.ptr.as_ptr(),
            session.epoch,
            &mut ticket,
            td.as_mut_ptr(),
        )
    };
    let slot = ticket % super::DEPTH as u64;
    let mut expected = [0u8; 16];
    expected[0] = (slot + 1) as u8;
    expected[8..].copy_from_slice(&(slot * 4096).to_le_bytes());
    (kind == 6 && td == expected && ticket != u64::MAX).then_some(ticket)
}

pub(super) fn receive(
    session: &mut Session,
    ticket: u64,
    mut frame: RxFrame,
) -> Result<Option<RxFrame>, PhyError> {
    let len = frame.payload.len();
    // Align the body of QoS data to a dword and simulate an included FCS.
    // This tests stripping both without claiming any real CRC measurement.
    let qos = frame.payload.first() == Some(&0x88);
    let header = if qos { 26 } else { 24 };
    let mut cd = [0u8; 32];
    cd[4] = (ticket % super::DEPTH as u64 + 1) as u8;
    let mut packet = std::mem::MaybeUninit::<Packet>::uninit();
    if !(header..=MAX_FRAME).contains(&len) {
        // Consume the reserved page even if no valid MPDU can be built.
        // SAFETY: the zero-length input is never read.
        let kind = unsafe {
            WfSimDecode(
                session.ptr.as_ptr(),
                session.epoch,
                ticket,
                cd.as_ptr(),
                cd.len(),
                std::ptr::null(),
                0,
                packet.as_mut_ptr(),
            )
        };
        return Err(if kind == 0 {
            PhyError::InvalidFrame(len)
        } else {
            PhyError::NotReady
        });
    }
    let pad = if qos { 2 } else { 0 };
    let mpdu = len + pad + 4;
    let mut wire = [0u8; 72 + MAX_FRAME + 6];
    wire[..4].copy_from_slice(&((68 + mpdu) as u32).to_le_bytes());
    wire[4] = 0xc1;
    wire[7] = 0x80;
    wire[8..10].copy_from_slice(&(mpdu as u16).to_le_bytes());
    wire[10] = 0x20;
    wire[11] = if qos { 0x20 } else { 0 };
    wire[20] = 3;
    wire[48] = frame.rssi_dbm.unsigned_abs();
    wire[50] = frame.channel;
    wire[52..56].copy_from_slice(&frame.tsf_us.to_le_bytes());
    wire[72..72 + header].copy_from_slice(&frame.payload[..header]);
    wire[72 + header + pad..72 + pad + len].copy_from_slice(&frame.payload[header..]);
    wire[72 + mpdu - 4..72 + mpdu].fill(0xcc);
    // SAFETY: wire is readable for the exact notification length. The disjoint
    // output has the C layout checked on both sides. The synchronous decoder
    // clears the entire output before parsing and retains no pointers.
    let kind = unsafe {
        WfSimDecode(
            session.ptr.as_ptr(),
            session.epoch,
            ticket,
            cd.as_ptr(),
            cd.len(),
            wire.as_ptr(),
            72 + mpdu,
            packet.as_mut_ptr(),
        )
    };
    match kind {
        1 => return Ok(None),
        4 | 7 => return Err(PhyError::NotReady),
        2 | 3 => {}
        _ => return Err(PhyError::InvalidFrame(len)),
    }
    // SAFETY: both success codes mean the decoder initialized every field.
    let decoded = unsafe { packet.assume_init() };
    if decoded.length as usize != len
        || decoded.channel != u32::from(frame.channel)
        || decoded.device_time != frame.tsf_us
        || decoded.rssi_dbm != i32::from(frame.rssi_dbm)
        || decoded.payload[..len] != frame.payload
    {
        return Err(PhyError::Transport("AX211 receive mismatch".into()));
    }
    frame.payload.copy_from_slice(&decoded.payload[..len]);
    Ok(Some(frame))
}
