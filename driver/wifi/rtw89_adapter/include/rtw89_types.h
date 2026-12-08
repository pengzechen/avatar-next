/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   rtw89_types.h — rtw89 兼容层的基础类型/宏

   从 rtw89_os.h 拆出来的“最底层”部分，只依赖 include/types.h：
     - Linux 标量类型（u8/s8/…、__le16/__be32、dma_addr_t、gfp_t）
     - 属性/修饰（__packed/__aligned/__must_check/likely…）
     - 位/算术宏（GENMASK、FIELD_PREP/FIELD_GET、min/max/clamp、round_up/ALIGN…）
     - 字节序与 le/be 位段助手（le32_get_bits 等）

   这一层不碰内核对象、不声明任何运行期函数，所以可以放心被任何
   子系统头先 include。
*/

#ifndef RTW89_TYPES_H
#define RTW89_TYPES_H

#include "types.h"

/* ── Linux 标量类型 ───────────────────────────────────────────── */
typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;

typedef uint8_t __u8;
typedef int8_t __s8;
typedef uint16_t __u16;
typedef int16_t __s16;
typedef uint32_t __u32;
typedef int32_t __s32;
typedef uint64_t __u64;
typedef int64_t __s64;

typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint16_t __be16;
typedef uint32_t __be32;
typedef uint64_t __be64;
typedef uint16_t __sum16;

typedef uintptr_t dma_addr_t;
typedef uint64_t phys_addr_t;
typedef unsigned int gfp_t;
typedef int irqreturn_t;
typedef unsigned long kernel_ulong_t;

/*
   注意：这些 atomic 只是“名字叫 atomic”的普通变量，没有内存屏障、没有
   原子指令。当前只用于单线程初始化/状态位（wifi 路径是单写者 + 轮询），
   不要拿它们做跨核同步；真需要原子语义时换成 kernel 的 atomic。
*/
typedef struct {
    int counter;
} atomic_t;

typedef struct {
    int64_t counter;
} atomic64_t;

static inline int64_t atomic64_read(const atomic64_t *v)
{
    return v->counter;
}

static inline void atomic64_set(atomic64_t *v, int64_t i)
{
    v->counter = i;
}

static inline int64_t atomic64_inc_return(atomic64_t *v)
{
    return ++v->counter;
}

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif
#ifndef ETH_HLEN
#define ETH_HLEN 14
#endif

/* ── 属性/修饰 ────────────────────────────────────────────────── */
#ifndef __packed
#define __packed PACKED
#endif
#define __aligned(x) __attribute__((aligned(x)))
#define __iomem
#define __force
#define __bitwise
#define __user
#define __rcu
#define __must_check
#define __maybe_unused UNUSED
#define __init
#define __exit
#define __ref
#define __always_inline       inline __attribute__((always_inline))
#define noinline              __attribute__((noinline))
#define __printf(a, b)        __attribute__((format(printf, a, b)))
#define fallthrough           __attribute__((fallthrough))
#define ____cacheline_aligned __attribute__((aligned(64)))

#ifndef likely
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

/* ── 位/算术宏 ────────────────────────────────────────────────── */
#ifndef GENMASK
#define GENMASK(h, l) (((~0UL) << (l)) & (~0UL >> (63 - (h))))
#endif
#ifndef GENMASK_ULL
#define GENMASK_ULL(h, l) (((~0ULL) << (l)) & (~0ULL >> (63 - (h))))
#endif
#ifndef FIELD_PREP
#define FIELD_PREP(mask, val) (((mask) & ((val) << __builtin_ctzll(mask))))
#endif
#ifndef FIELD_GET
#define FIELD_GET(mask, val) (((val) & (mask)) >> __builtin_ctzll(mask))
#endif

#define lower_32_bits(n)           ((u32)((n) & 0xffffffffU))
#define upper_32_bits(n)           ((u32)(((n) >> 16) >> 16))
#define IS_ERR_OR_NULL(p)          (!(p))
#define PTR_ERR(p)                 (-1L)
#define ERR_PTR(e)                 ((void *)(long)(e))
#define IS_ERR(p)                  (0)
#define UINT_MAX                   0xffffffffU
#define S8_MIN                     (-128)
#define S8_MAX                     127
#define U8_MAX                     255U
#define S16_MIN                    (-32768)
#define S16_MAX                    32767
#define U16_MAX                    65535U
#define S32_MIN                    (-2147483647 - 1)
#define S32_MAX                    2147483647
#define U32_MAX                    0xffffffffU
#define INT_MAX                    0x7fffffff
#define MAX_ORDER                  11
#define HZ                         100U
#define DEFINE_MUTEX(m)            struct mutex m = { 0 }
#define DECLARE_BITMAP(name, bits) unsigned long name[((bits) + 63) / 64]
#define BITS_PER_LONG              64
#define BITS_TO_LONGS(n)           (((n) + 63) / 64)
#ifndef round_up
#define round_up(x, y) ((((x) + (y) - 1) / (y)) * (y))
#endif
#define ALIGN(x, a)          ALIGN_UP(x, a)
#define __ALIGN_KERNEL(x, a) ALIGN_UP(x, a)
#define min_t(t, a, b)       ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b)       ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
/*
   用三个临时变量（而不是直接对 (t)(lo)/(t)(hi) 比较）：当 t 是无符号类型且
   lo == 0 时，`__v < (t)0` 恒假，GCC 会报 -Wtype-limits。临时变量同时把
   v/lo/hi 的求值次数固定为一次（原宏是“两次求值”）。
*/
#define clamp_t(t, v, lo, hi) \
    ({ \
        t __v = (t)(v); \
        t __lo = (t)(lo); \
        t __hi = (t)(hi); \
        __v < __lo ? __lo : (__v > __hi ? __hi : __v); \
    })
#define clamp_val(v, lo, hi) clamp_t(__typeof__(v), v, lo, hi)

/* Linux 同名宏；上游大量使用，注意它们都是“两次求值”的宏。 */
#ifndef abs
#define abs(x) ((x) < 0 ? -(x) : (x))
#endif
#ifndef clamp
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
#endif
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#endif
#define IS_ENABLED(x) 0
#ifndef static_assert
#define static_assert _Static_assert
#endif

/* 编译期/一次性访问助手。BUILD_BUG_ON 是空实现：只保证编译通过，
   不要把它当成真正的布局检查。 */
#define BUILD_BUG_ON(c)          ((void)0)
#define READ_ONCE(x)             (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)         (*(volatile __typeof__(x) *)&(x) = (v))
#define DIV_ROUND_DOWN_ULL(a, b) ((a) / (b))
#define DMA_BIT_MASK(n)          ((n) == 64 ? ~0ULL : ((1ULL << (n)) - 1))

/* 字节序：RK3588 是 little-endian */
#define cpu_to_le16(x) ((__le16)(x))
#define htons(x)       cpu_to_be16(x)
#define ntohs(x)       be16_to_cpu(x)
#define le16_to_cpu(x) ((u16)(x))
#define cpu_to_le32(x) ((__le32)(x))
#define le32_to_cpu(x) ((u32)(x))
#define cpu_to_le64(x) ((__le64)(x))
#define le64_to_cpu(x) ((u64)(x))
#define cpu_to_be16(x) ((__be16)(((x) >> 8) | (((x) & 0xff) << 8)))
#define cpu_to_be32(x) ((__be32)__builtin_bswap32((u32)(x)))
#define be16_to_cpu(x) cpu_to_be16(x)
#define be32_to_cpu(x) __builtin_bswap32((u32)(x))

static inline u32 le32_get_bits(__le32 v, u32 mask)
{
    return ((u32)v & mask) >> __builtin_ctzll(mask);
}

static inline void le32p_replace_bits(__le32 *p, u32 v, u32 mask)
{
    u32 val = (u32)*p;
    val &= ~mask;
    val |= FIELD_PREP(mask, v);
    *p = (__le32)val;
}

static inline __le16 le16_encode_bits(u16 v, u16 mask)
{
    return (__le16)(((u32)v << __builtin_ctz((unsigned)mask)) & mask);
}

static inline u16 le16_get_bits(__le16 v, u16 mask)
{
    return (u16)(((u16)v & mask) >> __builtin_ctz((unsigned)mask));
}

#endif /* RTW89_TYPES_H */
