/* skedaddle_nm_pack —— 把 products/graph/<省>/ 目录打包成单文件 <省>.nm
 *
 * 背景（PLAN.md §50 之后的新工作，2026-12-06）：
 *   现在一个省是几十个文件（nodes.bin / edges.bin / t_X_Y.areas ...），
 *   Windows 上同时 mmap 几百个文件会撞 168 句柄上限（PROGRESS 已踩过）。
 *   打包成单文件后：
 *     - 一个省 = 一个 mmap 句柄（不再吃满 Windows 限制）
 *     - 分发只需拷 1 个文件（不再是 270+ 个 tile）
 *     - 磁盘占用：routing 不压缩（热数据），disp tiles 可后续接 zstd
 *
 * v1 格式（先跑通闭环，压缩留 v2）：
 *
 *   ┌─ NM Header（128 字节）──────────────────────────┐
 *   │ magic   "NMAP"          4 字节                    │
 *   │ version  uint32 = 1     4 字节                    │
 *   │ nsec    uint32          section 个数               │
 *   │ bbox_w  int32 e7       西                       │
 *   │ bbox_e  int32 e7       东                       │
 *   │ bbox_s  int32 e7       南                       │
 *   │ bbox_n  int32 e7       北                       │
 *   │ reserved 76 字节                                        │
 *   └──────────────────────────────────────────────────┘
 *   ┌─ Section 目录表（nsec × 32 字节）────────────────┐
 *   │ name[24]  char    section 名（NUL 终止）           │
 *   │ offset    uint32   从文件头算起                  │
 *   │ size      uint32   字节数                        │
 *   └──────────────────────────────────────────────────┘
 *   ┌─ Section 数据（顺序拼接）───────────────────────┐
 *   │  <routing: nodes.bin + edges.bin + ...>          │
 *   │  <disp: t_X_Y.areas/lines/polyrefs>              │
 *   │  ...                                              │
 *   └──────────────────────────────────────────────────┘
 *
 * 用法：
 *   skedaddle_nm_pack --in=products/graph/beijing --out=products/maps/beijing.nm
 *   skedaddle_nm_pack --in=... --list         # 只打印将要打包哪些文件
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>

#define NM_MAGIC   0x4E4D4150u   /* "NMAP" */
#define NM_VERSION 1u
#define NM_HEADER_SIZE   128u
#define NM_SECTION_HDR   32u     /* name[24] + offset(4) + size(4) */

typedef struct {
    char     name[24];
    uint32_t offset;
    uint32_t size;
} NmSection;

/* 递归收集目录下所有文件（平铺，记录相对路径） */
typedef struct {
    char   **paths;      /* 相对路径，如 "nodes.bin" 或 "t_5_0.areas" */
    size_t  *sizes;
    size_t   n, cap;
} FileList;

static int fl_push(FileList *fl, const char *rel, uint32_t sz)
{
    if (fl->n == fl->cap) {
        size_t ncap = fl->cap ? fl->cap * 2 : 64;
        char **np = realloc(fl->paths, ncap * sizeof(char *));
        if (!np) return -1;
        fl->paths = np;
        size_t *ns = realloc(fl->sizes, ncap * sizeof(size_t));
        if (!ns) return -1;
        fl->sizes = ns;
        fl->cap = ncap;
    }
    fl->paths[fl->n] = malloc(strlen(rel) + 1);
    if (!fl->paths[fl->n]) return -1;
    strcpy(fl->paths[fl->n], rel);
    fl->sizes[fl->n] = sz;
    fl->n++;
    return 0;
}

static int walk_dir(const char *root, const char *sub, FileList *fl)
{
    char dir[4096];
    if (sub[0])
        snprintf(dir, sizeof(dir), "%s/%s", root, sub);
    else
        snprintf(dir, sizeof(dir), "%s", root);

    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        char rel[4096];
        if (sub[0])
            snprintf(rel, sizeof(rel), "%s/%s", sub, e->d_name);
        else
            snprintf(rel, sizeof(rel), "%s", e->d_name);
        if (S_ISDIR(st.st_mode)) {
            if (walk_dir(root, rel, fl) != 0) { rc = -1; break; }
        } else if (S_ISREG(st.st_mode)) {
            if (fl_push(fl, rel, (uint32_t)st.st_size) != 0) { rc = -1; break; }
        }
    }
    closedir(d);
    return rc;
}

/* 按前缀分 section（v1：3 个 section） */
static const char *section_of(const char *rel)
{
    if (strncmp(rel, "t_", 2) == 0)      return "disp";   /* 显示层 tile */
    if (strncmp(rel, "contour", 7) == 0) return "contour";
    return "routing";                                     /* nodes/edges/restrictions/names/manifest ... */
}

static int cmp_str(const void *a, const void *b)
{
    const char *const *sa = a, *const *sb = b;
    return strcmp(*sa, *sb);
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL;
    int list_only = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        size_t L = strlen(a);
        if (L >= 6 && a[0]=='-' && a[1]=='-' && a[2]=='i' && a[3]=='n' && a[4]=='=') {
            in = a + 5;
        } else if (L >= 7 && a[0]=='-' && a[1]=='-' && a[2]=='o' && a[3]=='u' && a[4]=='t' && a[5]=='=') {
            out = a + 6;
        } else if (strcmp(a, "--list") == 0) {
            list_only = 1;
        }
    }
    if (!in || (!out && !list_only)) {
        fprintf(stderr, "用法: %s --in=<省目录> --out=<输出.nm> [--list]\n", argv[0]);
        return 1;
    }

    FileList fl = {0};
    if (walk_dir(in, "", &fl) != 0) {
        fprintf(stderr, "ERROR: 扫描目录失败 %s\n", in);
        return 1;
    }
    if (fl.n == 0) {
        fprintf(stderr, "ERROR: 目录是空的 %s\n", in);
        return 1;
    }

    /* 按名字排序，让输出可复现 */
    qsort(fl.paths, fl.n, sizeof(char *), cmp_str);

    /* 分 section 统计 */
    uint32_t sz_route = 0, sz_disp = 0, sz_contour = 0;
    uint32_t n_route = 0, n_disp = 0, n_contour = 0;
    for (size_t i = 0; i < fl.n; i++) {
        const char *sec = section_of(fl.paths[i]);
        if (strcmp(sec, "disp") == 0)      { sz_disp += (uint32_t)fl.sizes[i]; n_disp++; }
        else if (strcmp(sec, "contour")==0){ sz_contour += (uint32_t)fl.sizes[i]; n_contour++; }
        else                               { sz_route += (uint32_t)fl.sizes[i]; n_route++; }
    }

    printf("=== nm_pack ===\n");
    printf("输入目录: %s\n", in);
    printf("  routing : %u 文件, %u 字节\n", n_route, sz_route);
    printf("  disp    : %u 文件, %u 字节\n", n_disp, sz_disp);
    printf("  contour : %u 文件, %u 字节\n", n_contour, sz_contour);
    printf("  合计    : %zu 文件\n", fl.n);

    if (list_only) {
        for (size_t i = 0; i < fl.n; i++)
            printf("    [%s] %s  %zu 字节\n",
                   section_of(fl.paths[i]), fl.paths[i], fl.sizes[i]);
        return 0;
    }

    /* 写文件 */
    FILE *f = fopen(out, "wb");
    if (!f) { perror("fopen"); return 1; }

    /* 3 个 section（顺序固定） */
    NmSection sec[3];
    memset(sec, 0, sizeof(sec));
    strcpy(sec[0].name, "routing");
    strcpy(sec[1].name, "disp");
    strcpy(sec[2].name, "contour");

    /* section 数据起始偏移 = header + 目录表 */
    uint32_t base = NM_HEADER_SIZE + 3 * NM_SECTION_HDR;
    sec[0].offset = base;
    sec[0].size   = sz_route;
    sec[1].offset = sec[0].offset + sec[0].size;
    sec[1].size   = sz_disp;
    sec[2].offset = sec[1].offset + sec[1].size;
    sec[2].size   = sz_contour;

    /* 写 header */
    uint8_t hdr[NM_HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    uint32_t magic = NM_MAGIC;
    uint32_t ver   = NM_VERSION;
    uint32_t nsec  = 3;
    memcpy(hdr + 0, &magic, 4);
    memcpy(hdr + 4, &ver,   4);
    memcpy(hdr + 8, &nsec,  4);
    /* bbox 留空，v2 再填（从 manifest 读） */
    fwrite(hdr, 1, sizeof(hdr), f);

    /* 写目录表 */
    for (int i = 0; i < 3; i++) fwrite(&sec[i], NM_SECTION_HDR, 1, f);

    /* 逐 section 写文件（文件名清单也一起写进 section 头部，方便读取端按名索回） */
    for (int s = 0; s < 3; s++) {
        const char *want = sec[s].name;
        /* section 头：文件数 + 每个文件 (relpath_offset, size) */
        uint32_t nfiles = 0;
        for (size_t i = 0; i < fl.n; i++)
            if (strcmp(section_of(fl.paths[i]), want) == 0) nfiles++;
        fwrite(&nfiles, 4, 1, f);
        /* 每个文件占 8 字节：path_off(4) + size(4) */
        uint32_t toc_base = (uint32_t)ftell(f);
        for (uint32_t i = 0; i < nfiles; i++) fwrite("\0\0\0\0\0\0\0\0", 1, 8, f);
        /* 先写文件名池，再写数据 */
        uint32_t name_off = 0;
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            uint32_t rel_len = (uint32_t)strlen(fl.paths[i]) + 1;
            fwrite(fl.paths[i], 1, rel_len, f);
            name_off += rel_len;
        }
        /* 对齐到 4 字节 */
        while ((ftell(f) & 3) != 0) fputc(0, f);

        /* 回写 toc（path_off 相对 name_pool_start） */
        fseek(f, toc_base, SEEK_SET);
        name_off = 0;
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            uint32_t rel_len = (uint32_t)strlen(fl.paths[i]) + 1;
            uint32_t path_off = name_off;
            fwrite(&path_off, 4, 1, f);
            uint32_t sz = (uint32_t)fl.sizes[i];
            fwrite(&sz, 4, 1, f);
            name_off += rel_len;
        }
        fseek(f, 0, SEEK_END);

        /* 写数据 */
        for (size_t i = 0; i < fl.n; i++) {
            if (strcmp(section_of(fl.paths[i]), want) != 0) continue;
            char full[4096];
            snprintf(full, sizeof(full), "%s/%s", in, fl.paths[i]);
            FILE *df = fopen(full, "rb");
            if (!df) { fprintf(stderr, "WARN: 打不开 %s\n", full); continue; }
            /* 不依赖 stat()——Windows 上 stat 对某些文件返回错误大小 */
            fseek(df, 0, SEEK_END);
            long fsz = ftell(df);
            fseek(df, 0, SEEK_SET);
            if (fsz < 0) { fclose(df); continue; }
            uint32_t sz = (uint32_t)fsz;
            uint8_t *buf = malloc(sz ? sz : 1);
            if (!buf) { fclose(df); fprintf(stderr, "WARN: malloc %u %s\n", sz, full); continue; }
            uint32_t got = 0;
            while (got < sz) {
                size_t r = fread(buf + got, 1, sz - got, df);
                if (r == 0) break;
                got += (uint32_t)r;
            }
            fclose(df);
            if (got != sz) {
                fprintf(stderr, "WARN: %s 期望 %lu 实得 %u\n", full, fsz, got);
            }
            fwrite(buf, 1, got, f);
            free(buf);
        }
        while ((ftell(f) & 3) != 0) fputc(0, f);
    }

    fclose(f);
    printf("输出: %s\n", out);
    printf("DONE\n");
    return 0;
}
