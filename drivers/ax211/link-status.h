// Windows inventory only. Never infer Internet access or permission to
// displace a driver from a link snapshot.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

typedef enum { WfLinkUnknown, WfLinkActive, WfLinkDisconnected } WF_LINK;

static inline WF_LINK WfLinkState(const MIB_IF_ROW2 *row, const GUID *expected)
{
    if (!row || !expected || !IsEqualGUID(&row->InterfaceGuid, expected) ||
        row->Type != IF_TYPE_IEEE80211 || !row->InterfaceAndOperStatusFlags.HardwareInterface)
        return WfLinkUnknown;
    if (row->OperStatus == IfOperStatusUp && row->MediaConnectState == MediaConnectStateConnected)
        return WfLinkActive;
    if (row->OperStatus == IfOperStatusDown && row->MediaConnectState == MediaConnectStateDisconnected)
        return WfLinkDisconnected;
    return WfLinkUnknown;
}
