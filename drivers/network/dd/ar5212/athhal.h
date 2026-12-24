/*
 * PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Narrow interface between the miniport and the FreeBSD HAL.
 *              The miniport sees only plain C types, so NDIS and HAL headers
 *              never meet in one translation unit.
 */

#pragma once

typedef struct _ATH_GLUE ATH_GLUE, *PATH_GLUE;

/* HAL_INT values (stable across the HAL, see ah.h) */
#define ATH_INT_RX          0x00000001
#define ATH_INT_RXDESC      0x00000002
#define ATH_INT_RXNOFRM     0x00000008
#define ATH_INT_RXEOL       0x00000010
#define ATH_INT_RXORN       0x00000020
#define ATH_INT_TX          0x00000040
#define ATH_INT_TXDESC      0x00000080
#define ATH_INT_TXURN       0x00000800
#define ATH_INT_MIB         0x00001000
#define ATH_INT_BMISS       0x00040000
#define ATH_INT_FATAL       0x40000000
#define ATH_INT_GLOBAL      0x80000000

/* HAL_RX_FILTER values */
#define ATH_RXF_UCAST       0x00000001
#define ATH_RXF_MCAST       0x00000002
#define ATH_RXF_BCAST       0x00000004
#define ATH_RXF_BEACON      0x00000010
#define ATH_RXF_PROBEREQ    0x00000080

/* rs_status bits */
#define ATH_RXERR_CRC       0x01
#define ATH_RXERR_PHY       0x02
#define ATH_RXERR_FIFO      0x04
#define ATH_RXERR_DECRYPT   0x08
#define ATH_RXERR_MIC       0x10
#define ATH_RXERR_KEYMISS   0x40

/* Return codes of the descriptor helpers */
#define ATH_DESC_DONE       0
#define ATH_DESC_BUSY       1
#define ATH_DESC_ERROR      2

typedef struct _ATH_RX_INFO
{
    unsigned int Length;        /* frame length without the FCS */
    unsigned int Status;        /* ATH_RXERR_* */
    int Rssi;                   /* dBm */
    unsigned int RateKbps;
    unsigned int More;
    unsigned int HwDecrypted;   /* the key cache matched and decryption succeeded */
} ATH_RX_INFO;

typedef struct _ATH_TX_INFO
{
    unsigned int Status;        /* 0 = sent and acknowledged when an ACK was due */
    unsigned int RateKbps;
    unsigned int ShortRetries;
    unsigned int LongRetries;
    unsigned int FinalSeries;   /* which of the four rate series sent it */
} ATH_TX_INFO;

/* Lifecycle */
PATH_GLUE AthAttach(unsigned short DeviceId, volatile unsigned char *Registers, void *Softc, int *HalStatus);
void AthDetach(PATH_GLUE Glue);
void AthGetMacAddress(PATH_GLUE Glue, unsigned char Mac[6]);
const char *AthChipName(PATH_GLUE Glue);
unsigned int AthDescriptorSize(void);
int AthDualBand(PATH_GLUE Glue);

/* Channels: build the regulatory list; returns how many 2.4/5 GHz channels */
int AthInitChannels(PATH_GLUE Glue);
int AthHasChannel(PATH_GLUE Glue, unsigned int Ieee);

/* Reset to a channel (IEEE number). Leaves interrupts disabled. */
int AthReset(PATH_GLUE Glue, unsigned int Ieee, int FastChange, int *HalStatus);
int AthSetupTxQueue(PATH_GLUE Glue);
void AthSetInterrupts(PATH_GLUE Glue, unsigned int Mask);
int AthInterruptPending(PATH_GLUE Glue);
unsigned int AthGetInterrupts(PATH_GLUE Glue);

/* Addressing and filtering */
void AthSetMacAddress(PATH_GLUE Glue, const unsigned char Mac[6]);
void AthSetBssid(PATH_GLUE Glue, const unsigned char Bssid[6], unsigned short Aid);
void AthSetRxFilter(PATH_GLUE Glue, unsigned int Filter);

/* Receive */
void AthRxSetupDesc(PATH_GLUE Glue, void *Desc, unsigned int DescPhys, unsigned int BufPhys, unsigned int BufSize);
void AthRxLink(void *Desc, unsigned int NextPhys);
int AthRxProcess(PATH_GLUE Glue, void *Desc, unsigned int DescPhys, void *NextDesc, ATH_RX_INFO *Info);
void AthRxStart(PATH_GLUE Glue, unsigned int FirstDescPhys);
void AthRxStop(PATH_GLUE Glue);

/* Transmit: one queue, descriptors chained through ds_link */
int AthTxSetup(PATH_GLUE Glue, void *Desc, unsigned int BufPhys, const unsigned char *Frame, unsigned int Length,
               unsigned int HeaderLength, int Management, int KeyIndex);
int AthTxStart(PATH_GLUE Glue, unsigned int DescPhys);
int AthTxProcess(PATH_GLUE Glue, void *Desc, int RateControlled, ATH_TX_INFO *Info);
void AthTxLink(void *Desc, unsigned int NextPhys);
unsigned int AthCurrentRateKbps(PATH_GLUE Glue);
void AthTxStop(PATH_GLUE Glue);
unsigned int AthTxPending(PATH_GLUE Glue);

/* Hardware CCMP through the key cache. KeyIndex -1: no encryption. */
#define ATH_KEYIX_PAIRWISE  32
int AthCcmpSupported(PATH_GLUE Glue);
int AthSetCcmpKey(PATH_GLUE Glue, unsigned int Index, const unsigned char Key[16], const unsigned char *Mac);
void AthClearKey(PATH_GLUE Glue, unsigned int Index);

/* Periodic work: calibration (every second until the long calibration
 * completes, then every 30 seconds) and adaptive noise immunity. */
void AthCalibrate(PATH_GLUE Glue, int Long);
void AthAniPoll(PATH_GLUE Glue);
