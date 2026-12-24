/*
 * PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Kernel services for the FreeBSD Atheros HAL (memory, delays,
 *              debug output)
 */

#include <ntddk.h>
#include <stdarg.h>

#define ATH_OS_TAG 'W5tH'

void
ath_hal_delay(int usecs)
{
    /* KeStallExecutionProcessor is meant for short waits; split long ones. */
    while (usecs > 0)
    {
        ULONG Step = usecs > 50 ? 50 : (ULONG)usecs;

        KeStallExecutionProcessor(Step);
        usecs -= (int)Step;
    }
}

void *
ath_hal_memset(void *p, int c, size_t n)
{
    RtlFillMemory(p, n, (UCHAR)c);
    return p;
}

void *
ath_hal_memcpy(void *d, const void *s, size_t n)
{
    RtlCopyMemory(d, s, n);
    return d;
}

int
ath_hal_memcmp(const void *a, const void *b, size_t n)
{
    const UCHAR *x = a, *y = b;
    size_t i;

    for (i = 0; i < n; i++)
    {
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

void *
ath_os_alloc(size_t Size)
{
    PVOID Buffer = ExAllocatePoolWithTag(NonPagedPool, Size, ATH_OS_TAG);

    if (Buffer)
        RtlZeroMemory(Buffer, Size);
    return Buffer;
}

void
ath_os_free(void *Buffer)
{
    if (Buffer)
        ExFreePoolWithTag(Buffer, ATH_OS_TAG);
}

void
ath_os_vprintf(const char *Format, va_list Args)
{
    vDbgPrintEx(DPFLTR_DEFAULT_ID, DPFLTR_ERROR_LEVEL, Format, Args);
}
