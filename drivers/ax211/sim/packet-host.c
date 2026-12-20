// SPDX-License-Identifier: GPL-2.0-only
// Only the user-mode simulator links this shim. No WDK or device interface.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include "transmit.h"

_Static_assert(sizeof(WF_TX_PLAN) == 2392 && offsetof(WF_TX_PLAN, bytes) == 12,
               "Check Rust TxPlan layout");

unsigned WfSimPrepareTx(const unsigned char *frame, size_t length, const unsigned char sender[6],
                        unsigned channel, unsigned index, WF_TX_PLAN *out)
{
    return (unsigned)WfPrepareAwdlTx(frame, length, sender, channel, index, out);
}

_Static_assert(sizeof(WF_PACKET) == 2368 && offsetof(WF_PACKET, payload) == 20,
               "Check Rust Packet layout");

unsigned WfSimDecode(const unsigned char *wire, size_t size, WF_PACKET *packet)
{
    return (unsigned)WfDecodeAwdlRx(wire, size, packet);
}
