/* SPDX-License-Identifier: MIT */
#ifndef RTW89_LINUX_AVERAGE_H
#define RTW89_LINUX_AVERAGE_H
#include "rtw89_os.h"

/* Linux 的 EWMA 是一种定点指数平均；这里只要编译/运行语义近似即可 */
#define DECLARE_EWMA(name, prec, weight)                                                   \
    struct ewma_##name {                                                                   \
        u64 internal;                                                                      \
    };                                                                                     \
    static inline void ewma_##name##_init(struct ewma_##name *e)                           \
    {                                                                                      \
        e->internal = 0;                                                                   \
    }                                                                                      \
    static inline unsigned long ewma_##name##_read(struct ewma_##name *e)                  \
    {                                                                                      \
        return (unsigned long)e->internal;                                                 \
    }                                                                                      \
    static inline void ewma_##name##_add(struct ewma_##name *e, unsigned long val)         \
    {                                                                                      \
        e->internal = (u64)val;                                                            \
    }

#endif
