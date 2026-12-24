/*
 * PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Driver entry, miniport lifecycle and transmit queue
 * COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 */

#include "ar5212.h"

#define NDEBUG
#include <debug.h>

static NDIS_HANDLE AtwMiniportDriverHandle;

PVOID
AtwAllocate(
    _In_ SIZE_T Size)
{
    PVOID Buffer = ExAllocatePoolWithTag(NonPagedPool, Size, ATW_TAG);

    if (Buffer)
        RtlZeroMemory(Buffer, Size);
    return Buffer;
}

VOID
AtwFree(
    _In_opt_ PVOID Buffer)
{
    if (Buffer)
        ExFreePoolWithTag(Buffer, ATW_TAG);
}

VOID
AtwSleep(
    _In_ ULONG Milliseconds)
{
    LARGE_INTEGER Interval;

    Interval.QuadPart = -(LONGLONG)Milliseconds * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &Interval);
}

VOID
AtwWakeWorker(
    _In_ PATW_ADAPTER Adapter)
{
    KeSetEvent(&Adapter->WorkerEvent, IO_NETWORK_INCREMENT, FALSE);
}

static
ULONG
AtwNetBufferCount(
    _In_ PNET_BUFFER_LIST Nbl)
{
    PNET_BUFFER NetBuffer;
    ULONG Count = 0;

    for (NetBuffer = NET_BUFFER_LIST_FIRST_NB(Nbl); NetBuffer; NetBuffer = NET_BUFFER_NEXT_NB(NetBuffer))
        Count++;

    return Count;
}

static
VOID
AtwCompleteNbls(
    _In_ PATW_ADAPTER Adapter,
    _In_opt_ PNET_BUFFER_LIST Nbls,
    _In_ NDIS_STATUS Status,
    _In_ BOOLEAN AtDispatch)
{
    PNET_BUFFER_LIST Nbl;

    if (!Nbls)
        return;

    for (Nbl = Nbls; Nbl; Nbl = NET_BUFFER_LIST_NEXT_NBL(Nbl))
        NET_BUFFER_LIST_STATUS(Nbl) = Status;

    NdisMSendNetBufferListsComplete(Adapter->MiniportAdapterHandle,
                                    Nbls,
                                    AtDispatch ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0);
}

VOID
AtwTxPump(
    _In_ PATW_ADAPTER Adapter,
    _In_ BOOLEAN AtDispatch)
{
    PNET_BUFFER_LIST Nbl, Failed = NULL;
    PDOT11_EXTSTA_SEND_CONTEXT SendContext;
    PNET_BUFFER NetBuffer, Next;
    BOOLEAN Exempt;
    ULONG Count;

    for (;;)
    {
        NdisAcquireSpinLock(&Adapter->TxLock);
        Nbl = Adapter->TxQueueHead;
        if (!Nbl)
        {
            NdisReleaseSpinLock(&Adapter->TxLock);
            break;
        }
        NdisReleaseSpinLock(&Adapter->TxLock);

        Count = AtwNetBufferCount(Nbl);
        if (Count > ATW_TX_URBS || Adapter->LinkState != AtwLinkAssociated || !Adapter->DataPathRunning)
        {
            NdisAcquireSpinLock(&Adapter->TxLock);
            Adapter->TxQueueHead = NET_BUFFER_LIST_NEXT_NBL(Nbl);
            if (!Adapter->TxQueueHead)
                Adapter->TxQueueTail = NULL;
            NdisReleaseSpinLock(&Adapter->TxLock);
            NET_BUFFER_LIST_NEXT_NBL(Nbl) = Failed;
            Failed = Nbl;
            continue;
        }

        if (AtwFreeTxCount(Adapter) < Count)
            break;

        NdisAcquireSpinLock(&Adapter->TxLock);
        if (Adapter->TxQueueHead != Nbl)
        {
            NdisReleaseSpinLock(&Adapter->TxLock);
            continue;
        }
        Adapter->TxQueueHead = NET_BUFFER_LIST_NEXT_NBL(Nbl);
        if (!Adapter->TxQueueHead)
            Adapter->TxQueueTail = NULL;
        NdisReleaseSpinLock(&Adapter->TxLock);
        NET_BUFFER_LIST_NEXT_NBL(Nbl) = NULL;

        SendContext = NET_BUFFER_LIST_INFO(Nbl, MediaSpecificInformation);
        Exempt = SendContext && SendContext->usExemptionActionType == DOT11_EXEMPT_ALWAYS;

        for (NetBuffer = NET_BUFFER_LIST_FIRST_NB(Nbl); NetBuffer; NetBuffer = Next)
        {
            Next = NET_BUFFER_NEXT_NB(NetBuffer);
            if (!NT_SUCCESS(AtwSendNetBuffer(Adapter, NetBuffer, Exempt, Next ? NULL : Nbl)) && !Next)
            {
                NET_BUFFER_LIST_NEXT_NBL(Nbl) = Failed;
                Failed = Nbl;
            }
        }
    }

    AtwCompleteNbls(Adapter, Failed, NDIS_STATUS_FAILURE, AtDispatch);
}

static
VOID
NTAPI
AtwMiniportSendNetBufferLists(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ PNET_BUFFER_LIST NetBufferLists,
    _In_ NDIS_PORT_NUMBER PortNumber,
    _In_ ULONG SendFlags)
{
    PATW_ADAPTER Adapter = MiniportAdapterContext;
    BOOLEAN AtDispatch = NDIS_TEST_SEND_AT_DISPATCH_LEVEL(SendFlags) ? TRUE : FALSE;
    PNET_BUFFER_LIST Tail;

    UNREFERENCED_PARAMETER(PortNumber);

    if (!Adapter->DataPathRunning || Adapter->Halting)
    {
        AtwCompleteNbls(Adapter, NetBufferLists, NDIS_STATUS_PAUSED, AtDispatch);
        return;
    }

    if (Adapter->LinkState != AtwLinkAssociated)
    {
        AtwCompleteNbls(Adapter, NetBufferLists, NDIS_STATUS_MEDIA_DISCONNECTED, AtDispatch);
        return;
    }

    for (Tail = NetBufferLists; NET_BUFFER_LIST_NEXT_NBL(Tail); Tail = NET_BUFFER_LIST_NEXT_NBL(Tail))
    {
    }

    NdisAcquireSpinLock(&Adapter->TxLock);
    if (Adapter->TxQueueTail)
        NET_BUFFER_LIST_NEXT_NBL(Adapter->TxQueueTail) = NetBufferLists;
    else
        Adapter->TxQueueHead = NetBufferLists;
    Adapter->TxQueueTail = Tail;
    NdisReleaseSpinLock(&Adapter->TxLock);

    AtwTxPump(Adapter, AtDispatch);
}

static
VOID
NTAPI
AtwMiniportCancelSend(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ PVOID CancelId)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(CancelId);
}

static
VOID
AtwFlushTxQueue(
    _In_ PATW_ADAPTER Adapter,
    _In_ NDIS_STATUS Status)
{
    PNET_BUFFER_LIST Nbls;

    NdisAcquireSpinLock(&Adapter->TxLock);
    Nbls = Adapter->TxQueueHead;
    Adapter->TxQueueHead = NULL;
    Adapter->TxQueueTail = NULL;
    NdisReleaseSpinLock(&Adapter->TxLock);

    AtwCompleteNbls(Adapter, Nbls, Status, FALSE);
}

static
NDIS_STATUS
AtwSetRegistrationAttributes(
    _In_ PATW_ADAPTER Adapter)
{
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES Registration;

    RtlZeroMemory(&Registration, sizeof(Registration));
    Registration.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    Registration.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1;
    Registration.Header.Size = sizeof(Registration);
    Registration.MiniportAdapterContext = Adapter;
    Registration.AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_NO_HALT_ON_SUSPEND |
                                  NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE |
                                  NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER;
    Registration.InterfaceType = NdisInterfacePci;

    return NdisMSetMiniportAttributes(Adapter->MiniportAdapterHandle,
                                      (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&Registration);
}

static
NDIS_STATUS
AtwSetAttributes(
    _In_ PATW_ADAPTER Adapter)
{
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES General;

    RtlZeroMemory(&General, sizeof(General));
    General.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    General.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1;
    General.Header.Size = sizeof(General);
    General.MediaType = NdisMediumNative802_11;
    General.PhysicalMediumType = NdisPhysicalMediumNative802_11;
    General.MtuSize = ATW_MTU_SIZE;
    General.MaxXmitLinkSpeed = ATW_LINK_SPEED_BPS;
    General.MaxRcvLinkSpeed = ATW_LINK_SPEED_BPS;
    General.XmitLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    General.RcvLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    General.MediaConnectState = MediaConnectStateDisconnected;
    General.MediaDuplexState = MediaDuplexStateFull;
    General.LookaheadSize = ATW_MAX_80211_FRAME;
    General.MacOptions = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                         NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                         NDIS_MAC_OPTION_NO_LOOPBACK;
    General.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED |
                                     NDIS_PACKET_TYPE_MULTICAST |
                                     NDIS_PACKET_TYPE_ALL_MULTICAST |
                                     NDIS_PACKET_TYPE_BROADCAST;
    General.MaxMulticastListSize = 32;
    General.MacAddressLength = ATW_ADDRESS_LENGTH;
    RtlCopyMemory(General.PermanentMacAddress, Adapter->PermanentAddress, ATW_ADDRESS_LENGTH);
    RtlCopyMemory(General.CurrentMacAddress, Adapter->CurrentAddress, ATW_ADDRESS_LENGTH);
    General.AccessType = NET_IF_ACCESS_BROADCAST;
    General.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    General.ConnectionType = NET_IF_CONNECTION_DEDICATED;
    General.IfType = IF_TYPE_IEEE80211;
    General.IfConnectorPresent = TRUE;
    General.SupportedOidList = AtwSupportedOids;
    General.SupportedOidListLength = AtwSupportedOidCount * sizeof(NDIS_OID);

    return NdisMSetMiniportAttributes(Adapter->MiniportAdapterHandle,
                                      (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&General);
}

static
VOID
AtwReleaseAdapter(
    _In_ PATW_ADAPTER Adapter)
{
    if (Adapter->WorkerThread)
    {
        Adapter->WorkerStop = TRUE;
        AtwWakeWorker(Adapter);
        KeWaitForSingleObject(&Adapter->WorkerStopped, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Adapter->WorkerThread);
        Adapter->WorkerThread = NULL;
    }

    Adapter->Halting = TRUE;
    AtwHardwareShutdown(Adapter);
    AtwFlushTxQueue(Adapter, NDIS_STATUS_FAILURE);

    if (Adapter->RxNblPool)
        NdisFreeNetBufferListPool(Adapter->RxNblPool);

    AtwPciCleanup(Adapter);
    NdisFreeSpinLock(&Adapter->Lock);
    NdisFreeSpinLock(&Adapter->TxLock);
    NdisFreeSpinLock(&Adapter->RxLock);
    AtwFree(Adapter);
}

static
NDIS_STATUS
NTAPI
AtwMiniportInitializeEx(
    _In_ NDIS_HANDLE MiniportAdapterHandle,
    _In_ NDIS_HANDLE MiniportDriverContext,
    _In_ PNDIS_MINIPORT_INIT_PARAMETERS InitParameters)
{
    NET_BUFFER_LIST_POOL_PARAMETERS PoolParameters;
    PDEVICE_OBJECT FunctionalDeviceObject, NextDeviceObject;
    HANDLE ThreadHandle;
    PATW_ADAPTER Adapter;
    NDIS_STATUS Status;
    NTSTATUS NtStatus;

    UNREFERENCED_PARAMETER(MiniportDriverContext);

    Adapter = AtwAllocate(sizeof(*Adapter));
    if (!Adapter)
        return NDIS_STATUS_RESOURCES;

    Adapter->MiniportAdapterHandle = MiniportAdapterHandle;
    NdisAllocateSpinLock(&Adapter->Lock);
    NdisAllocateSpinLock(&Adapter->TxLock);
    NdisAllocateSpinLock(&Adapter->RxLock);
    KeInitializeMutex(&Adapter->HwLock, 0);
    KeInitializeEvent(&Adapter->WorkerEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Adapter->WorkerStopped, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->MlmeEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Adapter->SaeEvent, SynchronizationEvent, FALSE);

    Adapter->OperationMode = DOT11_OPERATION_MODE_EXTENSIBLE_STATION;
    Adapter->CurrentPhyType = dot11_phy_type_erp;
    Adapter->RadioOn = TRUE;
    Adapter->AutoConfigEnabled = TRUE;
    Adapter->RtsThreshold = 2347;
    Adapter->FragmentationThreshold = 2346;
    Adapter->DesiredBssType = dot11_BSS_type_infrastructure;
    Adapter->AuthAlgorithm = DOT11_AUTH_ALGO_80211_OPEN;
    Adapter->UnicastCipher = DOT11_CIPHER_ALGO_NONE;
    Adapter->MulticastCipher = DOT11_CIPHER_ALGO_NONE;
    Adapter->LinkState = AtwLinkIdle;

    NdisMGetDeviceProperty(MiniportAdapterHandle,
                           &Adapter->PhysicalDeviceObject,
                           &FunctionalDeviceObject,
                           &NextDeviceObject,
                           NULL,
                           NULL);

    Status = AtwSetRegistrationAttributes(Adapter);
    if (Status != NDIS_STATUS_SUCCESS)
        goto Fail;

    Status = AtwPciInitialize(Adapter, InitParameters);
    if (Status != NDIS_STATUS_SUCCESS)
    {
        DPRINT1("AR5212: PCI setup failed 0x%08lx\n", Status);
        goto Fail;
    }

    NtStatus = AtwHardwareInitialize(Adapter);
    if (!NT_SUCCESS(NtStatus))
    {
        DPRINT1("AR5212: hardware initialization failed 0x%08lx\n", NtStatus);
        Status = NDIS_STATUS_HARD_ERRORS;
        goto Fail;
    }

    RtlZeroMemory(&PoolParameters, sizeof(PoolParameters));
    PoolParameters.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    PoolParameters.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    PoolParameters.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    PoolParameters.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    PoolParameters.fAllocateNetBuffer = TRUE;
    PoolParameters.PoolTag = ATW_TAG;
    Adapter->RxNblPool = NdisAllocateNetBufferListPool(MiniportAdapterHandle, &PoolParameters);
    if (!Adapter->RxNblPool)
    {
        Status = NDIS_STATUS_RESOURCES;
        goto Fail;
    }

    Status = AtwSetAttributes(Adapter);
    if (Status != NDIS_STATUS_SUCCESS)
        goto Fail;

    NtStatus = PsCreateSystemThread(&ThreadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL, AtwWorkerThread, Adapter);
    if (!NT_SUCCESS(NtStatus))
    {
        Status = NDIS_STATUS_RESOURCES;
        goto Fail;
    }

    ObReferenceObjectByHandle(ThreadHandle, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID*)&Adapter->WorkerThread, NULL);
    ZwClose(ThreadHandle);

    AtwStartReceive(Adapter);
    DPRINT1("AR5212: adapter ready\n");
    return NDIS_STATUS_SUCCESS;

Fail:
    AtwReleaseAdapter(Adapter);
    return Status;
}

static
VOID
NTAPI
AtwMiniportHaltEx(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ NDIS_HALT_ACTION HaltAction)
{
    PATW_ADAPTER Adapter = MiniportAdapterContext;

    UNREFERENCED_PARAMETER(HaltAction);

    Adapter->DataPathRunning = FALSE;
    AtwReleaseAdapter(Adapter);
}

static
NDIS_STATUS
NTAPI
AtwMiniportPauseEx(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ PNDIS_MINIPORT_PAUSE_PARAMETERS PauseParameters)
{
    PATW_ADAPTER Adapter = MiniportAdapterContext;
    ULONG Wait;

    UNREFERENCED_PARAMETER(PauseParameters);

    Adapter->DataPathRunning = FALSE;
    AtwFlushTxQueue(Adapter, NDIS_STATUS_PAUSED);
    for (Wait = 0; Wait < 500 && (Adapter->RxIndicated || Adapter->TxPending); Wait++)
        AtwSleep(2);

    return NDIS_STATUS_SUCCESS;
}

static
NDIS_STATUS
NTAPI
AtwMiniportRestartEx(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ PNDIS_MINIPORT_RESTART_PARAMETERS RestartParameters)
{
    PATW_ADAPTER Adapter = MiniportAdapterContext;

    UNREFERENCED_PARAMETER(RestartParameters);

    Adapter->DataPathRunning = TRUE;
    AtwIndicateLinkState(Adapter, Adapter->LinkState == AtwLinkAssociated);
    return NDIS_STATUS_SUCCESS;
}

static
VOID
NTAPI
AtwMiniportShutdownEx(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ NDIS_SHUTDOWN_ACTION ShutdownAction)
{
    PATW_ADAPTER Adapter = MiniportAdapterContext;

    UNREFERENCED_PARAMETER(ShutdownAction);

    Adapter->DataPathRunning = FALSE;
}

static
VOID
NTAPI
AtwMiniportDevicePnpEventNotify(
    _In_ NDIS_HANDLE MiniportAdapterContext,
    _In_ PNET_DEVICE_PNP_EVENT NetDevicePnPEvent)
{
    PATW_ADAPTER Adapter = MiniportAdapterContext;

    if (NetDevicePnPEvent->DevicePnPEvent == NdisDevicePnPEventSurpriseRemoved)
    {
        Adapter->Halting = TRUE;
        Adapter->DataPathRunning = FALSE;
    }
}

static
VOID
NTAPI
AtwMiniportUnload(
    _In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);

    if (AtwMiniportDriverHandle)
    {
        NdisMDeregisterMiniportDriver(AtwMiniportDriverHandle);
        AtwMiniportDriverHandle = NULL;
    }
}

NTSTATUS
NTAPI
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS Characteristics;

    RtlZeroMemory(&Characteristics, sizeof(Characteristics));
    Characteristics.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    Characteristics.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    Characteristics.Header.Size = sizeof(Characteristics);
    Characteristics.MajorNdisVersion = 6;
    Characteristics.MinorNdisVersion = 20;
    Characteristics.MajorDriverVersion = 1;
    Characteristics.MinorDriverVersion = 0;
    Characteristics.InitializeHandlerEx = AtwMiniportInitializeEx;
    Characteristics.HaltHandlerEx = AtwMiniportHaltEx;
    Characteristics.UnloadHandler = AtwMiniportUnload;
    Characteristics.PauseHandler = AtwMiniportPauseEx;
    Characteristics.RestartHandler = AtwMiniportRestartEx;
    Characteristics.OidRequestHandler = AtwMiniportOidRequest;
    Characteristics.SendNetBufferListsHandler = AtwMiniportSendNetBufferLists;
    Characteristics.ReturnNetBufferListsHandler = AtwMiniportReturnNetBufferLists;
    Characteristics.CancelSendHandler = AtwMiniportCancelSend;
    Characteristics.DevicePnPEventNotifyHandler = AtwMiniportDevicePnpEventNotify;
    Characteristics.ShutdownHandlerEx = AtwMiniportShutdownEx;
    Characteristics.CancelOidRequestHandler = AtwMiniportCancelOidRequest;

    return NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL, &Characteristics, &AtwMiniportDriverHandle);
}
