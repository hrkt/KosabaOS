/* kernel/common/fdt.c -- アーキ非依存の最小 FDT (Flattened Device Tree) パーサ
 *
 * 仕様の根拠: Devicetree Specification v0.4 Section 5 (Flattened Devicetree Format)
 *   - ヘッダ (40 バイト、すべてビッグエンディアン uint32_t):
 *       0x00 magic (0xD00DFEED)
 *       0x04 totalsize
 *       0x08 off_dt_struct
 *       0x0C off_dt_strings
 *       0x10 off_mem_rsvmap
 *       0x14 version (>= 17)
 *       0x18 last_comp_version (<= 17)
 *       0x1C boot_cpuid_phys
 *       0x20 size_dt_strings
 *       0x24 size_dt_struct
 *   - 構造トークン:
 *       FDT_BEGIN_NODE = 1, FDT_END_NODE = 2, FDT_PROP = 3,
 *       FDT_NOP = 4, FDT_END = 9
 */

#include <stdint.h>
#include "fdt.h"

#define FDT_MAGIC       0xD00DFEEDU
#define FDT_HEADER_SIZE 40U
#define FDT_MIN_VERSION 17U

#define FDT_BEGIN_NODE  1U
#define FDT_END_NODE    2U
#define FDT_PROP        3U
#define FDT_NOP         4U
#define FDT_END         9U

#define FDT_MAX_DEPTH   16

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
}

static uint32_t align4(uint32_t n)
{
    return (n + 3U) & ~3U;
}

static int str_eq(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* ノード名 node_name とパス要素 seg[0..seg_len-1] の一致判定。
 * seg に '@' が無ければ "name@unit" の '@' 前までとも一致させる */
static int node_name_match(const char *node_name, const char *seg, int seg_len)
{
    int i;
    int has_at = 0;

    for (i = 0; i < seg_len; i++) {
        if (seg[i] == '@') {
            has_at = 1;
        }
        if (node_name[i] == '\0' || node_name[i] != seg[i]) {
            return 0;
        }
    }
    if (node_name[seg_len] == '\0') {
        return 1;
    }
    if (!has_at && node_name[seg_len] == '@') {
        return 1;
    }
    return 0;
}

struct fdt_view {
    const uint8_t *base;
    uint32_t totalsize;
    uint32_t off_struct;
    uint32_t size_struct;
    uint32_t off_strings;
    uint32_t size_strings;
};

static int fdt_open(const void *fdt, struct fdt_view *v)
{
    const uint8_t *b = (const uint8_t *)fdt;
    uint32_t magic, total, off_s, sz_s, off_str, sz_str, ver, last_ver;

    if (fdt == 0) {
        return -1;
    }
    magic = be32(b + 0);
    if (magic != FDT_MAGIC) {
        return -1;
    }
    total = be32(b + 4);
    off_s = be32(b + 8);
    off_str = be32(b + 12);
    ver = be32(b + 20);
    last_ver = be32(b + 24);
    sz_str = be32(b + 32);
    sz_s = be32(b + 36);

    if (total < FDT_HEADER_SIZE || ver < FDT_MIN_VERSION || last_ver > ver) {
        return -1;
    }
    if (off_s < FDT_HEADER_SIZE || off_s > total || sz_s > total - off_s ||
        (off_s & 3U) != 0) {
        return -1;
    }
    if (off_str < FDT_HEADER_SIZE || off_str > total || sz_str > total - off_str) {
        return -1;
    }
    v->base = b;
    v->totalsize = total;
    v->off_struct = off_s;
    v->size_struct = sz_s;
    v->off_strings = off_str;
    v->size_strings = sz_str;
    return 0;
}

int fdt_check(const void *fdt)
{
    struct fdt_view v;
    return fdt_open(fdt, &v);
}

uint32_t fdt_totalsize(const void *fdt)
{
    struct fdt_view v;
    if (fdt_open(fdt, &v) != 0) {
        return 0;
    }
    return v.totalsize;
}

/* 構造ブロック内オフセット off から文字列終端までの長さを安全に測る。
 * 終端 NUL が領域外なら -1 */
static int struct_str_len(const struct fdt_view *v, uint32_t off)
{
    uint32_t p = off;
    while (p < v->size_struct) {
        if (v->base[v->off_struct + p] == 0) {
            return (int)(p - off);
        }
        p++;
    }
    return -1;
}

/* 文字列ブロックからプロパティ名を安全に取得 */
static const char *get_str_name(const struct fdt_view *v, uint32_t nameoff)
{
    uint32_t p = nameoff;
    if (nameoff >= v->size_strings) {
        return 0;
    }
    while (p < v->size_strings) {
        if (v->base[v->off_strings + p] == 0) {
            return (const char *)(v->base + v->off_strings + nameoff);
        }
        p++;
    }
    return 0;
}

/* FDT_BEGIN_NODE の直後 (名前文字列の終わりを 4B 整列した位置) を返す */
static int skip_node_header(const struct fdt_view *v, uint32_t node_off,
                            const char **name_out)
{
    int nlen;
    uint32_t next;

    if (node_off + 4U > v->size_struct) {
        return -1;
    }
    if (be32(v->base + v->off_struct + node_off) != FDT_BEGIN_NODE) {
        return -1;
    }
    nlen = struct_str_len(v, node_off + 4U);
    if (nlen < 0) {
        return -1;
    }
    if (name_out != 0) {
        *name_out = (const char *)(v->base + v->off_struct + node_off + 4U);
    }
    next = node_off + 4U + align4((uint32_t)nlen + 1U);
    if (next > v->size_struct) {
        return -1;
    }
    return (int)next;
}

const void *fdt_get_prop(const void *fdt, int node_off, const char *name,
                         int *len_out)
{
    struct fdt_view v;
    int pos;
    uint32_t p;

    if (node_off < 0 || name == 0 || fdt_open(fdt, &v) != 0) {
        return 0;
    }
    pos = skip_node_header(&v, (uint32_t)node_off, 0);
    if (pos < 0) {
        return 0;
    }
    p = (uint32_t)pos;
    while (p + 4U <= v.size_struct) {
        uint32_t tok = be32(v.base + v.off_struct + p);
        p += 4U;
        if (tok == FDT_NOP) {
            continue;
        }
        if (tok == FDT_PROP) {
            uint32_t plen, nameoff, data_off;
            const char *pname;
            if (p + 8U > v.size_struct) {
                return 0;
            }
            plen = be32(v.base + v.off_struct + p);
            nameoff = be32(v.base + v.off_struct + p + 4U);
            data_off = p + 8U;
            if (plen > v.size_struct - data_off) {
                return 0;
            }
            pname = get_str_name(&v, nameoff);
            if (pname != 0 && str_eq(pname, name)) {
                if (len_out != 0) {
                    *len_out = (int)plen;
                }
                return (const void *)(v.base + v.off_struct + data_off);
            }
            p = data_off + align4(plen);
            continue;
        }
        /* 子ノード (FDT_BEGIN_NODE) や終端 (FDT_END_NODE / FDT_END) に達したら終わり */
        break;
    }
    return 0;
}

int fdt_get_u32(const void *fdt, int node_off, const char *name, uint32_t *out)
{
    int len = 0;
    const void *p = fdt_get_prop(fdt, node_off, name, &len);
    if (p == 0 || len < 4) {
        return -1;
    }
    if (out != 0) {
        *out = be32((const uint8_t *)p);
    }
    return 0;
}

int fdt_get_u64(const void *fdt, int node_off, const char *name, uint64_t *out)
{
    int len = 0;
    const void *p = fdt_get_prop(fdt, node_off, name, &len);
    if (p == 0) {
        return -1;
    }
    if (len >= 8) {
        if (out != 0) {
            *out = be64((const uint8_t *)p);
        }
        return 0;
    }
    if (len >= 4) {
        if (out != 0) {
            *out = (uint64_t)be32((const uint8_t *)p);
        }
        return 0;
    }
    return -1;
}

const char *fdt_get_string(const void *fdt, int node_off, const char *name)
{
    int len = 0;
    const char *s = (const char *)fdt_get_prop(fdt, node_off, name, &len);
    if (s == 0 || len <= 0 || s[len - 1] != '\0') {
        return 0;
    }
    return s;
}

int fdt_find_node(const void *fdt, const char *path)
{
    struct fdt_view v;
    const char *segs[FDT_MAX_DEPTH];
    int seg_lens[FDT_MAX_DEPTH];
    int nsegs = 0;
    int depth = 0;
    int match_depth = 0;
    uint32_t p = 0;
    const char *s;

    if (path == 0 || path[0] != '/' || fdt_open(fdt, &v) != 0) {
        return -1;
    }
    s = path + 1;
    while (*s != '\0') {
        const char *start;
        while (*s == '/') {
            s++;
        }
        if (*s == '\0') {
            break;
        }
        if (nsegs >= FDT_MAX_DEPTH) {
            return -1;
        }
        start = s;
        while (*s != '\0' && *s != '/') {
            s++;
        }
        segs[nsegs] = start;
        seg_lens[nsegs] = (int)(s - start);
        nsegs++;
    }

    while (p + 4U <= v.size_struct) {
        uint32_t tok = be32(v.base + v.off_struct + p);
        if (tok == FDT_NOP) {
            p += 4U;
            continue;
        }
        if (tok == FDT_END) {
            break;
        }
        if (tok == FDT_BEGIN_NODE) {
            const char *name = 0;
            int next = skip_node_header(&v, p, &name);
            if (next < 0) {
                return -1;
            }
            if (depth == 0) {
                /* ルートノード */
                if (nsegs == 0) {
                    return (int)p;
                }
                match_depth = 1;
            } else if (match_depth == depth && depth <= nsegs &&
                       node_name_match(name, segs[depth - 1],
                                       seg_lens[depth - 1])) {
                if (depth == nsegs) {
                    return (int)p;
                }
                match_depth = depth + 1;
            }
            depth++;
            p = (uint32_t)next;
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (depth == 0) {
                return -1;
            }
            depth--;
            if (match_depth > depth) {
                match_depth = depth;
            }
            p += 4U;
            continue;
        }
        if (tok == FDT_PROP) {
            uint32_t plen;
            if (p + 12U > v.size_struct) {
                return -1;
            }
            plen = be32(v.base + v.off_struct + p + 4U);
            if (plen > v.size_struct - (p + 12U)) {
                return -1;
            }
            p += 12U + align4(plen);
            continue;
        }
        return -1;
    }
    return -1;
}

static int compat_contains(const char *prop, int len, const char *want)
{
    int i = 0;
    while (i < len) {
        int start = i;
        while (i < len && prop[i] != '\0') {
            i++;
        }
        if (i < len && str_eq(prop + start, want)) {
            return 1;
        }
        i++;
    }
    return 0;
}

int fdt_find_compatible(const void *fdt, const char *compat)
{
    struct fdt_view v;
    uint32_t p = 0;

    if (compat == 0 || fdt_open(fdt, &v) != 0) {
        return -1;
    }
    while (p + 4U <= v.size_struct) {
        uint32_t tok = be32(v.base + v.off_struct + p);
        if (tok == FDT_NOP) {
            p += 4U;
            continue;
        }
        if (tok == FDT_END) {
            break;
        }
        if (tok == FDT_BEGIN_NODE) {
            int next = skip_node_header(&v, p, 0);
            int clen = 0;
            const char *cprop;
            if (next < 0) {
                return -1;
            }
            cprop = (const char *)fdt_get_prop(fdt, (int)p, "compatible", &clen);
            if (cprop != 0 && compat_contains(cprop, clen, compat)) {
                return (int)p;
            }
            p = (uint32_t)next;
            continue;
        }
        if (tok == FDT_END_NODE) {
            p += 4U;
            continue;
        }
        if (tok == FDT_PROP) {
            uint32_t plen;
            if (p + 12U > v.size_struct) {
                return -1;
            }
            plen = be32(v.base + v.off_struct + p + 4U);
            if (plen > v.size_struct - (p + 12U)) {
                return -1;
            }
            p += 12U + align4(plen);
            continue;
        }
        return -1;
    }
    return -1;
}

/* node_off の親ノードオフセットを返す (ルートや不正なら -1) */
static int find_parent_off(const struct fdt_view *v, int target_off)
{
    int stack[FDT_MAX_DEPTH];
    int depth = 0;
    uint32_t p = 0;

    while (p + 4U <= v->size_struct) {
        uint32_t tok = be32(v->base + v->off_struct + p);
        if (tok == FDT_NOP) {
            p += 4U;
            continue;
        }
        if (tok == FDT_END) {
            break;
        }
        if (tok == FDT_BEGIN_NODE) {
            int next = skip_node_header(v, p, 0);
            if (next < 0) {
                return -1;
            }
            if ((int)p == target_off) {
                return (depth > 0) ? stack[depth - 1] : -1;
            }
            if (depth >= FDT_MAX_DEPTH) {
                return -1;
            }
            stack[depth++] = (int)p;
            p = (uint32_t)next;
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (depth == 0) {
                return -1;
            }
            depth--;
            p += 4U;
            continue;
        }
        if (tok == FDT_PROP) {
            uint32_t plen;
            if (p + 12U > v->size_struct) {
                return -1;
            }
            plen = be32(v->base + v->off_struct + p + 4U);
            if (plen > v->size_struct - (p + 12U)) {
                return -1;
            }
            p += 12U + align4(plen);
            continue;
        }
        return -1;
    }
    return -1;
}

static uint64_t read_cells(const uint8_t *p, uint32_t cells)
{
    if (cells == 2U) {
        return be64(p);
    }
    if (cells == 1U) {
        return (uint64_t)be32(p);
    }
    return 0;
}

int fdt_get_reg(const void *fdt, int node_off, int index,
                uint64_t *addr_out, uint64_t *size_out)
{
    struct fdt_view v;
    int parent_off;
    uint32_t acells = 2U;
    uint32_t scells = 1U;
    int len = 0;
    const uint8_t *reg;
    uint32_t stride, off;

    if (node_off < 0 || index < 0 || fdt_open(fdt, &v) != 0) {
        return -1;
    }
    parent_off = find_parent_off(&v, node_off);
    if (parent_off >= 0) {
        (void)fdt_get_u32(fdt, parent_off, "#address-cells", &acells);
        (void)fdt_get_u32(fdt, parent_off, "#size-cells", &scells);
    }
    if (acells < 1U || acells > 2U || scells > 2U) {
        return -1;
    }
    reg = (const uint8_t *)fdt_get_prop(fdt, node_off, "reg", &len);
    if (reg == 0) {
        return -1;
    }
    stride = (acells + scells) * 4U;
    off = (uint32_t)index * stride;
    if (off + stride > (uint32_t)len) {
        return -1;
    }
    if (addr_out != 0) {
        *addr_out = read_cells(reg + off, acells);
    }
    if (size_out != 0) {
        *size_out = (scells > 0U) ? read_cells(reg + off + acells * 4U, scells) : 0ULL;
    }
    return 0;
}
