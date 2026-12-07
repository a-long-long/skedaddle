/* nm_crc32.h — .nm 格式 header 完整性校验用的 CRC-32（zlib 多项式 0xEDB88320）。
 *
 * 打包端（tools/nm_pack.c）与读取端（src/map/nm_read.c）共用同一实现，
 * 以 static inline 头文件分发，两处各自实例化、不引入新的链接依赖。
 * 对照 OBF：OsmAnd 二进制每个 section 头都有长度+版本强校验，损坏文件
 * 在打开时报错而不是解压到一半静默错位——.nm v3 起至少 header 有 CRC。
 */
#ifndef SK_NM_CRC32_H
#define SK_NM_CRC32_H

#include <stdint.h>
#include <stddef.h>

static inline uint32_t nm_crc32(const void *data, size_t len)
{
    static uint32_t tab[256];
    static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : (c >> 1);
            tab[i] = c;
        }
        init = 1;
    }
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFu;
    while (len--) c = tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

#endif
