/*
 * PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Driver definitions; MLME and OID layers derived from the
 *              LiberNT RT2800 USB miniport, hardware access through the
 *              FreeBSD Atheros HAL (ISC licence)
 * COPYRIGHT:   Copyright 2026 Ahmed ARIF <arif.ing@outlook.com>
 */

#pragma once

#include <ntddk.h>
#include <ndis.h>
#include <windot11.h>
#include <nwifi_sae.h>

#define ATW_TAG                          'W5tA'

#define ATW_ADDRESS_LENGTH               6
#define ATW_MTU_SIZE                     1500
#define ATW_MAX_80211_FRAME              2346
#define ATW_MAX_BSS                      48
#define ATW_MAX_IE_BYTES                 768
#define ATW_RX_URBS                      48
#define ATW_RX_BUFFER_SIZE               3072
#define ATW_TX_URBS                      32
#define ATW_HELD_RX_MAX                  8
#define ATW_LINK_SPEED_BPS               54000000ULL
#define ATW_SCAN_DWELL_MS                120
#define ATW_AUTH_TIMEOUT_MS              300
#define ATW_ASSOC_TIMEOUT_MS             300
#define ATW_MLME_RETRIES                 3
#define ATW_ASSOC_COMEBACK_MAX           8
#define ATW_JOIN_ATTEMPTS                2
#define ATW_SA_QUERY_MAX_TIMEOUT_MS      1024
#define ATW_SAE_TIMEOUT_MS               500
#define ATW_SAE_PARAMS_TIMEOUT_MS        3000
#define ATW_SAE_ROUNDS                   8
#define ATW_BEACON_LOSS_MS               8000

#define ATW_CIPHER_NONE                  0
#define ATW_CIPHER_WEP64                 1
#define ATW_CIPHER_WEP128                2
#define ATW_CIPHER_TKIP                  3
#define ATW_CIPHER_AES                   4

#define ATW_TX_RING                      64
#define ATW_TX_GUARD                     2   /* slots kept free: the last finished descriptor may still be re-read */
#define ATW_RX_RING                      48
#define ATW_RX_BUF_SIZE                  3072
#define ATW_TX_BUF_SIZE                  2560

#define DOT11_FC0_TYPE_MASK             0x0c
#define DOT11_FC0_TYPE_MGMT             0x00
#define DOT11_FC0_TYPE_CTRL             0x04
#define DOT11_FC0_TYPE_DATA             0x08
#define DOT11_FC0_SUBTYPE_MASK          0xf0
#define DOT11_SUBTYPE_ASSOC_REQ         0x00
#define DOT11_SUBTYPE_ASSOC_RESP        0x10
#define DOT11_SUBTYPE_PROBE_REQ         0x40
#define DOT11_SUBTYPE_PROBE_RESP        0x50
#define DOT11_SUBTYPE_BEACON            0x80
#define DOT11_SUBTYPE_DISASSOC          0xa0
#define DOT11_SUBTYPE_AUTH              0xb0
#define DOT11_SUBTYPE_DEAUTH            0xc0
#define DOT11_SUBTYPE_ACTION            0xd0
#define DOT11_FC1_TODS                  0x01
#define DOT11_FC1_FROMDS                0x02
#define DOT11_FC1_PROTECTED             0x40
#define DOT11_HEADER_LENGTH             24
#define DOT11_QOS_SUBTYPE               0x80

#define DOT11_IE_SSID                   0
#define DOT11_IE_RATES                  1
#define DOT11_IE_DS_PARAMS              3
#define DOT11_IE_RSN                    48
#define DOT11_IE_TIMEOUT_INTERVAL       56
#define DOT11_IE_EXT_RATES              50
#define DOT11_IE_VENDOR                 221

typedef struct _ATW_BSS
{
    UCHAR Bssid[ATW_ADDRESS_LENGTH];
    UCHAR Ssid[DOT11_SSID_MAX_LENGTH];
    ULONG SsidLength;
    ULONG Channel;
    LONG Rssi;
    USHORT Capability;
    USHORT BeaconPeriod;
    ULONGLONG Timestamp;
    ULONGLONG LastSeen;
    ULONG IeLength;
    UCHAR Ies[ATW_MAX_IE_BYTES];
} ATW_BSS, *PATW_BSS;

typedef enum _ATW_LINK_STATE
{
    AtwLinkIdle,
    AtwLinkAuthenticating,
    AtwLinkAssociating,
    AtwLinkAssociated
} ATW_LINK_STATE;

typedef enum _ATW_COMMAND
{
    AtwCommandNone,
    AtwCommandScan,
    AtwCommandConnect,
    AtwCommandDisconnect,
    AtwCommandReset
} ATW_COMMAND;

typedef struct _ATW_ADAPTER ATW_ADAPTER, *PATW_ADAPTER;

typedef struct _ATW_DMA_SLOT
{
    struct ath_desc* Desc;          /* virtual address of the hardware descriptor */
    ULONG DescPhys;                 /* its bus address */
    PUCHAR Buffer;                  /* frame buffer */
    ULONG BufferPhys;
    PNET_BUFFER_LIST Nbl;           /* NBL to complete with this frame (last NB) */
    ULONG Length;
    BOOLEAN InUse;
    BOOLEAN RateControlled;         /* unicast data: feeds the rate control */
    LONG KeyIndex;                  /* key cache slot for hardware CCMP, -1 none */
} ATW_DMA_SLOT, *PATW_DMA_SLOT;

struct _ATW_ADAPTER
{
    NDIS_HANDLE MiniportAdapterHandle;
    PDEVICE_OBJECT PhysicalDeviceObject;
    NDIS_SPIN_LOCK Lock;
    NDIS_SPIN_LOCK TxLock;
    NDIS_SPIN_LOCK RxLock;          /* receive ring; taken before TxLock */

    /* PCI resources */
    PHYSICAL_ADDRESS RegisterPhys;
    ULONG RegisterLength;
    volatile UCHAR* Registers;
    NDIS_HANDLE InterruptHandle;
    NDIS_HANDLE DmaHandle;
    USHORT DeviceId;
    LONG PendingIsr;                /* HAL_INT bits gathered by the ISR */

    /* FreeBSD HAL */
    struct ath_hal* Hal;
    KMUTEX HwLock;                  /* serialises resets, channel changes, calibration */
    BOOLEAN Resetting;
    ULONG ChannelCount;
    struct ieee80211_channel* Channels;
    struct ieee80211_channel* CurrentHalChannel;
    const void* RateTable;
    ULONG TxQueue;
    ULONG ImrMask;
    ULONGLONG LastCalibration;
    BOOLEAN LongCalibrationDone;
    BOOLEAN DualBand;
    BOOLEAN HwCrypto;               /* AES-CCMP in the key cache */
    UCHAR Bssid[ATW_ADDRESS_LENGTH];
    USHORT Aid;
    ULONG RxFilter;

    /* DMA rings: descriptors and buffers, one shared allocation each */
    PVOID DescVirt;
    NDIS_PHYSICAL_ADDRESS DescPhys;
    ULONG DescLength;
    PVOID RxBufVirt;
    NDIS_PHYSICAL_ADDRESS RxBufPhys;
    PVOID TxBufVirt;
    NDIS_PHYSICAL_ADDRESS TxBufPhys;
    ATW_DMA_SLOT RxSlot[ATW_RX_RING];
    ULONG RxNext;
    ATW_DMA_SLOT TxSlot[ATW_TX_RING];
    ULONG TxHead;                   /* oldest slot in use */
    ULONG TxTail;                   /* next free slot */
    ULONG TxCount;                  /* slots in use */

    UCHAR PermanentAddress[ATW_ADDRESS_LENGTH];
    UCHAR CurrentAddress[ATW_ADDRESS_LENGTH];
    ULONG CurrentChannel;
    BOOLEAN HardwareReady;

    PETHREAD WorkerThread;
    KEVENT WorkerEvent;
    KEVENT WorkerStopped;
    BOOLEAN WorkerStop;
    ATW_COMMAND PendingCommand;
    BOOLEAN ScanQueued;
    BOOLEAN ConnectQueued;
    BOOLEAN DisconnectQueued;
    DOT11_SSID ScanSsid;

    ATW_BSS Bss[ATW_MAX_BSS];
    ULONG BssCount;
    BOOLEAN Scanning;
    PNDIS_OID_REQUEST PendingScanOid;

    ULONG OperationMode;
    DOT11_PHY_TYPE CurrentPhyType;
    ULONG PacketFilter;
    BOOLEAN RadioOn;
    BOOLEAN AutoConfigEnabled;
    ULONG RtsThreshold;
    ULONG FragmentationThreshold;
    DOT11_SSID DesiredSsid;
    BOOLEAN HaveDesiredSsid;
    UCHAR DesiredBssid[ATW_ADDRESS_LENGTH];
    BOOLEAN HaveDesiredBssid;
    DOT11_BSS_TYPE DesiredBssType;
    DOT11_AUTH_ALGORITHM AuthAlgorithm;
    DOT11_CIPHER_ALGORITHM UnicastCipher;
    DOT11_CIPHER_ALGORITHM MulticastCipher;

    ATW_LINK_STATE LinkState;
    UCHAR ConnectedBssid[ATW_ADDRESS_LENGTH];
    ULONG ConnectedChannel;
    USHORT AssociationId;
    USHORT SequenceNumber;
    LONG ConnectedRssi;
    ULONGLONG LastBeaconTime;
    KEVENT MlmeEvent;
    KEVENT SaeEvent;
    BOOLEAN SaeParamsValid;
    NWIFI_SAE_PARAMS SaeParams;
    USHORT SaeSequence;
    BOOLEAN SaeH2e;
    ULONG SaeFrameLength;
    UCHAR SaeFrame[NWIFI_SAE_MAX_FRAME];
    UCHAR MlmeExpect;
    USHORT MlmeStatus;
    USHORT MlmeAid;
    ULONG AssocRequestIeLength;
    UCHAR AssocRequestIes[ATW_MAX_IE_BYTES];
    ULONG AssocResponseIeLength;
    UCHAR AssocResponseIes[ATW_MAX_IE_BYTES];
    UCHAR SupportedRates[16];
    ULONG SupportedRateCount;
    BOOLEAN PairwiseKeyInstalled;
    BOOLEAN PmfActive;
    BOOLEAN SoftwareCrypto;
    BOOLEAN MgmtKeyValid;
    ULONGLONG DataRxPn;
    BOOLEAN GroupKeyValid[4];
    UCHAR GroupKey[4][16];
    ULONGLONG GroupRxPn[4];
    UCHAR MgmtTk[16];
    ULONGLONG MgmtTxPn;
    ULONGLONG MgmtRxPn;
    BOOLEAN SaQueryPending;
    USHORT SaQueryId;
    ULONGLONG SaQueryDeadline;
    BOOLEAN IgtkValid;
    USHORT IgtkKeyId;
    UCHAR Igtk[16];
    ULONGLONG IgtkRxIpn;

    NDIS_HANDLE RxNblPool;
    LONG RxPending;
    LONG TxPending;
    PNET_BUFFER_LIST TxQueueHead;
    PNET_BUFFER_LIST TxQueueTail;
    BOOLEAN Halting;
    BOOLEAN Paused;
    BOOLEAN DataPathRunning;
    LONG RxIndicated;
    BOOLEAN HoldRx;
    PNET_BUFFER_LIST HeldRxHead;
    PNET_BUFFER_LIST HeldRxTail;
    ULONG HeldRxCount;

    ULONG64 TxOk;
    ULONG64 TxError;
    ULONG64 TxBytes;
    ULONG64 RxOk;
    ULONG64 RxError;
    ULONG64 RxBytes;

    /* Link statistics printed every 10 s while associated */
    ULONG RxOverruns;
    ULONG TxRetries;
    ULONG TxStalls;
    ULONG RxReplayDrops;
    ULONG RxUcastSeen, RxUcastOk, RxGroupSeen, RxGroupOk;
    ULONG RxReplayStreak;
    ULONG RxUndecrypted;
    ULONG RxSwRecovered;
    ULONG TxFailStreak;             /* unicast data frames lost in a row */
    ULONGLONG LastTxProgress;
    ULONG TxLowerRate;
    ULONGLONG LastStats;
    ULONG64 StatsTxBytes;
    ULONG64 StatsRxBytes;
};

PVOID AtwAllocate(_In_ SIZE_T Size);
VOID AtwFree(_In_opt_ PVOID Buffer);
VOID AtwSleep(_In_ ULONG Milliseconds);
VOID AtwWakeWorker(_In_ PATW_ADAPTER Adapter);

NDIS_STATUS AtwPciInitialize(_In_ PATW_ADAPTER Adapter, _In_ PNDIS_MINIPORT_INIT_PARAMETERS InitParameters);
VOID AtwPciCleanup(_In_ PATW_ADAPTER Adapter);
VOID AtwPeriodic(_In_ PATW_ADAPTER Adapter);
VOID AtwLeave(_In_ PATW_ADAPTER Adapter, _In_ BOOLEAN SendDeauth, _In_ ULONG Reason);
NTSTATUS AtwStartReceive(_In_ PATW_ADAPTER Adapter);
VOID AtwStopIo(_In_ PATW_ADAPTER Adapter);
NTSTATUS AtwSendFrame(_In_ PATW_ADAPTER Adapter, _In_reads_bytes_(Length) const UCHAR* Frame, _In_ ULONG Length, _In_ BOOLEAN Management, _In_opt_ PNET_BUFFER_LIST Nbl);
ULONG AtwFreeTxCount(_In_ PATW_ADAPTER Adapter);
VOID AtwTxPump(_In_ PATW_ADAPTER Adapter, _In_ BOOLEAN AtDispatch);
MINIPORT_RETURN_NET_BUFFER_LISTS AtwMiniportReturnNetBufferLists;
NTSTATUS AtwSendNetBuffer(_In_ PATW_ADAPTER Adapter, _In_ PNET_BUFFER NetBuffer, _In_ BOOLEAN Exempt, _In_opt_ PNET_BUFFER_LIST Nbl);

NTSTATUS AtwHardwareInitialize(_In_ PATW_ADAPTER Adapter);
VOID AtwHardwareShutdown(_In_ PATW_ADAPTER Adapter);
VOID AtwSetChannel(_In_ PATW_ADAPTER Adapter, _In_ ULONG Channel);
VOID AtwSetBssid(_In_ PATW_ADAPTER Adapter, _In_reads_bytes_opt_(ATW_ADDRESS_LENGTH) const UCHAR* Bssid);
VOID AtwSetRxFilter(_In_ PATW_ADAPTER Adapter, _In_ BOOLEAN Scanning);
VOID AtwSetAssociated(_In_ PATW_ADAPTER Adapter, _In_ BOOLEAN Associated, _In_ USHORT BeaconInterval);
NTSTATUS AtwInstallKey(_In_ PATW_ADAPTER Adapter, _In_ BOOLEAN Pairwise, _In_ ULONG KeyIndex, _In_ ULONG Cipher, _In_reads_bytes_(KeyLength) const UCHAR* Key, _In_ ULONG KeyLength, _In_reads_bytes_opt_(ATW_ADDRESS_LENGTH) const UCHAR* Peer);
VOID AtwRemoveKeys(_In_ PATW_ADAPTER Adapter);

VOID AtwMlmeReceive(_In_ PATW_ADAPTER Adapter, _In_reads_bytes_(Length) const UCHAR* Frame, _In_ ULONG Length, _In_ LONG Rssi, _In_ BOOLEAN HwDecrypted);
KSTART_ROUTINE AtwWorkerThread;
VOID AtwIndicateLinkState(_In_ PATW_ADAPTER Adapter, _In_ BOOLEAN Connected);
VOID AtwIndicateDot11Status(_In_ PATW_ADAPTER Adapter, _In_ NDIS_STATUS StatusCode, _In_reads_bytes_opt_(BufferSize) PVOID Buffer, _In_ ULONG BufferSize);
ULONG AtwBuildBssList(_In_ PATW_ADAPTER Adapter, _Out_writes_bytes_opt_(BufferLength) PUCHAR Buffer, _In_ ULONG BufferLength, _Out_ PULONG BytesNeeded);
ULONG AtwChannelToFrequency(_In_ ULONG Channel);

VOID AtwReceiveData(_In_ PATW_ADAPTER Adapter, _In_reads_bytes_(Length) const UCHAR* Frame, _In_ ULONG Length, _In_ LONG Rssi, _In_ ULONG Rate);

MINIPORT_OID_REQUEST AtwMiniportOidRequest;
MINIPORT_CANCEL_OID_REQUEST AtwMiniportCancelOidRequest;
extern NDIS_OID AtwSupportedOids[];
extern ULONG AtwSupportedOidCount;
