#pragma once
#ifndef __packed
#define __packed __attribute__((__packed__))
#endif
#ifndef __aligned
#define __aligned(x) __attribute__((__aligned__(x)))
#endif
#ifndef __unused
#define __unused __attribute__((__unused__))
#endif
#ifndef __STRING
#define __STRING(x) #x
#endif
#ifndef __DECONST
#define __DECONST(type, var) ((type)(unsigned long long)(const void *)(var))
#endif
#ifndef __predict_false
#define __predict_false(x) (x)
#define __predict_true(x) (x)
#endif
#ifndef __containerof
#define __containerof(x, s, m) ((s *)((char *)(x) - __builtin_offsetof(s, m)))
#endif
#define __BEGIN_DECLS
#define __END_DECLS
#ifndef __printflike
#define __printflike(a, b) __attribute__((__format__(__printf__, a, b)))
#endif
#include <stdarg.h>
#ifndef __va_list
#define __va_list va_list
#endif
