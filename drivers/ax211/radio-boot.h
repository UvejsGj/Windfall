// Private passive interface between KMDF startup and the packet library.
// No IOCTL, register address, file name or user buffer crosses it.
#pragma once
#include "calibration.h"
#include "channel.h"
#include "pnvm-wait.h"
#include "stream.h"
#include "queue-renew.h"

// CPU-owned snapshots. The producer puts the request captured at issue
// beside each notification. Never assign a request when draining a page.
typedef struct {
    unsigned bytes, count;
    WF_PNVM_ID first, owner[WF_PAGE_RECORDS];
    unsigned char data[WF_RX_COPY_BYTES];
} WF_RADIO_PAGE;

typedef struct {
    WF_PNVM_ID owner;
    unsigned nvmBytes, mccBytes;
    unsigned char nvm[WF_NVM_V4_BYTES], mcc[WF_MCC_MAX_BYTES];
} WF_RADIO_CHANNEL;

typedef struct {
    unsigned char pnvm[WF_PNVM_SIZE];
    unsigned char profile[WF_PNVM_SIZE];
    WF_RADIO_PAGE page;
    WF_RADIO_CHANNEL channel;
} WF_RADIO_SCRATCH;

// Internal CPU packet operations. The provider must drain all calls and
// release this table and the device on detach, including a failed attach.
typedef struct {
    WF_PACKET_ID (*open)(WDFDEVICE, const unsigned char *, const unsigned char *, unsigned, unsigned, WF_QUEUE_PLAN *);
    int (*bind)(WDFDEVICE, WF_PACKET_ID, const unsigned char *, size_t, const WF_QUEUE_PLAN *);
    WF_PACKET_KIND (*tx)(WDFDEVICE, WF_PACKET_ID, const unsigned char *, size_t, unsigned, WF_PACKET_ID *, WF_TX_PLAN *);
    WF_PACKET_KIND (*postRx)(WDFDEVICE, WF_PACKET_ID, WF_PACKET_ID *, WF_RX_POST *);
    WF_STREAM_RESULT (*submit)(WDFDEVICE, const WF_STREAM_CONTEXT *, unsigned, const unsigned char *, size_t, WF_STREAM_WAKE *);
    WF_STREAM_RESULT (*next)(WDFDEVICE, WF_PACKET_ID, WF_PACKET_ID *, WF_PACKET *);
    int (*expired)(WDFDEVICE, WF_PACKET_ID);
    int (*revoke)(WDFDEVICE, WF_PACKET_ID);
    // The mapped path receives only trusted ownership metadata. Its page
    // comes from the completion ring. Only the CPU fixture accepts submit.
    WF_STREAM_RESULT (*receive)(WDFDEVICE, const WF_STREAM_CONTEXT *, unsigned, WF_STREAM_WAKE *);
    // After the queue handshake only. Exclusive receive mode until D0 exit.
    int (*startRx)(WDFDEVICE, WF_PACKET_ID);
    // Mapped lab only. Stage sends and consume their in-order responses
    // on queue zero. The optional runtime hook is internal to the driver.
    int (*startDuplex)(WDFDEVICE, WF_PACKET_ID);
} WF_RADIO_PACKETS;

// A command completion cannot establish retirement of the data DMA.
// The separate stop observer must supply independent unwrapped positions
// and a strictly advancing fence for this exact mapping and REMOVE.
typedef struct {
    WF_PACKET_ID request, mapping, serial, producer, consumer;
    unsigned slot, stopped, queue, position;
} WF_SCHED_FENCE;

typedef struct {
    // Nonblocking pointer publication under the packet lock. No reentry.
    // The provider must reject loss or expiry at the point of publication.
    NTSTATUS (*publish)(WDFDEVICE, unsigned, ULONGLONG);
    // Same lock and no-wait rule. Receive only queue ID and next 16-bit
    // position. This is not a caller-supplied register or DMA address.
    NTSTATUS (*send)(WDFDEVICE, unsigned, unsigned, ULONGLONG);
    // Synchronous at PASSIVE_LEVEL without either lock. No retained
    // pointers or PnP reentry. Success requires positive DMA retirement.
    // Only a fresh correlation token is passed. The observer must count
    // locally since the mapping began, including every 16-bit wrap.
    NTSTATUS (*retire)(WDFDEVICE, WF_PACKET_ID, ULONGLONG, WF_SCHED_FENCE *);
} WF_SCHED_IO;

typedef struct {
    WF_RENEW_COMMAND command;
    WF_PACKET_ID mapping, epoch, token, fence;
    WF_PACKET_ID base, published, confirmed;
    unsigned char *ring;
    unsigned next, retiring, staged;
} WF_SCHED_RING;

// The caller owns immutable images for the entire device lifetime. Operations
// are synchronous at PASSIVE_LEVEL with a common absolute deadline in 100 ns
// units. No operation may retain a buffer or use it for DMA. Issue snapshots
// the last already-produced sequence before publishing the request. Sequence
// numbers start at 1, are contiguous through the response, and never wrap.
// The PCIe control implementation is confined to the offline link target.
typedef struct {
    const unsigned char *image, *pnvm;
    size_t imageBytes, pnvmBytes;
    NTSTATUS (*issue)(WDFDEVICE, WF_PNVM_ID request, ULONGLONG deadline,
                      const unsigned char *data, WF_PROFILE_COPY layout, WF_PNVM_ID *fence);
    NTSTATUS (*read)(WDFDEVICE, ULONGLONG deadline, WF_RADIO_PAGE *page);
    NTSTATUS (*channels)(WDFDEVICE, WF_PNVM_ID request, ULONGLONG deadline, WF_RADIO_CHANNEL *out);
    NTSTATUS (*attach)(WDFDEVICE, const WF_RADIO_PACKETS *packets);
    void (*detach)(WDFDEVICE);
    // Optional offline scheduler. Synchronous with no packet/IRQ lock
    // held. Return an issue-bound result before the absolute deadline.
    // Cannot keep either pointer or call back into PnP. NULL keeps the cap.
    NTSTATUS (*renew)(WDFDEVICE, const WF_RENEW_COMMAND *, ULONGLONG, WF_RENEW_REPLY *);
    // Alternative mapped scheduler. The inert Windows source supplies neither.
    const WF_SCHED_IO *runtime;
} WF_RADIO_SOURCE;

// Inspect the whole frozen page before accepting a matching record. An
// unrelated notification cannot mask a corrupt suffix or a second reply.
static inline WF_PNVM_RESULT WfRadioPage(const WF_RADIO_PAGE *p, WF_PNVM_ID fence,
    WF_PNVM_ID *last, WF_PNVM_WAIT *wait, unsigned now)
{
    if (!p->count || p->count > WF_PAGE_RECORDS || p->bytes > sizeof(p->data) ||
        !p->first || p->first <= *last || p->first > ~0ULL - (p->count - 1u) ||
        (*last ? p->first - *last != 1 : p->first - 1 > fence))
        return WfPnvmFailed;
    const unsigned char *match = NULL;
    unsigned offset = 0;
    for (unsigned i = 0; i < p->count; ++i) {
        if (offset + WF_FW_PREFIX > p->bytes) return WfPnvmFailed;
        const unsigned char *record = p->data + offset;
        unsigned length = (WfDword(record) & 0x3fffu) + 4u;
        if (offset + length > p->bytes || !WfFwRecord(record, length)) return WfPnvmFailed;
        if (p->first + i > fence) {
            if (WfStreamClass(record) == WfRecordAlive || WfInvalidatesRadio(record))
                return WfPnvmFailed;
            if (p->owner[i] == wait->request && record[4] == 0xfe && record[5] == 12) {
                if (match || length != WF_PNVM_STATUS_BYTES) return WfPnvmFailed;
                match = record;
            }
        }
        offset += length;
        if (i + 1 < p->count) offset = WfStreamAlign(offset);
    }
    if (offset != p->bytes) return WfPnvmFailed;
    *last = p->first + (p->count - 1u);
    if (!match) return WfPnvmStale;
    return WfPnvmCapture(wait, wait->request, now, match, WF_PNVM_STATUS_BYTES);
}
