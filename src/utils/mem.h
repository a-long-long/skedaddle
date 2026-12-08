#ifndef SKEDADDLE_MEM_H
#define SKEDADDLE_MEM_H

#include <stddef.h>
#include <stdint.h>

/* ---------------------------------------------------------------------------
 * 本机（UOS 20 / glibc 2.28.34-deepin1 / aarch64）实测：
 *   glibc 会动态调整 mmap_threshold —— 每释放一个 mmap 大块，阈值就被抬到该块大小。
 *   于是之后十几 MB 的数组不再走 mmap，改从 brk 主堆分配，而这条路径在本机不可靠，
 *   表现为某个函数里出现"不可能的取值"并 SIGSEGV（上一版 Skedaddle 正是崩在
 *   append_block_to_map）。进程启动时钉死分配器即可，与具体取值无关，
 *   "显式设置这两个参数"这件事本身才是关键（置上 no_dyn_threshold）。
 * ------------------------------------------------------------------------- */
#define SK_MMAP_THRESHOLD_BYTES (128 * 1024)

/* 只读文件映射；返回映射地址，长度写入 *out_len。失败返回 NULL。
 * 实现走平台层（utils/plat.c）：POSIX mmap / Windows CreateFileMapping。 */
void *sk_mmap_file(const char *path, size_t *out_len);

/* 解除映射（Windows 上还要关掉映射句柄，所以地址和长度都要原样传回）。 */
int sk_munmap(void *addr, size_t len);

/* 异步预读整块映射：只触发内核 readahead，不改变映射语义，也不保证常驻。
 * 用于「马上要随机访问的 rev.bin」——mmap 后不预读时，双向 A* 每次反向
 * 展开都是一次磁盘缺页，实测能把 0.7s 的路线拖到 6s+。Windows 上暂空操作。 */
void sk_mmap_willneed(void *addr, size_t len);

#endif
