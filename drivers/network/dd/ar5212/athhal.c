/*
 * PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Glue between the miniport and the FreeBSD Atheros HAL.
 *              The HAL calls follow FreeBSD if_ath.c (ath_reset, ath_startrecv,
 *              ath_tx_start, ath_calibrate).
 */

#include "opt_ah.h"
#include "ah.h"
#include "ah_internal.h"
#include "ah_desc.h"
#include "ah_devid.h"
#include <net80211/_ieee80211.h>
#include <net80211/ieee80211_regdomain.h>

#include "athhal.h"

#define ATH_MAX_CHANNELS    64
#define ATH_NOISE_FLOOR     (-95)

extern struct ath_hal_chip AR5212_chip;
extern struct ath_hal_rf RF5111_rf, RF5112_rf, RF2413_rf, RF5413_rf, RF2425_rf;

struct ath_hal_chip *const ath_hal_set_ah_chips[] = { &AR5212_chip, NULL };
struct ath_hal_rf *const ath_hal_set_ah_rfs[] = {
    &RF5413_rf, &RF2425_rf, &RF2413_rf, &RF5112_rf, &RF5111_rf, NULL };

/* Set any bit (0x40000000 is unused on AR5212) to see the HAL's error messages. */
int ath_hal_debug = 0;

/* From athos.c (built with the NT headers) */
void ath_os_vprintf(const char *Format, va_list Args);
void *ath_os_alloc(size_t Size);
void ath_os_free(void *Buffer);

struct _ATH_GLUE
{
    struct ath_hal *Ah;
    struct ieee80211_channel Channels[ATH_MAX_CHANNELS];
    int ChannelCount;
    struct ieee80211_channel *Current;
    const HAL_RATE_TABLE *Rates;
    int TxQueue;
    int CalibrationRounds;

    /* Rate control (AMRR-like, after Lacage, Manshaei and Turletti):
     * a ladder of rates ordered by throughput, a window of transmit
     * results, step up after a clean window, step down after a bad one,
     * and an exponentially growing wait before retrying a failed step up. */
    int Ladder[12];
    int LadderCount;
    int RateStep;               /* index into Ladder */
    unsigned int WinFrames;
    unsigned int WinRetried;
    unsigned int WinFailed;
    unsigned int GoodWindows;
    unsigned int SuccessThreshold;
    int Recovery;               /* last move was a step up being tested */
};

#define ATH_RC_WINDOW       16
#define ATH_RC_MIN_THRESH   1
#define ATH_RC_MAX_THRESH   16

/* ------------------------------------------------------------------------
 * OS services the HAL expects (ah_osdep.h / ah_internal.h)
 * ---------------------------------------------------------------------- */

void
ath_hal_reg_write(struct ath_hal *ah, u_int reg, u_int32_t val)
{
    *(volatile uint32_t *)((volatile uint8_t *)ah->ah_sh + reg) = val;
    __sync_synchronize();
}

u_int32_t
ath_hal_reg_read(struct ath_hal *ah, u_int reg)
{
    __sync_synchronize();
    return *(volatile uint32_t *)((volatile uint8_t *)ah->ah_sh + reg);
}

void *
ath_hal_malloc(size_t size)
{
    return ath_os_alloc(size);
}

void
ath_hal_free(void *p)
{
    ath_os_free(p);
}

void
ath_hal_vprintf(struct ath_hal *ah, const char *fmt, va_list ap)
{
    (void)ah;
    ath_os_vprintf(fmt, ap);
}

void
ath_hal_printf(struct ath_hal *ah, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    ath_hal_vprintf(ah, fmt, ap);
    va_end(ap);
}

void
DO_HALDEBUG(struct ath_hal *ah, u_int mask, const char *fmt, ...)
{
    va_list ap;

    (void)mask;
    va_start(ap, fmt);
    ath_hal_vprintf(ah, fmt, ap);
    va_end(ap);
}

const char *
ath_hal_ether_sprintf(const uint8_t *mac)
{
    static char Text[18];
    static const char Hex[] = "0123456789abcdef";
    int i;

    for (i = 0; i < 6; i++)
    {
        Text[i * 3] = Hex[mac[i] >> 4];
        Text[i * 3 + 1] = Hex[mac[i] & 15];
        Text[i * 3 + 2] = (i == 5) ? '\0' : ':';
    }
    return Text;
}

void
ath_hal_assert_failed(const char *filename, int lineno, const char *msg)
{
    ath_hal_printf(NULL, "AR5212: HAL assertion failed: %s:%d: %s\n", filename, lineno, msg);
}

/* ------------------------------------------------------------------------
 * Lifecycle
 * ---------------------------------------------------------------------- */

PATH_GLUE
AthAttach(unsigned short DeviceId, volatile unsigned char *Registers, void *Softc, int *HalStatus)
{
    HAL_OPS_CONFIG Config;
    HAL_STATUS Status = HAL_OK;
    PATH_GLUE Glue;

    Glue = ath_os_alloc(sizeof(*Glue));
    if (!Glue)
    {
        *HalStatus = HAL_ENOMEM;
        return NULL;
    }
    OS_MEMZERO(Glue, sizeof(*Glue));
    OS_MEMZERO(&Config, sizeof(Config));

    Glue->Ah = ath_hal_attach(DeviceId, Softc, NULL, (HAL_BUS_HANDLE)Registers, NULL, &Config, &Status);
    *HalStatus = Status;
    if (!Glue->Ah)
    {
        ath_os_free(Glue);
        return NULL;
    }

    Glue->TxQueue = -1;
    return Glue;
}

void
AthDetach(PATH_GLUE Glue)
{
    if (!Glue)
        return;
    if (Glue->Ah)
    {
        Glue->Ah->ah_setInterrupts(Glue->Ah, 0);
        if (Glue->TxQueue >= 0)
            Glue->Ah->ah_releaseTxQueue(Glue->Ah, Glue->TxQueue);
        Glue->Ah->ah_disable(Glue->Ah);
        Glue->Ah->ah_setPowerMode(Glue->Ah, HAL_PM_FULL_SLEEP, AH_TRUE);
        Glue->Ah->ah_detach(Glue->Ah);
    }
    ath_os_free(Glue);
}

void
AthGetMacAddress(PATH_GLUE Glue, unsigned char Mac[6])
{
    Glue->Ah->ah_getMacAddress(Glue->Ah, Mac);
}

const char *
AthChipName(PATH_GLUE Glue)
{
    return ath_hal_mac_name(Glue->Ah);
}

unsigned int
AthDescriptorSize(void)
{
    return sizeof(struct ath_desc);
}

int
AthDualBand(PATH_GLUE Glue)
{
    int i;

    for (i = 0; i < Glue->ChannelCount; i++)
    {
        if (IEEE80211_IS_CHAN_5GHZ(&Glue->Channels[i]))
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * Channels
 * ---------------------------------------------------------------------- */

int
AthInitChannels(PATH_GLUE Glue)
{
    struct ieee80211_channel *All;
    int Count = 0, i, Kept = 0;
    HAL_STATUS Status;

    All = ath_os_alloc(sizeof(*All) * 256);
    if (!All)
        return 0;
    OS_MEMZERO(All, sizeof(*All) * 256);

    /* As FreeBSD ath_getchannels: default country, EEPROM regulatory domain. */
    Status = ath_hal_init_channels(Glue->Ah, All, 256, &Count,
                                   HAL_MODE_11B | HAL_MODE_11G | HAL_MODE_11A,
                                   CTRY_DEFAULT, SKU_NONE, AH_TRUE);
    if (Status != HAL_OK)
    {
        ath_hal_printf(Glue->Ah, "AR5212: regulatory channel list failed (%d)\n", Status);
        ath_os_free(All);
        return 0;
    }

    /* Keep one entry per channel: 11g on 2.4 GHz (it also carries the CCK
     * rates), plain 11a on 5 GHz. */
    for (i = 0; i < Count && Kept < ATH_MAX_CHANNELS; i++)
    {
        struct ieee80211_channel *c = &All[i];

        if (IEEE80211_IS_CHAN_HALF(c) || IEEE80211_IS_CHAN_QUARTER(c) ||
            IEEE80211_IS_CHAN_TURBO(c) || IEEE80211_IS_CHAN_HT(c))
            continue;
        if (IEEE80211_IS_CHAN_2GHZ(c) && !IEEE80211_IS_CHAN_G(c))
            continue;
        if (IEEE80211_IS_CHAN_5GHZ(c) && !IEEE80211_IS_CHAN_A(c))
            continue;
        /* The HAL leaves the IEEE number to net80211; derive it here. */
        if (c->ic_freq == 2484)
            c->ic_ieee = 14;
        else if (c->ic_freq < 2484)
            c->ic_ieee = (uint8_t)((c->ic_freq - 2407) / 5);
        else if (c->ic_freq >= 5000)
            c->ic_ieee = (uint8_t)((c->ic_freq - 5000) / 5);
        else
            c->ic_ieee = (uint8_t)((c->ic_freq - 4000) / 5);
        Glue->Channels[Kept++] = *c;
    }
    Glue->ChannelCount = Kept;
    ath_os_free(All);

    ath_hal_printf(Glue->Ah, "AR5212: %d channels (%u..%u MHz), country %u\n", Kept,
                   Kept ? Glue->Channels[0].ic_freq : 0, Kept ? Glue->Channels[Kept - 1].ic_freq : 0,
                   Glue->Ah->ah_countryCode);
    return Kept;
}

static struct ieee80211_channel *
AthFindChannel(PATH_GLUE Glue, unsigned int Ieee)
{
    int i;

    for (i = 0; i < Glue->ChannelCount; i++)
    {
        if (Glue->Channels[i].ic_ieee == Ieee)
            return &Glue->Channels[i];
    }
    return NULL;
}

int
AthHasChannel(PATH_GLUE Glue, unsigned int Ieee)
{
    return AthFindChannel(Glue, Ieee) != NULL;
}

/* ------------------------------------------------------------------------
 * Rate control
 * ---------------------------------------------------------------------- */

static int
AthRateIndex(const HAL_RATE_TABLE *Rt, uint32_t Kbps);

static void
AthRateInit(PATH_GLUE Glue)
{
    static const uint32_t Ladder2G[] = { 1000, 2000, 5500, 6000, 11000, 12000, 18000, 24000, 36000, 48000, 54000 };
    static const uint32_t Ladder5G[] = { 6000, 9000, 12000, 18000, 24000, 36000, 48000, 54000 };
    const uint32_t *Ladder = Ladder2G;
    int Count = (int)nitems(Ladder2G), i;
    const HAL_RATE_TABLE *Rt = Glue->Rates;

    Glue->LadderCount = 0;
    if (!Rt)
        return;
    if (Glue->Current && IEEE80211_IS_CHAN_5GHZ(Glue->Current))
    {
        Ladder = Ladder5G;
        Count = (int)nitems(Ladder5G);
    }
    for (i = 0; i < Count; i++)
    {
        int Ix = AthRateIndex(Rt, Ladder[i]);

        if (Ix >= 0 && Rt->info[Ix].rateKbps == Ladder[i])
            Glue->Ladder[Glue->LadderCount++] = Ix;
    }

    /* Start in the middle (24 Mbit/s on 2.4 GHz): fast enough, and a bad
     * start only costs one window. */
    Glue->RateStep = 0;
    for (i = 0; i < Glue->LadderCount; i++)
    {
        if (Rt->info[Glue->Ladder[i]].rateKbps <= 24000)
            Glue->RateStep = i;
    }
    Glue->WinFrames = Glue->WinRetried = Glue->WinFailed = 0;
    Glue->GoodWindows = 0;
    Glue->SuccessThreshold = ATH_RC_MIN_THRESH;
    Glue->Recovery = 0;
}

static void
AthRateUpdate(PATH_GLUE Glue, const struct ath_tx_status *Ts)
{
    if (Glue->LadderCount == 0)
        return;

    Glue->WinFrames++;
    if (Ts->ts_status != 0)
        Glue->WinFailed++;
    else if (Ts->ts_finaltsi != 0 || Ts->ts_longretry > 1)
        Glue->WinRetried++;

    if (Glue->WinFrames < ATH_RC_WINDOW)
        return;

    /* Good: under 10 % of frames needed a retry and none was lost.
     * Bad: a third of the frames needed retries, or any was lost twice. */
    if (Glue->WinFailed == 0 && Glue->WinRetried * 10 < Glue->WinFrames)
    {
        Glue->Recovery = 0;
        if (++Glue->GoodWindows >= Glue->SuccessThreshold && Glue->RateStep + 1 < Glue->LadderCount)
        {
            Glue->RateStep++;
            Glue->GoodWindows = 0;
            Glue->Recovery = 1;
        }
    }
    else if (Glue->WinFailed > 1 || (Glue->WinRetried + Glue->WinFailed) * 3 > Glue->WinFrames)
    {
        if (Glue->Recovery)
        {
            /* The step up just tried did not hold: wait longer next time. */
            Glue->SuccessThreshold = MIN(Glue->SuccessThreshold * 2, ATH_RC_MAX_THRESH);
        }
        else
        {
            Glue->SuccessThreshold = ATH_RC_MIN_THRESH;
        }
        Glue->Recovery = 0;
        Glue->GoodWindows = 0;
        if (Glue->RateStep > 0)
            Glue->RateStep--;
    }
    else
    {
        Glue->Recovery = 0;
    }

    Glue->WinFrames = Glue->WinRetried = Glue->WinFailed = 0;
}

unsigned int
AthCurrentRateKbps(PATH_GLUE Glue)
{
    if (!Glue->Rates || Glue->LadderCount == 0)
        return 0;
    return Glue->Rates->info[Glue->Ladder[Glue->RateStep]].rateKbps;
}

/* ------------------------------------------------------------------------
 * Reset and interrupts
 * ---------------------------------------------------------------------- */

int
AthReset(PATH_GLUE Glue, unsigned int Ieee, int FastChange, int *HalStatus)
{
    struct ath_hal *ah = Glue->Ah;
    struct ieee80211_channel *Chan = AthFindChannel(Glue, Ieee);
    HAL_STATUS Status = HAL_OK;

    if (!Chan)
    {
        *HalStatus = HAL_EINVAL;
        return 0;
    }

    ah->ah_setInterrupts(ah, 0);
    if (!ah->ah_reset(ah, HAL_M_STA, Chan, FastChange && Glue->Current ? AH_TRUE : AH_FALSE,
                      HAL_RESET_NORMAL, &Status))
    {
        *HalStatus = Status;
        return 0;
    }

    if (Glue->Current != Chan)
    {
        Glue->Current = Chan;
        Glue->Rates = ah->ah_getRateTable(ah, IEEE80211_IS_CHAN_5GHZ(Chan) ? HAL_MODE_11A : HAL_MODE_11G);
        AthRateInit(Glue);
    }
    Glue->CalibrationRounds = 0;
    *HalStatus = HAL_OK;
    return 1;
}

int
AthSetupTxQueue(PATH_GLUE Glue)
{
    struct ath_hal *ah = Glue->Ah;
    HAL_TXQ_INFO Info;

    if (Glue->TxQueue >= 0)
        return Glue->TxQueue;

    OS_MEMZERO(&Info, sizeof(Info));
    Info.tqi_subtype = HAL_WME_AC_BE;
    Info.tqi_aifs = HAL_TXQ_USEDEFAULT;
    Info.tqi_cwmin = HAL_TXQ_USEDEFAULT;
    Info.tqi_cwmax = HAL_TXQ_USEDEFAULT;
    Info.tqi_qflags = HAL_TXQ_TXOKINT_ENABLE | HAL_TXQ_TXERRINT_ENABLE | HAL_TXQ_TXDESCINT_ENABLE;

    Glue->TxQueue = ah->ah_setupTxQueue(ah, HAL_TX_QUEUE_DATA, &Info);
    if (Glue->TxQueue >= 0)
        ah->ah_resetTxQueue(ah, Glue->TxQueue);
    return Glue->TxQueue;
}

void
AthSetInterrupts(PATH_GLUE Glue, unsigned int Mask)
{
    Glue->Ah->ah_setInterrupts(Glue->Ah, (HAL_INT)Mask);
}

int
AthInterruptPending(PATH_GLUE Glue)
{
    return Glue->Ah->ah_isInterruptPending(Glue->Ah) ? 1 : 0;
}

unsigned int
AthGetInterrupts(PATH_GLUE Glue)
{
    HAL_INT Status = 0;

    Glue->Ah->ah_getPendingInterrupts(Glue->Ah, &Status);
    return (unsigned int)Status;
}

/* ------------------------------------------------------------------------
 * Addressing and filtering
 * ---------------------------------------------------------------------- */

void
AthSetMacAddress(PATH_GLUE Glue, const unsigned char Mac[6])
{
    static const uint8_t AllOnes[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    Glue->Ah->ah_setMacAddress(Glue->Ah, Mac);
    Glue->Ah->ah_setBssIdMask(Glue->Ah, AllOnes);
}

void
AthSetBssid(PATH_GLUE Glue, const unsigned char Bssid[6], unsigned short Aid)
{
    Glue->Ah->ah_writeAssocid(Glue->Ah, Bssid, Aid);
}

void
AthSetRxFilter(PATH_GLUE Glue, unsigned int Filter)
{
    Glue->Ah->ah_setRxFilter(Glue->Ah, Filter);
}

/* ------------------------------------------------------------------------
 * Receive
 * ---------------------------------------------------------------------- */

void
AthRxSetupDesc(PATH_GLUE Glue, void *Desc, unsigned int DescPhys, unsigned int BufPhys, unsigned int BufSize)
{
    struct ath_desc *ds = Desc;

    /* Self-linked, as FreeBSD ath_rxbuf_init: the hardware parks on the
     * last descriptor instead of running past the end of the list. */
    ds->ds_link = DescPhys;
    ds->ds_data = BufPhys;
    Glue->Ah->ah_setupRxDesc(Glue->Ah, ds, BufSize, 0);
}

void
AthRxLink(void *Desc, unsigned int NextPhys)
{
    ((struct ath_desc *)Desc)->ds_link = NextPhys;
}

int
AthRxProcess(PATH_GLUE Glue, void *Desc, unsigned int DescPhys, void *NextDesc, ATH_RX_INFO *Info)
{
    struct ath_hal *ah = Glue->Ah;
    struct ath_rx_status Rs;
    HAL_STATUS Status;
    const HAL_RATE_TABLE *Rt = Glue->Rates;

    OS_MEMZERO(&Rs, sizeof(Rs));
    Status = ah->ah_procRxDesc(ah, Desc, DescPhys, NextDesc, 0, &Rs);
    if (Status == HAL_EINPROGRESS)
        return ATH_DESC_BUSY;

    Info->Status = Rs.rs_status;
    Info->Length = Rs.rs_datalen >= IEEE80211_CRC_LEN ? Rs.rs_datalen - IEEE80211_CRC_LEN : 0;
    Info->Rssi = ATH_NOISE_FLOOR + Rs.rs_rssi;
    Info->More = Rs.rs_more;
    Info->HwDecrypted = (Rs.rs_keyix != HAL_RXKEYIX_INVALID) && !(Rs.rs_status & HAL_RXERR_DECRYPT);
    Info->RateKbps = 0;
    if (Rt && Rt->rateCodeToIndex[Rs.rs_rate] != (uint8_t)-1)
        Info->RateKbps = Rt->info[Rt->rateCodeToIndex[Rs.rs_rate]].rateKbps;
    return Status == HAL_OK ? ATH_DESC_DONE : ATH_DESC_ERROR;
}

void
AthRxStart(PATH_GLUE Glue, unsigned int FirstDescPhys)
{
    struct ath_hal *ah = Glue->Ah;

    ah->ah_setRxDP(ah, FirstDescPhys, HAL_RX_QUEUE_HP);
    ah->ah_enableReceive(ah);
    ah->ah_startPcuReceive(ah, AH_FALSE);
}

void
AthRxStop(PATH_GLUE Glue)
{
    struct ath_hal *ah = Glue->Ah;

    ah->ah_stopPcuReceive(ah);
    ah->ah_setRxFilter(ah, 0);
    ah->ah_stopDmaReceive(ah);
}

/* ------------------------------------------------------------------------
 * Transmit
 * ---------------------------------------------------------------------- */

static int
AthRateIndex(const HAL_RATE_TABLE *Rt, uint32_t Kbps)
{
    int i;

    for (i = 0; i < Rt->rateCount; i++)
    {
        if (Rt->info[i].rateKbps == Kbps)
            return i;
    }
    return -1;
}

static u_int
AthRateCode(const HAL_RATE_TABLE *Rt, uint32_t Kbps)
{
    int Ix = AthRateIndex(Rt, Kbps);

    return Rt->info[Ix >= 0 ? Ix : 0].rateCode;
}

int
AthTxSetup(PATH_GLUE Glue, void *Desc, unsigned int BufPhys, const unsigned char *Frame, unsigned int Length,
           unsigned int HeaderLength, int Management, int KeyIndex)
{
    /* With a key the hardware appends the 8-byte CCMP MIC: count it in the
     * frame length the descriptor announces, as FreeBSD ath_tx_start does. */
    u_int KeyIx = KeyIndex >= 0 ? (u_int)KeyIndex : HAL_TXKEYIX_INVALID;
    u_int Trailer = KeyIndex >= 0 ? 8 : 0;
    struct ath_hal *ah = Glue->Ah;
    const HAL_RATE_TABLE *Rt = Glue->Rates;
    struct ath_desc *ds = Desc;
    HAL_DMA_ADDR Addr = BufPhys;
    uint32_t SegLen = Length;
    u_int Flags = HAL_TXDESC_CLRDMASK | HAL_TXDESC_INTREQ;
    int Multicast = (Frame[4] & 0x01) != 0;
    int Is5Ghz;
    u_int Rate0, Rate1, Rate2, Rate3;

    if (!Rt || Glue->TxQueue < 0)
        return 0;

    Is5Ghz = Glue->Current && IEEE80211_IS_CHAN_5GHZ(Glue->Current);

    if (Multicast)
        Flags |= HAL_TXDESC_NOACK;
    else
        Flags |= HAL_TXDESC_DURENA;     /* hardware fills in the ACK duration */

    /* Basic rates for management and group frames, a fixed fallback ladder
     * for unicast data until a rate-control algorithm is added. */
    if (Management || Multicast || Glue->LadderCount == 0)
    {
        Rate0 = AthRateCode(Rt, Is5Ghz ? 6000 : 1000);
        ds->ds_link = 0;
        if (!ah->ah_setupTxDesc(ah, ds, Length + Trailer + IEEE80211_CRC_LEN, HeaderLength, HAL_PKT_TYPE_NORMAL,
                                60, Rate0, Multicast ? 1 : 8, KeyIx, 0, Flags, 0, 0, 0, 0, 0))
            return 0;
    }
    else
    {
        /* Multi-rate retry down the ladder: current rate, the two below it,
         * then the most robust one. */
        int Step = Glue->RateStep;

        Rate0 = Rt->info[Glue->Ladder[Step]].rateCode;
        Rate1 = Rt->info[Glue->Ladder[Step > 0 ? Step - 1 : 0]].rateCode;
        Rate2 = Rt->info[Glue->Ladder[Step > 1 ? Step - 2 : 0]].rateCode;
        Rate3 = Rt->info[Glue->Ladder[0]].rateCode;
        ds->ds_link = 0;
        if (!ah->ah_setupTxDesc(ah, ds, Length + Trailer + IEEE80211_CRC_LEN, HeaderLength, HAL_PKT_TYPE_NORMAL,
                                60, Rate0, 2, KeyIx, 0, Flags, 0, 0, 0, 0, 0))
            return 0;
        ah->ah_setupXTxDesc(ah, ds, Rate1, 2, Rate2, 2, Rate3, 4);
    }

    if (!ah->ah_fillTxDesc(ah, ds, &Addr, &SegLen, 0, Glue->TxQueue, AH_TRUE, AH_TRUE, ds))
        return 0;
    ah->ah_setTxDescLink(ah, ds, 0);
    return 1;
}

int
AthTxStart(PATH_GLUE Glue, unsigned int DescPhys)
{
    struct ath_hal *ah = Glue->Ah;

    if (Glue->TxQueue < 0)
        return 0;
    if (!ah->ah_setTxDP(ah, Glue->TxQueue, DescPhys))
        return 0;
    return ah->ah_startTxDma(ah, Glue->TxQueue) ? 1 : 0;
}

void
AthTxLink(void *Desc, unsigned int NextPhys)
{
    ((struct ath_desc *)Desc)->ds_link = NextPhys;
}

int
AthTxProcess(PATH_GLUE Glue, void *Desc, int RateControlled, ATH_TX_INFO *Info)
{
    struct ath_hal *ah = Glue->Ah;
    struct ath_tx_status Ts;
    HAL_STATUS Status;
    const HAL_RATE_TABLE *Rt = Glue->Rates;

    OS_MEMZERO(&Ts, sizeof(Ts));
    Status = ah->ah_procTxDesc(ah, Desc, &Ts);
    if (Status == HAL_EINPROGRESS)
        return ATH_DESC_BUSY;

    Info->Status = Ts.ts_status;
    Info->ShortRetries = Ts.ts_shortretry;
    Info->LongRetries = Ts.ts_longretry;
    Info->FinalSeries = Ts.ts_finaltsi;
    if (RateControlled)
        AthRateUpdate(Glue, &Ts);
    Info->RateKbps = 0;
    if (Rt && Rt->rateCodeToIndex[Ts.ts_rate] != (uint8_t)-1)
        Info->RateKbps = Rt->info[Rt->rateCodeToIndex[Ts.ts_rate]].rateKbps;
    return ATH_DESC_DONE;
}

void
AthTxStop(PATH_GLUE Glue)
{
    if (Glue->TxQueue >= 0)
        Glue->Ah->ah_stopTxDma(Glue->Ah, Glue->TxQueue);
}

unsigned int
AthTxPending(PATH_GLUE Glue)
{
    if (Glue->TxQueue < 0)
        return 0;
    return Glue->Ah->ah_numTxPending(Glue->Ah, Glue->TxQueue);
}

/* ------------------------------------------------------------------------
 * Key cache
 * ---------------------------------------------------------------------- */

int
AthCcmpSupported(PATH_GLUE Glue)
{
    return Glue->Ah->ah_getCapability(Glue->Ah, HAL_CAP_CIPHER, HAL_CIPHER_AES_CCM, NULL) == HAL_OK;
}

int
AthSetCcmpKey(PATH_GLUE Glue, unsigned int Index, const unsigned char Key[16], const unsigned char *Mac)
{
    static const uint8_t Zero[6] = { 0 };
    HAL_KEYVAL Kv;
    int Ok;

    OS_MEMZERO(&Kv, sizeof(Kv));
    Kv.kv_type = HAL_CIPHER_AES_CCM;
    Kv.kv_len = 16;
    OS_MEMCPY(Kv.kv_val, Key, 16);
    /* Group keys sit in slots 0-3 with no address (looked up by key id);
     * the pairwise key carries the AP's address for the key search. */
    Ok = Glue->Ah->ah_setKeyCacheEntry(Glue->Ah, Index, &Kv, Mac ? Mac : Zero, AH_FALSE) ? 1 : 0;
    OS_MEMZERO(&Kv, sizeof(Kv));
    return Ok;
}

void
AthClearKey(PATH_GLUE Glue, unsigned int Index)
{
    Glue->Ah->ah_resetKeyCacheEntry(Glue->Ah, Index);
}

/* ------------------------------------------------------------------------
 * Periodic work
 * ---------------------------------------------------------------------- */

void
AthCalibrate(PATH_GLUE Glue, int Long)
{
    struct ath_hal *ah = Glue->Ah;
    HAL_BOOL Done = AH_TRUE;

    if (!Glue->Current)
        return;
    ah->ah_perCalibrationN(ah, Glue->Current, 0x1, Long ? AH_TRUE : AH_FALSE, &Done);
}

void
AthAniPoll(PATH_GLUE Glue)
{
    if (Glue->Current && Glue->Ah->ah_aniPoll)
        Glue->Ah->ah_aniPoll(Glue->Ah, Glue->Current);
}
