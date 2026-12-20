// Build the portable decoder with kernel compiler rules and static analysis.
// No WDF entry point and no device access. Neither driver links this object.
#include <ntddk.h>
#include "packet.h"

WF_PACKET_KIND WfDecodeOfflinePacket(const unsigned char *bytes, size_t length, WF_PACKET *result)
{
    return WfDecodeAwdlRx(bytes, length, result);
}
