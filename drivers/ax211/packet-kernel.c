// Build the portable decoder with kernel compiler rules and static analysis.
// No WDF entry point and no device access. Neither driver links this object.
#include <ntddk.h>
#include "rx-snapshot.h"

WF_PACKET_KIND WfDecodeOfflinePacket(const unsigned char *bytes, size_t length, WF_PACKET *result)
{
    return WfDecodeAwdlRx(bytes, length, result);
}

int WfDecodeOfflineSnapshot(WF_RX *rx, WF_RX_RESULT_SET *out)
{
    return WfDecodeRxSnapshot(rx, out);
}
