/*
 * PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     PCI resources, interrupts, DMA rings, transmit and receive,
 *              and the hardware operations the MLME layer needs
 */

#include "ar5212.h"
#include "athhal.h"
#include <rsna_ccmp.h>

#define NDEBUG
#include <debug.h>

#define ATW_IMR (ATH_INT_GLOBAL | ATH_INT_RX | ATH_INT_TX | ATH_INT_RXEOL | ATH_INT_RXORN | ATH_INT_FATAL)

#define GLUE(Adapter) ((PATH_GLUE)(Adapter)->Hal)

static const UCHAR AtwBroadcast[ATW_ADDRESS_LENGTH] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

/* ------------------------------------------------------------------------
 * 802.11 helpers and software CCMP (as in the RT2800 USB miniport)
 * ---------------------------------------------------------------------- */

static
ULONG
AtwFrameHeaderLength(
    _In_reads_bytes_(Length) const UCHAR* Frame,
    _In_ ULONG Length)
{
    ULONG HeaderLength = DOT11_HEADER_LENGTH;

    if (Length < 2)
        return Length;

    if ((Frame[0] & DOT11_FC0_TYPE_MASK) == DOT11_FC0_TYPE_CTRL)
        return min(Length, 16);

    if ((Frame[0] & DOT11_FC0_TYPE_MASK) == DOT11_FC0_TYPE_DATA)
    {
        if ((Frame[1] & (DOT11_FC1_TODS | DOT11_FC1_FROMDS)) == (DOT11_FC1_TODS | DOT11_FC1_FROMDS))
            HeaderLength += ATW_ADDRESS_LENGTH;
        if (Frame[0] & DOT11_QOS_SUBTYPE)
        {
            HeaderLength += 2;
            if (Frame[1] & 0x80)
                HeaderLength += 4;
        }
    }
    else if (Frame[1] & 0x80)
    {
        HeaderLength += 4;
    }

    return min(HeaderLength, Length);
}

/* Unicast replay check, called with Adapter->Lock held. A packet number
 * that does not grow is dropped; but if the counter itself got stuck far
 * ahead (32 authentic frames in a row all look old) resynchronise to the
 * AP instead of silently dropping everything until the next reconnect. */
static
BOOLEAN
AtwCheckUnicastPn(
    _In_ PATW_ADAPTER Adapter,
    _In_ ULONGLONG Pn)
{
    if (Pn > Adapter->DataRxPn)
    {
        Adapter->DataRxPn = Pn;
        Adapter->RxReplayStreak = 0;
        return TRUE;
    }

    Adapter->RxReplayDrops++;
    if (++Adapter->RxReplayStreak == 4 || (Adapter->RxReplayStreak % 8) == 0)
        DPRINT1("AR5212: unicast frame dropped as replay, pn %I64u last %I64u (%lu in a row)\n",
                Pn, Adapter->DataRxPn, Adapter->RxReplayStreak);
    if (Adapter->RxReplayStreak >= 32)
    {
        DPRINT1("AR5212: receive packet number stuck at %I64u, resynchronising to %I64u\n",
                Adapter->DataRxPn, Pn);
        Adapter->DataRxPn = Pn;
        Adapter->RxReplayStreak = 0;
        return TRUE;
    }
    return FALSE;
}

static
BOOLEAN
AtwSoftwareDecrypt(
    _In_ PATW_ADAPTER Adapter,
    _Inout_updates_bytes_(*Length) PUCHAR Frame,
    _Inout_ PULONG Length,
    _In_ BOOLEAN Fallback)
{
    ULONG HeaderLength = AtwFrameHeaderLength(Frame, *Length);
    PUCHAR Body = Frame + HeaderLength;
    BOOLEAN Group = (Frame[4] & 0x01) != 0;
    ULONGLONG Pn = 0;
    UCHAR KeyId, Tk[16];
    BOOLEAN Valid;

    if (*Length < HeaderLength + RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN)
        return FALSE;
    KeyId = Body[3] >> 6;

    NdisAcquireSpinLock(&Adapter->Lock);
    Valid = (Adapter->SoftwareCrypto || Fallback) &&
            (Group ? Adapter->GroupKeyValid[KeyId] : Adapter->MgmtKeyValid);
    if (Valid)
        RtlCopyMemory(Tk, Group ? Adapter->GroupKey[KeyId] : Adapter->MgmtTk, sizeof(Tk));
    NdisReleaseSpinLock(&Adapter->Lock);
    if (!Valid)
        return FALSE;

    Valid = RsnaCcmpDecrypt(Tk, Frame, HeaderLength, Body, *Length - HeaderLength, Body, &Pn) == 0;
    RtlSecureZeroMemory(Tk, sizeof(Tk));
    if (!Valid)
        return FALSE;

    NdisAcquireSpinLock(&Adapter->Lock);
    if (Group)
    {
        Valid = Adapter->GroupKeyValid[KeyId] && Pn > Adapter->GroupRxPn[KeyId];
        if (Valid)
            Adapter->GroupRxPn[KeyId] = Pn;
        else
            Adapter->RxReplayDrops++;
    }
    else
    {
        Valid = AtwCheckUnicastPn(Adapter, Pn);
    }
    NdisReleaseSpinLock(&Adapter->Lock);
    if (!Valid)
        return FALSE;

    Frame[1] &= ~DOT11_FC1_PROTECTED;
    *Length -= RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN;
    return TRUE;
}

static
BOOLEAN
AtwSoftwareEncrypt(
    _In_ PATW_ADAPTER Adapter,
    _Inout_updates_bytes_(*Length + RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN) PUCHAR Frame,
    _Inout_ PULONG Length)
{
    ULONG HeaderLength, BodyLength;
    ULONGLONG Pn = 0;
    UCHAR Tk[16];
    BOOLEAN Valid;

    if ((Frame[0] & DOT11_FC0_TYPE_MASK) != DOT11_FC0_TYPE_DATA || (Frame[4] & 0x01))
        return FALSE;

    NdisAcquireSpinLock(&Adapter->Lock);
    Valid = Adapter->SoftwareCrypto && Adapter->MgmtKeyValid;
    if (Valid)
    {
        Pn = ++Adapter->MgmtTxPn;
        RtlCopyMemory(Tk, Adapter->MgmtTk, sizeof(Tk));
    }
    NdisReleaseSpinLock(&Adapter->Lock);
    if (!Valid)
        return FALSE;

    HeaderLength = AtwFrameHeaderLength(Frame, *Length);
    BodyLength = *Length - HeaderLength;
    RtlMoveMemory(Frame + HeaderLength + RSNA_CCMP_HDR_LEN, Frame + HeaderLength, BodyLength);
    Frame[1] |= DOT11_FC1_PROTECTED;
    RsnaCcmpEncrypt(Tk, Frame, HeaderLength, Pn, 0,
                    Frame + HeaderLength + RSNA_CCMP_HDR_LEN, BodyLength,
                    Frame + HeaderLength);
    RtlSecureZeroMemory(Tk, sizeof(Tk));
    *Length += RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN;
    return TRUE;
}

/* Hardware CCMP: the chip decrypted the body and checked the MIC; what is
 * left is to check the packet number and drop the CCMP header and MIC. */
static
BOOLEAN
AtwHardwareDecap(
    _In_ PATW_ADAPTER Adapter,
    _Inout_updates_bytes_(*Length) PUCHAR Frame,
    _Inout_ PULONG Length)
{
    ULONG HeaderLength = AtwFrameHeaderLength(Frame, *Length);
    PUCHAR Iv = Frame + HeaderLength;
    BOOLEAN Group = (Frame[4] & 0x01) != 0;
    ULONGLONG Pn;
    UCHAR KeyId;
    BOOLEAN Valid;

    if (*Length < HeaderLength + RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN || !(Iv[3] & 0x20))
        return FALSE;
    KeyId = Iv[3] >> 6;
    Pn = (ULONGLONG)Iv[0] | ((ULONGLONG)Iv[1] << 8) | ((ULONGLONG)Iv[4] << 16) |
         ((ULONGLONG)Iv[5] << 24) | ((ULONGLONG)Iv[6] << 32) | ((ULONGLONG)Iv[7] << 40);

    NdisAcquireSpinLock(&Adapter->Lock);
    if (Group)
    {
        Valid = Pn > Adapter->GroupRxPn[KeyId];
        if (Valid)
            Adapter->GroupRxPn[KeyId] = Pn;
        else
            Adapter->RxReplayDrops++;
    }
    else
    {
        Valid = Adapter->PairwiseKeyInstalled && AtwCheckUnicastPn(Adapter, Pn);
    }
    NdisReleaseSpinLock(&Adapter->Lock);
    if (!Valid)
        return FALSE;

    /* Slide the body back over the CCMP header and drop the MIC. */
    RtlMoveMemory(Frame + HeaderLength, Frame + HeaderLength + RSNA_CCMP_HDR_LEN,
                  *Length - HeaderLength - RSNA_CCMP_HDR_LEN - RSNA_CCMP_MIC_LEN);
    *Length -= RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN;
    Frame[1] &= ~DOT11_FC1_PROTECTED;
    return TRUE;
}

/* Hardware CCMP on transmit: insert the CCMP header with the next packet
 * number; the chip encrypts and appends the MIC. Returns the key slot. */
static
LONG
AtwHardwareEncap(
    _In_ PATW_ADAPTER Adapter,
    _Inout_updates_bytes_(*Length + RSNA_CCMP_HDR_LEN) PUCHAR Frame,
    _Inout_ PULONG Length)
{
    ULONG HeaderLength, BodyLength;
    ULONGLONG Pn;
    PUCHAR Iv;
    BOOLEAN Valid;

    if ((Frame[0] & DOT11_FC0_TYPE_MASK) != DOT11_FC0_TYPE_DATA || (Frame[4] & 0x01))
        return -1;

    NdisAcquireSpinLock(&Adapter->Lock);
    Valid = !Adapter->SoftwareCrypto && Adapter->HwCrypto && Adapter->PairwiseKeyInstalled;
    Pn = Valid ? ++Adapter->MgmtTxPn : 0;
    NdisReleaseSpinLock(&Adapter->Lock);
    if (!Valid)
        return -1;

    HeaderLength = AtwFrameHeaderLength(Frame, *Length);
    BodyLength = *Length - HeaderLength;
    RtlMoveMemory(Frame + HeaderLength + RSNA_CCMP_HDR_LEN, Frame + HeaderLength, BodyLength);
    Iv = Frame + HeaderLength;
    Iv[0] = (UCHAR)Pn;
    Iv[1] = (UCHAR)(Pn >> 8);
    Iv[2] = 0;
    Iv[3] = 0x20;                      /* extended IV, key id 0 */
    Iv[4] = (UCHAR)(Pn >> 16);
    Iv[5] = (UCHAR)(Pn >> 24);
    Iv[6] = (UCHAR)(Pn >> 32);
    Iv[7] = (UCHAR)(Pn >> 40);
    Frame[1] |= DOT11_FC1_PROTECTED;
    *Length += RSNA_CCMP_HDR_LEN;
    return ATH_KEYIX_PAIRWISE;
}

/* ------------------------------------------------------------------------
 * Receive ring
 * ---------------------------------------------------------------------- */

static
VOID
AtwRxInitRing(
    _In_ PATW_ADAPTER Adapter)
{
    ULONG i;

    for (i = 0; i < ATW_RX_RING; i++)
    {
        PATW_DMA_SLOT Slot = &Adapter->RxSlot[i];

        AthRxSetupDesc(GLUE(Adapter), Slot->Desc, Slot->DescPhys, Slot->BufferPhys, ATW_RX_BUF_SIZE);
        if (i > 0)
            AthRxLink(Adapter->RxSlot[i - 1].Desc, Slot->DescPhys);
    }
    Adapter->RxNext = 0;
}


static
BOOLEAN
AtwChipDecryptedGroup(
    _In_reads_bytes_(Length) const UCHAR* Frame,
    _In_ ULONG Length)
{
    static const UCHAR Llc[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
    ULONG Hl = AtwFrameHeaderLength((PUCHAR)Frame, Length);

    if (Length < Hl + RSNA_CCMP_HDR_LEN + sizeof(Llc) + RSNA_CCMP_MIC_LEN)
        return FALSE;
    return RtlEqualMemory(Frame + Hl + RSNA_CCMP_HDR_LEN, Llc, sizeof(Llc));
}

static
VOID
AtwHandleFrame(
    _In_ PATW_ADAPTER Adapter,
    _Inout_updates_bytes_(Length) PUCHAR Frame,
    _In_ ULONG Length,
    _In_ const ATH_RX_INFO* Info)
{
    if (Length < 10 || Length > ATW_MAX_80211_FRAME)
        return;

    if ((Frame[0] & DOT11_FC0_TYPE_MASK) == DOT11_FC0_TYPE_MGMT)
    {
        AtwMlmeReceive(Adapter, Frame, Length, Info->Rssi, FALSE);
    }
    else if ((Frame[0] & DOT11_FC0_TYPE_MASK) == DOT11_FC0_TYPE_DATA)
    {
        BOOLEAN Group = (Frame[4] & 0x01) != 0;
        BOOLEAN Delivered = FALSE;

        /* Data from other networks on the channel is none of our business
         * (and cannot be decrypted with our keys). */
        if (Length < DOT11_HEADER_LENGTH || !RtlEqualMemory(Frame + 10, Adapter->ConnectedBssid, ATW_ADDRESS_LENGTH))
            return;
        if (Group)
            Adapter->RxGroupSeen++;
        else
            Adapter->RxUcastSeen++;

        if (Frame[1] & DOT11_FC1_PROTECTED)
        {
            if (Adapter->SoftwareCrypto)
            {
                Delivered = AtwSoftwareDecrypt(Adapter, Frame, &Length, FALSE);
            }
            else if (Info->HwDecrypted)
            {
                Delivered = AtwHardwareDecap(Adapter, Frame, &Length);
            }
            else if (Group && !(Info->Status & (ATH_RXERR_DECRYPT | ATH_RXERR_MIC)) &&
                     AtwChipDecryptedGroup(Frame, Length))
            {
                /* The AR5212 decrypts group frames with the key picked by
                 * key id but reports a key-cache miss, since no address
                 * matched. The body is already plain (MIC still attached). */
                Delivered = AtwHardwareDecap(Adapter, Frame, &Length);
            }
            else
            {
                ULONG Hl = AtwFrameHeaderLength(Frame, Length);
                UCHAR MissKeyId = Length > Hl + 3 ? Frame[Hl + 3] >> 6 : 9;
                UCHAR Iv[4] = { 0 };
                ULONG RawLength = Length;

                if (Length > Hl + 4)
                    RtlCopyMemory(Iv, Frame + Hl, 4);
                Adapter->RxUndecrypted++;
                Delivered = AtwSoftwareDecrypt(Adapter, Frame, &Length, TRUE);
                if (Delivered)
                {
                    Adapter->RxSwRecovered++;
                    if ((Adapter->RxSwRecovered % 16) == 1)
                        DPRINT1("AR5212: %s frame missed by the chip, decrypted in software (%lu)\n",
                                Group ? "group" : "unicast", Adapter->RxSwRecovered);
                }
                else if ((Adapter->RxUndecrypted % 16) == 1)
                {
                    if (Group)
                        DPRINT1("AR5212: group frame fc %02x %02x, header %lu, length %lu, iv %02x %02x %02x %02x, keys valid %u%u%u%u\n",
                                Frame[0], Frame[1], Hl, RawLength, Iv[0], Iv[1], Iv[2], Iv[3],
                                Adapter->GroupKeyValid[0], Adapter->GroupKeyValid[1],
                                Adapter->GroupKeyValid[2], Adapter->GroupKeyValid[3]);
                    DPRINT1("AR5212: protected %s frame from the AP dropped, not decrypted (%lu, status 0x%x, key id %u)\n",
                            Group ? "group" : "unicast", Adapter->RxUndecrypted, Info->Status, MissKeyId);
                }
            }
        }
        else
        {
            Delivered = TRUE;
        }

        if (Delivered)
        {
            if (Group)
                Adapter->RxGroupOk++;
            else
                Adapter->RxUcastOk++;
            AtwReceiveData(Adapter, Frame, Length, Info->Rssi, Info->RateKbps);
        }
    }
}

static
VOID
AtwRxProcess(
    _In_ PATW_ADAPTER Adapter)
{
    ULONG Budget = ATW_RX_RING;
    ULONG LastIndex;

    while (Budget--)
    {
        ULONG Index = Adapter->RxNext;
        PATW_DMA_SLOT Slot = &Adapter->RxSlot[Index];
        PATW_DMA_SLOT Next = &Adapter->RxSlot[(Index + 1) % ATW_RX_RING];
        ATH_RX_INFO Info;
        int Result;

        RtlZeroMemory(&Info, sizeof(Info));
        Result = AthRxProcess(GLUE(Adapter), Slot->Desc, Slot->DescPhys, Next->Desc, &Info);
        if (Result == ATH_DESC_BUSY)
            break;

        if (Result == ATH_DESC_DONE &&
            !(Info.Status & (ATH_RXERR_CRC | ATH_RXERR_PHY | ATH_RXERR_FIFO)) &&
            !Info.More &&
            Info.Length <= ATW_RX_BUF_SIZE)
        {
            AtwHandleFrame(Adapter, Slot->Buffer, Info.Length, &Info);
        }
        else
        {
            Adapter->RxError++;
        }

        /* Give the buffer back: self-link it and hang it after the last one. */
        AthRxSetupDesc(GLUE(Adapter), Slot->Desc, Slot->DescPhys, Slot->BufferPhys, ATW_RX_BUF_SIZE);
        LastIndex = (Index + ATW_RX_RING - 1) % ATW_RX_RING;
        AthRxLink(Adapter->RxSlot[LastIndex].Desc, Slot->DescPhys);

        Adapter->RxNext = (Index + 1) % ATW_RX_RING;
    }
}

/* ------------------------------------------------------------------------
 * Transmit ring: frames are chained through ds_link as they arrive. When
 * the hardware has gone idle (it reached a descriptor whose link was still
 * zero), the first unfinished frame is handed to it again.
 * ---------------------------------------------------------------------- */

static
VOID
AtwTxKickLocked(
    _In_ PATW_ADAPTER Adapter)
{
    PATW_DMA_SLOT Slot;
    ATH_TX_INFO Info;

    if (Adapter->TxCount == 0 || Adapter->Resetting || !Adapter->HardwareReady)
        return;

    /* Still working through the chain: it will pick up what was linked. */
    if (AthTxPending(GLUE(Adapter)))
        return;

    /* Idle. If the oldest frame is already done, its completion is on the
     * way and the DPC will come back here; otherwise restart from it. */
    Slot = &Adapter->TxSlot[Adapter->TxHead];
    if (AthTxProcess(GLUE(Adapter), Slot->Desc, FALSE, &Info) != ATH_DESC_BUSY)
        return;

    if (!AthTxStart(GLUE(Adapter), Slot->DescPhys))
        DPRINT1("AR5212: could not start transmit DMA\n");
}

static
PNET_BUFFER_LIST
AtwTxProcessLocked(
    _In_ PATW_ADAPTER Adapter,
    _In_ BOOLEAN FailAll)
{
    PNET_BUFFER_LIST Done = NULL, *Tail = &Done;

    while (Adapter->TxCount)
    {
        PATW_DMA_SLOT Slot = &Adapter->TxSlot[Adapter->TxHead];
        ATH_TX_INFO Info;
        NDIS_STATUS Status;

        RtlZeroMemory(&Info, sizeof(Info));
        if (FailAll)
        {
            Status = NDIS_STATUS_FAILURE;
            Adapter->TxError++;
        }
        else
        {
            if (AthTxProcess(GLUE(Adapter), Slot->Desc, Slot->RateControlled, &Info) == ATH_DESC_BUSY)
                break;
            Adapter->TxRetries += Info.LongRetries;
            if (Info.FinalSeries)
                Adapter->TxLowerRate++;
            if (Info.Status == 0)
            {
                Status = NDIS_STATUS_SUCCESS;
                Adapter->TxOk++;
            }
            else
            {
                Status = NDIS_STATUS_FAILURE;
                Adapter->TxError++;
            }
        }

        if (Slot->Nbl)
        {
            NET_BUFFER_LIST_STATUS(Slot->Nbl) = Status;
            *Tail = Slot->Nbl;
            Tail = &NET_BUFFER_LIST_NEXT_NBL(Slot->Nbl);
            *Tail = NULL;
            Slot->Nbl = NULL;
        }
        if (!FailAll)
        {
            Adapter->LastTxProgress = KeQueryInterruptTime();
            if (Slot->RateControlled)
                Adapter->TxFailStreak = (Status == NDIS_STATUS_SUCCESS) ? 0 : Adapter->TxFailStreak + 1;
        }
        Slot->InUse = FALSE;
        Adapter->TxHead = (Adapter->TxHead + 1) % ATW_TX_RING;
        Adapter->TxCount--;
        InterlockedDecrement(&Adapter->TxPending);
    }

    if (!FailAll)
        AtwTxKickLocked(Adapter);
    return Done;
}

static
VOID
AtwCompleteSends(
    _In_ PATW_ADAPTER Adapter,
    _In_opt_ PNET_BUFFER_LIST Nbls,
    _In_ BOOLEAN AtDispatch)
{
    if (Nbls)
    {
        NdisMSendNetBufferListsComplete(Adapter->MiniportAdapterHandle, Nbls,
                                        AtDispatch ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0);
    }
}

static
NTSTATUS
AtwQueueFrame(
    _In_ PATW_ADAPTER Adapter,
    _In_ PATW_DMA_SLOT Slot,
    _In_ ULONG Length,
    _In_ BOOLEAN Management,
    _In_opt_ PNET_BUFFER_LIST Nbl)
{
    ULONG HeaderLength = AtwFrameHeaderLength(Slot->Buffer, Length);

    if (!AthTxSetup(GLUE(Adapter), Slot->Desc, Slot->BufferPhys, Slot->Buffer, Length, HeaderLength, Management,
                    Management ? -1 : Slot->KeyIndex))
        return STATUS_UNSUCCESSFUL;

    Slot->Nbl = Nbl;
    Slot->Length = Length;
    Slot->RateControlled = !Management &&
                           (Slot->Buffer[0] & DOT11_FC0_TYPE_MASK) == DOT11_FC0_TYPE_DATA &&
                           !(Slot->Buffer[4] & 0x01);

    /* Chain behind the newest frame; the descriptor must be complete
     * before the hardware can see the link to it. */
    if (Adapter->TxCount)
    {
        ULONG Previous = (Adapter->TxTail + ATW_TX_RING - 1) % ATW_TX_RING;

        KeMemoryBarrier();
        AthTxLink(Adapter->TxSlot[Previous].Desc, Slot->DescPhys);
    }

    if (Adapter->TxCount == 0)
        Adapter->LastTxProgress = KeQueryInterruptTime();
    Adapter->TxTail = (Adapter->TxTail + 1) % ATW_TX_RING;
    Adapter->TxCount++;
    InterlockedIncrement(&Adapter->TxPending);
    Adapter->TxBytes += Length;
    KeMemoryBarrier();
    AtwTxKickLocked(Adapter);
    return STATUS_PENDING;
}

static
PATW_DMA_SLOT
AtwAcquireSlotLocked(
    _In_ PATW_ADAPTER Adapter)
{
    PATW_DMA_SLOT Slot;

    if (!Adapter->HardwareReady || Adapter->Resetting || Adapter->TxCount >= ATW_TX_RING - ATW_TX_GUARD)
        return NULL;
    Slot = &Adapter->TxSlot[Adapter->TxTail];
    if (Slot->InUse)
        return NULL;
    Slot->InUse = TRUE;
    return Slot;
}

NTSTATUS
AtwSendFrame(
    _In_ PATW_ADAPTER Adapter,
    _In_reads_bytes_(Length) const UCHAR* Frame,
    _In_ ULONG Length,
    _In_ BOOLEAN Management,
    _In_opt_ PNET_BUFFER_LIST Nbl)
{
    PATW_DMA_SLOT Slot;
    NTSTATUS Status;

    if (Length < DOT11_HEADER_LENGTH || Length > ATW_MAX_80211_FRAME)
        return STATUS_INVALID_PARAMETER;

    NdisAcquireSpinLock(&Adapter->TxLock);
    Slot = AtwAcquireSlotLocked(Adapter);
    if (!Slot)
    {
        NdisReleaseSpinLock(&Adapter->TxLock);
        return STATUS_DEVICE_BUSY;
    }
    RtlCopyMemory(Slot->Buffer, Frame, Length);
    Slot->KeyIndex = -1;
    Status = AtwQueueFrame(Adapter, Slot, Length, Management, Nbl);
    if (!NT_SUCCESS(Status))
        Slot->InUse = FALSE;
    NdisReleaseSpinLock(&Adapter->TxLock);
    return Status;
}

NTSTATUS
AtwSendNetBuffer(
    _In_ PATW_ADAPTER Adapter,
    _In_ PNET_BUFFER NetBuffer,
    _In_ BOOLEAN Exempt,
    _In_opt_ PNET_BUFFER_LIST Nbl)
{
    ULONG Length = NET_BUFFER_DATA_LENGTH(NetBuffer);
    PATW_DMA_SLOT Slot;
    PUCHAR Data;
    NTSTATUS Status;

    if (Length < DOT11_HEADER_LENGTH || Length + RSNA_CCMP_HDR_LEN + RSNA_CCMP_MIC_LEN > ATW_TX_BUF_SIZE)
        return STATUS_INVALID_PARAMETER;

    /* The whole copy (and the software CCMP pass) runs under TxLock: it is
     * short, and it keeps the slot order equal to the order of the chain. */
    NdisAcquireSpinLock(&Adapter->TxLock);
    Slot = AtwAcquireSlotLocked(Adapter);
    if (!Slot)
    {
        NdisReleaseSpinLock(&Adapter->TxLock);
        return STATUS_DEVICE_BUSY;
    }

    Data = NdisGetDataBuffer(NetBuffer, Length, Slot->Buffer, 1, 0);
    if (!Data)
    {
        Slot->InUse = FALSE;
        NdisReleaseSpinLock(&Adapter->TxLock);
        return STATUS_INVALID_PARAMETER;
    }
    if (Data != Slot->Buffer)
        RtlCopyMemory(Slot->Buffer, Data, Length);

    Slot->KeyIndex = -1;
    if (!Exempt)
    {
        if (Adapter->SoftwareCrypto)
            AtwSoftwareEncrypt(Adapter, Slot->Buffer, &Length);
        else
            Slot->KeyIndex = AtwHardwareEncap(Adapter, Slot->Buffer, &Length);
    }

    Status = AtwQueueFrame(Adapter, Slot, Length, FALSE, Nbl);
    if (!NT_SUCCESS(Status))
        Slot->InUse = FALSE;
    NdisReleaseSpinLock(&Adapter->TxLock);
    return Status;
}

ULONG
AtwFreeTxCount(
    _In_ PATW_ADAPTER Adapter)
{
    ULONG Count;

    NdisAcquireSpinLock(&Adapter->TxLock);
    Count = (Adapter->HardwareReady && !Adapter->Resetting) ? ATW_TX_RING - ATW_TX_GUARD - Adapter->TxCount : 0;
    NdisReleaseSpinLock(&Adapter->TxLock);
    return Count;
}

/* ------------------------------------------------------------------------
 * Interrupts
 * ---------------------------------------------------------------------- */

static
BOOLEAN
NTAPI
AtwIsr(
    _In_ NDIS_HANDLE MiniportInterruptContext,
    _Out_ PBOOLEAN QueueDefaultInterruptDpc,
    _Out_ PULONG TargetProcessors)
{
    PATW_ADAPTER Adapter = MiniportInterruptContext;
    ULONG Status;

    *QueueDefaultInterruptDpc = FALSE;
    *TargetProcessors = 0;

    if (!Adapter->Hal || Adapter->Resetting)
        return FALSE;
    if (!AthInterruptPending(GLUE(Adapter)))
        return FALSE;

    Status = AthGetInterrupts(GLUE(Adapter)) & Adapter->ImrMask;
    InterlockedOr(&Adapter->PendingIsr, (LONG)Status);
    *QueueDefaultInterruptDpc = TRUE;
    return TRUE;
}

static
VOID
NTAPI
AtwIsrDpc(
    _In_ NDIS_HANDLE MiniportInterruptContext,
    _In_ PVOID MiniportDpcContext,
    _In_ PVOID ReceiveThrottleParameters,
    _In_ PVOID NdisReserved2)
{
    PATW_ADAPTER Adapter = MiniportInterruptContext;
    PNET_BUFFER_LIST Done = NULL;
    ULONG Status;

    UNREFERENCED_PARAMETER(MiniportDpcContext);
    UNREFERENCED_PARAMETER(ReceiveThrottleParameters);
    UNREFERENCED_PARAMETER(NdisReserved2);

    Status = (ULONG)InterlockedExchange(&Adapter->PendingIsr, 0);

    /* Receive under RxLock only: the MLME layer may transmit from here. */
    if (Status & (ATH_INT_RX | ATH_INT_RXEOL | ATH_INT_RXORN))
    {
        NdisDprAcquireSpinLock(&Adapter->RxLock);
        if (!Adapter->Resetting && Adapter->HardwareReady)
        {
            AtwRxProcess(Adapter);
            if (Status & (ATH_INT_RXEOL | ATH_INT_RXORN))
            {
                Adapter->RxOverruns++;
                /* Ran out of descriptors: restart at the next one to fill. */
                AthRxStart(GLUE(Adapter), Adapter->RxSlot[Adapter->RxNext].DescPhys);
            }
        }
        NdisDprReleaseSpinLock(&Adapter->RxLock);
    }

    if (Status & (ATH_INT_TX | ATH_INT_TXDESC))
    {
        NdisDprAcquireSpinLock(&Adapter->TxLock);
        if (!Adapter->Resetting && Adapter->HardwareReady)
            Done = AtwTxProcessLocked(Adapter, FALSE);
        NdisDprReleaseSpinLock(&Adapter->TxLock);
    }

    if (Status & ATH_INT_FATAL)
        DPRINT1("AR5212: fatal interrupt, status 0x%08lx\n", Status);

    AtwCompleteSends(Adapter, Done, TRUE);
    if (Done && !Adapter->Halting)
        AtwTxPump(Adapter, TRUE);
}

/* ------------------------------------------------------------------------
 * Reset: everything that touches the rings runs under TxLock with the
 * hardware interrupts masked, as FreeBSD ath_reset does under its locks.
 * ---------------------------------------------------------------------- */

static
BOOLEAN
AtwResetLocked(
    _In_ PATW_ADAPTER Adapter,
    _In_ ULONG Channel,
    _In_ BOOLEAN FastChange,
    _Out_ PNET_BUFFER_LIST* Failed)
{
    int HalStatus = 0;
    BOOLEAN Ok;

    Adapter->Resetting = TRUE;
    AthSetInterrupts(GLUE(Adapter), 0);
    AthTxStop(GLUE(Adapter));
    AthRxStop(GLUE(Adapter));
    *Failed = AtwTxProcessLocked(Adapter, TRUE);

    Ok = AthReset(GLUE(Adapter), Channel, FastChange, &HalStatus) != 0;
    if (!Ok)
    {
        DPRINT1("AR5212: reset to channel %lu failed (HAL status %d)\n", Channel, HalStatus);
        if (FastChange)
            Ok = AthReset(GLUE(Adapter), Channel, FALSE, &HalStatus) != 0;
    }

    if (Ok)
    {
        Adapter->CurrentChannel = Channel;
        AthSetMacAddress(GLUE(Adapter), Adapter->CurrentAddress);
        AthSetBssid(GLUE(Adapter), Adapter->Bssid, Adapter->Aid);
        AtwRxInitRing(Adapter);
        AthRxStart(GLUE(Adapter), Adapter->RxSlot[0].DescPhys);
        AthSetRxFilter(GLUE(Adapter), Adapter->RxFilter);
        Adapter->TxHead = Adapter->TxTail = Adapter->TxCount = 0;
        Adapter->ImrMask = ATW_IMR;
        AthSetInterrupts(GLUE(Adapter), Adapter->ImrMask);
    }

    Adapter->Resetting = FALSE;
    return Ok;
}

static
BOOLEAN
AtwReset(
    _In_ PATW_ADAPTER Adapter,
    _In_ ULONG Channel,
    _In_ BOOLEAN FastChange)
{
    PNET_BUFFER_LIST Failed = NULL;
    BOOLEAN Ok;

    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    NdisAcquireSpinLock(&Adapter->RxLock);
    NdisDprAcquireSpinLock(&Adapter->TxLock);
    Ok = AtwResetLocked(Adapter, Channel, FastChange, &Failed);
    NdisDprReleaseSpinLock(&Adapter->TxLock);
    NdisReleaseSpinLock(&Adapter->RxLock);
    KeReleaseMutex(&Adapter->HwLock, FALSE);

    AtwCompleteSends(Adapter, Failed, FALSE);
    return Ok;
}

/* ------------------------------------------------------------------------
 * Operations used by the MLME layer
 * ---------------------------------------------------------------------- */

VOID
AtwSetChannel(
    _In_ PATW_ADAPTER Adapter,
    _In_ ULONG Channel)
{
    if (!Adapter->Hal || !AthHasChannel(GLUE(Adapter), Channel))
        return;
    if (Adapter->HardwareReady && Adapter->CurrentChannel == Channel)
        return;
    AtwReset(Adapter, Channel, TRUE);
}

VOID
AtwSetBssid(
    _In_ PATW_ADAPTER Adapter,
    _In_reads_bytes_opt_(ATW_ADDRESS_LENGTH) const UCHAR* Bssid)
{
    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    RtlCopyMemory(Adapter->Bssid, Bssid ? Bssid : AtwBroadcast, ATW_ADDRESS_LENGTH);
    if (!Bssid)
        Adapter->Aid = 0;
    if (Adapter->HardwareReady)
        AthSetBssid(GLUE(Adapter), Adapter->Bssid, Adapter->Aid);
    KeReleaseMutex(&Adapter->HwLock, FALSE);
}

VOID
AtwSetRxFilter(
    _In_ PATW_ADAPTER Adapter,
    _In_ BOOLEAN Scanning)
{
    UNREFERENCED_PARAMETER(Scanning);

    /* Beacons from every BSS: the scan list and beacon-loss detection both
     * rely on them. */
    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    Adapter->RxFilter = ATH_RXF_UCAST | ATH_RXF_MCAST | ATH_RXF_BCAST | ATH_RXF_BEACON;
    if (Adapter->HardwareReady)
        AthSetRxFilter(GLUE(Adapter), Adapter->RxFilter);
    KeReleaseMutex(&Adapter->HwLock, FALSE);
}

VOID
AtwSetAssociated(
    _In_ PATW_ADAPTER Adapter,
    _In_ BOOLEAN Associated,
    _In_ USHORT BeaconInterval)
{
    UNREFERENCED_PARAMETER(BeaconInterval);

    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    Adapter->Aid = Associated ? (Adapter->AssociationId & 0x3fff) : 0;
    if (Adapter->HardwareReady)
        AthSetBssid(GLUE(Adapter), Adapter->Bssid, Adapter->Aid);
    KeReleaseMutex(&Adapter->HwLock, FALSE);
}

NTSTATUS
AtwInstallKey(
    _In_ PATW_ADAPTER Adapter,
    _In_ BOOLEAN Pairwise,
    _In_ ULONG KeyIndex,
    _In_ ULONG Cipher,
    _In_reads_bytes_(KeyLength) const UCHAR* Key,
    _In_ ULONG KeyLength,
    _In_reads_bytes_opt_(ATW_ADDRESS_LENGTH) const UCHAR* Peer)
{
    ULONG Slot = Pairwise ? ATH_KEYIX_PAIRWISE : KeyIndex;
    BOOLEAN Ok;

    if (Cipher != ATW_CIPHER_AES || KeyLength != 16 || (!Pairwise && KeyIndex >= 4))
        return STATUS_NOT_SUPPORTED;

    if (Adapter->SoftwareCrypto || !Adapter->HwCrypto)
    {
        /* Software path: oid.c keeps the key itself. */
        if (Pairwise)
            Adapter->PairwiseKeyInstalled = TRUE;
        return STATUS_SUCCESS;
    }

    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    Ok = AthSetCcmpKey(GLUE(Adapter), Slot, Key, Pairwise ? (Peer ? Peer : Adapter->ConnectedBssid) : NULL) != 0;
    KeReleaseMutex(&Adapter->HwLock, FALSE);
    if (!Ok)
    {
        DPRINT1("AR5212: key cache slot %lu refused the key\n", Slot);
        return STATUS_UNSUCCESSFUL;
    }

    NdisAcquireSpinLock(&Adapter->Lock);
    if (Pairwise)
    {
        Adapter->PairwiseKeyInstalled = TRUE;
        Adapter->DataRxPn = 0;
    }
    else
    {
        /* Kept in software too: frames the chip misses in its key cache
         * (status KEYMISS) are decrypted in software instead of dropped. */
        RtlCopyMemory(Adapter->GroupKey[KeyIndex], Key, 16);
        Adapter->GroupRxPn[KeyIndex] = 0;
        Adapter->GroupKeyValid[KeyIndex] = TRUE;
    }
    NdisReleaseSpinLock(&Adapter->Lock);
    return STATUS_SUCCESS;
}

VOID
AtwRemoveKeys(
    _In_ PATW_ADAPTER Adapter)
{
    if (Adapter->HwCrypto && Adapter->Hal && KeGetCurrentIrql() == PASSIVE_LEVEL)
    {
        ULONG i;

        KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
        for (i = 0; i < 4; i++)
            AthClearKey(GLUE(Adapter), i);
        AthClearKey(GLUE(Adapter), ATH_KEYIX_PAIRWISE);
        KeReleaseMutex(&Adapter->HwLock, FALSE);
    }

    NdisAcquireSpinLock(&Adapter->Lock);
    Adapter->PairwiseKeyInstalled = FALSE;
    Adapter->MgmtKeyValid = FALSE;
    Adapter->IgtkValid = FALSE;
    RtlSecureZeroMemory(Adapter->MgmtTk, sizeof(Adapter->MgmtTk));
    RtlSecureZeroMemory(Adapter->Igtk, sizeof(Adapter->Igtk));
    RtlZeroMemory(Adapter->GroupKeyValid, sizeof(Adapter->GroupKeyValid));
    RtlSecureZeroMemory(Adapter->GroupKey, sizeof(Adapter->GroupKey));
    NdisReleaseSpinLock(&Adapter->Lock);
}

/* Called from the worker thread about once a second. */
VOID
AtwPeriodic(
    _In_ PATW_ADAPTER Adapter)
{
    ULONGLONG Now = KeQueryInterruptTime();
    ULONGLONG Interval;

    if (!Adapter->HardwareReady || Adapter->Scanning)
        return;

    /* Transmit watchdog: frames queued but none finished for 3 s means the
     * queue is stuck; reset the chip on the same channel (keys survive). */
    {
        BOOLEAN Stuck;

        NdisAcquireSpinLock(&Adapter->TxLock);
        Stuck = Adapter->TxCount != 0 && Now - Adapter->LastTxProgress > 3ULL * 10000000ULL;
        NdisReleaseSpinLock(&Adapter->TxLock);
        if (Stuck)
        {
            Adapter->TxStalls++;
            DPRINT1("AR5212: transmit queue stuck, resetting the chip (%lu)\n", Adapter->TxStalls);
            AtwReset(Adapter, Adapter->CurrentChannel, FALSE);
            Adapter->LastTxProgress = Now;
        }
    }

    /* The AP no longer acknowledges anything we send while its beacons
     * still arrive: treat it as lost so Native Wi-Fi reconnects. */
    if (Adapter->LinkState == AtwLinkAssociated && Adapter->TxFailStreak >= 30)
    {
        DPRINT1("AR5212: %lu frames in a row not acknowledged, dropping the association\n", Adapter->TxFailStreak);
        Adapter->TxFailStreak = 0;
        AtwLeave(Adapter, TRUE, DOT11_ASSOC_STATUS_UNREACHABLE);
        return;
    }

    if (Adapter->LinkState == AtwLinkAssociated && Now - Adapter->LastStats >= 10ULL * 10000000ULL)
    {
        ULONG Seconds = Adapter->LastStats ? (ULONG)((Now - Adapter->LastStats) / 10000000ULL) : 10;

        DPRINT1("AR5212: rate %u kbit/s, tx %I64u ok %I64u err (%lu retries, %lu at a lower rate), "
                "rx %I64u ok %I64u err, %lu rx overruns, %lu tx stalls, dropped %lu replay %lu undecrypted (%lu recovered), from AP unicast %lu/%lu group %lu/%lu, %lu/%lu kB/s out/in\n",
                AthCurrentRateKbps(GLUE(Adapter)), Adapter->TxOk, Adapter->TxError,
                Adapter->TxRetries, Adapter->TxLowerRate, Adapter->RxOk, Adapter->RxError,
                Adapter->RxOverruns, Adapter->TxStalls,
                Adapter->RxReplayDrops, Adapter->RxUndecrypted, Adapter->RxSwRecovered,
                Adapter->RxUcastOk, Adapter->RxUcastSeen, Adapter->RxGroupOk, Adapter->RxGroupSeen,
                (ULONG)((Adapter->TxBytes - Adapter->StatsTxBytes) / 1024 / max(Seconds, 1)),
                (ULONG)((Adapter->RxBytes - Adapter->StatsRxBytes) / 1024 / max(Seconds, 1)));
        Adapter->LastStats = Now;
        Adapter->StatsTxBytes = Adapter->TxBytes;
        Adapter->StatsRxBytes = Adapter->RxBytes;
    }

    Interval = Adapter->LongCalibrationDone ? 30ULL * 10000000ULL : 1ULL * 10000000ULL;
    if (Now - Adapter->LastCalibration < Interval)
        return;

    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    NdisAcquireSpinLock(&Adapter->RxLock);
    NdisDprAcquireSpinLock(&Adapter->TxLock);
    if (!Adapter->Resetting)
    {
        AthCalibrate(GLUE(Adapter), !Adapter->LongCalibrationDone);
        AthAniPoll(GLUE(Adapter));
    }
    NdisDprReleaseSpinLock(&Adapter->TxLock);
    NdisReleaseSpinLock(&Adapter->RxLock);
    KeReleaseMutex(&Adapter->HwLock, FALSE);

    Adapter->LongCalibrationDone = TRUE;
    Adapter->LastCalibration = Now;
}

/* ------------------------------------------------------------------------
 * Start/stop
 * ---------------------------------------------------------------------- */

NTSTATUS
AtwStartReceive(
    _In_ PATW_ADAPTER Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);
    return STATUS_SUCCESS;
}

VOID
AtwStopIo(
    _In_ PATW_ADAPTER Adapter)
{
    PNET_BUFFER_LIST Failed = NULL;

    if (!Adapter->Hal)
        return;

    KeWaitForSingleObject(&Adapter->HwLock, Executive, KernelMode, FALSE, NULL);
    NdisAcquireSpinLock(&Adapter->RxLock);
    NdisDprAcquireSpinLock(&Adapter->TxLock);
    Adapter->Resetting = TRUE;
    AthSetInterrupts(GLUE(Adapter), 0);
    AthTxStop(GLUE(Adapter));
    AthRxStop(GLUE(Adapter));
    Failed = AtwTxProcessLocked(Adapter, TRUE);
    Adapter->HardwareReady = FALSE;
    NdisDprReleaseSpinLock(&Adapter->TxLock);
    NdisReleaseSpinLock(&Adapter->RxLock);
    KeReleaseMutex(&Adapter->HwLock, FALSE);

    AtwCompleteSends(Adapter, Failed, FALSE);
}

NTSTATUS
AtwHardwareInitialize(
    _In_ PATW_ADAPTER Adapter)
{
    ULONG Channel = 1;

    if (!AthInitChannels(GLUE(Adapter)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Adapter->DualBand = AthDualBand(GLUE(Adapter)) ? TRUE : FALSE;
    Adapter->HwCrypto = AthCcmpSupported(GLUE(Adapter)) ? TRUE : FALSE;

    if (AthSetupTxQueue(GLUE(Adapter)) < 0)
    {
        DPRINT1("AR5212: no transmit queue\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlCopyMemory(Adapter->Bssid, AtwBroadcast, ATW_ADDRESS_LENGTH);
    Adapter->RxFilter = ATH_RXF_UCAST | ATH_RXF_MCAST | ATH_RXF_BCAST | ATH_RXF_BEACON;

    Adapter->HardwareReady = TRUE;
    if (!AtwReset(Adapter, Channel, FALSE))
    {
        Adapter->HardwareReady = FALSE;
        return STATUS_ADAPTER_HARDWARE_ERROR;
    }

    DPRINT1("AR5212: %s ready, MAC %02x:%02x:%02x:%02x:%02x:%02x, %s\n",
            AthChipName(GLUE(Adapter)),
            Adapter->CurrentAddress[0], Adapter->CurrentAddress[1], Adapter->CurrentAddress[2],
            Adapter->CurrentAddress[3], Adapter->CurrentAddress[4], Adapter->CurrentAddress[5],
            Adapter->DualBand ? "2.4 and 5 GHz" : "2.4 GHz");
    DPRINT1("AR5212: CCMP %s\n", Adapter->HwCrypto ? "in hardware" : "in software");
    return STATUS_SUCCESS;
}

VOID
AtwHardwareShutdown(
    _In_ PATW_ADAPTER Adapter)
{
    AtwStopIo(Adapter);
}

/* ------------------------------------------------------------------------
 * PCI setup
 * ---------------------------------------------------------------------- */

static
VOID
AtwPciQuirks(
    _In_ PATW_ADAPTER Adapter)
{
    UCHAR Value;
    USHORT Command;

    /* As FreeBSD ath_pci_setup: bus mastering on, a cache line size the
     * DMA engine can work with, and no PCI retry timeout (it interferes
     * with C3 states). */
    if (NdisMGetBusData(Adapter->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG,
                        FIELD_OFFSET(PCI_COMMON_CONFIG, Command), &Command, sizeof(Command)) == sizeof(Command))
    {
        if ((Command & (PCI_ENABLE_BUS_MASTER | PCI_ENABLE_MEMORY_SPACE)) !=
            (PCI_ENABLE_BUS_MASTER | PCI_ENABLE_MEMORY_SPACE))
        {
            Command |= PCI_ENABLE_BUS_MASTER | PCI_ENABLE_MEMORY_SPACE;
            NdisMSetBusData(Adapter->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG,
                            FIELD_OFFSET(PCI_COMMON_CONFIG, Command), &Command, sizeof(Command));
        }
    }

    if (NdisMGetBusData(Adapter->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG,
                        FIELD_OFFSET(PCI_COMMON_CONFIG, CacheLineSize), &Value, 1) == 1 && Value == 0)
    {
        Value = 32 / 4;
        NdisMSetBusData(Adapter->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG,
                        FIELD_OFFSET(PCI_COMMON_CONFIG, CacheLineSize), &Value, 1);
    }

    Value = 0;
    NdisMSetBusData(Adapter->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 0x41, &Value, 1);
}

static
NDIS_STATUS
AtwAllocateRings(
    _In_ PATW_ADAPTER Adapter)
{
    ULONG DescSize = (AthDescriptorSize() + 31) & ~31u;
    ULONG i;
    PUCHAR Desc, RxBuf, TxBuf;
    ULONG DescPhys, RxPhys, TxPhys;

    Adapter->DescLength = DescSize * (ATW_RX_RING + ATW_TX_RING);
    NdisMAllocateSharedMemory(Adapter->MiniportAdapterHandle, Adapter->DescLength, FALSE,
                              &Adapter->DescVirt, &Adapter->DescPhys);
    NdisMAllocateSharedMemory(Adapter->MiniportAdapterHandle, ATW_RX_BUF_SIZE * ATW_RX_RING, TRUE,
                              &Adapter->RxBufVirt, &Adapter->RxBufPhys);
    NdisMAllocateSharedMemory(Adapter->MiniportAdapterHandle, ATW_TX_BUF_SIZE * ATW_TX_RING, TRUE,
                              &Adapter->TxBufVirt, &Adapter->TxBufPhys);
    if (!Adapter->DescVirt || !Adapter->RxBufVirt || !Adapter->TxBufVirt)
        return NDIS_STATUS_RESOURCES;

    if (Adapter->DescPhys.HighPart || Adapter->RxBufPhys.HighPart || Adapter->TxBufPhys.HighPart)
    {
        DPRINT1("AR5212: DMA memory above 4 GB, the chip cannot reach it\n");
        return NDIS_STATUS_RESOURCES;
    }

    RtlZeroMemory(Adapter->DescVirt, Adapter->DescLength);
    Desc = Adapter->DescVirt;
    DescPhys = Adapter->DescPhys.LowPart;
    RxBuf = Adapter->RxBufVirt;
    RxPhys = Adapter->RxBufPhys.LowPart;
    TxBuf = Adapter->TxBufVirt;
    TxPhys = Adapter->TxBufPhys.LowPart;

    for (i = 0; i < ATW_RX_RING; i++)
    {
        Adapter->RxSlot[i].Desc = (struct ath_desc*)Desc;
        Adapter->RxSlot[i].DescPhys = DescPhys;
        Adapter->RxSlot[i].Buffer = RxBuf + i * ATW_RX_BUF_SIZE;
        Adapter->RxSlot[i].BufferPhys = RxPhys + i * ATW_RX_BUF_SIZE;
        Desc += DescSize;
        DescPhys += DescSize;
    }
    for (i = 0; i < ATW_TX_RING; i++)
    {
        Adapter->TxSlot[i].Desc = (struct ath_desc*)Desc;
        Adapter->TxSlot[i].DescPhys = DescPhys;
        Adapter->TxSlot[i].Buffer = TxBuf + i * ATW_TX_BUF_SIZE;
        Adapter->TxSlot[i].BufferPhys = TxPhys + i * ATW_TX_BUF_SIZE;
        Desc += DescSize;
        DescPhys += DescSize;
    }
    return NDIS_STATUS_SUCCESS;
}

NDIS_STATUS
AtwPciInitialize(
    _In_ PATW_ADAPTER Adapter,
    _In_ PNDIS_MINIPORT_INIT_PARAMETERS InitParameters)
{
    PNDIS_RESOURCE_LIST Resources = InitParameters->AllocatedResources;
    NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS Interrupt;
    NDIS_SG_DMA_DESCRIPTION Dma;
    PCI_COMMON_HEADER Header;
    NDIS_STATUS Status;
    int HalStatus = 0;
    ULONG i;

    if (NdisMGetBusData(Adapter->MiniportAdapterHandle, PCI_WHICHSPACE_CONFIG, 0,
                        &Header, sizeof(Header)) != sizeof(Header) ||
        Header.VendorID != 0x168c)
    {
        DPRINT1("AR5212: not an Atheros PCI function\n");
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }
    Adapter->DeviceId = Header.DeviceID;

    for (i = 0; Resources && i < Resources->Count; i++)
    {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor = &Resources->PartialDescriptors[i];

        if (Descriptor->Type == CmResourceTypeMemory && !Adapter->RegisterLength)
        {
            Adapter->RegisterPhys = Descriptor->u.Memory.Start;
            Adapter->RegisterLength = Descriptor->u.Memory.Length;
        }
    }
    if (!Adapter->RegisterLength)
    {
        DPRINT1("AR5212: no register window\n");
        return NDIS_STATUS_RESOURCES;
    }

    Status = NdisMMapIoSpace((PVOID*)&Adapter->Registers, Adapter->MiniportAdapterHandle,
                             Adapter->RegisterPhys, Adapter->RegisterLength);
    if (Status != NDIS_STATUS_SUCCESS)
        return Status;

    AtwPciQuirks(Adapter);

    /* 32-bit bus master: shared memory comes from below 4 GB. */
    RtlZeroMemory(&Dma, sizeof(Dma));
    Dma.Header.Type = NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION;
    Dma.Header.Revision = NDIS_SG_DMA_DESCRIPTION_REVISION_1;
    Dma.Header.Size = NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1;
    Dma.MaximumPhysicalMapping = ATW_TX_BUF_SIZE;
    Status = NdisMRegisterScatterGatherDma(Adapter->MiniportAdapterHandle, &Dma, &Adapter->DmaHandle);
    if (Status != NDIS_STATUS_SUCCESS)
    {
        DPRINT1("AR5212: DMA registration failed 0x%08lx\n", Status);
        return Status;
    }

    Adapter->Hal = (struct ath_hal*)AthAttach(Adapter->DeviceId, Adapter->Registers, Adapter, &HalStatus);
    if (!Adapter->Hal)
    {
        DPRINT1("AR5212: HAL attach failed for device 0x%04x (HAL status %d)\n", Adapter->DeviceId, HalStatus);
        return NDIS_STATUS_ADAPTER_NOT_FOUND;
    }

    AthGetMacAddress(GLUE(Adapter), Adapter->PermanentAddress);
    RtlCopyMemory(Adapter->CurrentAddress, Adapter->PermanentAddress, ATW_ADDRESS_LENGTH);

    Status = AtwAllocateRings(Adapter);
    if (Status != NDIS_STATUS_SUCCESS)
        return Status;

    RtlZeroMemory(&Interrupt, sizeof(Interrupt));
    Interrupt.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT;
    Interrupt.Header.Revision = NDIS_MINIPORT_INTERRUPT_REVISION_1;
    Interrupt.Header.Size = NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1;
    Interrupt.InterruptHandler = AtwIsr;
    Interrupt.InterruptDpcHandler = AtwIsrDpc;
    Status = NdisMRegisterInterruptEx(Adapter->MiniportAdapterHandle, Adapter, &Interrupt, &Adapter->InterruptHandle);
    if (Status != NDIS_STATUS_SUCCESS)
    {
        DPRINT1("AR5212: interrupt registration failed 0x%08lx\n", Status);
        Adapter->InterruptHandle = NULL;
        return Status;
    }

    DPRINT1("AR5212: device 0x%04x, registers %I64x+%lx\n",
            Adapter->DeviceId, Adapter->RegisterPhys.QuadPart, Adapter->RegisterLength);
    return NDIS_STATUS_SUCCESS;
}

VOID
AtwPciCleanup(
    _In_ PATW_ADAPTER Adapter)
{
    if (Adapter->InterruptHandle)
    {
        NdisMDeregisterInterruptEx(Adapter->InterruptHandle);
        Adapter->InterruptHandle = NULL;
    }
    if (Adapter->Hal)
    {
        AthDetach(GLUE(Adapter));
        Adapter->Hal = NULL;
    }
    if (Adapter->DescVirt)
        NdisMFreeSharedMemory(Adapter->MiniportAdapterHandle, Adapter->DescLength, FALSE, Adapter->DescVirt, Adapter->DescPhys);
    if (Adapter->RxBufVirt)
        NdisMFreeSharedMemory(Adapter->MiniportAdapterHandle, ATW_RX_BUF_SIZE * ATW_RX_RING, TRUE, Adapter->RxBufVirt, Adapter->RxBufPhys);
    if (Adapter->TxBufVirt)
        NdisMFreeSharedMemory(Adapter->MiniportAdapterHandle, ATW_TX_BUF_SIZE * ATW_TX_RING, TRUE, Adapter->TxBufVirt, Adapter->TxBufPhys);
    Adapter->DescVirt = Adapter->RxBufVirt = Adapter->TxBufVirt = NULL;
    if (Adapter->DmaHandle)
    {
        NdisMDeregisterScatterGatherDma(Adapter->DmaHandle);
        Adapter->DmaHandle = NULL;
    }
    if (Adapter->Registers)
    {
        NdisMUnmapIoSpace(Adapter->MiniportAdapterHandle, (PVOID)Adapter->Registers, Adapter->RegisterLength);
        Adapter->Registers = NULL;
    }
}
