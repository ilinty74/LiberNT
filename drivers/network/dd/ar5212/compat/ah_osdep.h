/*
 * PROJECT:     LiberNT Atheros AR5212 Native 802.11 Miniport
 * LICENSE:     ISC (matches the FreeBSD HAL this header serves)
 * PURPOSE:     OS-dependent definitions for the FreeBSD Atheros HAL
 */
#pragma once

#include <stddef.h>
#include <sys/cdefs.h>

typedef unsigned char       uint8_t;
typedef signed char         int8_t;
typedef unsigned short      uint16_t;
typedef short               int16_t;
typedef unsigned int        uint32_t;
typedef int                 int32_t;
typedef unsigned long long  uint64_t;
typedef long long           int64_t;
typedef uint8_t  u_int8_t;
typedef uint16_t u_int16_t;
typedef uint32_t u_int32_t;
typedef uint64_t u_int64_t;
typedef unsigned int  u_int;
typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned long u_long;
#if !defined(_UINTPTR_T_DEFINED) && !defined(__uintptr_t_defined)
typedef unsigned long long uintptr_t;
#define _UINTPTR_T_DEFINED
#endif

#ifndef __cplusplus
#ifndef bool
typedef _Bool bool;
#define true 1
#define false 0
#endif
#endif

#define _LITTLE_ENDIAN  1234
#define _BIG_ENDIAN     4321
#define _BYTE_ORDER     _LITTLE_ENDIAN
#define BYTE_ORDER      _BYTE_ORDER
#define LITTLE_ENDIAN   _LITTLE_ENDIAN
#define BIG_ENDIAN      _BIG_ENDIAN

#define le16toh(x) ((uint16_t)(x))
#define le32toh(x) ((uint32_t)(x))
#define htole16(x) ((uint16_t)(x))
#define htole32(x) ((uint32_t)(x))
#define __bswap16(x) __builtin_bswap16(x)
#define __bswap32(x) __builtin_bswap32(x)
#define bswap16(x) __builtin_bswap16(x)
#define bswap32(x) __builtin_bswap32(x)

#ifndef nitems
#define nitems(x) (sizeof(x) / sizeof((x)[0]))
#endif
#ifndef howmany
#define howmany(x, y) (((x) + ((y) - 1)) / (y))
#endif
#ifndef roundup
#define roundup(x, y) ((((x) + ((y) - 1)) / (y)) * (y))
#endif
#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef NBBY
#define NBBY 8
#endif
#define setbit(a, i)  (((uint8_t *)(a))[(i) / NBBY] |= 1 << ((i) % NBBY))
#define clrbit(a, i)  (((uint8_t *)(a))[(i) / NBBY] &= ~(1 << ((i) % NBBY)))
#define isset(a, i)   (((const uint8_t *)(a))[(i) / NBBY] & (1 << ((i) % NBBY)))
#define isclr(a, i)   ((((const uint8_t *)(a))[(i) / NBBY] & (1 << ((i) % NBBY))) == 0)

typedef void *HAL_SOFTC;
typedef void *HAL_BUS_TAG;
typedef void *HAL_BUS_HANDLE;
typedef uint32_t HAL_DMA_ADDR;

/*
 * The chip and RF backend "linker sets" become NULL-terminated arrays
 * defined in athglue.c.
 */
#define OS_DATA_SET(set, item)
#define OS_SET_DECLARE(set, ptype) extern ptype *const ath_hal_set_##set[]
#define OS_SET_FOREACH(pvar, set) \
    for ((pvar) = ath_hal_set_##set; *(pvar) != NULL; (pvar)++)

struct ath_hal;

void ath_hal_delay(int usecs);
void ath_hal_reg_write(struct ath_hal *ah, u_int reg, u_int32_t val);
u_int32_t ath_hal_reg_read(struct ath_hal *ah, u_int reg);
void *ath_hal_memset(void *p, int c, size_t n);
void *ath_hal_memcpy(void *d, const void *s, size_t n);
int ath_hal_memcmp(const void *a, const void *b, size_t n);

#define OS_DELAY(_n)            ath_hal_delay(_n)
#define OS_INLINE               __inline
#define OS_MEMZERO(_a, _n)      ath_hal_memset((_a), 0, (_n))
#define OS_MEMCPY(_d, _s, _n)   ath_hal_memcpy((_d), (_s), (_n))
#define OS_MEMCMP(_a, _b, _l)   ath_hal_memcmp((_a), (_b), (_l))
#define bzero(_a, _n)           ath_hal_memset((_a), 0, (_n))
#define memcpy(_d, _s, _n)      ath_hal_memcpy((_d), (_s), (_n))
#define memset(_p, _c, _n)      ath_hal_memset((_p), (_c), (_n))
#define memcmp(_a, _b, _n)      ath_hal_memcmp((_a), (_b), (_n))
#ifndef abs
#define abs(_a)                 __builtin_abs(_a)
#endif

#define OS_REG_UNSWAPPED(_reg)  (0)
#define OS_REG_WRITE_BUFFER_ENABLE(_ah)  do { } while (0)
#define OS_REG_WRITE_BUFFER_DISABLE(_ah) do { } while (0)
#define OS_REG_WRITE_BUFFER_FLUSH(_ah)   do { } while (0)
#define OS_BUS_BARRIER_READ     1
#define OS_BUS_BARRIER_WRITE    2
#define OS_BUS_BARRIER_RW       3
#define OS_BUS_BARRIER(_ah, _start, _len, _t)  __sync_synchronize()
#define OS_BUS_BARRIER_REG(_ah, _reg, _t)      __sync_synchronize()

#define OS_REG_WRITE(_ah, _reg, _val)   ath_hal_reg_write(_ah, _reg, _val)
#define OS_REG_READ(_ah, _reg)          ath_hal_reg_read(_ah, _reg)
#define OS_MARK(_ah, _id, _v)

#define KASSERT(exp, msg) do { } while (0)
