// Link test only. Reject entry before framework registration. Keep this
// separate so the linker must actually resolve the lifecycle and IRQ path.
#include <ntddk.h>
#include <wdf.h>
#include "lifecycle-kmdf.h"

const WF_RADIO_SOURCE *WfRadioSource(void)
{
    return WfLifecycleControl();
}
