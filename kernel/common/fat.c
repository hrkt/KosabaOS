/* fat.c -- FAT32 読み取り専用ドライバ (doc/sd-design.md)
 *
 * ボリュームの構造 (BPB から読む):
 *   [予約領域][FAT × 個数][データ領域 (クラスタの並び)]
 * ファイルもディレクトリも「クラスタの鎖」でできていて、
 * FAT が各クラスタの「次」を持つ。RAM FS のブロック
 * チェーン (fs.c) と同じ考え方を、ディスクの形式のまま
 * たどるのがこのドライバの仕事。
 *
 * 割り切り (設計どおり): FAT32 のみ、同時に相手にするのは
 * 1 ボリューム。名前は VFAT LFN の読みに対応し (表示と
 * 照合は長い名前と 8.3 別名の両方)、ゲスト側の新規作成は
 * 8.3 名のみで LFN エントリは作らない (読み側先行、
 * doc/rootfs-design.md 4 節)。削除では対応する LFN 項も
 * 一緒に消す。
 * マウントは遅延 (最初の利用時)。
 *
 * 書き込み対応 (doc/sd-write-design.md): 段1 で blkdev の
 * write と FAT キャッシュの書き戻し (dirty 管理) と FSInfo
 * の読みを用意し、段2 で確保・作成・削除の本体を足した。
 * 書き込みの順序は「データ → FAT → ディレクトリ (サイズは
 * close 時)」で、FAT の変更はキャッシュに溜めてから
 * 全面へ書き戻す。
 *
 * 読みは位置指定 (fat_read_at) に統一する。開いたファイル
 * の状態は {先頭クラスタ, サイズ} に加えて、読み位置の
 * クラスタのキャッシュを持つ (鎖を毎回先頭からたどると
 * 逐次読みが位置に比例して遅くなるため。fat.h 参照)。
 * それ以外のキャッシュは FAT 用 1 セクタと部分読み用の
 * バウンス 1 セクタだけ。
 */

#include <stdint.h>
#include "fat.h"
#include "mem.h"
#include "blkdev.h"
#include "klog.h"
#include "time.h"
#include "page.h"

#define SECTOR 512

static struct blkdev *dev = 0;
static int mounted = 0;
static uint64_t fat_start;   /* FAT 先頭の LBA (絶対) */
static uint64_t data_start;  /* データ領域先頭の LBA (絶対) */
static uint32_t root_cluster;
static uint32_t sec_per_cluster;
static uint64_t total_clusters;
static uint32_t num_fats;         /* FAT の面数 (通常 2) */
static uint32_t fat_sectors;      /* FAT 1 面のセクタ数 */
static uint64_t fsinfo_lba;       /* FSInfo の LBA (絶対)。無ければ 0 */
static uint64_t free_clusters;    /* 空きクラスタ数 (FSInfo 由来。
                                   * 不明なら 0xFFFFFFFFFFFFFFFF) */
static uint32_t alloc_hint;       /* 空き探索の開始クラスタ */

static unsigned char fat_cache[SECTOR];
static uint64_t fat_cache_lba = 0xFFFFFFFFFFFFFFFFULL;
static int fat_cache_dirty;  /* キャッシュに未書き戻しの変更がある */
static unsigned char bounce[SECTOR];

/* --- 小物 ------------------------------------------------------------ */

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void wr32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

/* 壁時計を FAT の日時形式にする (doc/sd-write-design.md の
 * 決め事4)。RTC 未設定などで読めなければ 0 (1980-01-01) */
static void fat_now(uint16_t *date, uint16_t *tim)
{
    struct datetime dt;

    if (time_read(&dt) != 0 || dt.year < 1980 || dt.year > 2107) {
        *date = 0;
        *tim = 0;
        return;
    }
    *date = (uint16_t)(((uint32_t)(dt.year - 1980) << 9) |
                       ((uint32_t)dt.month << 5) | (uint32_t)dt.day);
    *tim = (uint16_t)(((uint32_t)dt.hour << 11) |
                      ((uint32_t)dt.minute << 5) |
                      ((uint32_t)dt.second >> 1));
}

static int read_sector(uint64_t lba, unsigned char *buf)
{
    return dev->read(dev, lba, buf, 1);
}

static int write_sector(uint64_t lba, const unsigned char *buf)
{
    if (dev->write == 0) {
        return -1;  /* 書き込みに対応しないデバイス */
    }
    return dev->write(dev, lba, buf, 1);
}

/* 書きかけの FAT セクタを全ての面へ書き戻す。FAT は複数面が
 * 同じ内容でなければならないので、キャッシュの 1 セクタは
 * 全面に同じ形で出す。成功したら dirty を落とす */
static int fat_cache_flush(void)
{
    uint64_t off;
    uint32_t i;

    if (!fat_cache_dirty) {
        return 0;
    }
    off = fat_cache_lba - fat_start;  /* FAT 先頭からのセクタ数 */
    for (i = 0; i < num_fats; i++) {
        if (write_sector(fat_start + (uint64_t)i * fat_sectors + off,
                         fat_cache) != 0) {
            return -1;  /* dirty は残し、呼び出し側に失敗を返す */
        }
    }
    fat_cache_dirty = 0;
    return 0;
}

/* 公開口: 溜まった FAT の変更を全部書き戻す
 * (doc/sd-write-design.md 段1。段2 の close 等が使う) */
int fat_sync(void)
{
    return fat_cache_flush();
}

/* キャッシュに lba の FAT セクタを載せる。載せ替えの前に
 * 書きかけがあれば書き戻す。失敗は -1 */
static int fat_cache_ensure(uint64_t lba)
{
    if (lba == fat_cache_lba) {
        return 0;
    }
    if (fat_cache_flush() != 0) {
        return -1;
    }
    if (read_sector(lba, fat_cache) != 0) {
        fat_cache_lba = 0xFFFFFFFFFFFFFFFFULL;
        return -1;
    }
    fat_cache_lba = lba;
    return 0;
}

/* クラスタ番号 → データ領域の先頭 LBA */
static uint64_t cluster_lba(uint32_t cluster)
{
    return data_start + (uint64_t)(cluster - 2) * sec_per_cluster;
}

/* FAT の 1 項を読む (読めなければ鎖の終わりとして扱う) */
static uint32_t fat_entry_get(uint32_t cluster)
{
    uint64_t off = (uint64_t)cluster * 4;
    uint64_t lba = fat_start + off / SECTOR;

    if (fat_cache_ensure(lba) != 0) {
        return 0x0FFFFFF8;
    }
    return rd32(fat_cache + (off % SECTOR)) & 0x0FFFFFFF;
}

/* FAT の 1 項を書く。実デバイスへの反映はキャッシュの
 * 書き戻し (fat_cache_flush) まで遅らせる。最上位 4 ビットは
 * 予約分として元の値を保つ */
static int fat_entry_set(uint32_t cluster, uint32_t value)
{
    uint64_t off = (uint64_t)cluster * 4;
    uint64_t lba = fat_start + off / SECTOR;
    unsigned char *p;
    uint32_t v;

    if (fat_cache_ensure(lba) != 0) {
        return -1;
    }
    p = fat_cache + (off % SECTOR);
    v = (rd32(p) & 0xF0000000u) | (value & 0x0FFFFFFFu);
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
    fat_cache_dirty = 1;
    return 0;
}

/* FAT の鎖で「次」を引く (終わりは 0x0FFFFFF8 以上) */
static uint32_t fat_next(uint32_t cluster)
{
    return fat_entry_get(cluster);
}

/* 鎖をたどって pos から n バイト読む。limit はファイルの
 * サイズ (ディレクトリは「鎖の終わりまで」として大きな値を
 * 渡す)。読みはセクタ単位で、端数だけバウンスを経由する。
 * cache があれば読み位置のキャッシュ (fat.h) を使う:
 * 目標がキャッシュ位置以降ならそこから前方だけたどり、
 * 読み終わった位置のクラスタを覚え直す。ディレクトリ
 * 読みなどは cache に 0 を渡し、従来どおり先頭からたどる */
static uint64_t chain_read(uint32_t first_cluster, uint64_t pos,
                           unsigned char *dst, uint64_t n,
                           uint64_t limit, struct fat_file *cache)
{
    uint64_t cluster_bytes = (uint64_t)sec_per_cluster * SECTOR;
    uint64_t done = 0;
    uint32_t cluster;
    uint64_t idx, target, guard = total_clusters + 2;

    if (pos >= limit || n == 0) {
        return 0;
    }
    if (n > limit - pos) {
        n = limit - pos;
    }
    /* pos が属するクラスタまで鎖を進める。キャッシュが
     * 目標以前を指していれば、そこから前方だけたどる */
    target = pos / cluster_bytes;
    if (cache != 0 && cache->read_cache_valid &&
        cache->read_index <= target) {
        cluster = cache->read_cluster;
        idx = cache->read_index;
    } else {
        cluster = first_cluster;
        idx = 0;
    }
    while (idx < target) {
        if (cluster < 2 || cluster >= 0x0FFFFFF8 || guard-- == 0) {
            if (cache != 0) {
                cache->read_cache_valid = 0;
            }
            return 0;
        }
        cluster = fat_next(cluster);
        idx++;
    }
    while (done < n) {
        uint64_t in_cluster = (pos + done) % cluster_bytes;
        uint64_t lba, in_sector, chunk;

        if (cluster < 2 || cluster >= 0x0FFFFFF8) {
            break;  /* 鎖の終わり */
        }
        lba = cluster_lba(cluster) + in_cluster / SECTOR;
        in_sector = in_cluster % SECTOR;
        chunk = SECTOR - in_sector;
        if (chunk > n - done) {
            chunk = n - done;
        }
        if (chunk > cluster_bytes - in_cluster) {
            chunk = cluster_bytes - in_cluster;
        }
        if (in_sector == 0 && chunk == SECTOR) {
            /* セクタ丸ごとは直接読む */
            if (read_sector(lba, dst + done) != 0) {
                break;
            }
        } else {
            if (read_sector(lba, bounce) != 0) {
                break;
            }
            memcpy(dst + done, bounce + in_sector, chunk);
        }
        done += chunk;
        if ((pos + done) % cluster_bytes == 0 && done < n) {
            cluster = fat_next(cluster);
            idx++;
            if (guard-- == 0) {
                break;  /* 鎖が循環していたら諦める */
            }
        }
    }
    if (cache != 0) {
        uint64_t next_pos = pos + done;

        if (done == n && next_pos < limit &&
            cluster >= 2 && cluster < 0x0FFFFFF8) {
            /* 次に読む位置のクラスタを覚える。クラスタ
             * 境界ちょうどで終わったときは次のクラスタを
             * 1 段だけ先読みする (逐次読みの次回が
             * たどり直し無しで済む) */
            if (next_pos % cluster_bytes == 0) {
                uint32_t next = fat_next(cluster);
                if (next >= 2 && next < 0x0FFFFFF8) {
                    cache->read_cluster = next;
                    cache->read_index = idx + 1;
                    cache->read_cache_valid = 1;
                } else {
                    cache->read_cache_valid = 0;
                }
            } else {
                cache->read_cluster = cluster;
                cache->read_index = idx;
                cache->read_cache_valid = 1;
            }
        } else {
            /* EOF まで読んだ、鎖が途中で終わった、読みが
             * 失敗した等。次の読みは先頭からたどり直す */
            cache->read_cache_valid = 0;
        }
    }
    return done;
}

/* --- マウント -------------------------------------------------------- */

static int fat_mount(struct blkdev *d)
{
    uint64_t bpb_lba;
    uint32_t total32, fatsz32, reserved;

    if (read_sector(0, bounce) != 0) {
        return -1;
    }
    if (bounce[82] == 'F' && bounce[83] == 'A' && bounce[84] == 'T') {
        bpb_lba = 0;  /* スーパーフロッピー形式 (BPB が先頭) */
    } else {
        /* MBR のパーティション表エントリ 1 を見る */
        uint8_t type;
        if (bounce[510] != 0x55 || bounce[511] != 0xAA) {
            return -1;
        }
        type = bounce[446 + 4];
        if (type != 0x0B && type != 0x0C) {
            return -1;  /* FAT32 のパーティションではない */
        }
        bpb_lba = rd32(bounce + 446 + 8);
        if (read_sector(bpb_lba, bounce) != 0) {
            return -1;
        }
    }
    if (rd16(bounce + 11) != SECTOR) {
        return -1;  /* セクタ 512 前提 */
    }
    sec_per_cluster = bounce[13];
    if (sec_per_cluster == 0 ||
        (sec_per_cluster & (sec_per_cluster - 1)) != 0) {
        return -1;  /* 2 の冪でなければおかしい */
    }
    reserved = rd16(bounce + 14);
    if (bounce[16] < 1) {
        return -1;  /* FAT が最低 1 つ */
    }
    fatsz32 = rd32(bounce + 36);
    root_cluster = rd32(bounce + 44);
    total32 = rd32(bounce + 32);
    if (fatsz32 == 0 || root_cluster < 2 || total32 == 0) {
        return -1;  /* FAT32 の形をしていない */
    }
    fat_start = bpb_lba + reserved;
    num_fats = bounce[16];
    fat_sectors = fatsz32;
    data_start = fat_start + (uint64_t)num_fats * fatsz32;
    total_clusters =
        (total32 - (data_start - bpb_lba)) / sec_per_cluster;

    /* FSInfo (空きクラスタ数と探索ヒント)。署名が正しい
     * ときだけ信用する。壊れている・無いボリュームでは
     * 「不明」のままにし、書き込み側も FSInfo を触らない */
    fsinfo_lba = 0;
    free_clusters = 0xFFFFFFFFFFFFFFFFULL;
    alloc_hint = 2;
    {
        uint32_t fsinfo_sec = rd16(bounce + 48);
        if (fsinfo_sec != 0 &&
            read_sector(bpb_lba + fsinfo_sec, bounce) == 0 &&
            rd32(bounce + 0) == 0x41615252u &&
            rd32(bounce + 484) == 0x61417272u &&
            rd32(bounce + 508) == 0xAA550000u) {
            uint32_t free_n = rd32(bounce + 488);
            uint32_t next_free = rd32(bounce + 492);
            fsinfo_lba = bpb_lba + fsinfo_sec;
            if (free_n != 0xFFFFFFFFu &&
                (uint64_t)free_n <= total_clusters) {
                free_clusters = free_n;
            }
            if (next_free >= 2 &&
                (uint64_t)next_free <= total_clusters + 1) {
                alloc_hint = next_free;
            }
        }
    }
    mounted = 1;
    /* マウントは遅延 (最初の /mnt/sd アクセス時) なので、起きた
     * ことをログに残す (コンソールにも出る) */
    kputs("[fat] /mnt/sd mounted\n");
    return 0;
}

int fat_ensure_mounted(void)
{
    if (mounted) {
        return 0;
    }
    dev = board_blkdev();
    if (dev == 0) {
        return -1;  /* ブロックデバイスが無い (カード未対応等) */
    }
    return fat_mount(dev);
}

/* --- ディレクトリ ---------------------------------------------------- */

struct dir_entry {
    uint32_t first_cluster;
    uint64_t size;
    int is_dir;
    int is_exec;       /* 8.3 別名の拡張子が .ELF か */
    char name[32];     /* 表示名 (LFN があればその綴り) */
    char alias[13];    /* 8.3 別名の "NAME.EXT" 形 */
    uint64_t lfn_off;  /* 対応する LFN 項の先頭位置 (削除用) */
    int lfn_count;     /* 対応する LFN 項の数 (無ければ 0) */
    uint64_t mtime;    /* 更新時刻 (epoch 秒、stat 用) */
    int mtime_valid;   /* 日付欄が読めたか */
};

/* パスから要素を 1 つ取り出す。区切り '/' と '.' 要素は
 * 読み飛ばす。要素があれば 1 (out は NUL 終端)、無ければ 0。
 * 要素が out に収まらないときは空文字列にして 1 を返す
 * (切り捨てた名前で別のファイルに当たらないため) */
static int next_component(const char **cursor, char *out, int max)
{
    const char *p = *cursor;
    int n = 0;
    int too_long = 0;

    for (;;) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            *cursor = p;
            return 0;
        }
        n = 0;
        too_long = 0;
        while (*p != '\0' && *p != '/') {
            if (n < max - 1) {
                out[n++] = *p;
            } else {
                too_long = 1;
            }
            p++;
        }
        out[n] = '\0';
        *cursor = p;
        if (too_long) {
            out[0] = '\0';
            return 1;
        }
        if (!(n == 1 && out[0] == '.')) {
            return 1;  /* '.' 要素は飛ばして次へ */
        }
    }
}

/* 要素名を 8.3 の 11 バイト (空白詰め、大文字) にする。
 * 形が合わなければ -1。ゲスト側の新規作成はこの形のみで、
 * LFN エントリは作らない (読み側先行) */
static int to_83(const char *comp, char out[11])
{
    int i = 0, j;

    for (j = 0; j < 11; j++) {
        out[j] = ' ';
    }
    j = 0;
    while (comp[i] != '\0' && comp[i] != '.') {
        char c = comp[i];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        if (j >= 8) {
            return -1;
        }
        out[j++] = c;
        i++;
    }
    if (j == 0) {
        return -1;
    }
    if (comp[i] == '.') {
        i++;
        j = 8;
        while (comp[i] != '\0') {
            char c = comp[i];
            if (c >= 'a' && c <= 'z') {
                c = (char)(c - 'a' + 'A');
            }
            if (j >= 11) {
                return -1;
            }
            out[j++] = c;
            i++;
        }
    }
    return 0;
}

/* 名前の照合。大文字小文字は区別しない (FAT の流儀)。
 * ASCII 以外のバイト (UTF-8) はそのまま比べる */
static int name_eq_ci(const char *a, const char *b)
{
    int i = 0;
    for (;;) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
        if (ca == '\0') {
            return 1;
        }
        i++;
    }
}

/* 8.3 項の名前 11 バイトを "NAME.EXT" 形へ戻す */
static void alias_display(const unsigned char *e, char out[13])
{
    int i, n = 0;
    for (i = 0; i < 8 && e[i] != ' '; i++) {
        out[n++] = (char)e[i];
    }
    if (e[8] != ' ') {
        out[n++] = '.';
        for (i = 8; i < 11 && e[i] != ' '; i++) {
            out[n++] = (char)e[i];
        }
    }
    out[n] = '\0';
}

/* LFN のチェックサム (8.3 名 11 バイトから決まる値)。
 * 対応の壊れた LFN を見分けるために使う */
static unsigned char lfn_checksum(const unsigned char *name83)
{
    unsigned char sum = 0;
    int i;
    for (i = 0; i < 11; i++) {
        sum = (unsigned char)(((sum & 1) << 7) + (sum >> 1) +
                              name83[i]);
    }
    return sum;
}

/* LFN 項列の組み立て状態。ディレクトリ上では、最後の断片
 * (0x40 付き) から逆順に並び、直後に 8.3 項が来る。
 * 断片は 1 項あたり UTF-16 で 13 文字分を持つ */
struct lfn_state {
    uint16_t units[20 * 13];
    int valid;         /* 途中まで正しく並んでいるか */
    int complete;      /* 断片 1 まで受け取ったか */
    int next_seq;      /* 次に来るべき断片番号 */
    int frag_count;    /* 断片の総数 */
    unsigned char checksum;
    uint64_t start_off;
};

static void lfn_reset(struct lfn_state *st)
{
    st->valid = 0;
    st->complete = 0;
    st->next_seq = 0;
    st->frag_count = 0;
    st->checksum = 0;
    st->start_off = 0;
}

/* LFN 項を 1 つ食わせる。並びが壊れていたら valid を落とし、
 * 後続の 8.3 項は別名表示に落とす */
static void lfn_feed(struct lfn_state *st, const unsigned char *e,
                     uint64_t pos)
{
    static const unsigned char offs[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    int seq = e[0] & 0x1F;
    int i;

    if (e[0] & 0x40) {
        /* 最後の断片が先頭に来る。ここから組み立て直す */
        lfn_reset(st);
        if (seq < 1 || seq > 20 || e[12] != 0 ||
            rd16(e + 26) != 0) {
            return;
        }
        st->valid = 1;
        st->frag_count = seq;
        st->next_seq = seq;
        st->checksum = e[13];
        st->start_off = pos;
    }
    if (!st->valid || seq != st->next_seq ||
        e[13] != st->checksum || e[12] != 0 ||
        rd16(e + 26) != 0) {
        st->valid = 0;
        st->complete = 0;
        return;
    }
    for (i = 0; i < 13; i++) {
        st->units[(seq - 1) * 13 + i] = rd16(e + offs[i]);
    }
    st->next_seq--;
    if (seq == 1) {
        st->complete = 1;
    }
}

/* 組み立てた LFN を UTF-8 の表示名へ変換する。要素名の
 * 上限 31 文字に収まらない・空・'/' や制御文字を含む形は
 * -1 として、呼び出し側が別名表示に落とす。長い曲名等が
 * ここに当たるが、別名では開ける形を残す */
static int lfn_to_name(const struct lfn_state *st, char out[32])
{
    int i, n = 0;
    int total = st->frag_count * 13;

    for (i = 0; i < total; i++) {
        uint32_t cp = st->units[i];
        char enc[4];
        int elen, k;
        if (cp == 0x0000) {
            break;  /* 終端。後ろは 0xFFFF 詰め */
        }
        if (cp == 0xFFFF) {
            return -1;  /* 終端より前に詰めが来たら壊れている */
        }
        if (cp >= 0xD800 && cp <= 0xDBFF &&
            i + 1 < total &&
            st->units[i + 1] >= 0xDC00 &&
            st->units[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) +
                 (st->units[i + 1] - 0xDC00);
            i++;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            return -1;  /* 対にならないサロゲート */
        }
        if (cp < 0x20 || cp == '/') {
            return -1;
        }
        if (cp < 0x80) {
            enc[0] = (char)cp;
            elen = 1;
        } else if (cp < 0x800) {
            enc[0] = (char)(0xC0 | (cp >> 6));
            enc[1] = (char)(0x80 | (cp & 0x3F));
            elen = 2;
        } else if (cp < 0x10000) {
            enc[0] = (char)(0xE0 | (cp >> 12));
            enc[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
            enc[2] = (char)(0x80 | (cp & 0x3F));
            elen = 3;
        } else {
            enc[0] = (char)(0xF0 | (cp >> 18));
            enc[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
            enc[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
            enc[3] = (char)(0x80 | (cp & 0x3F));
            elen = 4;
        }
        if (n + elen > 31) {
            return -1;
        }
        for (k = 0; k < elen; k++) {
            out[n++] = enc[k];
        }
    }
    out[n] = '\0';
    if (n == 0 ||
        (n == 1 && out[0] == '.') ||
        (n == 2 && out[0] == '.' && out[1] == '.')) {
        return -1;
    }
    return 0;
}

/* 8.3 項 1 つと、その前に並んだ LFN の状態から dir_entry を
 * 作る。LFN が完成していてチェックサムが合えば表示名は
 * LFN の綴り、でなければ別名表示に落とす */
static void entry_fill(const unsigned char *e,
                       const struct lfn_state *st,
                       struct dir_entry *out)
{
    int i;
    out->first_cluster =
        ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
    out->size = rd32(e + 28);
    out->is_dir = (e[11] & 0x10) != 0;
    /* 実行可否は別名の拡張子で決める (LFN の論理名には
     * 拡張子が無いことがあるため) */
    out->is_exec = !out->is_dir &&
        (e[8] == 'E' || e[8] == 'e') &&
        (e[9] == 'L' || e[9] == 'l') &&
        (e[10] == 'F' || e[10] == 'f');
    /* 更新日時 (時刻 22、日付 24。2 秒分解能、地方時) を
     * epoch 秒へ。日付欄 0 や範囲外は不明として落とす
     * (RTC 未設定で書かれた項を 1980 年と誤らないため) */
    {
        uint16_t tim = rd16(e + 22);
        uint16_t date = rd16(e + 24);
        struct datetime dt;
        dt.year = 1980 + (date >> 9);
        dt.month = (date >> 5) & 0xF;
        dt.day = date & 0x1F;
        dt.hour = tim >> 11;
        dt.minute = (tim >> 5) & 0x3F;
        dt.second = (tim & 0x1F) * 2;
        if (date != 0 && time_valid(&dt)) {
            out->mtime = time_to_epoch(&dt);
            out->mtime_valid = 1;
        } else {
            out->mtime = 0;
            out->mtime_valid = 0;
        }
    }
    alias_display(e, out->alias);
    out->lfn_off = 0;
    out->lfn_count = 0;
    if (st->valid && st->complete &&
        st->checksum == lfn_checksum(e) &&
        lfn_to_name(st, out->name) == 0) {
        out->lfn_off = st->start_off;
        out->lfn_count = st->frag_count;
    } else {
        for (i = 0; out->alias[i] != '\0'; i++) {
            out->name[i] = out->alias[i];
        }
        out->name[i] = '\0';
        /* チェックサムが合う LFN なら、表示に使えなくても
         * 削除時に一緒に消す対象として覚える */
        if (st->valid && st->complete &&
            st->checksum == lfn_checksum(e)) {
            out->lfn_off = st->start_off;
            out->lfn_count = st->frag_count;
        }
    }
}

/* ディレクトリの鎖から、要素名が一致する項目を探す。
 * 照合は LFN の表示名と 8.3 別名の両方に当たり、大文字
 * 小文字は区別しない。off_out があれば、見つけた 8.3 項の
 * バイト位置も返す (書き込み側がその項を書き戻すため) */
static int find_in_dir_comp(uint32_t dir_cluster, const char *comp,
                            struct dir_entry *out, uint64_t *off_out)
{
    unsigned char e[32];
    uint64_t pos = 0;
    struct lfn_state st;

    lfn_reset(&st);
    for (;;) {
        uint64_t cur = pos;
        if (chain_read(dir_cluster, pos, e, 32,
                       0xFFFFFFFFFFFFFFFFULL, 0) < 32) {
            return -1;  /* 鎖の終わりまで無かった */
        }
        pos += 32;
        if (e[0] == 0x00) {
            return -1;  /* ここから先は未使用 */
        }
        if (e[0] == 0xE5) {
            lfn_reset(&st);  /* 削除済み。LFN の対応も切れる */
            continue;
        }
        if (e[11] == 0x0F) {
            lfn_feed(&st, e, cur);
            continue;
        }
        if (e[11] & 0x08) {
            lfn_reset(&st);  /* ボリュームラベル */
            continue;
        }
        entry_fill(e, &st, out);
        lfn_reset(&st);
        if (name_eq_ci(comp, out->name) ||
            name_eq_ci(comp, out->alias)) {
            if (off_out != 0) {
                *off_out = cur;
            }
            return 0;
        }
    }
}

/* パスのディレクトリ部分をたどって、対象ディレクトリの
 * 先頭クラスタを返す。path が "" ならルート。
 * ファイルを指すパスに対しては使えない */
static int resolve_dir(const char *path, uint32_t *dir_cluster)
{
    uint32_t cur = root_cluster;
    const char *cursor = path;
    char comp[32];
    int depth = 0;

    while (next_component(&cursor, comp, sizeof(comp))) {
        struct dir_entry e;
        if (++depth > 16) {
            return -1;  /* 深さ上限 */
        }
        if (find_in_dir_comp(cur, comp, &e, 0) != 0 || !e.is_dir) {
            return -1;
        }
        cur = e.first_cluster;
    }
    *dir_cluster = cur;
    return 0;
}

/* パスを要素ごとにたどり、最後の要素の項を返す。
 * "" (ルート) は is_dir の項として成功する */
static int fat_lookup(const char *path, struct dir_entry *out,
                      uint32_t *dir_cluster_out, uint64_t *off_out)
{
    uint32_t cur;
    const char *cursor = path;
    char comp[32];
    int depth = 0;

    if (fat_ensure_mounted() != 0) {
        return -1;
    }
    cur = root_cluster;
    if (!next_component(&cursor, comp, sizeof(comp))) {
        /* ルート自体 */
        out->first_cluster = root_cluster;
        out->size = 0;
        out->is_dir = 1;
        out->is_exec = 0;
        out->name[0] = '\0';
        out->alias[0] = '\0';
        out->lfn_off = 0;
        out->lfn_count = 0;
        out->mtime = 0;
        out->mtime_valid = 0;
        if (dir_cluster_out != 0) {
            *dir_cluster_out = root_cluster;
        }
        if (off_out != 0) {
            *off_out = 0;
        }
        return 0;
    }
    for (;;) {
        char next[32];
        const char *save = cursor;
        int has_next;
        uint64_t off = 0;
        if (++depth > 16) {
            return -1;
        }
        if (find_in_dir_comp(cur, comp, out, &off) != 0) {
            return -1;
        }
        has_next = next_component(&cursor, next, sizeof(next));
        if (!has_next) {
            if (dir_cluster_out != 0) {
                *dir_cluster_out = cur;
            }
            if (off_out != 0) {
                *off_out = off;
            }
            return 0;
        }
        (void)save;
        if (!out->is_dir) {
            return -1;  /* 途中がファイルだった */
        }
        cur = out->first_cluster;
        {
            int i;
            for (i = 0; next[i] != '\0'; i++) {
                comp[i] = next[i];
            }
            comp[i] = '\0';
        }
    }
}

int fat_find(const char *path, struct fat_file *out)
{
    struct dir_entry e;
    uint32_t dir_cluster;
    uint64_t off;

    if (fat_lookup(path, &e, &dir_cluster, &off) != 0 ||
        e.is_dir) {
        return -1;  /* 無いか、ディレクトリは開けない */
    }
    out->first_cluster = e.first_cluster;
    out->size = e.size;
    /* 目録項の位置も記録する (書き込み側と unlink の
     * 照合用。読み取り専用の利用では使わない) */
    out->dir_cluster = dir_cluster;
    out->dir_off = off;
    out->tail_cluster = 0;
    out->capacity = 0;
    out->has_dir = 1;
    out->dirty = 0;
    out->read_cluster = 0;
    out->read_index = 0;
    out->read_cache_valid = 0;
    out->is_exec = e.is_exec;
    out->mtime = e.mtime;
    out->mtime_valid = e.mtime_valid;
    return 0;
}

int fat_stat(const char *path, int *is_dir, int *is_exec)
{
    struct dir_entry e;
    if (fat_lookup(path, &e, 0, 0) != 0) {
        return -1;
    }
    *is_dir = e.is_dir;
    *is_exec = e.is_exec;
    return 0;
}

int fat_stat_info(const char *path, struct fat_stat_info *out)
{
    struct dir_entry e;
    uint32_t dir_cluster;
    uint64_t off;
    if (fat_lookup(path, &e, &dir_cluster, &off) != 0) {
        return -1;
    }
    out->is_dir = e.is_dir;
    out->is_exec = e.is_exec;
    out->size = e.is_dir ? 0 : e.size;
    out->mtime = e.mtime;
    out->mtime_valid = e.mtime_valid;
    /* inode 相当は目録項の位置。/mnt/sd 経由でも /usr 経由でも
     * 同じ項に当たるので同じ値になる (マウント点の違いは
     * classify が基点へ付け替えるだけ) */
    out->ino = ((uint64_t)dir_cluster << 32) | (off / 32 + 1);
    out->blksize = sec_per_cluster * SECTOR;
    return 0;
}

uint32_t fat_blksize(void)
{
    return mounted ? sec_per_cluster * SECTOR : SECTOR;
}

uint64_t fat_read_at(struct fat_file *f, uint64_t pos,
                     unsigned char *dst, uint64_t n)
{
    return chain_read(f->first_cluster, pos, dst, n, f->size, f);
}

int fat_list(const char *dir_path, int index, char *name,
             uint64_t *size_out, int *is_dir, int *is_exec)
{
    uint32_t dir_cluster;
    unsigned char e[32];
    uint64_t pos = 0;
    int seen = 0;
    struct lfn_state st;

    if (fat_ensure_mounted() != 0) {
        return -1;
    }
    if (resolve_dir(dir_path, &dir_cluster) != 0) {
        return -1;
    }
    lfn_reset(&st);
    for (;;) {
        struct dir_entry ent;
        uint64_t cur = pos;
        int i;
        if (chain_read(dir_cluster, pos, e, 32,
                       0xFFFFFFFFFFFFFFFFULL, 0) < 32) {
            return 0;
        }
        pos += 32;
        if (e[0] == 0x00) {
            return 0;
        }
        if (e[0] == 0xE5) {
            lfn_reset(&st);
            continue;
        }
        if (e[11] == 0x0F) {
            lfn_feed(&st, e, cur);
            continue;
        }
        if (e[11] & 0x08) {
            lfn_reset(&st);  /* ボリュームラベル */
            continue;
        }
        entry_fill(e, &st, &ent);
        lfn_reset(&st);
        if (e[0] == '.') {
            continue;  /* '.' と '..' は一覧に出さない */
        }
        if (seen++ != index) {
            continue;
        }
        for (i = 0; ent.name[i] != '\0'; i++) {
            name[i] = ent.name[i];
        }
        name[i] = '\0';
        *size_out = ent.size;
        *is_dir = ent.is_dir;
        *is_exec = ent.is_exec;
        return 1;
    }
}

/* --- 書き込み (doc/sd-write-design.md 段2) ----------------------------
 *
 * 書き込みの順序 (設計の決め事2): データを先に書き、FAT の
 * リンクはキャッシュに溜め、close で「FAT → 目録項 (サイズ
 * 最後)」の順に確定させる。電源断の被害は書いていた
 * ファイルに寄る形にし、ジャーナルは持たない (割り切り)。 */

/* 鎖へ pos から n バイト書く (鎖の容量の範囲内が前提)。
 * 書けたバイト数を返す。部分セクタは読み戻してから直す
 * (chain_read の鏡像) */
static uint64_t chain_write_bytes(uint32_t first_cluster, uint64_t pos,
                                  const unsigned char *src, uint64_t n)
{
    uint64_t cluster_bytes = (uint64_t)sec_per_cluster * SECTOR;
    uint64_t done = 0;
    uint32_t cluster = first_cluster;
    uint64_t idx, guard = total_clusters + 2;

    idx = pos / cluster_bytes;
    while (idx > 0) {
        if (cluster < 2 || cluster >= 0x0FFFFFF8 || guard-- == 0) {
            return 0;
        }
        cluster = fat_next(cluster);
        idx--;
    }
    while (done < n) {
        uint64_t in_cluster = (pos + done) % cluster_bytes;
        uint64_t lba, in_sector, chunk;

        if (cluster < 2 || cluster >= 0x0FFFFFF8) {
            break;  /* 鎖の終わり */
        }
        lba = cluster_lba(cluster) + in_cluster / SECTOR;
        in_sector = in_cluster % SECTOR;
        chunk = SECTOR - in_sector;
        if (chunk > n - done) {
            chunk = n - done;
        }
        if (chunk > cluster_bytes - in_cluster) {
            chunk = cluster_bytes - in_cluster;
        }
        if (in_sector == 0 && chunk == SECTOR) {
            if (write_sector(lba, src + done) != 0) {
                break;
            }
        } else {
            if (read_sector(lba, bounce) != 0) {
                break;
            }
            memcpy(bounce + in_sector, src + done, chunk);
            if (write_sector(lba, bounce) != 0) {
                break;
            }
        }
        done += chunk;
        if ((pos + done) % cluster_bytes == 0 && done < n) {
            cluster = fat_next(cluster);
            if (guard-- == 0) {
                break;
            }
        }
    }
    return done;
}

/* 目録項 1 つ (32 バイト) の読み書き */
static int entry_read(uint32_t dir_cluster, uint64_t off,
                      unsigned char e[32])
{
    return chain_read(dir_cluster, off, e, 32,
                      0xFFFFFFFFFFFFFFFFULL, 0) == 32 ? 0 : -1;
}

static int entry_write(uint32_t dir_cluster, uint64_t off,
                       const unsigned char e[32])
{
    return chain_write_bytes(dir_cluster, off, e, 32) == 32 ? 0 : -1;
}

/* 鎖の最後のクラスタ (と、数えればクラスタ数) */
static uint32_t chain_last(uint32_t first, uint64_t *count_out)
{
    uint32_t c = first, last = first;
    uint64_t n = 0, guard = total_clusters + 2;

    while (c >= 2 && c < 0x0FFFFFF8 && guard-- > 0) {
        last = c;
        n++;
        c = fat_next(c);
    }
    if (count_out != 0) {
        *count_out = n;
    }
    return last;
}

/* 空きクラスタを [from, to) から探す。無ければ 0 */
static uint32_t scan_free(uint32_t from, uint32_t to)
{
    uint32_t c;
    for (c = from; c < to; c++) {
        if (fat_entry_get(c) == 0) {
            return c;
        }
    }
    return 0;
}

/* 空きクラスタを 1 つ確保し、鎖の終端印を打つ。無ければ 0。
 * 探索は FSInfo 由来のヒントから始め、末尾まで行ったら
 * 先頭へ回る (大きなカードでの素朴な対策。実測は未決事項) */
static uint32_t alloc_cluster(void)
{
    uint32_t limit = (uint32_t)(total_clusters + 2);
    uint32_t c = scan_free(alloc_hint, limit);

    if (c == 0) {
        c = scan_free(2, alloc_hint);
    }
    if (c == 0) {
        return 0;  /* 空きが無い */
    }
    if (fat_entry_set(c, 0x0FFFFFFFu) != 0) {
        return 0;
    }
    if (free_clusters != 0xFFFFFFFFFFFFFFFFULL) {
        free_clusters--;
    }
    alloc_hint = c + 1;
    if (alloc_hint >= limit) {
        alloc_hint = 2;
    }
    return c;
}

/* 鎖をまるごと空きに戻す。返した数を返す */
static uint64_t free_chain(uint32_t first)
{
    uint64_t freed = 0, guard = total_clusters + 2;
    uint32_t c = first;

    while (c >= 2 && c < 0x0FFFFFF8 && guard-- > 0) {
        uint32_t next = fat_next(c);
        if (fat_entry_set(c, 0) != 0) {
            break;
        }
        freed++;
        c = next;
    }
    if (free_clusters != 0xFFFFFFFFFFFFFFFFULL) {
        free_clusters += freed;
    }
    return freed;
}

/* FSInfo の空き数とヒントを実態に合わせて書き戻す。
 * FSInfo が無い・空き数が不明なボリュームでは何もしない */
static int fsinfo_sync(void)
{
    if (fsinfo_lba == 0 ||
        free_clusters == 0xFFFFFFFFFFFFFFFFULL) {
        return 0;
    }
    if (read_sector(fsinfo_lba, bounce) != 0) {
        return -1;
    }
    wr32(bounce + 488, (uint32_t)free_clusters);
    wr32(bounce + 492, alloc_hint);
    return write_sector(fsinfo_lba, bounce);
}

/* パスを「親ディレクトリのパス」と「最後の要素」に分ける。
 * 親は "" (ルート) になり得る。成功 0、形が悪ければ -1 */
static int split_parent(const char *path, char *dir, int dir_max,
                        char *last, int last_max)
{
    int i = 0, slash = -1, n;

    while (path[i] != '\0') {
        if (path[i] == '/') {
            slash = i;
        }
        i++;
    }
    if (slash < 0) {
        n = 0;
        dir[0] = '\0';
    } else {
        if (slash >= dir_max) {
            return -1;
        }
        for (n = 0; n < slash; n++) {
            dir[n] = path[n];
        }
        dir[n] = '\0';
    }
    n = 0;
    i = slash + 1;
    while (path[i] != '\0') {
        if (n >= last_max - 1) {
            return -1;
        }
        last[n++] = path[i++];
    }
    last[n] = '\0';
    if (n == 0) {
        return -1;  /* 最後の要素が無い */
    }
    return 0;
}

/* ディレクトリの鎖の中の空きスロット (0x00 = ここから先は
 * 未使用、0xE5 = 削除済み) を探す。見つかれば 0 で位置を、
 * 鎖が満杯なら 1 で「末尾の位置」(= 新しいクラスタの先頭に
 * なる位置) を返す */
static int find_free_slot(uint32_t dir_cluster, uint64_t *off_out)
{
    unsigned char e[32];
    uint64_t pos = 0;

    for (;;) {
        if (chain_read(dir_cluster, pos, e, 32,
                       0xFFFFFFFFFFFFFFFFULL, 0) < 32) {
            *off_out = pos;
            return 1;  /* 鎖の終わり = 満杯 */
        }
        if (e[0] == 0x00 || e[0] == 0xE5) {
            *off_out = pos;
            return 0;
        }
        pos += 32;
    }
}

/* クラスタを 0 で埋める (ディレクトリ用) */
static int zero_cluster(uint32_t cluster)
{
    uint32_t s;

    memset(bounce, 0, SECTOR);
    for (s = 0; s < sec_per_cluster; s++) {
        if (write_sector(cluster_lba(cluster) + s, bounce) != 0) {
            return -1;
        }
    }
    return 0;
}

/* ディレクトリの鎖を 1 クラスタ伸ばす (0 埋めしてから繋ぐ) */
static int extend_dir_chain(uint32_t dir_cluster)
{
    uint32_t last = chain_last(dir_cluster, 0);
    uint32_t nc = alloc_cluster();

    if (nc == 0) {
        return -1;
    }
    if (zero_cluster(nc) != 0) {
        return -1;
    }
    if (fat_entry_set(last, nc) != 0) {
        return -1;
    }
    return 0;
}

/* 目録項を組み立てる */
static void build_entry(unsigned char ent[32], const char name83[11],
                        uint8_t attr, uint32_t cluster, uint32_t size,
                        uint16_t date, uint16_t tim)
{
    int i;

    for (i = 0; i < 32; i++) {
        ent[i] = 0;
    }
    for (i = 0; i < 11; i++) {
        ent[i] = (unsigned char)name83[i];
    }
    ent[11] = attr;
    wr16(ent + 14, tim);   /* 作成時刻 */
    wr16(ent + 16, date);  /* 作成日 */
    wr16(ent + 18, date);  /* アクセス日 */
    wr16(ent + 20, (uint16_t)(cluster >> 16));
    wr16(ent + 22, tim);   /* 更新時刻 */
    wr16(ent + 24, date);  /* 更新日 */
    wr16(ent + 26, (uint16_t)(cluster & 0xFFFF));
    wr32(ent + 28, size);
}

/* 親ディレクトリと名前から、書き込み先の目録項の場所を
 * 決める。同名ファイルがあれば *exist にその内容を入れて
 * 0 を返す (呼び出し側が切り捨て等を判断する)。無ければ
 * 空きスロット (必要なら鎖を伸ばす) の位置を返して 1。
 * 失敗は -1。
 * 既存の判定は LFN と別名の両方で見る。こうしないと、
 * LFN "wm" (別名 WM.ELF) の隣に 8.3 の "WM" を作って
 * 論理名が二重になる。既存 LFN ファイルへの切り捨て・
 * 追記は項をそのまま使うので LFN は保たれる。新規作成は
 * 8.3 名のみで、長い名前の新規作成は -1 (読み側先行) */
static int prepare_slot(const char *path, uint32_t *dir_cluster_out,
                        char name83[11], uint64_t *off_out,
                        struct dir_entry *exist)
{
    char dirpart[160], last[40];
    uint32_t dir_cluster;

    if (split_parent(path, dirpart, sizeof(dirpart),
                     last, sizeof(last)) != 0 ||
        resolve_dir(dirpart, &dir_cluster) != 0) {
        return -1;
    }
    *dir_cluster_out = dir_cluster;
    if (find_in_dir_comp(dir_cluster, last, exist, off_out) == 0) {
        return 0;  /* 既にある (LFN / 別名のどちらで当たっても) */
    }
    if (to_83(last, name83) != 0) {
        return -1;  /* 新規作成は 8.3 名のみ */
    }
    if (find_free_slot(dir_cluster, off_out) == 1) {
        /* 満杯: 1 クラスタ伸ばして、その先頭を使う */
        if (extend_dir_chain(dir_cluster) != 0) {
            return -1;
        }
    }
    return 1;
}

int fat_create(const char *path, struct fat_file *out, int append)
{
    char name83[11];
    uint32_t dir_cluster;
    uint64_t off;
    struct dir_entry exist;
    uint16_t date, tim;
    int r;

    if (fat_ensure_mounted() != 0) {
        return -1;
    }
    r = prepare_slot(path, &dir_cluster, name83, &off, &exist);
    if (r < 0) {
        return -1;
    }
    fat_now(&date, &tim);
    if (r == 0 && append) {
        /* 追記用に開く: 目録項には触らず、既存の鎖と
         * サイズをそのまま渡す。tail_cluster / capacity は
         * 0 のままで、fat_write_at が鎖を数え直す */
        if (exist.is_dir) {
            return -1;  /* ディレクトリは開けない */
        }
        out->first_cluster = exist.first_cluster;
        out->size = exist.size;
        out->dir_cluster = dir_cluster;
        out->dir_off = off;
        out->tail_cluster = 0;
        out->capacity = 0;
        out->has_dir = 1;
        out->dirty = 0;
        out->read_cluster = 0;
        out->read_index = 0;
        out->read_cache_valid = 0;
        out->is_exec = exist.is_exec;
        out->mtime = exist.mtime;
        out->mtime_valid = exist.mtime_valid;
        return 0;
    }
    if (r == 0) {
        unsigned char ent[32];
        if (exist.is_dir) {
            return -1;  /* ディレクトリは作り直せない */
        }
        /* 切り捨て: 鎖を返してから項を空にする (FAT → 目録
         * の順)。作成日時は元の項を保ち、更新日時だけ進める */
        free_chain(exist.first_cluster);
        if (fat_cache_flush() != 0 ||
            entry_read(dir_cluster, off, ent) != 0) {
            return -1;
        }
        wr16(ent + 20, 0);
        wr16(ent + 26, 0);
        wr32(ent + 28, 0);
        wr16(ent + 22, tim);
        wr16(ent + 24, date);
        if (entry_write(dir_cluster, off, ent) != 0) {
            return -1;
        }
    } else {
        unsigned char ent[32];
        build_entry(ent, name83, 0x20, 0, 0, date, tim);
        if (entry_write(dir_cluster, off, ent) != 0) {
            return -1;
        }
    }
    out->first_cluster = 0;
    out->size = 0;
    out->dir_cluster = dir_cluster;
    out->dir_off = off;
    out->tail_cluster = 0;
    out->capacity = 0;
    out->has_dir = 1;
    out->dirty = 0;
    out->read_cluster = 0;
    out->read_index = 0;
    out->read_cache_valid = 0;
    /* 既存を切り捨てた場合は別名の判定、新規は作った名前の判定 */
    out->is_exec = (r == 0) ? exist.is_exec
        : (name83[8] == 'E' && name83[9] == 'L' && name83[10] == 'F');
    /* 目録項へは今の日時を刻んだので、fstat でも同じ値を返す。
     * RTC が読めなければ date が 0 で不明のまま */
    if (date != 0) {
        struct datetime dt;
        dt.year = 1980 + (date >> 9);
        dt.month = (date >> 5) & 0xF;
        dt.day = date & 0x1F;
        dt.hour = tim >> 11;
        dt.minute = (tim >> 5) & 0x3F;
        dt.second = (tim & 0x1F) * 2;
        out->mtime = time_valid(&dt) ? time_to_epoch(&dt) : 0;
        out->mtime_valid = time_valid(&dt);
    } else {
        out->mtime = 0;
        out->mtime_valid = 0;
    }
    return 0;
}

static void fat_chain_recount(struct fat_file *f);

/* ファイルの鎖を need バイト収まるまで育てる */
static int chain_grow(struct fat_file *f, uint64_t need)
{
    uint64_t cluster_bytes = (uint64_t)sec_per_cluster * SECTOR;

    while (f->capacity < need) {
        uint32_t c = alloc_cluster();
        if (c == 0) {
            return -1;  /* 空きが尽きた */
        }
        if (f->first_cluster == 0) {
            f->first_cluster = c;
        } else if (fat_entry_set(f->tail_cluster, c) != 0) {
            return -1;
        }
        f->tail_cluster = c;
        f->capacity += cluster_bytes;
    }
    return 0;
}

uint64_t fat_write_at(struct fat_file *f, uint64_t pos,
                      const unsigned char *src, uint64_t n)
{
    uint64_t written;

    if (!f->has_dir || fat_ensure_mounted() != 0 || n == 0) {
        return 0;
    }
    /* 鎖が伸びる・中身が変わるので読みキャッシュは捨てる
     * (書き込み用 fd からは読めない現行でも、防御として) */
    f->read_cache_valid = 0;
    fat_chain_recount(f);  /* 作成を経ていない開き方への防御 */
    if (chain_grow(f, pos + n) != 0 && f->capacity <= pos) {
        if (f->first_cluster != 0) {
            f->dirty = 1;  /* 確保だけ進んだ分は close で残す */
        }
        return 0;
    }
    if (pos + n > f->capacity) {
        n = f->capacity - pos;  /* 育った分まで */
    }
    /* 終端より後ろへの書き込みは、間を 0 で埋めてから
     * (FS 再設計 段3。鎖の容量の範囲内であることは上で
     * 保証済み) */
    if (pos > f->size) {
        static const unsigned char zeros[256] = { 0 };
        uint64_t gap = pos - f->size;

        while (gap > 0) {
            uint64_t chunk = gap > sizeof(zeros)
                                 ? sizeof(zeros) : gap;
            uint64_t w = chain_write_bytes(f->first_cluster,
                                           f->size, zeros, chunk);
            if (w == 0) {
                return 0;
            }
            f->size += w;
            gap -= w;
        }
        f->dirty = 1;
    }
    written = chain_write_bytes(f->first_cluster, pos, src, n);
    if (written > 0) {
        if (pos + written > f->size) {
            f->size = pos + written;
        }
        f->dirty = 1;
    }
    return written;
}

uint64_t fat_write_data(struct fat_file *f,
                        const unsigned char *src, uint64_t n)
{
    return fat_write_at(f, f->size, src, n);
}

int fat_close_write(struct fat_file *f)
{
    unsigned char ent[32];
    uint16_t date, tim;

    if (!f->has_dir) {
        return -1;
    }
    f->read_cache_valid = 0;  /* 確定のついでに捨てる */
    if (!f->dirty) {
        return 0;  /* 書き戻すものが無い */
    }
    /* FAT → 目録項 → FSInfo の順に確定させる */
    if (fat_cache_flush() != 0) {
        return -1;
    }
    if (entry_read(f->dir_cluster, f->dir_off, ent) != 0) {
        return -1;
    }
    if (ent[0] == 0x00 || ent[0] == 0xE5) {
        return -1;  /* 項が消えている (unlink と競合した等) */
    }
    wr16(ent + 20, (uint16_t)(f->first_cluster >> 16));
    wr16(ent + 26, (uint16_t)(f->first_cluster & 0xFFFF));
    wr32(ent + 28, (uint32_t)f->size);
    fat_now(&date, &tim);
    wr16(ent + 18, date);
    wr16(ent + 22, tim);
    wr16(ent + 24, date);
    if (entry_write(f->dir_cluster, f->dir_off, ent) != 0) {
        return -1;
    }
    if (fsinfo_sync() != 0) {
        return -1;
    }
    f->dirty = 0;
    return 0;
}

/* 鎖の数え直し: 作成を経ていない開き方 (読みで開いて
 * 両用へ、等) では tail / capacity が 0 のままなので、
 * 書き込み・切り詰めの前に実態へ合わせる */
static void fat_chain_recount(struct fat_file *f)
{
    if (f->capacity == 0 && f->first_cluster != 0) {
        uint64_t cnt = 0;
        f->tail_cluster = chain_last(f->first_cluster, &cnt);
        f->capacity = cnt * (uint64_t)sec_per_cluster * SECTOR;
    }
}

int fat_truncate(struct fat_file *f, uint64_t length)
{
    uint64_t cluster_bytes = (uint64_t)sec_per_cluster * SECTOR;

    if (!f->has_dir || fat_ensure_mounted() != 0) {
        return -1;
    }
    f->read_cache_valid = 0;
    if (length == f->size) {
        return 0;
    }
    fat_chain_recount(f);
    if (length > f->size) {
        /* 伸長: 鎖を育ててから間を 0 で埋める。
         * 育て切れなければ大きさは変えず容量不足。
         * 確保だけ進んだ分は dirty として残し、
         * 確定時に目録 (先頭クラスタ) へ入る */
        static const unsigned char zeros[256] = { 0 };
        uint64_t pos = f->size;

        if (chain_grow(f, length) != 0) {
            if (f->first_cluster != 0) {
                f->dirty = 1;
            }
            return -2;
        }
        while (pos < length) {
            uint64_t chunk = length - pos;
            uint64_t w;
            if (chunk > sizeof(zeros)) {
                chunk = sizeof(zeros);
            }
            w = chain_write_bytes(f->first_cluster, pos,
                                  zeros, chunk);
            if (w == 0) {
                return -1;  /* 大きさはまだ変えていない */
            }
            pos += w;
        }
        f->size = length;
        f->dirty = 1;
        return 0;
    }
    /* 縮小: 残るクラスタの末尾を 0 で埋め、目録項を
     * 先に確定してから、余った鎖を解放する。
     * 解放を先にすると、電源断のときに目録が解放済み
     * クラスタを指す形になるため (設計メモ 4 節) */
    {
        uint64_t keep = (length + cluster_bytes - 1) /
                        cluster_bytes;
        uint32_t first = f->first_cluster;
        uint32_t keep_tail = 0;
        uint32_t rest = 0;
        unsigned char ent[32];
        uint16_t date, tim;
        uint64_t i;

        if (length % cluster_bytes != 0 && first != 0) {
            static const unsigned char zeros[256] = { 0 };
            uint64_t pos = length;
            uint64_t end = keep * cluster_bytes;
            while (pos < end) {
                uint64_t chunk = end - pos;
                uint64_t w;
                if (chunk > sizeof(zeros)) {
                    chunk = sizeof(zeros);
                }
                w = chain_write_bytes(first, pos, zeros, chunk);
                if (w == 0) {
                    return -1;
                }
                pos += w;
            }
        }
        /* 残す鎖の末尾と、解放する鎖の先頭を分ける */
        if (keep == 0) {
            rest = first;
        } else {
            uint32_t c = first;
            for (i = 1; i < keep && c >= 2 &&
                        c < 0x0FFFFFF8; i++) {
                c = fat_next(c);
            }
            keep_tail = c;
            if (c >= 2 && c < 0x0FFFFFF8) {
                rest = fat_next(c);
                if (rest >= 0x0FFFFFF8) {
                    rest = 0;
                }
            }
        }
        /* 目録項の先行確定: 大きさと (長さ 0 なら)
         * 先頭クラスタを新しい値にして書き出す。
         * FAT キャッシュの未確定分 (鎖の伸長等) も
         * ここで一緒に出す */
        if (fat_cache_flush() != 0 ||
            entry_read(f->dir_cluster, f->dir_off, ent) != 0) {
            return -1;
        }
        if (ent[0] == 0x00 || ent[0] == 0xE5) {
            return -1;  /* 項が消えている */
        }
        wr16(ent + 20,
             (uint16_t)((keep == 0 ? 0 : first) >> 16));
        wr16(ent + 26,
             (uint16_t)((keep == 0 ? 0 : first) & 0xFFFF));
        wr32(ent + 28, (uint32_t)length);
        fat_now(&date, &tim);
        wr16(ent + 18, date);
        wr16(ent + 22, tim);
        wr16(ent + 24, date);
        if (entry_write(f->dir_cluster, f->dir_off, ent) != 0) {
            return -1;
        }
        /* 目録が確定してから鎖を解放する */
        if (keep == 0) {
            f->first_cluster = 0;
            f->tail_cluster = 0;
            f->capacity = 0;
        } else {
            if (keep_tail >= 2 && keep_tail < 0x0FFFFFF8) {
                fat_entry_set(keep_tail, 0x0FFFFFFFu);
            }
            f->tail_cluster = keep_tail;
            f->capacity = keep * cluster_bytes;
        }
        if (rest != 0) {
            free_chain(rest);
        }
        if (fat_cache_flush() != 0 || fsinfo_sync() != 0) {
            /* 目録は新しい大きさで確定済みなので、
             * 実体の大きさも合わせてから失敗を返す */
            f->size = length;
            f->dirty = 1;
            return -1;
        }
        f->size = length;
        f->dirty = 0;  /* メタデータ確定まで済んだ */
        return 0;
    }
}

/* 項と、対応する LFN 項を一緒に削除済みにする。
 * LFN を先に消すのは、中断したときに「別名だけのファイルが
 * 残る」側へ被害を寄せるため。8.3 項を先に消すと、残った
 * LFN が次にそのスロットへ作られた別ファイルへ化けて
 * 付くおそれがある (チェックサムが偶然合った場合) */
static int delete_entry(uint32_t dir_cluster,
                        const struct dir_entry *e, uint64_t off)
{
    unsigned char ent[32];
    int i;
    for (i = 0; i < e->lfn_count; i++) {
        uint64_t loff = e->lfn_off + (uint64_t)i * 32;
        if (entry_read(dir_cluster, loff, ent) != 0) {
            return -1;
        }
        ent[0] = 0xE5;
        if (entry_write(dir_cluster, loff, ent) != 0) {
            return -1;
        }
    }
    if (entry_read(dir_cluster, off, ent) != 0) {
        return -1;
    }
    ent[0] = 0xE5;
    return entry_write(dir_cluster, off, ent);
}

int fat_unlink(const char *path)
{
    char dirpart[160], last[40];
    uint32_t dir_cluster;
    struct dir_entry e;
    uint64_t off;

    if (fat_ensure_mounted() != 0 ||
        split_parent(path, dirpart, sizeof(dirpart),
                     last, sizeof(last)) != 0 ||
        resolve_dir(dirpart, &dir_cluster) != 0 ||
        find_in_dir_comp(dir_cluster, last, &e, &off) != 0) {
        return -1;
    }
    if (e.is_dir) {
        return -1;  /* ディレクトリは unlink しない */
    }
    /* 項を先に消す (LFN も一緒に)。中断したときの被害は
     * 「鎖が迷子になる」側に寄せ、生きている項が解放済み
     * クラスタを指す形は作らない */
    if (delete_entry(dir_cluster, &e, off) != 0) {
        return -1;
    }
    free_chain(e.first_cluster);
    if (fat_cache_flush() != 0) {
        return -1;
    }
    return fsinfo_sync();
}

int fat_rmdir(const char *path)
{
    char dirpart[160], last[40];
    uint32_t dir_cluster;
    struct dir_entry e;
    uint64_t off;
    uint64_t pos;

    if (fat_ensure_mounted() != 0 ||
        split_parent(path, dirpart, sizeof(dirpart),
                     last, sizeof(last)) != 0 ||
        resolve_dir(dirpart, &dir_cluster) != 0 ||
        find_in_dir_comp(dir_cluster, last, &e, &off) != 0) {
        return -1;
    }
    if (!e.is_dir) {
        return -1;  /* ファイルは rmdir しない (unlink の担当) */
    }
    /* 空であること: "." と ".." 以外の生きている項が 1 つ
     * でもあれば消せない。削除済み (0xE5) と LFN とボリューム
     * ラベルは数えない (fat_list の読み飛ばしと同じ扱い)。
     * 中のファイルが開かれている間はその項が存在するので、
     * この点検が「開いているものを含むディレクトリは消せ
     * ない」を兼ねる (ディレクトリ自体を開く fd は現行ない) */
    pos = 0;
    for (;;) {
        unsigned char chk[32];
        if (chain_read(e.first_cluster, pos, chk, 32,
                       0xFFFFFFFFFFFFFFFFULL, 0) < 32) {
            break;  /* 鎖の終わりまで見た */
        }
        pos += 32;
        if (chk[0] == 0x00) {
            break;  /* ここから先は未使用 */
        }
        if (chk[0] == 0xE5 || chk[11] == 0x0F || (chk[11] & 0x08)) {
            continue;
        }
        if (chk[0] == '.') {
            continue;  /* "." と ".." */
        }
        return -1;  /* 中身がある */
    }
    /* 順序は fat_unlink と同じ: 項を先に消してから鎖を返し
     * (LFN も一緒に)、最後に FAT の書き戻しと FSInfo の更新 */
    if (delete_entry(dir_cluster, &e, off) != 0) {
        return -1;
    }
    free_chain(e.first_cluster);
    if (fat_cache_flush() != 0) {
        return -1;
    }
    return fsinfo_sync();
}

int fat_mkdir(const char *path)
{
    char name83[11];
    uint32_t dir_cluster, nc;
    uint64_t off;
    struct dir_entry exist;
    uint16_t date, tim;
    unsigned char dots[64];
    unsigned char ent[32];
    int r;

    if (fat_ensure_mounted() != 0) {
        return -1;
    }
    r = prepare_slot(path, &dir_cluster, name83, &off, &exist);
    if (r != 1) {
        return -1;  /* 既にある (r == 0) か、親がたどれない */
    }
    nc = alloc_cluster();
    if (nc == 0) {
        return -1;
    }
    if (zero_cluster(nc) != 0) {
        return -1;
    }
    fat_now(&date, &tim);
    /* "." は自分、".." は親 (親がルートなら 0 が約束)。
     * 名前は空白詰めの 11 バイトを組み立てて渡す */
    {
        char dot1[11], dot2[11];
        int i;
        for (i = 0; i < 11; i++) {
            dot1[i] = ' ';
            dot2[i] = ' ';
        }
        dot1[0] = '.';
        dot2[0] = '.';
        dot2[1] = '.';
        build_entry(dots, dot1, 0x10, nc, 0, date, tim);
        build_entry(dots + 32, dot2, 0x10,
                    dir_cluster == root_cluster ? 0 : dir_cluster,
                    0, date, tim);
    }
    if (chain_write_bytes(nc, 0, dots, 64) != 64) {
        return -1;
    }
    build_entry(ent, name83, 0x10, nc, 0, date, tim);
    if (entry_write(dir_cluster, off, ent) != 0) {
        return -1;
    }
    if (fat_cache_flush() != 0) {
        return -1;
    }
    return fsinfo_sync();
}

/* --- FAT 上のファイルを仮想 blkdev にする (kfs 段0) --------------
 * KOSABA.IMG のような固定長のイメージファイルを、内側 FS
 * からは通常の blkdev に見せる。クラスタ鎖はマウント時に
 * 変換表へ写すので、通常の読み書きは表引きとセクタ入出力
 * だけになる (断片化していても吸収できる)。変換表は
 * ページプールから借りる (1 ページに u32 が 1024 個)。
 * 上限は表 64 ページ分で、クラスタ 1 KiB なら 64 MiB、
 * 4 KiB なら 256 MiB のイメージまで扱える。
 * 書き込みはファイルの大きさの範囲内だけを許し、外側 FAT の
 * 目録項と鎖は書き換えない (段0の kfs は読み専用なので
 * 当面は使わないが、段1の書き込み用に口だけ用意する) */

#define FAT_IMAGE_TABLE_PAGES 64
#define FAT_IMAGE_PER_PAGE 1024  /* 4096 / sizeof(u32) */

static struct {
    struct blkdev dev;
    uint64_t size;                 /* ファイルの大きさ */
    uint64_t cluster_bytes;
    uint32_t cluster_count;        /* 変換表の項数 */
    uint64_t table[FAT_IMAGE_TABLE_PAGES];  /* 表のページ (物理) */
    int table_pages;
    int open;
} fat_image;

static uint32_t fat_image_cluster(uint32_t idx)
{
    uint32_t *page =
        (uint32_t *)(uintptr_t)fat_image.table[idx / FAT_IMAGE_PER_PAGE];
    return page[idx % FAT_IMAGE_PER_PAGE];
}

/* lba から count セクタを読み書きする共通処理。
 * クラスタ境界をまたぐ分は割って回す */
static int fat_image_io(uint64_t lba, unsigned char *buf,
                        uint32_t count, int is_write)
{
    uint64_t pos = lba * SECTOR;
    uint64_t n = (uint64_t)count * SECTOR;
    uint64_t done = 0;

    if (!fat_image.open || pos > fat_image.size ||
        n > fat_image.size - pos) {
        return -1;
    }
    while (done < n) {
        uint64_t at = pos + done;
        uint32_t idx = (uint32_t)(at / fat_image.cluster_bytes);
        uint64_t in = at % fat_image.cluster_bytes;
        uint64_t chunk = fat_image.cluster_bytes - in;
        uint64_t sector_lba;
        uint32_t sectors;

        if (chunk > n - done) {
            chunk = n - done;
        }
        sector_lba = cluster_lba(fat_image_cluster(idx)) + in / SECTOR;
        sectors = (uint32_t)(chunk / SECTOR);
        if (is_write) {
            if (dev->write == 0 ||
                dev->write(dev, sector_lba, buf + done, sectors) != 0) {
                return -1;
            }
        } else {
            if (dev->read(dev, sector_lba, buf + done, sectors) != 0) {
                return -1;
            }
        }
        done += chunk;
    }
    return 0;
}

static int fat_image_read(struct blkdev *d, uint64_t lba,
                          unsigned char *buf, uint32_t count)
{
    (void)d;
    return fat_image_io(lba, buf, count, 0);
}

static int fat_image_write(struct blkdev *d, uint64_t lba,
                           const unsigned char *buf, uint32_t count)
{
    (void)d;
    return fat_image_io(lba, (unsigned char *)buf, count, 1);
}

int fat_image_blkdev(const char *path, struct blkdev **out,
                     uint64_t *size_out)
{
    struct fat_file f;
    uint64_t cluster_bytes, need, guard;
    uint32_t cluster, i;
    int pages;

    if (fat_image.open) {
        return -1;  /* 同時に開けるのは 1 本だけ */
    }
    if (fat_ensure_mounted() != 0) {
        return 1;  /* メディアが無い = イメージも無い */
    }
    if (fat_find(path, &f) != 0) {
        return 1;  /* ファイルが無い */
    }
    cluster_bytes = (uint64_t)sec_per_cluster * SECTOR;
    if (f.size == 0 || f.first_cluster < 2) {
        return -1;
    }
    need = (f.size + cluster_bytes - 1) / cluster_bytes;
    pages = (int)((need + FAT_IMAGE_PER_PAGE - 1) /
                  FAT_IMAGE_PER_PAGE);
    if (pages > FAT_IMAGE_TABLE_PAGES) {
        return -1;  /* 変換表の上限を超える大きさ */
    }
    for (i = 0; i < (uint32_t)pages; i++) {
        fat_image.table[i] = page_alloc();
        if (fat_image.table[i] == 0) {
            while (i > 0) {
                page_free(fat_image.table[--i]);
            }
            return -1;
        }
    }
    fat_image.table_pages = pages;
    /* 鎖をたどって変換表へ写す。途中で切れている・循環して
     * いる場合は使えないものとして弾く */
    cluster = f.first_cluster;
    guard = total_clusters + 2;
    for (i = 0; i < need; i++) {
        uint32_t *page;
        if (cluster < 2 || cluster >= 0x0FFFFFF8 ||
            (uint64_t)cluster > total_clusters + 1 || guard-- == 0) {
            int p;
            for (p = 0; p < pages; p++) {
                page_free(fat_image.table[p]);
            }
            fat_image.table_pages = 0;
            return -1;
        }
        page = (uint32_t *)(uintptr_t)
            fat_image.table[i / FAT_IMAGE_PER_PAGE];
        page[i % FAT_IMAGE_PER_PAGE] = cluster;
        if (i + 1 < need) {
            cluster = fat_next(cluster);
        }
    }
    fat_image.size = f.size;
    fat_image.cluster_bytes = cluster_bytes;
    fat_image.cluster_count = (uint32_t)need;
    fat_image.dev.name = "fat-image";
    fat_image.dev.block_count = f.size / SECTOR;
    fat_image.dev.read = fat_image_read;
    fat_image.dev.write = fat_image_write;
    fat_image.open = 1;
    *out = &fat_image.dev;
    *size_out = f.size;
    return 0;
}
