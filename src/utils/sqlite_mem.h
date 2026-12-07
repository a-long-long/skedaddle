#ifndef SK_SQLITE_MEM_H
#define SK_SQLITE_MEM_H

/* ---------------------------------------------------------------------------
 * 从内存镜像打开只读 sqlite 连接（sqlite3_deserialize 封装，header-only）。
 *
 * 用途：.nm 第 4 段 address 里的内嵌地名库（places.db 是完整 sqlite 文件
 * 镜像）。三方都要用：
 *   map/mapset.c   —— 多省子库合并时挂 ATTACH 式镜像 schema（可写 main + 只读镜像）
 *   render/labels.c —— 地名标注连接
 *   search/search.c —— 搜索连接
 * 放 utils 是依赖方向的要求：search 是叶子库（只链 utils），render→map→utils。
 *
 * ★ 版本门槛：sqlite3_deserialize 需 3.36+（默认编译进）。老库返回 NULL，
 *   调用方回落 sidecar 文件路径并提示——优雅降级，不是错误。
 *
 * 所有权：内部把镜像**拷贝**一份交给 sqlite（FREEONCLOSE），原镜像归调用方
 * 继续——同一份省子库可以开出多条连接（标注 + 搜索），互不影响。
 * ------------------------------------------------------------------------- */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sqlite3.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 打开失败（镜像坏 / sqlite 太老 / OOM）返回 NULL。 */
static inline sqlite3 *sk_sqlite_open_mem(const uint8_t *img, uint32_t len)
{
    if (!img || len == 0) return NULL;
    if (sqlite3_libversion_number() < 3036000) return NULL;
    if (len > 0x7FFFFF00u) return NULL;   /* sqlite3_int64 安全余量 */

    /* 拷贝交给 sqlite 持有（FREEONCLOSE 由 sqlite 释放） */
    uint8_t *copy = sqlite3_malloc64((sqlite3_uint64)len);
    if (!copy) return NULL;
    memcpy(copy, img, len);

    sqlite3 *db = NULL;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        sqlite3_free(copy);
        return NULL;
    }
    if (sqlite3_deserialize(db, "main", copy, (sqlite3_int64)len,
                            (sqlite3_int64)len,
                            SQLITE_DESERIALIZE_FREEONCLOSE |
                            SQLITE_DESERIALIZE_READONLY) != SQLITE_OK) {
        sqlite3_free(copy);
        sqlite3_close(db);
        return NULL;
    }
    return db;
}

#ifdef __cplusplus
}
#endif
#endif /* SK_SQLITE_MEM_H */
