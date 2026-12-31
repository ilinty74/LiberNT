#define STANDALONE
#include <apitest.h>

extern void func_RxFrame(void);
extern void func_SendContext(void);

const struct test winetest_testlist[] =
{
    { "RxFrame", func_RxFrame },
    { "SendContext", func_SendContext },
    { 0, 0 }
};
