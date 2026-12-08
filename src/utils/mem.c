#include "utils/mem.h"
#include "utils/plat.h"

#include <malloc.h>
#include <stdio.h>

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

/* 必须在任何业务分配之前生效，所以用构造函数（优先级 101，早于大多数库）。
 *
 * ★ 只在"参数确实存在"的平台编译：mallopt/M_MMAP_THRESHOLD 是 glibc 的
 *   （musl / macOS / Windows 没有或语义不同），__attribute__((constructor))
 *   是 GCC/Clang 的（MSVC 没有）。两个条件都不满足时整段消失——不能留个
 *   空函数，-Wall -Wextra 会把未使用的 static 函数当警告（零警告门禁）。
 *
 * 映射本身走平台层（sk_map_file/sk_unmap_file）：POSIX 是 mmap，
 * Windows 是 CreateFileMapping + MapViewOfFile。 */
#if !defined(_WIN32) && defined(M_MMAP_THRESHOLD) && defined(__GNUC__)
__attribute__((constructor(101)))
static void sk_pin_allocator(void)
{
    mallopt(M_MMAP_THRESHOLD, SK_MMAP_THRESHOLD_BYTES);
    mallopt(M_TRIM_THRESHOLD, -1);
}
#endif

void *sk_mmap_file(const char *path, size_t *out_len)
{
    return sk_map_file(path, out_len);
}

int sk_munmap(void *addr, size_t len)
{
    sk_unmap_file(addr, len);
    return 0;
}

void sk_mmap_willneed(void *addr, size_t len)
{
    if (!addr || len == 0) return;
#if !defined(_WIN32)
    (void)madvise(addr, len, MADV_WILLNEED);
#else
    (void)addr; (void)len;
#endif
}
