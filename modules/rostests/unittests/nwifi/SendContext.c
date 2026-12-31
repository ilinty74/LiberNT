/*
 * PROJECT:     LiberNT API tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Test the extended station send context that nwifi attaches to frames
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include <apitest.h>
#include <windef.h>
#include <winbase.h>
#include <windot11.h>
#include <nwifi_frame.h>

static
VOID
TestSendContext(
    _In_ USHORT ExemptionActionType)
{
    DOT11_EXTSTA_SEND_CONTEXT SendContext;

    FillMemory(&SendContext, sizeof(SendContext), 0xCC);
    NwifiInitExtStaSendContext(&SendContext, ExemptionActionType);

    ok_int(SendContext.Header.Type, NDIS_OBJECT_TYPE_DEFAULT);
    ok_int(SendContext.Header.Revision, DOT11_EXTSTA_SEND_CONTEXT_REVISION_1);
    ok_int(SendContext.Header.Size, sizeof(DOT11_EXTSTA_SEND_CONTEXT));
    ok_int(SendContext.usExemptionActionType, ExemptionActionType);
    ok(SendContext.uPhyId == DOT11_PHY_ID_ANY, "uPhyId is %lu, expected DOT11_PHY_ID_ANY\n", SendContext.uPhyId);
    ok_long(SendContext.uDelayedSleepValue, 0);
    ok_ptr(SendContext.pvMediaSpecificInfo, NULL);
    ok_long(SendContext.uSendFlags, 0);
}

START_TEST(SendContext)
{
    TestSendContext(DOT11_EXEMPT_NO_EXEMPTION);
    TestSendContext(DOT11_EXEMPT_ALWAYS);
}
