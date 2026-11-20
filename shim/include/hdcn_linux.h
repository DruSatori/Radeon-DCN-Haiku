/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * hdcn_linux.h: clean-room Linux kernel API subset for the vendored DC code
 * (plan P1c 4.1, DC-SHIM-MEASUREMENT.md section 2). Header-only; every
 * <linux/...>, <asm/...>, <drm/...> stub in shim/include includes this
 * file. OS services go through hdcn_os.h. Written from the documented
 * semantics of each name, not copied from Linux.
 *
 * Rules: WARN_ON/ASSERT/BUG_ON log and count (hdcn_warn), never vanish and
 * never panic. Allocation failures return NULL as in Linux.
 */
#ifndef HDCN_LINUX_H
#define HDCN_LINUX_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * ---- types ----
 * As Linux (int-ll64): the 64-bit types are long long, and uintN_t are the
 * same types as uN, so DC's mixing of u64 and uint64_t pointers is valid.
 * gcc's <stdint.h> (unsigned long for uint64_t) is therefore kept out of the
 * DC world: its include guard is set here and the limits are defined below.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed char s8;
typedef short s16;
typedef int s32;
typedef long long s64;
typedef u8 uint8_t;
typedef u16 uint16_t;
typedef u32 uint32_t;
typedef u64 uint64_t;
typedef s8 int8_t;
typedef s16 int16_t;
typedef s32 int32_t;
typedef s64 int64_t;
typedef unsigned long uintptr_t;
typedef long intptr_t;
#define _GCC_STDINT_H
#define INT8_MAX	127
#define INT16_MAX	32767
#define INT32_MAX	2147483647
#define INT32_MIN	(-INT32_MAX - 1)
#define INT64_MAX	9223372036854775807LL
#define INT64_MIN	(-INT64_MAX - 1)
#define UINT8_MAX	255
#define UINT16_MAX	65535
#define UINT32_MAX	4294967295U
#define UINT64_MAX	18446744073709551615ULL
#define SIZE_MAX	(~(size_t)0)

#include "../hdcn_os.h"
typedef u8 __u8;
typedef u16 __u16;
typedef u32 __u32;
typedef u64 __u64;
typedef s8 __s8;
typedef s16 __s16;
typedef s32 __s32;
typedef s64 __s64;
typedef u16 __le16;
typedef u32 __le32;
typedef u64 __le64;
typedef u16 __be16;
typedef u32 __be32;
typedef u64 __be64;
typedef long ssize_t;
typedef unsigned int uint;
typedef unsigned long ulong;
typedef u64 phys_addr_t;
typedef u64 dma_addr_t;
typedef u64 resource_size_t;
typedef unsigned int gfp_t;
typedef long long loff_t;
typedef struct { int counter; } atomic_t;

/* ---- limits ---- */
#define U8_MAX		((u8)~0U)
#define U16_MAX		((u16)~0U)
#define U32_MAX		((u32)~0U)
#define U64_MAX		((u64)~0ULL)
#define S8_MAX		((s8)(U8_MAX >> 1))
#define S16_MAX		((s16)(U16_MAX >> 1))
#define S32_MAX		((s32)(U32_MAX >> 1))
#define S32_MIN		((s32)(-S32_MAX - 1))
#define S64_MAX		((s64)(U64_MAX >> 1))
#define S64_MIN		((s64)(-S64_MAX - 1))
#define INT_MAX		__INT_MAX__
#define INT_MIN		(-INT_MAX - 1)
#define UINT_MAX	(INT_MAX * 2U + 1U)
#define LONG_MAX	__LONG_MAX__
#define LONG_MIN	(-LONG_MAX - 1)
#define ULONG_MAX	(LONG_MAX * 2UL + 1UL)
#define LLONG_MAX	__LONG_LONG_MAX__
#define ULLONG_MAX	(LLONG_MAX * 2ULL + 1ULL)
#define SHRT_MAX	__SHRT_MAX__
#define USHRT_MAX	(SHRT_MAX * 2 + 1)

/* ---- errno (Linux values; they never leave the DC world) ---- */
#define EPERM		1
#define ENOENT		2
#define EIO		5
#define ENXIO		6
#define E2BIG		7
#define EAGAIN		11
#define ENOMEM		12
#define EFAULT		14
#define EBUSY		16
#define EEXIST		17
#define ENODEV		19
#define EINVAL		22
#define ENOSPC		28
#define ERANGE		34
#define ENODATA		61
#define ETIME		62
#define EPROTO		71
#define EOVERFLOW	75
#define EOPNOTSUPP	95
#define ETIMEDOUT	110
#define ENOTSUPP	524

/* ---- compiler attributes (Linux compiler_attributes.h names) ---- */
#define __packed		__attribute__((__packed__))
#define __aligned(x)		__attribute__((__aligned__(x)))
#define __printf(a, b)		__attribute__((__format__(printf, a, b)))
#define __maybe_unused		__attribute__((__unused__))
#define __always_unused		__attribute__((__unused__))
#define __used			__attribute__((__used__))
#define __always_inline		inline __attribute__((__always_inline__))
#define noinline		__attribute__((__noinline__))
#define noinline_for_stack	noinline
#define __noreturn		__attribute__((__noreturn__))
#define __must_check		__attribute__((__warn_unused_result__))
#define __cold			__attribute__((__cold__))
#define __pure			__attribute__((__pure__))
#define __weak			__attribute__((__weak__))
#define __counted_by(m)
#define __nonstring
#define __user
#define __iomem
#define __force
#define __rcu
#define __init
#define __exit
#define __read_mostly
#define __randomize_layout
#define fallthrough		__attribute__((__fallthrough__))
#define likely(x)		__builtin_expect(!!(x), 1)
#define unlikely(x)		__builtin_expect(!!(x), 0)
#define barrier()		__asm__ __volatile__("" ::: "memory")
#define EXPORT_SYMBOL(s)
#define EXPORT_SYMBOL_GPL(s)
#define EXPORT_SYMBOL_NS_GPL(s, ns)
#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_DESCRIPTION(x)

/* ---- generic helpers ---- */
#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))
#define container_of(ptr, type, member) \
	((type *)(void *)((char *)(ptr) - offsetof(type, member)))
/* Linux semantics: a statement, the condition need only fold at -O2 */
#define BUILD_BUG_ON(c)		do { 	extern void __hdcn_bbo(void) __attribute__((__error__("BUILD_BUG_ON(" #c ")"))); 	if (c) __hdcn_bbo(); } while (0)
#define BUILD_BUG_ON_MSG(c, m)	_Static_assert(!(c), m)
/* reached only from DC_FP_START in an SSE file: must not compile */
#define BUILD_BUG()		__hdcn_build_bug()
extern void __hdcn_build_bug(void) __attribute__((__error__("BUILD_BUG")));
#define __HDCN_SA1(c)		_Static_assert(c, #c)
#define __HDCN_SA2(c, m)	_Static_assert(c, m)
#define __HDCN_SAX(_1, _2, n, ...) n
#define static_assert(...)	__HDCN_SAX(__VA_ARGS__, __HDCN_SA2, __HDCN_SA1, x)(__VA_ARGS__)
#define READ_ONCE(x)		(*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)	(*(volatile __typeof__(x) *)&(x) = (v))
#define BIT(n)			(1UL << (n))
#define BIT_ULL(n)		(1ULL << (n))
#define GENMASK(h, l)		(((~0UL) << (l)) & (~0UL >> (63 - (h))))
#define GENMASK_ULL(h, l)	(((~0ULL) << (l)) & (~0ULL >> (63 - (h))))
#define lower_32_bits(n)	((u32)((n) & 0xffffffff))
#define upper_32_bits(n)	((u32)(((u64)(n)) >> 32))
#define DIV_ROUND_UP(n, d)	(((n) + (d) - 1) / (d))
#define DIV_ROUND_UP_ULL(n, d)	((u64)DIV_ROUND_UP((u64)(n), (u64)(d)))
#define DIV_ROUND_CLOSEST(x, d)	({ __typeof__(x) __x = (x); __typeof__(d) __d = (d); \
	(((__typeof__(x))-1) > 0 || ((__typeof__(d))-1) > 0 || ((__x) > 0) == ((__d) > 0)) ? \
	(((__x) + ((__d) / 2)) / (__d)) : (((__x) - ((__d) / 2)) / (__d)); })
#define DIV_ROUND_CLOSEST_ULL(x, d) ({ u64 __x = (x); u32 __d = (d); (__x + __d / 2) / __d; })
#define roundup(x, y)		((((x) + ((y) - 1)) / (y)) * (y))
#define rounddown(x, y)		((x) - ((x) % (y)))
#define round_up(x, y)		((((x) - 1) | ((__typeof__(x))((y) - 1))) + 1)
#define round_down(x, y)	((x) & ~((__typeof__(x))((y) - 1)))
#define ALIGN(x, a)		(((x) + ((__typeof__(x))(a) - 1)) & ~((__typeof__(x))(a) - 1))
#define IS_ALIGNED(x, a)	(((x) & ((__typeof__(x))(a) - 1)) == 0)

#define min(a, b)	({ __typeof__(a) __a = (a); __typeof__(b) __b = (b); __a < __b ? __a : __b; })
#define max(a, b)	({ __typeof__(a) __a = (a); __typeof__(b) __b = (b); __a > __b ? __a : __b; })
#define min_t(t, a, b)	({ t __a = (a); t __b = (b); __a < __b ? __a : __b; })
#define max_t(t, a, b)	({ t __a = (a); t __b = (b); __a > __b ? __a : __b; })
#define min3(a, b, c)	min(min(a, b), c)
#define max3(a, b, c)	max(max(a, b), c)
#define clamp(v, lo, hi)	min(max(v, lo), hi)
#define clamp_t(t, v, lo, hi)	min_t(t, max_t(t, v, lo), hi)
#define clamp_val(v, lo, hi)	clamp_t(__typeof__(v), v, lo, hi)
#define swap(a, b)	do { __typeof__(a) __t = (a); (a) = (b); (b) = __t; } while (0)
#define abs(x)		({ __typeof__(x) __v = (x); __v < 0 ? -__v : __v; })

#define ilog2(n)	((int)(sizeof(n) <= 4 ? 31 - __builtin_clz((u32)(n)) : 63 - __builtin_clzll((u64)(n))))
#define is_power_of_2(n)	((n) != 0 && (((n) & ((n) - 1)) == 0))
#define order_base_2(n)	((n) > 1 ? ilog2((n) - 1) + 1 : 0)
static inline unsigned long roundup_pow_of_two(unsigned long n)
{
	return n <= 1 ? 1 : 1UL << (64 - __builtin_clzl(n - 1));
}
static inline unsigned int hweight32(u32 w) { return __builtin_popcount(w); }
static inline unsigned int hweight8(u8 w) { return __builtin_popcount(w); }
static inline unsigned long __ffs(unsigned long w) { return __builtin_ctzl(w); }
static inline int fls(unsigned int x) { return x ? 32 - __builtin_clz(x) : 0; }
static inline int ffs(int x) { return __builtin_ffs(x); }

/* ---- 64-bit division (x86_64: native) ---- */
static inline u64 div_u64_rem(u64 n, u32 d, u32 *rem) { *rem = n % d; return n / d; }
static inline u64 div_u64(u64 n, u32 d) { return n / d; }
static inline s64 div_s64(s64 n, s32 d) { return n / d; }
static inline u64 div64_u64(u64 n, u64 d) { return n / d; }
static inline s64 div64_s64(s64 n, s64 d) { return n / d; }
static inline u64 div64_u64_rem(u64 n, u64 d, u64 *rem) { *rem = n % d; return n / d; }
static inline u64 mul_u64_u32_div(u64 a, u32 m, u32 d) { return (u64)(((unsigned __int128)a * m) / d); }
#define do_div(n, base)	({ u32 __b = (base); u32 __r = (u32)((u64)(n) % __b); (n) = (u64)(n) / __b; __r; })
#define size_mul(a, b)	((size_t)(a) * (size_t)(b))

/* ---- byte order (x86_64: little endian) ---- */
#define le16_to_cpu(x)	((u16)(x))
#define le32_to_cpu(x)	((u32)(x))
#define le64_to_cpu(x)	((u64)(x))
#define cpu_to_le16(x)	((__le16)(x))
#define cpu_to_le32(x)	((__le32)(x))
#define cpu_to_le64(x)	((__le64)(x))
#define be16_to_cpu(x)	__builtin_bswap16(x)
#define be32_to_cpu(x)	__builtin_bswap32(x)
#define cpu_to_be16(x)	__builtin_bswap16(x)
#define cpu_to_be32(x)	__builtin_bswap32(x)
#define le16_to_cpup(p)	(*(const u16 *)(p))
#define le32_to_cpup(p)	(*(const u32 *)(p))
static inline void le16_add_cpu(__le16 *v, u16 x) { *v += x; }
static inline void le32_add_cpu(__le32 *v, u32 x) { *v += x; }
static inline u16 get_unaligned_le16(const void *p) { u16 v; __builtin_memcpy(&v, p, 2); return v; }
static inline u32 get_unaligned_le32(const void *p) { u32 v; __builtin_memcpy(&v, p, 4); return v; }
static inline void put_unaligned_le16(u16 v, void *p) { __builtin_memcpy(p, &v, 2); }
static inline void put_unaligned_le32(u32 v, void *p) { __builtin_memcpy(p, &v, 4); }

/* ---- strings (Haiku kernel exports these; small constant sizes inline) ---- */
void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
int memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
size_t strnlen(const char *, size_t);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strncpy(char *, const char *, size_t);
char *strstr(const char *, const char *);
size_t strlcpy(char *, const char *, size_t);
int snprintf(char *, size_t, const char *, ...) __printf(3, 4);
int vsnprintf(char *, size_t, const char *, va_list);
int sprintf(char *, const char *, ...) __printf(2, 3);
#define memset(d, c, n)		__builtin_memset(d, c, n)
#define memcpy(d, s, n)		__builtin_memcpy(d, s, n)
#define memmove(d, s, n)	__builtin_memmove(d, s, n)
#define memcmp(a, b, n)		__builtin_memcmp(a, b, n)
static inline ssize_t strscpy(char *d, const char *s, size_t n)
{
	size_t l = strnlen(s, n);
	if (n == 0)
		return -E2BIG;
	if (l == n) {
		memcpy(d, s, n - 1);
		d[n - 1] = '\0';
		return -E2BIG;
	}
	memcpy(d, s, l + 1);
	return l;
}
static inline const char *str_yes_no(bool v) { return v ? "yes" : "no"; }
static inline const char *str_on_off(bool v) { return v ? "on" : "off"; }
static inline const char *str_true_false(bool v) { return v ? "true" : "false"; }
static inline const char *str_enable_disable(bool v) { return v ? "enable" : "disable"; }
static inline const char *str_enabled_disabled(bool v) { return v ? "enabled" : "disabled"; }

/* ---- allocation (gfp flags ignored: DC allocates from thread context) ---- */
#define GFP_KERNEL	0x1u
#define GFP_ATOMIC	0x2u
#define GFP_NOWAIT	0x4u
#define __GFP_ZERO	0x100u
#define GFP_DMA32	0x8u
static inline void *kmalloc(size_t n, gfp_t f) { return hdcn_alloc(n, (f & __GFP_ZERO) != 0); }
static inline void *kzalloc(size_t n, gfp_t f) { (void)f; return hdcn_alloc(n, 1); }
static inline void *kvmalloc(size_t n, gfp_t f) { return kmalloc(n, f); }
static inline void *kvzalloc(size_t n, gfp_t f) { return kzalloc(n, f); }
static inline void *vzalloc(size_t n) { return hdcn_alloc(n, 1); }
static inline void *vmalloc(size_t n) { return hdcn_alloc(n, 0); }
static inline void *kmalloc_array(size_t n, size_t s, gfp_t f)
{
	if (s != 0 && n > (size_t)-1 / s)
		return NULL;
	return kmalloc(n * s, f);
}
static inline void *kcalloc(size_t n, size_t s, gfp_t f) { return kmalloc_array(n, s, f | __GFP_ZERO); }
static inline void *krealloc(void *p, size_t n, gfp_t f) { (void)f; return hdcn_realloc(p, n); }
static inline void *krealloc_array(void *p, size_t n, size_t s, gfp_t f)
{
	if (s != 0 && n > (size_t)-1 / s)
		return NULL;
	return krealloc(p, n * s, f);
}
static inline void *kmemdup(const void *s, size_t n, gfp_t f)
{
	void *p = kmalloc(n, f);
	if (p != NULL)
		memcpy(p, s, n);
	return p;
}
static inline void kfree(const void *p) { hdcn_free((void *)p); }
static inline void kvfree(const void *p) { hdcn_free((void *)p); }
static inline void vfree(const void *p) { hdcn_free((void *)p); }
/* Linux 7.x typed allocators: optional trailing gfp argument */
#define __hdcn_objs(fn, T, n)	((T *)fn(size_mul(sizeof(T), (n)), GFP_KERNEL))
#define kmalloc_obj(V, ...)	__hdcn_objs(kmalloc, __typeof__(V), 1)
#define kmalloc_objs(V, n, ...)	__hdcn_objs(kmalloc, __typeof__(V), n)
#define kzalloc_obj(V, ...)	__hdcn_objs(kzalloc, __typeof__(V), 1)
#define kzalloc_objs(V, n, ...)	__hdcn_objs(kzalloc, __typeof__(V), n)
#define kvmalloc_obj(V, ...)	__hdcn_objs(kvmalloc, __typeof__(V), 1)
#define kvmalloc_objs(V, n, ...) __hdcn_objs(kvmalloc, __typeof__(V), n)
#define kvzalloc_obj(V, ...)	__hdcn_objs(kvzalloc, __typeof__(V), 1)
#define kvzalloc_objs(V, n, ...) __hdcn_objs(kvzalloc, __typeof__(V), n)

/* ---- time and delays ---- */
#define NSEC_PER_USEC	1000L
#define NSEC_PER_MSEC	1000000L
#define USEC_PER_MSEC	1000L
#define MSEC_PER_SEC	1000L
#define USEC_PER_SEC	1000000L
#define NSEC_PER_SEC	1000000000L
#define TASK_UNINTERRUPTIBLE	2
typedef s64 ktime_t;
static inline void udelay(unsigned long us) { hdcn_udelay((u32)us); }
static inline void ndelay(unsigned long ns) { hdcn_udelay((u32)((ns + 999) / 1000)); }
static inline void mdelay(unsigned long ms) { while (ms--) hdcn_udelay(1000); }
static inline void msleep(unsigned int ms) { hdcn_sleep_us((u64)ms * 1000); }
static inline void usleep_range(unsigned long lo, unsigned long hi) { (void)hi; hdcn_sleep_us(lo); }
static inline void usleep_range_state(unsigned long lo, unsigned long hi, unsigned int s)
{
	(void)s;
	usleep_range(lo, hi);
}
/* Linux fsleep: udelay below 10 us, else sleep */
static inline void fsleep(unsigned long us) { if (us < 10) udelay(us); else hdcn_sleep_us(us); }
static inline u64 ktime_get_raw_ns(void) { return hdcn_now_ns(); }
static inline u64 ktime_get_ns(void) { return hdcn_now_ns(); }
static inline ktime_t ktime_get(void) { return (ktime_t)hdcn_now_ns(); }
static inline s64 ktime_to_ns(ktime_t t) { return t; }
static inline s64 ktime_us_delta(ktime_t a, ktime_t b) { return (a - b) / 1000; }
static inline ktime_t ktime_sub(ktime_t a, ktime_t b) { return a - b; }
static inline s64 ktime_to_us(ktime_t t) { return t / 1000; }
static inline s64 ktime_to_ms(ktime_t t) { return t / 1000000; }

/* ---- logging ---- */
#define __hdcn_log(l, fmt, ...)	hdcn_log(l, fmt, ##__VA_ARGS__)
#define pr_err(fmt, ...)	__hdcn_log(HDCN_ERR, fmt, ##__VA_ARGS__)
#define pr_warn(fmt, ...)	__hdcn_log(HDCN_WARN, fmt, ##__VA_ARGS__)
#define pr_info(fmt, ...)	__hdcn_log(HDCN_INFO, fmt, ##__VA_ARGS__)
#define pr_debug(fmt, ...)	__hdcn_log(HDCN_DEBUG, fmt, ##__VA_ARGS__)
#define printk(fmt, ...)	__hdcn_log(HDCN_INFO, fmt, ##__VA_ARGS__)
#define KERN_ERR	""
#define KERN_WARNING	""
#define KERN_INFO	""
#define KERN_DEBUG	""

/* ---- WARN/BUG: log + count, the value is the condition (Linux semantics) ---- */
#define WARN_ON(c) ({ int __w = !!(c); if (unlikely(__w)) hdcn_warn(__FILE__, __LINE__, "WARN_ON(" #c ")"); __w; })
#define WARN_ON_ONCE(c) ({ static bool __once; int __w = !!(c); \
	if (unlikely(__w) && !__once) { __once = true; hdcn_warn(__FILE__, __LINE__, "WARN_ON_ONCE(" #c ")"); } __w; })
#define WARN(c, fmt, ...) ({ int __w = !!(c); if (unlikely(__w)) { \
	hdcn_warn(__FILE__, __LINE__, "WARN(" #c ")"); hdcn_log(HDCN_WARN, fmt, ##__VA_ARGS__); } __w; })
#define WARN_ONCE(c, fmt, ...)	WARN(c, fmt, ##__VA_ARGS__)
#define BUG_ON(c)	do { if (unlikely(c)) hdcn_warn(__FILE__, __LINE__, "BUG_ON(" #c ")"); } while (0)
#define BUG()		hdcn_warn(__FILE__, __LINE__, "BUG()")

/* ---- kref (atomic, no locks needed) ---- */
struct kref { int refcount; };
static inline void kref_init(struct kref *k) { __atomic_store_n(&k->refcount, 1, __ATOMIC_RELAXED); }
static inline void kref_get(struct kref *k) { __atomic_add_fetch(&k->refcount, 1, __ATOMIC_RELAXED); }
static inline unsigned int kref_read(const struct kref *k) { return __atomic_load_n(&k->refcount, __ATOMIC_RELAXED); }
static inline int kref_put(struct kref *k, void (*release)(struct kref *))
{
	if (__atomic_sub_fetch(&k->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
		release(k);
		return 1;
	}
	return 0;
}
static inline int atomic_read(const atomic_t *v) { return __atomic_load_n(&v->counter, __ATOMIC_RELAXED); }
static inline void atomic_set(atomic_t *v, int i) { __atomic_store_n(&v->counter, i, __ATOMIC_RELAXED); }
static inline void atomic_inc(atomic_t *v) { __atomic_add_fetch(&v->counter, 1, __ATOMIC_RELAXED); }
static inline void atomic_dec(atomic_t *v) { __atomic_sub_fetch(&v->counter, 1, __ATOMIC_RELAXED); }

/*
 * Kernel objects that vendored drm_dp_helper.h embeds by value. DC never
 * touches them (measurement section 2); they only need a size.
 */
struct mutex { long _unused; };
struct i2c_adapter { long _unused; };
struct work_struct { long _unused; };
struct delayed_work { long _unused; };
struct list_head { struct list_head *next, *prev; };
struct device;
struct module;
struct edid;
struct seq_file;
struct drm_printer;
struct drm_device;
struct drm_connector;
struct drm_edid;
struct cec_adapter;
struct dentry;

#endif /* HDCN_LINUX_H */
