// Build the portable decoder with kernel compiler rules and static analysis.
// No WDF entry point and no device access. Neither driver links this object.
#include <ntddk.h>
#include "rx-snapshot.h"
#include "transmit.h"
#include "pnvm-wait.h"

// Compile and analyze the passive capture path. No interrupt or device.
WF_PNVM_RESULT WfOfflineCalibrationCapture(WF_PNVM_WAIT *wait, WF_PNVM_ID request,
                                           unsigned tick, const unsigned char *record, size_t bytes)
{
    return WfPnvmCapture(wait, request, tick, record, bytes);
}

WF_PNVM_RESULT WfOfflineCalibrationDispatch(WF_PNVM_WAIT *wait, WF_PNVM_ID request, unsigned tick)
{
    return WfPnvmDispatch(wait, request, tick);
}

WF_PACKET_KIND WfPlanOfflineTx(const unsigned char *frame, size_t length,
                              const unsigned char sender[6], unsigned channel,
                              unsigned index, WF_TX_PLAN *plan)
{
    return WfPrepareAwdlTx(frame, length, sender, channel, index, plan);
}

WF_PACKET_KIND WfDecodeOfflinePacket(const unsigned char *bytes, size_t length, WF_PACKET *result)
{
    return WfDecodeAwdlRx(bytes, length, result);
}

int WfDecodeOfflineSnapshot(WF_RX *rx, WF_RX_RESULT_SET *out)
{
    return WfDecodeRxSnapshot(rx, out);
}
