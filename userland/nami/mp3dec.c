/* mp3dec.c -- 仕様から書く MPEG-1 Layer III デコーダ
 *
 * 参照仕様 (doc/clean-room.md 準拠):
 * - ISO/IEC 11172-3 (MPEG-1 Audio Layer III: §2.4.1〜§2.4.3.4.10)
 * - IEEE 754-2019 (単精度浮動小数点 binary32・FMA)
 * - Byeong-Gi Lee (1984), IEEE Trans. ASSP 32(6):1243-1245 (高速 32 点 DCT-II)
 *
 * 設計 (doc/native-decoder-plan.md):
 * - IwaC のサブセット内で書き、同時に通常の C (C99) としても
 *   正しくする。ホストではこのファイルとハーネスを連結して
 *   gcc でビルドし、IwaC では同じ連結を iwac に渡す
 * - 段1〜3 のハフマン・スケールファクタ・再量子化は整数 (64bit
 *   ビットバッファ＋rzero 追跡、自前判断)、再量子化出力 xr から
 *   段4 (エイリアス低減・IMDCT)・段5 (高速 32 点 DCT + ミラーリング
 *   バッファ 16 タップ窓掛け) は単精度 float で処理する (自前判断)
 * - 状態は struct Mp3Dec に集め、ポインタで渡す
 * - バイト列は char の配列で扱い、読むときに & 0xFF する
 *   (IwaC に uint8 はなく、char の読みはゼロ拡張される)
 * - switch / enum / do-while / sizeof(式) / 引数付きマクロ /
 *   関数ポインタ / 共用体 / goto / 再帰は使わない
 *
 * このファイルは段5 まで: バイト源、フレーム同期、ヘッダと
 * サイド情報の解釈、ビットリザーバ、スケールファクタと
 * ハフマン復号、再量子化 (xr float 直渡し) とステレオ処理、並べ替え、
 * エイリアス低減、IMDCT と符号反転、ポリフェーズ合成。
 */

/* ハーネス側が用意するバイト源: dst へ最大 len バイト読み、
 * 読めた数を返す (0 = EOF)。逐次読み専用 */
int32 dec_read(char *dst, int32 len);

/* ---- 定数 ---------------------------------------------------- */

#define SRCBUF_SIZE 4096   /* バイト源のバッファ */
#define SI_MAX 32          /* サイド情報の最大バイト数 (2ch) */
#define RES_SIZE 8192      /* ビットリザーバ (511 + 最大フレーム分) */
#define TREE_NODES 16384   /* ハフマン木のノード池 (ペア表用) */
#define QTREE_NODES 512    /* ハフマン木のノード池 (quad 表用) */
#define TREE_EMPTY 999999  /* 木の子が無い印 */
/* 多ビット先行表の幅は 9 ビット、項数は 512。IwaC の
 * #define 上限 (16、定義済みマクロ込み) に触れるため、
 * ここでは定数として直接書く */

/* MPEG-1 Layer III のビットレート表 (kbps、index 1..14) */
static int32 br_table[15] = {
    0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320
};
/* MPEG-1 のサンプルレート表 (index 0..2) */
static int32 sr_table[3] = { 44100, 48000, 32000 };

/* ---- 構造体 -------------------------------------------------- */

/* サイド情報 (グラニュール×チャンネルの配列はフラットに置く。
 * 添字は (gr * 2 + ch)、table_select は ((gr * 2 + ch) * 3 + r)、
 * subblock_gain は ((gr * 2 + ch) * 3 + w)、scfsi は (ch * 4 + b) */
struct Mp3Side {
    int32 main_data_begin;
    int32 scfsi[8];
    int32 part2_3_length[4];       /* グラニュール×チャンネル毎 */
    int32 big_values[4];
    int32 global_gain[4];
    int32 scalefac_compress[4];
    int32 window_switching[4];
    int32 block_type[4];           /* 0=long 1=start 2=short 3=stop */
    int32 mixed_block[4];
    int32 table_select[12];
    int32 subblock_gain[12];
    int32 region0_count[4];
    int32 region1_count[4];
    int32 preflag[4];
    int32 scalefac_scale[4];
    int32 count1table[4];
};

/* 1 フレーム分の解釈結果 */
struct Mp3Frame {
    int64 offset;        /* ファイル先頭からのバイト位置 */
    int32 frame_len;     /* ヘッダ込みの総バイト数 */
    int32 bitrate_kbps;
    int32 sample_rate;
    int32 sr_idx;        /* 0=44.1k 1=48k 2=32k (表の行) */
    int32 padding;
    int32 mode;          /* 0=stereo 1=joint 2=dual 3=mono */
    int32 mode_ext;
    int32 channels;
    int32 has_crc;
    int32 is_xing;       /* Xing / Info ヘッダフレーム */
    int32 main_bytes;    /* メインデータのバイト数 */
    struct Mp3Side side;
};

/* デコーダの状態 (段が進むとここに履歴が増える) */
struct Mp3Dec {
    /* バイト源 */
    char srcbuf[SRCBUF_SIZE];
    int32 src_pos;       /* 次に読む位置 */
    int32 src_len;       /* バッファ内の有効バイト数 */
    int32 src_eof;       /* 1 = もう読めない */
    int64 consumed;      /* これまでに消費したバイト数 */
    /* サイド情報のビット読み */
    char sibuf[SI_MAX];
    int32 si_bitpos;
    /* 直近フレーム */
    struct Mp3Frame frame;
    int32 frames_seen;
    /* ビットリザーバの帳簿 (ビット単位) */
    int64 appended_bits;   /* 受け取ったメインデータの累計 */
    int64 prev_end_bits;   /* 前フレームのデータ消費末尾 */
    int32 max_gap_bits;    /* 消費末尾→次データ先頭の最大間隔 */
    int32 err;             /* 0 以外 = 異常の種別 */
    /* ビットリザーバ本体: 先頭は常に「現在のフレームの
     * データ先頭」のバイトに合わせてある */
    char reservoir[RES_SIZE];
    int32 res_len;         /* 有効バイト数 */
    int32 br_pos;          /* ビット読み位置 (リザーバ内) */
    /* ハフマン木 (dec_init で構築)。子が負なら葉で、
     * -(1 + シンボル) を入れる。シンボルは (x<<4)|y、
     * quad では値4個を4ビットに詰めたもの */
    int32 tree_ch0[TREE_NODES];
    int32 tree_ch1[TREE_NODES];
    int32 tree_nodes;
    int32 tree_root[32];
    int32 qtree_ch0[QTREE_NODES];
    int32 qtree_ch1[QTREE_NODES];
    int32 qtree_nodes;
    int32 qtree_root[2];
    /* 多ビット先行表 (dec_init で構築): 次の 9 ビットを
     * 引いて (len << 8) | sym が返れば符号語は len ビットで
     * 確定する。-1 の項は符号語が 9 ビットより長く、
     * 木を辿る従来経路に落とす。表ごとに 512 項、
     * 共有表 (17..23 は 16、25..31 は 24) は中身を複製する */
    int32 huff_fast[16384];   /* 32 表 × 512 項 */
    int32 qhuff_fast[1024];   /* 2 表 × 512 項 */
    /* 復号結果: is は (gr*2+ch)*576、scf は (gr*2+ch)*40 */
    int32 is[2304];
    int32 scf[160];
    int32 rzero[4];        /* 各 (gr,ch) の非ゼロ末尾位置 (0..576) */
    int32 ovl_nz[2];       /* 各 ch で前グラニュールに非ゼロ overlap を持つバンド数 */
    /* ist は scf と並行に保つインテンシティ用の生値
     * (右チャンネルの分を段3 で使う)。xr は再量子化後の
     * スペクトル (単精度 float)、is と同じ並び */
    int32 ist[160];
    float xr[2304];
    /* IMDCT のオーバーラップ状態 (ch 毎に 9*32、float) と
     * 並べ替え用スクラッチ。xr は段4 の変換でサブバンド
     * サンプルに置き換わる */
    float overlap[576];
    float scratch[576];
    float mdct_co[9];
    float mdct_si[9];
    float mdct_tmp[18];
    /* 段チェック用: 何段まで進めるか (通常は 99 = 全部) */
    int32 stage_limit;
    /* ポリフェーズ合成の V 履歴 (ch 毎に 32 ブロック×64 行、
     * 16 ブロック分を二重書き込みミラーして折り返し分岐を廃止) */
    float v_hist[4096];
    int32 v_head;
    /* フレームの PCM 出力 (int16、インターリーブ) */
    int16 pcm[2304];
};

/* ---- バイト源 ------------------------------------------------ */

/* 1 バイト読む (0..255)。EOF は -1 */
int32 src_getbyte(struct Mp3Dec *d)
{
    int32 v;
    if (d->src_pos >= d->src_len) {
        if (d->src_eof) {
            return -1;
        }
        d->src_len = dec_read(d->srcbuf, SRCBUF_SIZE);
        d->src_pos = 0;
        if (d->src_len <= 0) {
            d->src_eof = 1;
            return -1;
        }
    }
    v = d->srcbuf[d->src_pos] & 0xFF;
    d->src_pos = d->src_pos + 1;
    d->consumed = d->consumed + 1;
    return v;
}

/* n バイト読み飛ばす。途中で EOF なら -1 */
int32 src_skip(struct Mp3Dec *d, int32 n)
{
    int32 i;
    int32 v;
    i = 0;
    while (i < n) {
        v = src_getbyte(d);
        if (v < 0) {
            return -1;
        }
        i = i + 1;
    }
    return 0;
}

/* 先頭の n バイトを消費せずに out へ写す。バッファの
 * 残りを先頭へ寄せ、継ぎ足しながら満たす。足りなければ
 * -1 (EOF)。ID3 タグの判定に使う */
int32 src_peek(struct Mp3Dec *d, int32 *out, int32 n)
{
    int32 i;
    int32 got;
    while (d->src_len - d->src_pos < n) {
        if (d->src_eof) {
            return -1;
        }
        i = 0;
        while (d->src_pos + i < d->src_len) {
            d->srcbuf[i] = d->srcbuf[d->src_pos + i];
            i = i + 1;
        }
        d->src_len = d->src_len - d->src_pos;
        d->src_pos = 0;
        got = dec_read(&d->srcbuf[d->src_len],
            SRCBUF_SIZE - d->src_len);
        if (got <= 0) {
            d->src_eof = 1;
            return -1;
        }
        d->src_len = d->src_len + got;
    }
    i = 0;
    while (i < n) {
        out[i] = d->srcbuf[d->src_pos + i] & 0xFF;
        i = i + 1;
    }
    return 0;
}

/* ---- サイド情報のビット読み (MSB ファースト) ------------------ */

int32 si_bits(struct Mp3Dec *d, int32 n)
{
    int32 v;
    int32 i;
    int32 byte;
    int32 bit;
    v = 0;
    i = 0;
    while (i < n) {
        byte = d->sibuf[d->si_bitpos >> 3] & 0xFF;
        bit = (byte >> (7 - (d->si_bitpos & 7))) & 1;
        v = (v << 1) | bit;
        d->si_bitpos = d->si_bitpos + 1;
        i = i + 1;
    }
    return v;
}

/* ---- ビットリーダ (リザーバ上、MSB ファースト) -----------------
 * 範囲外は 0 を返す (壊れた入力でも暴走しないため)。
 * ISO/IEC 11172-3 §2.4.2.7: 最大 24 ビットを一括抽出する */

int32 br_bits(struct Mp3Dec *d, int32 n)
{
    int32 bytepos;
    int32 bitpos;
    unsigned long w;
    if (n <= 0) {
        return 0;
    }
    bytepos = d->br_pos >> 3;
    bitpos = d->br_pos & 7;
    w = 0;
    if (bytepos < d->res_len) {
        w = (unsigned long)(d->reservoir[bytepos] & 255) << 24;
    }
    if (bytepos + 1 < d->res_len) {
        w = w | ((unsigned long)(d->reservoir[bytepos + 1] & 255) << 16);
    }
    if (bytepos + 2 < d->res_len) {
        w = w | ((unsigned long)(d->reservoir[bytepos + 2] & 255) << 8);
    }
    if (bytepos + 3 < d->res_len) {
        w = w | (unsigned long)(d->reservoir[bytepos + 3] & 255);
    }
    d->br_pos = d->br_pos + n;
    return (int32)((w >> (32 - bitpos - n)) & ((1UL << n) - 1));
}

int32 br_bit(struct Mp3Dec *d)
{
    int32 bytepos;
    int32 bit;
    bytepos = d->br_pos >> 3;
    bit = 0;
    if (bytepos < d->res_len) {
        bit = ((d->reservoir[bytepos] & 255) >> (7 - (d->br_pos & 7))) & 1;
    }
    d->br_pos = d->br_pos + 1;
    return bit;
}

/* ---- ハフマン木の構築 -------------------------------------------
 * 正規形の表 (hufftab.c) から二分木を作る。ノード池は
 * ペア表と quad 表で分ける。戻り値は根のノード番号 */

int32 tree_new_node(struct Mp3Dec *d, int32 quad)
{
    int32 idx;
    if (quad) {
        idx = d->qtree_nodes;
        d->qtree_nodes = d->qtree_nodes + 1;
        d->qtree_ch0[idx] = TREE_EMPTY;
        d->qtree_ch1[idx] = TREE_EMPTY;
    } else {
        idx = d->tree_nodes;
        d->tree_nodes = d->tree_nodes + 1;
        d->tree_ch0[idx] = TREE_EMPTY;
        d->tree_ch1[idx] = TREE_EMPTY;
    }
    return idx;
}

int32 tree_get_child(struct Mp3Dec *d, int32 quad, int32 node,
    int32 bit)
{
    if (quad) {
        if (bit) {
            return d->qtree_ch1[node];
        }
        return d->qtree_ch0[node];
    }
    if (bit) {
        return d->tree_ch1[node];
    }
    return d->tree_ch0[node];
}

void tree_set_child(struct Mp3Dec *d, int32 quad, int32 node,
    int32 bit, int32 v)
{
    if (quad) {
        if (bit) {
            d->qtree_ch1[node] = v;
        } else {
            d->qtree_ch0[node] = v;
        }
    } else {
        if (bit) {
            d->tree_ch1[node] = v;
        } else {
            d->tree_ch0[node] = v;
        }
    }
}

/* 符号表 (off から cnt 個、詰め形) を木に挿入する */
int32 tree_build(struct Mp3Dec *d, int32 quad, int32 off,
    int32 cnt, int32 is_quad_tab)
{
    int32 root;
    int32 i;
    int32 node;
    int32 len;
    int32 code;
    int32 sym;
    int32 depth;
    int32 bit;
    int32 w;
    root = tree_new_node(d, quad);
    i = 0;
    while (i < cnt) {
        if (is_quad_tab) {
            w = huff_quad_all[off + i];
        } else {
            w = huff_pair_all[off + i];
        }
        len = (w >> 27) & 31;
        code = (w >> 8) & 0x7FFFF;
        sym = (w >> 4) & 15;
        if (is_quad_tab == 0) {
            sym = (sym << 4) | (w & 15);
        }
        node = root;
        depth = 0;
        while (depth < len - 1) {
            bit = (code >> (len - 1 - depth)) & 1;
            if (tree_get_child(d, quad, node, bit) == TREE_EMPTY) {
                tree_set_child(d, quad, node, bit,
                    tree_new_node(d, quad));
            }
            node = tree_get_child(d, quad, node, bit);
            depth = depth + 1;
        }
        bit = (code >> 0) & 1;
        tree_set_child(d, quad, node, bit, -(1 + sym));
        i = i + 1;
    }
    return root;
}

void build_trees(struct Mp3Dec *d)
{
    int32 t;
    int32 src;
    d->tree_nodes = 0;
    d->qtree_nodes = 0;
    t = 0;
    while (t < 32) {
        d->tree_root[t] = -1;
        t = t + 1;
    }
    /* 17..23 は 16 と、25..31 は 24 と符号表を共有する */
    t = 0;
    while (t < 32) {
        if (huff_pair_cnt[t] > 0) {
            src = t;
            if (t >= 17 && t <= 23) {
                src = 16;
            }
            if (t >= 25 && t <= 31) {
                src = 24;
            }
            if (d->tree_root[src] < 0) {
                d->tree_root[src] = tree_build(d, 0,
                    huff_pair_off[src], huff_pair_cnt[src], 0);
            }
            d->tree_root[t] = d->tree_root[src];
        }
        t = t + 1;
    }
    d->qtree_root[0] = tree_build(d, 1, huff_quad_off[0],
        huff_quad_cnt[0], 1);
    d->qtree_root[1] = tree_build(d, 1, huff_quad_off[1],
        huff_quad_cnt[1], 1);
}

/* 多ビット先行表の構築: 長さ 9 以下の符号語は、
 * その符号語を上位に置いた全ての索引へ (len << 8) | sym を
 * 散らす。長い符号語の索引は -1 のまま (木に落とす)。
 * 接頭符号なので、短い符号語と長い符号語が同じ索引を
 * 取り合うことはない */
void build_fast(struct Mp3Dec *d)
{
    int32 t;
    int32 src;
    int32 i;
    int32 j;
    int32 base;
    int32 w;
    int32 len;
    int32 code;
    int32 sym;
    int32 start;
    int32 fill;
    i = 0;
    while (i < 32 * 512) {
        d->huff_fast[i] = -1;
        i = i + 1;
    }
    i = 0;
    while (i < 2 * 512) {
        d->qhuff_fast[i] = -1;
        i = i + 1;
    }
    t = 0;
    while (t < 32) {
        if (huff_pair_cnt[t] > 0) {
            src = t;
            if (t >= 17 && t <= 23) {
                src = 16;
            }
            if (t >= 25 && t <= 31) {
                src = 24;
            }
            base = t * 512;
            i = 0;
            while (i < huff_pair_cnt[src]) {
                w = huff_pair_all[huff_pair_off[src] + i];
                len = (w >> 27) & 31;
                code = (w >> 8) & 0x7FFFF;
                sym = (((w >> 4) & 15) << 4) | (w & 15);
                if (len <= 9) {
                    start = code << (9 - len);
                    fill = 1 << (9 - len);
                    j = 0;
                    while (j < fill) {
                        d->huff_fast[base + start + j] =
                            (len << 8) | sym;
                        j = j + 1;
                    }
                }
                i = i + 1;
            }
        }
        t = t + 1;
    }
    t = 0;
    while (t < 2) {
        base = t * 512;
        i = 0;
        while (i < huff_quad_cnt[t]) {
            w = huff_quad_all[huff_quad_off[t] + i];
            len = (w >> 27) & 31;
            code = (w >> 8) & 0x7FFFF;
            sym = (w >> 4) & 15;
            if (len <= 9) {
                start = code << (9 - len);
                fill = 1 << (9 - len);
                j = 0;
                while (j < fill) {
                    d->qhuff_fast[base + start + j] =
                        (len << 8) | sym;
                    j = j + 1;
                }
            }
            i = i + 1;
        }
        t = t + 1;
    }
}

/* ---- 初期化 --------------------------------------------------- */

void dec_init(struct Mp3Dec *d)
{
    d->src_pos = 0;
    d->src_len = 0;
    d->src_eof = 0;
    d->consumed = 0;
    d->si_bitpos = 0;
    d->frames_seen = 0;
    d->appended_bits = 0;
    d->prev_end_bits = 0;
    d->max_gap_bits = 0;
    d->err = 0;
    d->res_len = 0;
    d->br_pos = 0;
    d->stage_limit = 99;
    d->v_head = 0;
    d->ovl_nz[0] = 0;
    d->ovl_nz[1] = 0;
    {
        int32 i;
        i = 0;
        while (i < 576) {
            d->overlap[i] = 0.0f;
            i = i + 1;
        }
        i = 0;
        while (i < 4096) {
            d->v_hist[i] = 0.0f;
            i = i + 1;
        }
    }
    build_trees(d);
    build_fast(d);
}

/* ---- フレーム同期 --------------------------------------------- */

/* 妥当な Layer III ヘッダか (w は 4 バイトを並べた作業配列) */
int32 header_ok(int32 *w)
{
    int32 bri;
    int32 sri;
    if (w[0] != 0xFF) {
        return 0;
    }
    if ((w[1] & 0xE0) != 0xE0) {
        return 0;                    /* 同期語の下位 3 bit */
    }
    if (((w[1] >> 3) & 3) != 3) {
        return 0;                    /* MPEG-1 のみ */
    }
    if (((w[1] >> 1) & 3) != 1) {
        return 0;                    /* Layer III のみ */
    }
    bri = (w[2] >> 4) & 15;
    if (bri < 1 || bri > 14) {
        return 0;
    }
    sri = (w[2] >> 2) & 3;
    if (sri > 2) {
        return 0;
    }
    return 1;
}

/* ---- サイド情報の解釈 ------------------------------------------ */

void parse_side(struct Mp3Dec *d, int32 channels)
{
    struct Mp3Side *s;
    int32 gr;
    int32 ch;
    int32 i;
    int32 gc;
    s = &d->frame.side;
    d->si_bitpos = 0;
    i = 0;
    while (i < 4) {
        s->part2_3_length[i] = 0;   /* mono では使わない分を 0 に */
        i = i + 1;
    }
    s->main_data_begin = si_bits(d, 9);
    if (channels == 1) {
        si_bits(d, 5);               /* private bits */
    } else {
        /* 2ch では main_data_begin の後ろから granule まで
         * 11 ビットある (private 2 + scfsi 8 + 予備 1)。
         * 仕様書の素朴な合計 (255 ビット) より 1 ビット多く、
         * 実績ある実装 (minimp3 の読み方) と突き合わせて
         * 「scfsi は最後の 8 ビット」と確定した。先頭 3 ビットは
         * 読み飛ばす */
        si_bits(d, 3);
    }
    ch = 0;
    while (ch < channels) {
        i = 0;
        while (i < 4) {
            s->scfsi[ch * 4 + i] = si_bits(d, 1);
            i = i + 1;
        }
        ch = ch + 1;
    }
    gr = 0;
    while (gr < 2) {
        ch = 0;
        while (ch < channels) {
            gc = gr * 2 + ch;
            /* part2_3_length は (gr, ch) 毎にあり、その ch の
             * スケールファクタ+ハフマンデータのビット数 */
            s->part2_3_length[gc] = si_bits(d, 12);
            s->big_values[gc] = si_bits(d, 9);
            s->global_gain[gc] = si_bits(d, 8);
            s->scalefac_compress[gc] = si_bits(d, 4);
            s->window_switching[gc] = si_bits(d, 1);
            if (s->window_switching[gc]) {
                s->block_type[gc] = si_bits(d, 2);
                s->mixed_block[gc] = si_bits(d, 1);
                i = 0;
                while (i < 2) {
                    s->table_select[gc * 3 + i] = si_bits(d, 5);
                    i = i + 1;
                }
                s->table_select[gc * 3 + 2] = 0;
                i = 0;
                while (i < 3) {
                    s->subblock_gain[gc * 3 + i] = si_bits(d, 3);
                    i = i + 1;
                }
                s->region0_count[gc] = 0;
                s->region1_count[gc] = 0;
            } else {
                s->block_type[gc] = 0;
                s->mixed_block[gc] = 0;
                i = 0;
                while (i < 3) {
                    s->table_select[gc * 3 + i] = si_bits(d, 5);
                    i = i + 1;
                }
                s->region0_count[gc] = si_bits(d, 4);
                s->region1_count[gc] = si_bits(d, 3);
                i = 0;
                while (i < 3) {
                    s->subblock_gain[gc * 3 + i] = 0;
                    i = i + 1;
                }
            }
            s->preflag[gc] = si_bits(d, 1);
            s->scalefac_scale[gc] = si_bits(d, 1);
            s->count1table[gc] = si_bits(d, 1);
            ch = ch + 1;
        }
        gr = gr + 1;
    }
}

/* ---- フレーム反復子 ---------------------------------------------
 * 戻り値: 1 = フレームを1つ解釈した (d->frame に結果)
 *         0 = きれいに EOF (末尾の余りは d->consumed で分かる)
 *        -1 = フレームの途中で EOF (切断)
 *        -2 = main_data_begin が受け取り済みを超えた
 *        -3 = part2_3_length が未来のデータを要求した
 *        -4 = 前フレームの消費末尾とデータ先頭が重なった
 */
int32 dec_next_frame(struct Mp3Dec *d)
{
    struct Mp3Frame *f;
    int32 w[4];
    int32 b;
    int32 i;
    int32 bri;
    int32 sri;
    int32 side_len;
    int64 appended_before;
    int64 data_start;
    int64 consumed_end;
    int64 gap;

    f = &d->frame;

    /* ストリーム先頭の ID3v2 タグは、走査ではなく
     * ヘッダに書かれた大きさで読み飛ばす。タグの中の
     * 画像データには見かけの同期語が紛れており、1 バイト
     * 走査だとそこへ吸い寄せられてしまう (実例: 709KB の
     * タグを持つ曲で、本物より 23KB 手前に偽の同期が
     * あった)。タグが重なっている場合も繰り返しで飛ばす。
     * 判定は先頭を覗くだけで、消費はしない */
    if (d->frames_seen == 0) {
        int32 h[10];
        int32 j;
        int32 is_tag;
        is_tag = 1;
        while (is_tag) {
            if (src_peek(d, h, 10) < 0) {
                return 0;
            }
            if (h[0] == 73 && h[1] == 68 && h[2] == 51) {
                /* "ID3": 大きさは syncsafe (7 bit × 4) */
                int32 tsize;
                tsize = ((h[6] & 127) << 21)
                    + ((h[7] & 127) << 14)
                    + ((h[8] & 127) << 7)
                    + (h[9] & 127);
                j = 0;
                while (j < 10) {
                    src_getbyte(d);
                    j = j + 1;
                }
                if (src_skip(d, tsize) < 0) {
                    return 0;
                }
                if ((h[5] & 16) != 0) {
                    /* v2.4 のフッタ (10 バイト) */
                    if (src_skip(d, 10) < 0) {
                        return 0;
                    }
                }
            } else {
                is_tag = 0;
            }
        }
    }

    /* 同期スキャン: 4 バイトの窓を1バイトずつずらす */
    w[0] = 0; w[1] = 0; w[2] = 0; w[3] = 0;
    i = 0;
    while (1) {
        b = src_getbyte(d);
        if (b < 0) {
            return 0;
        }
        w[0] = w[1]; w[1] = w[2]; w[2] = w[3]; w[3] = b;
        i = i + 1;
        if (i >= 4 && header_ok(w)) {
            break;
        }
    }
    f->offset = d->consumed - 4;

    /* ヘッダ解釈 */
    bri = (w[2] >> 4) & 15;
    sri = (w[2] >> 2) & 3;
    f->bitrate_kbps = br_table[bri];
    f->sample_rate = sr_table[sri];
    f->sr_idx = sri;
    f->padding = (w[2] >> 1) & 1;
    f->mode = (w[3] >> 6) & 3;
    f->mode_ext = (w[3] >> 4) & 3;
    f->has_crc = 1 - (w[1] & 1);
    if (f->mode == 3) {
        f->channels = 1;
    } else {
        f->channels = 2;
    }
    f->frame_len = (144 * f->bitrate_kbps * 1000) / f->sample_rate
        + f->padding;

    if (f->has_crc) {
        if (src_skip(d, 2) < 0) {
            return -1;
        }
    }

    /* サイド情報を読み、解釈する */
    if (f->channels == 1) {
        side_len = 17;
    } else {
        side_len = 32;
    }
    i = 0;
    while (i < side_len) {
        b = src_getbyte(d);
        if (b < 0) {
            return -1;
        }
        d->sibuf[i] = b;
        i = i + 1;
    }
    parse_side(d, f->channels);

    f->main_bytes = f->frame_len - 4 - side_len;
    if (f->has_crc) {
        f->main_bytes = f->main_bytes - 2;
    }

    /* メインデータをビットリザーバへ追加する。
     * まず main_data_begin より手前 (前フレームまでに
     * 消費し終えた分) を捨てて原点をこのフレームの
     * データ先頭に合わせ、続けてこのフレーム分を読む */
    {
        int32 discard;
        int32 slot_start;
        int32 v;
        discard = d->res_len - f->side.main_data_begin;
        if (discard < 0) {
            discard = d->res_len;   /* 異常時は帳簿側で -2 になる */
        }
        if (discard > 0) {
            i = 0;
            while (i < d->res_len - discard) {
                d->reservoir[i] = d->reservoir[i + discard];
                i = i + 1;
            }
            d->res_len = d->res_len - discard;
        }
        slot_start = d->res_len;
        i = 0;
        while (i < f->main_bytes) {
            v = src_getbyte(d);
            if (v < 0) {
                return -1;
            }
            d->reservoir[d->res_len] = v;
            d->res_len = d->res_len + 1;
            i = i + 1;
        }

        /* Xing / Info の判定: このフレームのスロット先頭 */
        f->is_xing = 0;
        if (f->main_bytes >= 4) {
            int32 m0;
            int32 m1;
            int32 m2;
            int32 m3;
            m0 = d->reservoir[slot_start] & 0xFF;
            m1 = d->reservoir[slot_start + 1] & 0xFF;
            m2 = d->reservoir[slot_start + 2] & 0xFF;
            m3 = d->reservoir[slot_start + 3] & 0xFF;
            if ((m0 == 0x58 && m1 == 0x69 && m2 == 0x6E
                    && m3 == 0x67)
                || (m0 == 0x49 && m1 == 0x6E && m2 == 0x66
                    && m3 == 0x6F)) {
                f->is_xing = 1;
            }
        }
    }

    /* ビットリザーバの帳簿: 不変条件を検査する */
    appended_before = d->appended_bits;
    d->appended_bits = d->appended_bits + (int64)f->main_bytes * 8;
    if ((int64)f->side.main_data_begin * 8 > appended_before) {
        d->err = -2;
        return -2;
    }
    data_start = appended_before - (int64)f->side.main_data_begin * 8;
    consumed_end = data_start
        + (int64)f->side.part2_3_length[0]
        + (int64)f->side.part2_3_length[1]
        + (int64)f->side.part2_3_length[2]
        + (int64)f->side.part2_3_length[3];
    if (consumed_end > d->appended_bits) {
        d->err = -3;
        return -3;
    }
    gap = data_start - d->prev_end_bits;
    if (gap < 0 && d->frames_seen > 0) {
        d->err = -4;
        return -4;
    }
    if (gap > d->max_gap_bits) {
        d->max_gap_bits = (int32)gap;
    }
    d->prev_end_bits = consumed_end;
    d->frames_seen = d->frames_seen + 1;
    return 1;
}

/* ---- スケールファクタとハフマン (段2) --------------------------
 * バンド種別: 0=long 1=short 2=mixed。start / stop ブロックは
 * スケールファクタとバンド幅は long として扱う */

/* scalefac_compress -> (slen1, slen2) を1つに詰めた表 */
static int32 scfc_decode[16] = {
    0, 1, 2, 3, 12, 5, 6, 7, 9, 10, 11, 13, 14, 15, 18, 19
};
/* 伝送グループ毎の個数 (種別 × グループ4つ)。
 * long は scfsi のグループと一致する */
static int32 part_cnt[3][4] = {
    { 6, 5, 5, 5 },
    { 9, 9, 6, 12 },
    { 8, 9, 6, 12 }
};

int32 block_kind(struct Mp3Dec *d, int32 gc)
{
    struct Mp3Side *s;
    s = &d->frame.side;
    if (s->window_switching[gc] == 0) {
        return 0;
    }
    if (s->block_type[gc] != 2) {
        return 0;                    /* start / stop は long 扱い */
    }
    if (s->mixed_block[gc]) {
        return 2;
    }
    return 1;
}

int32 sfb_width(struct Mp3Dec *d, int32 kind, int32 i)
{
    int32 sr;
    sr = d->frame.sr_idx;
    if (kind == 1) {
        return sfb_short[sr][i];
    }
    if (kind == 2) {
        return sfb_mixed[sr][i];
    }
    return sfb_long[sr][i];
}

/* 1 グラニュール×チャンネルのスケールファクタを復号し、
 * d->scf (gc*40 先頭) に生の値を置く。再利用 (scfsi) は
 * 同じフレームのグラニュール0の値から写す */
void decode_scalefactors(struct Mp3Dec *d, int32 gc)
{
    struct Mp3Side *s;
    int32 kind;
    int32 part;
    int32 sizes[4];
    int32 gr;
    int32 ch;
    int32 g;
    int32 k;
    int32 cnt;
    int32 idx;
    int32 use_scfsi;
    int32 out;
    int32 prev;
    s = &d->frame.side;
    kind = block_kind(d, gc);
    gr = gc >> 1;
    ch = gc & 1;
    part = scfc_decode[s->scalefac_compress[gc]];
    sizes[0] = part >> 2;
    sizes[1] = part >> 2;
    sizes[2] = part & 3;
    sizes[3] = part & 3;
    use_scfsi = 0;
    if (gr == 1 && kind != 1) {
        use_scfsi = 1;
    }
    out = gc * 40;
    prev = ((gr - 1) * 2 + ch) * 40;
    idx = 0;
    g = 0;
    while (g < 4) {
        cnt = part_cnt[kind][g];
        if (use_scfsi && s->scfsi[ch * 4 + g]) {
            k = 0;
            while (k < cnt) {
                d->scf[out + idx + k] = d->scf[prev + idx + k];
                d->ist[out + idx + k] = d->ist[prev + idx + k];
                k = k + 1;
            }
        } else if (sizes[g] == 0) {
            k = 0;
            while (k < cnt) {
                d->scf[out + idx + k] = 0;
                d->ist[out + idx + k] = 0;
                k = k + 1;
            }
        } else {
            k = 0;
            while (k < cnt) {
                d->scf[out + idx + k] = br_bits(d, sizes[g]);
                d->ist[out + idx + k] = d->scf[out + idx + k];
                k = k + 1;
            }
        }
        idx = idx + cnt;
        g = g + 1;
    }
    /* 送られてこない末尾バンド (long の21番、short の12番、
     * mixed の最後) は 0 */
    d->scf[out + idx] = 0;
    d->scf[out + idx + 1] = 0;
    d->scf[out + idx + 2] = 0;
    d->ist[out + idx] = 0;
    d->ist[out + idx + 1] = 0;
    d->ist[out + idx + 2] = 0;
}

/* 1 グラニュール×チャンネルのハフマン復号 (ISO/IEC 11172-3 §2.4.2.7)。
 * 64bit MSB 詰めビットキャッシュでリザーバ読みと 9bit 先行表参照を
 * 内側ループへ統合し、非ゼロ末尾位置を d->rzero[gc] へ記録する (ビット不変) */
void decode_huffman(struct Mp3Dec *d, int32 gc, int32 gen_end)
{
    struct Mp3Side *s;
    char *res;
    int32 res_len;
    int32 bbyte;
    unsigned long bbuf;
    int32 bcnt;
    int32 kind;
    int32 base;
    int32 pos;
    int32 bv;
    int32 band;
    int32 ireg;
    int32 budgets[3];
    int32 tab;
    int32 budget;
    int32 width;
    int32 pairs;
    int32 k;
    int32 x;
    int32 y;
    int32 *is_out;
    s = &d->frame.side;
    res = d->reservoir;
    res_len = d->res_len;
    bbyte = d->br_pos >> 3;
    bbuf = 0;
    bcnt = 0;
    while (bcnt <= 48) {
        unsigned long b = 0;
        if (bbyte < res_len) {
            b = (unsigned long)(res[bbyte] & 255);
        }
        bbyte = bbyte + 1;
        bbuf = bbuf | (b << (56 - bcnt));
        bcnt = bcnt + 8;
    }
    {
        int32 bskip = d->br_pos & 7;
        if (bskip > 0) {
            bbuf = bbuf << bskip;
            bcnt = bcnt - bskip;
        }
    }
    kind = block_kind(d, gc);
    base = gc * 576;
    is_out = d->is + base;
    pos = 0;
    if (s->window_switching[gc]) {
        if (kind == 1) {
            budgets[0] = 9;
        } else {
            budgets[0] = 8;
        }
        budgets[1] = 1000;
        budgets[2] = 0;
    } else {
        budgets[0] = s->region0_count[gc] + 1;
        budgets[1] = s->region1_count[gc] + 1;
        budgets[2] = 1000;
    }
    bv = s->big_values[gc];
    band = 0;
    ireg = 0;
    while (bv > 0 && ireg < 3) {
        int32 *ftab;
        int32 root;
        int32 lin;
        tab = s->table_select[gc * 3 + ireg];
        budget = budgets[ireg];
        ireg = ireg + 1;
        ftab = d->huff_fast + tab * 512;
        root = d->tree_root[tab];
        lin = huff_linbits[tab];
        while (bv > 0 && budget > 0) {
            width = sfb_width(d, kind, band);
            band = band + 1;
            budget = budget - 1;
            pairs = width / 2;
            if (pairs > bv) {
                pairs = bv;
            }
            if (tab == 0 || root < 0) {
                k = 0;
                while (k < pairs) {
                    is_out[pos] = 0;
                    is_out[pos + 1] = 0;
                    pos = pos + 2;
                    k = k + 1;
                }
            } else {
                k = 0;
                while (k < pairs) {
                    int32 e;
                    int32 sym;
                    if (bcnt < 32) {
                        while (bcnt <= 56) {
                            unsigned long b = 0;
                            if (bbyte < res_len) {
                                b = (unsigned long)(res[bbyte] & 255);
                            }
                            bbyte = bbyte + 1;
                            bbuf = bbuf | (b << (56 - bcnt));
                            bcnt = bcnt + 8;
                        }
                    }
                    e = ftab[(int32)(bbuf >> 55)];
                    if (e >= 0) {
                        int32 ln = e >> 8;
                        bbuf = bbuf << ln;
                        bcnt = bcnt - ln;
                        sym = e & 255;
                    } else {
                        int32 node = root;
                        sym = -1;
                        while (node >= 0) {
                            int32 bit;
                            int32 nxt;
                            if (bcnt == 0) {
                                unsigned long b = 0;
                                if (bbyte < res_len) {
                                    b = (unsigned long)(res[bbyte] & 255);
                                }
                                bbyte = bbyte + 1;
                                bbuf = b << 56;
                                bcnt = 8;
                            }
                            bit = (int32)(bbuf >> 63);
                            bbuf = bbuf << 1;
                            bcnt = bcnt - 1;
                            nxt = bit ? d->tree_ch1[node] : d->tree_ch0[node];
                            if (nxt == TREE_EMPTY) {
                                break;
                            }
                            if (nxt < 0) {
                                sym = -nxt - 1;
                                break;
                            }
                            node = nxt;
                        }
                        if (sym < 0) {
                            is_out[pos] = 0;
                            is_out[pos + 1] = 0;
                            pos = pos + 2;
                            k = k + 1;
                            continue;
                        }
                    }
                    if (bcnt < 32) {
                        while (bcnt <= 56) {
                            unsigned long b = 0;
                            if (bbyte < res_len) {
                                b = (unsigned long)(res[bbyte] & 255);
                            }
                            bbyte = bbyte + 1;
                            bbuf = bbuf | (b << (56 - bcnt));
                            bcnt = bcnt + 8;
                        }
                    }
                    x = (sym >> 4) & 15;
                    y = sym & 15;
                    if (x == 15 && lin > 0) {
                        x = 15 + (int32)(bbuf >> (64 - lin));
                        bbuf = bbuf << lin;
                        bcnt = bcnt - lin;
                    }
                    if (x != 0) {
                        if ((int32)(bbuf >> 63) != 0) {
                            x = -x;
                        }
                        bbuf = bbuf << 1;
                        bcnt = bcnt - 1;
                    }
                    if (y == 15 && lin > 0) {
                        y = 15 + (int32)(bbuf >> (64 - lin));
                        bbuf = bbuf << lin;
                        bcnt = bcnt - lin;
                    }
                    if (y != 0) {
                        if ((int32)(bbuf >> 63) != 0) {
                            y = -y;
                        }
                        bbuf = bbuf << 1;
                        bcnt = bcnt - 1;
                    }
                    is_out[pos] = x;
                    is_out[pos + 1] = y;
                    pos = pos + 2;
                    k = k + 1;
                }
            }
            bv = bv - pairs;
        }
    }
    /* count1 領域: quad を末尾まで */
    {
        int32 qtab = s->count1table[gc];
        int32 *qftab = d->qhuff_fast + qtab * 512;
        int32 qroot = d->qtree_root[qtab];
        while (1) {
            int32 sym;
            int32 e;
            int32 q;
            int32 cur_pos;
            if (bcnt < 24) {
                while (bcnt <= 56) {
                    unsigned long b = 0;
                    if (bbyte < res_len) {
                        b = (unsigned long)(res[bbyte] & 255);
                    }
                    bbyte = bbyte + 1;
                    bbuf = bbuf | (b << (56 - bcnt));
                    bcnt = bcnt + 8;
                }
            }
            e = qftab[(int32)(bbuf >> 55)];
            if (e >= 0) {
                int32 ln = e >> 8;
                bbuf = bbuf << ln;
                bcnt = bcnt - ln;
                sym = e & 15;
            } else {
                int32 node = qroot;
                sym = -1;
                while (node >= 0) {
                    int32 bit;
                    int32 nxt;
                    if (bcnt == 0) {
                        unsigned long b = 0;
                        if (bbyte < res_len) {
                            b = (unsigned long)(res[bbyte] & 255);
                        }
                        bbyte = bbyte + 1;
                        bbuf = b << 56;
                        bcnt = 8;
                    }
                    bit = (int32)(bbuf >> 63);
                    bbuf = bbuf << 1;
                    bcnt = bcnt - 1;
                    nxt = bit ? d->qtree_ch1[node] : d->qtree_ch0[node];
                    if (nxt == TREE_EMPTY) {
                        break;
                    }
                    if (nxt < 0) {
                        sym = -nxt - 1;
                        break;
                    }
                    node = nxt;
                }
                if (sym < 0) {
                    break;
                }
            }
            cur_pos = (bbyte << 3) - bcnt;
            if (cur_pos > gen_end) {
                break;
            }
            q = 0;
            while (q < 4) {
                int32 v = 0;
                if ((sym >> (3 - q)) & 1) {
                    v = 1;
                    if ((int32)(bbuf >> 63) != 0) {
                        v = -1;
                    }
                    bbuf = bbuf << 1;
                    bcnt = bcnt - 1;
                }
                if (pos < 576) {
                    is_out[pos] = v;
                }
                pos = pos + 1;
                q = q + 1;
            }
        }
    }
    d->br_pos = (bbyte << 3) - bcnt;
    if (pos > 576) {
        pos = 576;
    }
    d->rzero[gc] = pos;
    while (pos < 576) {
        is_out[pos] = 0;
        pos = pos + 1;
    }
}

/* 段3・段4 の関数の前置宣言 (定義は後ろ) */
void requant(struct Mp3Dec *d, int32 gc);
void stereo_process(struct Mp3Dec *d, int32 gr);
void stage4(struct Mp3Dec *d, int32 gc);
void synth_granule(struct Mp3Dec *d, int32 gr);

/* 現在のフレームの全グラニュール×チャンネルを復号する */
int32 dec_decode_frame(struct Mp3Dec *d)
{
    int32 gr;
    int32 ch;
    int32 gc;
    int32 gpos;
    gpos = 0;
    gr = 0;
    while (gr < 2) {
        ch = 0;
        while (ch < d->frame.channels) {
            gc = gr * 2 + ch;
            d->br_pos = gpos;
            decode_scalefactors(d, gc);
            decode_huffman(d, gc,
                gpos + d->frame.side.part2_3_length[gc]);
            gpos = gpos + d->frame.side.part2_3_length[gc];
            ch = ch + 1;
        }
        ch = 0;
        while (ch < d->frame.channels) {
            requant(d, gr * 2 + ch);
            ch = ch + 1;
        }
        stereo_process(d, gr);
        if (d->stage_limit >= 4) {
            ch = 0;
            while (ch < d->frame.channels) {
                stage4(d, gr * 2 + ch);
                ch = ch + 1;
            }
        }
        if (d->stage_limit >= 5) {
            synth_granule(d, gr);
        }
        gr = gr + 1;
    }
    return 0;
}

/* ---- 再量子化とステレオ (段3) -----------------------------------
 * xr は Q18 (値 × 262144)。再量子化は
 *   xr = |is|^(4/3) * 2^((global_gain-210)/4
 *        - scalefac * (scalefac_scale ? 1 : 0.5))
 * を指数の四分音単位で計算する */

static int32 pretab[10] = { 1, 1, 1, 1, 2, 2, 3, 3, 3, 2 };

int32 n_entries(int32 kind)
{
    if (kind == 1) {
        return 39;
    }
    if (kind == 2) {
        return 38;
    }
    return 22;
}

int32 n_long_entries(int32 kind)
{
    if (kind == 1) {
        return 0;
    }
    if (kind == 2) {
        return 8;
    }
    return 22;
}

int32 sat32(int64 v)
{
    if (v > 2147483647) {
        return 2147483647;
    }
    if (v < -2147483647 - 1) {
        return -2147483647 - 1;
    }
    return (int32)v;
}

int32 frame_is_ms(struct Mp3Dec *d)
{
    if (d->frame.mode == 1 && (d->frame.mode_ext & 2)) {
        return 1;
    }
    return 0;
}

void requant(struct Mp3Dec *d, int32 gc)
{
    struct Mp3Side *s;
    int32 kind;
    int32 nent;
    int32 nlong;
    int32 ge_q;
    int32 pos;
    int32 e;
    int32 k;
    s = &d->frame.side;
    kind = block_kind(d, gc);
    nent = n_entries(kind);
    nlong = n_long_entries(kind);
    ge_q = s->global_gain[gc] - 210;
    if (frame_is_ms(d)) {
        ge_q = ge_q - 2;
    }
    pos = 0;
    e = 0;
    {
        int32 rz = d->rzero[gc];
        int32 *is_in = d->is + gc * 576;
        float *xr_out = d->xr + gc * 576;
        float q18_inv = 0.000003814697265625f; /* 2^-18 (厳密) */
        while (e < nent && pos < rz) {
            int32 width;
            int32 scf_e;
            int32 ex;
            int32 q;
            int32 r;
            int32 frac;
            int32 shift;
            int32 klim;
            width = sfb_width(d, kind, e);
            scf_e = d->scf[gc * 40 + e];
            if (kind == 0 && s->preflag[gc] && e >= 11 && e <= 20) {
                scf_e = scf_e + pretab[e - 11];
            }
            if (kind != 0 && e >= nlong) {
                int32 w;
                w = (e - nlong) % 3;
                scf_e = scf_e + (s->subblock_gain[gc * 3 + w]
                    << (2 - s->scalefac_scale[gc]));
            }
            ex = ge_q - (scf_e << (s->scalefac_scale[gc] + 1));
            if (ex >= 0) {
                q = ex / 4;
            } else {
                q = (ex - 3) / 4;
            }
            r = ex - 4 * q;
            frac = gain_frac_q24[r];
            shift = 24 - q;
            klim = width;
            if (pos + klim > rz) {
                klim = rz - pos;
            }
            k = 0;
            while (k < klim) {
                int32 v;
                int64 mag;
                int64 tmp;
                v = is_in[pos + k];
                if (v == 0) {
                    xr_out[pos + k] = 0.0f;
                } else {
                    if (v < 0) {
                        mag = ((int64)(-v) * cbrt_q24[-v] + 32)
                            >> 6;
                    } else {
                        mag = ((int64)v * cbrt_q24[v] + 32) >> 6;
                    }
                    if (shift > 62) {
                        xr_out[pos + k] = 0.0f;
                    } else {
                        tmp = mag * frac;
                        tmp = (tmp + ((int64)1 << (shift - 1)))
                            >> shift;
                        if (v < 0) {
                            tmp = -tmp;
                        }
                        xr_out[pos + k] = (float)sat32(tmp) * q18_inv;
                    }
                }
                k = k + 1;
            }
            pos = pos + width;
            e = e + 1;
        }
        k = rz;
        while (k < 576) {
            xr_out[k] = 0.0f;
            k = k + 1;
        }
    }
}

/* 1 グラニュールのステレオ処理 (float xr 上で直接計算、
 * ISO/IEC 11172-3 §2.4.3.4.9) */
void stereo_process(struct Mp3Dec *d, int32 gr)
{
    int32 i_st;
    int32 ms_t;
    int32 base0;
    int32 base1;
    int32 i;
    float *xr0;
    float *xr1;
    i_st = d->frame.mode_ext & 1;
    ms_t = d->frame.mode_ext & 2;
    base0 = (gr * 2) * 576;
    base1 = (gr * 2 + 1) * 576;
    xr0 = d->xr + base0;
    xr1 = d->xr + base1;
    if (d->frame.channels < 2) {
        return;
    }
    if (i_st == 0) {
        if (frame_is_ms(d)) {
            int32 rz = d->rzero[gr * 2];
            if (d->rzero[gr * 2 + 1] > rz) {
                rz = d->rzero[gr * 2 + 1];
            }
            d->rzero[gr * 2] = rz;
            d->rzero[gr * 2 + 1] = rz;
            i = 0;
            while (i < rz) {
                float a = xr0[i];
                float b = xr1[i];
                xr0[i] = a + b;
                xr1[i] = a - b;
                i = i + 1;
            }
        }
        return;
    }
    {
        int32 rz_max = d->rzero[gr * 2];
        if (d->rzero[gr * 2 + 1] > rz_max) {
            rz_max = d->rzero[gr * 2 + 1];
        }
        d->rzero[gr * 2] = rz_max;
        d->rzero[gr * 2 + 1] = rz_max;
    }
    {
        int32 kind0;
        int32 nent;
        int32 nlong;
        int32 istb;
        int32 max_band[3];
        int32 max_blocks;
        int32 pos;
        int32 e;
        int32 k;
        float q24_scale = ms_t ? 0.0000000842936970f : 0.0000000596046448f;
        kind0 = block_kind(d, gr * 2);
        nent = n_entries(kind0);
        nlong = n_long_entries(kind0);
        istb = (gr * 2 + 1) * 40;
        max_band[0] = -1;
        max_band[1] = -1;
        max_band[2] = -1;
        pos = 0;
        e = 0;
        while (e < nent) {
            int32 w;
            int32 found;
            w = sfb_width(d, kind0, e);
            found = 0;
            k = 0;
            while (k < w && found == 0) {
                if (xr1[pos + k] != 0.0f
                    || xr1[pos + k + 1] != 0.0f) {
                    max_band[e % 3] = e;
                    found = 1;
                }
                k = k + 2;
            }
            pos = pos + w;
            e = e + 1;
        }
        if (nlong > 0) {
            int32 m;
            m = max_band[0];
            if (max_band[1] > m) {
                m = max_band[1];
            }
            if (max_band[2] > m) {
                m = max_band[2];
            }
            max_band[0] = m;
            max_band[1] = m;
            max_band[2] = m;
        }
        if (nent - nlong > 0) {
            max_blocks = 3;
        } else {
            max_blocks = 1;
        }
        i = 0;
        while (i < max_blocks) {
            int32 itop;
            int32 prev;
            itop = nent - max_blocks + i;
            prev = itop - max_blocks;
            if (max_band[i] >= prev) {
                d->ist[istb + itop] = 3;
            } else {
                d->ist[istb + itop] = d->ist[istb + prev];
            }
            i = i + 1;
        }
        pos = 0;
        e = 0;
        while (e < nent) {
            int32 w;
            int32 ipos;
            w = sfb_width(d, kind0, e);
            ipos = d->ist[istb + e];
            if (e > max_band[e % 3] && ipos < 7) {
                float kl = (float)pan_q24[2 * ipos] * q24_scale;
                float kr = (float)pan_q24[2 * ipos + 1] * q24_scale;
                k = 0;
                while (k < w) {
                    float l = xr0[pos + k];
                    xr0[pos + k] = l * kl;
                    xr1[pos + k] = l * kr;
                    k = k + 1;
                }
            } else if (ms_t) {
                k = 0;
                while (k < w) {
                    float a = xr0[pos + k];
                    float b = xr1[pos + k];
                    xr0[pos + k] = a + b;
                    xr1[pos + k] = a - b;
                    k = k + 1;
                }
            }
            pos = pos + w;
            e = e + 1;
        }
    }
}

/* ---- 並べ替え・エイリアス低減・IMDCT (段4、単精度 float) --------
 * 参照仕様: ISO/IEC 11172-3 §2.4.3.4.7 (Alias reduction), §2.4.3.4.8 (IMDCT)。
 * 入出力とも float xr で直渡しし、Q18 丸め・sat32 分岐を全廃する */

void reorder(struct Mp3Dec *d, int32 gbase, int32 rel,
    int32 kind, int32 entries)
{
    int32 base;
    int32 i;
    int32 src;
    int32 dst;
    float *xr;
    float *sc;
    base = gbase + rel;
    xr = d->xr + base;
    sc = d->scratch;
    i = 0;
    while (i < 576 - rel) {
        sc[i] = xr[i];
        i = i + 1;
    }
    src = 0;
    dst = 0;
    while (entries < n_entries(kind)) {
        int32 len;
        int32 k;
        len = sfb_width(d, kind, entries);
        k = 0;
        while (k < len) {
            xr[dst] = sc[src + k];
            xr[dst + 1] = sc[src + len + k];
            xr[dst + 2] = sc[src + 2 * len + k];
            dst = dst + 3;
            k = k + 1;
        }
        src = src + 3 * len;
        entries = entries + 3;
    }
}

/* エイリアス低減: 隣り合うバンド境界 nbands 組にバタフライを掛ける */
void antialias(struct Mp3Dec *d, int32 base, int32 nbands)
{
    int32 b;
    int32 i;
    float *xr = d->xr + base;
    b = 0;
    while (b < nbands) {
        float *p = xr + b * 18;
        i = 0;
        while (i < 8) {
            float u = p[18 + i];
            float dn = p[17 - i];
            float cs = aa_cs_f[i];
            float ca = aa_ca_f[i];
            p[18 + i] = u * cs - dn * ca;
            p[17 - i] = u * ca + dn * cs;
            i = i + 1;
        }
        b = b + 1;
    }
}

/* 9 点の DCT-III カーネル (単精度 float) */
void dct3_9(float *y)
{
    float s0 = y[0];
    float s2 = y[2];
    float s4 = y[4];
    float s6 = y[6];
    float s8 = y[8];
    float t0 = s0 + s6 * 0.5f;
    float t4;
    float t2;
    float s1;
    float s3;
    float s5;
    float s7;
    s0 = s0 - s6;
    t4 = (s4 + s2) * c9_f[0];
    t2 = (s8 + s2) * c9_f[1];
    s6 = (s4 - s8) * c9_f[2];
    s4 = s4 + s8 - s2;
    s2 = s0 - s4 * 0.5f;
    y[4] = s4 + s0;
    s8 = t0 - t2 + s6;
    s0 = t0 - t4 + t2;
    s4 = t0 + t4 - s6;
    s1 = y[1];
    s3 = y[3] * c9_f[3];
    s5 = y[5];
    s7 = y[7];
    t0 = (s5 + s1) * c9_f[4];
    t4 = (s5 - s7) * c9_f[5];
    t2 = (s1 + s7) * c9_f[6];
    s1 = (s1 - s5 - s7) * c9_f[3];
    s5 = t0 - s3 - t2;
    s7 = t4 - s3 - t0;
    s3 = t4 + s3 - t2;
    y[0] = s4 - s7;
    y[1] = s2 + s1;
    y[2] = s0 - s3;
    y[3] = s8 + s5;
    y[5] = s8 - s5;
    y[6] = s0 + s3;
    y[7] = s2 - s1;
    y[8] = s4 + s7;
}

int32 band_all_zero(struct Mp3Dec *d, int32 x)
{
    float *p = d->xr + x;
    int32 i = 0;
    while (i < 18) {
        if (p[i] != 0.0f) {
            return 0;
        }
        i = i + 1;
    }
    return 1;
}

/* 長い IMDCT (36 点) を nbands バンドぶん行う (単精度 float) */
void imdct36(struct Mp3Dec *d, int32 base, int32 ob,
    float *win, int32 nbands)
{
    int32 j;
    int32 i;
    float *co = d->mdct_co;
    float *si = d->mdct_si;
    j = 0;
    while (j < nbands) {
        int32 x = base + j * 18;
        int32 o = ob + j * 9;
        float *xp = d->xr + x;
        float *op = d->overlap + o;
        if (band_all_zero(d, x)) {
            i = 0;
            while (i < 9) {
                float ovl = op[i];
                xp[i] = ovl * win[i];
                xp[17 - i] = ovl * win[9 + i];
                op[i] = 0.0f;
                i = i + 1;
            }
        } else {
            co[0] = -xp[0];
            si[0] = xp[17];
            i = 0;
            while (i < 4) {
                int32 k4 = 4 * i;
                si[8 - 2 * i] = xp[k4 + 1] - xp[k4 + 2];
                co[1 + 2 * i] = xp[k4 + 1] + xp[k4 + 2];
                si[7 - 2 * i] = xp[k4 + 4] - xp[k4 + 3];
                co[2 + 2 * i] = -(xp[k4 + 3] + xp[k4 + 4]);
                i = i + 1;
            }
            dct3_9(co);
            dct3_9(si);
            si[1] = -si[1];
            si[3] = -si[3];
            si[5] = -si[5];
            si[7] = -si[7];
            i = 0;
            while (i < 9) {
                float ovl = op[i];
                float cv = co[i];
                float sv = si[i];
                float t0 = twid9_f[i];
                float t9 = twid9_f[9 + i];
                float w0 = win[i];
                float w9 = win[9 + i];
                float sum = cv * t9 + sv * t0;
                op[i] = cv * t0 - sv * t9;
                xp[i] = ovl * w0 - sum * w9;
                xp[17 - i] = ovl * w9 + sum * w0;
                i = i + 1;
            }
        }
        j = j + 1;
    }
}

/* 3 点の IDCT (短い IMDCT のカーネル、A-3 で自動インライン展開) */
void idct3(float x0, float x1, float x2, float *dst)
{
    float m1 = x1 * c9_f[3];
    float a1 = x0 - x2 * 0.5f;
    dst[1] = x0 + x2;
    dst[0] = a1 + m1;
    dst[2] = a1 - m1;
}

void imdct12(struct Mp3Dec *d, int32 w, int32 dst_overlap,
    int32 dst_off, int32 st_off)
{
    int32 i;
    float *tmp = d->mdct_tmp;
    float *co = d->mdct_co;
    float *si = d->mdct_si;
    idct3(-tmp[w], tmp[w + 6] + tmp[w + 3], tmp[w + 12] + tmp[w + 9], co);
    idct3(tmp[w + 15], tmp[w + 12] - tmp[w + 9], tmp[w + 6] - tmp[w + 3], si);
    si[1] = -si[1];
    i = 0;
    while (i < 3) {
        float ovl = d->overlap[st_off + i];
        float sum = co[i] * twid3_f[3 + i] + si[i] * twid3_f[i];
        float v0;
        float v1;
        d->overlap[st_off + i] = co[i] * twid3_f[i] - si[i] * twid3_f[3 + i];
        v0 = ovl * twid3_f[2 - i] - sum * twid3_f[5 - i];
        v1 = ovl * twid3_f[5 - i] + sum * twid3_f[2 - i];
        if (dst_overlap) {
            d->overlap[dst_off + i] = v0;
            d->overlap[dst_off + 5 - i] = v1;
        } else {
            d->xr[dst_off + i] = v0;
            d->xr[dst_off + 5 - i] = v1;
        }
        i = i + 1;
    }
}

void imdct_short_band(struct Mp3Dec *d, int32 base, int32 ob)
{
    int32 i;
    if (band_all_zero(d, base)) {
        i = 0;
        while (i < 6) {
            d->xr[base + i] = d->overlap[ob + i];
            i = i + 1;
        }
        i = 0;
        while (i < 3) {
            float ovl = d->overlap[ob + 6 + i];
            d->xr[base + 6 + i] = ovl * twid3_f[2 - i];
            d->xr[base + 11 - i] = ovl * twid3_f[5 - i];
            d->overlap[ob + 6 + i] = 0.0f;
            i = i + 1;
        }
        i = 0;
        while (i < 6) {
            d->xr[base + 12 + i] = 0.0f;
            d->overlap[ob + i] = 0.0f;
            i = i + 1;
        }
        return;
    }
    i = 0;
    while (i < 18) {
        d->mdct_tmp[i] = d->xr[base + i];
        i = i + 1;
    }
    i = 0;
    while (i < 6) {
        d->xr[base + i] = d->overlap[ob + i];
        i = i + 1;
    }
    imdct12(d, 0, 0, base + 6, ob + 6);
    imdct12(d, 1, 0, base + 12, ob + 6);
    imdct12(d, 2, 1, ob, ob + 6);
}

/* (gr, ch) 1 つに段4 の変換を適用する */
void stage4(struct Mp3Dec *d, int32 gc)
{
    int32 kind;
    int32 base;
    int32 ob;
    int32 nlb;
    int32 bt;
    int32 j;
    int32 ch;
    int32 rz;
    int32 nz_bands;
    int32 act_bands;
    kind = block_kind(d, gc);
    base = gc * 576;
    ch = gc & 1;
    ob = ch * 288;
    rz = d->rzero[gc];
    nlb = 0;
    if (kind == 2) {
        nlb = 2;
    }
    if (kind != 0) {
        if (kind == 2) {
            reorder(d, base, 36, kind, 8);
        } else {
            reorder(d, base, 0, kind, 0);
        }
        if (kind == 2) {
            antialias(d, base, 1);
        }
        nz_bands = 32;
        act_bands = 32;
    } else {
        int32 aa_n = (rz + 17) / 18;
        if (aa_n > 31) {
            aa_n = 31;
        }
        if (aa_n > 0) {
            antialias(d, base, aa_n);
            nz_bands = aa_n + 1;
        } else {
            nz_bands = 0;
        }
        if (nz_bands > 32) {
            nz_bands = 32;
        }
        act_bands = nz_bands;
        if (d->ovl_nz[ch] > act_bands) {
            act_bands = d->ovl_nz[ch];
        }
    }
    if (nlb > 0) {
        imdct36(d, base, ob, win_norm_f, nlb);
    }
    if (kind == 0) {
        bt = d->frame.side.block_type[gc];
        if (bt == 3) {
            imdct36(d, base, ob, win_stop_f, act_bands);
        } else {
            imdct36(d, base, ob, win_norm_f, act_bands);
        }
        d->ovl_nz[ch] = nz_bands;
    } else {
        j = nlb;
        while (j < 32) {
            imdct_short_band(d, base + j * 18, ob + j * 9);
            j = j + 1;
        }
        d->ovl_nz[ch] = 32;
    }
    /* 周波数反転: 奇数バンドの奇数位置を反転 (非ゼロ帯域のみ) */
    j = 1;
    while (j < act_bands) {
        float *xp = d->xr + base + j * 18;
        int32 i = 1;
        while (i < 18) {
            xp[i] = -xp[i];
            i = i + 2;
        }
        j = j + 2;
    }
}

/* ---- ポリフェーズ合成 (段5、単精度 float + 高速 32 点 DCT + 16 タップ展開) ----
 * 参照仕様 (doc/clean-room.md 準拠):
 *   - ISO/IEC 11172-3 §2.4.3.4.10 & Table 3-B.3 (Synthesis subband filter)
 *   - Byeong-Gi Lee (1984), IEEE Trans. ASSP 32(6):1243-1245 (高速 32 点 DCT-II)
 *
 * (1) 行列演算 V[0..63]: 32 点 DCT-II を 5 段バタフライ (乗算 80 回) で計算し、
 *     対称性 (V[0..15]=C[16..31], V[16]=0, V[17..32]=-V[15..0],
 *     V[48-a]=V[48+a]=-C[a]) で V[0..63] を生成、ミラーリング履歴の
 *     slot と slot+16 の両方へ書き込む。
 * (2) 窓掛け: 履歴を 2 重化したことで折り返し分岐と synth_row テーブル参照が
 *     不要になり、各出力 m=0..31 の 16 タップを固定オフセット FMA で一括計算する。
 */

void dct32_to_v(float *sb, float *v0, float *v1)
{
    float a[32];
    float b[32];
    int32 k;
    int32 blk;
    /* Stage 1: L=32 (1 block, 16 muls) */
    k = 0;
    while (k < 16) {
        float x0 = sb[k];
        float x1 = sb[31 - k];
        a[k] = x0 + x1;
        a[16 + k] = (x0 - x1) * dct32_c16[k];
        k = k + 1;
    }
    /* Stage 2: L=16 (2 blocks, 16 muls) */
    blk = 0;
    while (blk < 32) {
        k = 0;
        while (k < 8) {
            float x0 = a[blk + k];
            float x1 = a[blk + 15 - k];
            b[blk + k] = x0 + x1;
            b[blk + 8 + k] = (x0 - x1) * dct32_c8[k];
            k = k + 1;
        }
        blk = blk + 16;
    }
    /* Stage 3: L=8 (4 blocks, 16 muls) */
    blk = 0;
    while (blk < 32) {
        k = 0;
        while (k < 4) {
            float x0 = b[blk + k];
            float x1 = b[blk + 7 - k];
            a[blk + k] = x0 + x1;
            a[blk + 4 + k] = (x0 - x1) * dct32_c4[k];
            k = k + 1;
        }
        blk = blk + 8;
    }
    /* Stage 4: L=4 (8 blocks, 16 muls) */
    {
        float c2_0 = dct32_c2[0];
        float c2_1 = dct32_c2[1];
        blk = 0;
        while (blk < 32) {
            float x0 = a[blk];
            float x1 = a[blk + 1];
            float x2 = a[blk + 2];
            float x3 = a[blk + 3];
            b[blk] = x0 + x3;
            b[blk + 1] = x1 + x2;
            b[blk + 2] = (x0 - x3) * c2_0;
            b[blk + 3] = (x1 - x2) * c2_1;
            blk = blk + 4;
        }
    }
    /* Stage 5: L=2 (16 blocks, 16 muls) + Combine L=4 (8 blocks) */
    {
        float c1 = dct32_c1[0];
        blk = 0;
        while (blk < 32) {
            float g0 = b[blk] + b[blk + 1];
            float g1 = (b[blk] - b[blk + 1]) * c1;
            float d0 = b[blk + 2] + b[blk + 3];
            float d1 = (b[blk + 2] - b[blk + 3]) * c1;
            a[blk] = g0;
            a[blk + 1] = d0 + d1;
            a[blk + 2] = g1;
            a[blk + 3] = d1;
            blk = blk + 4;
        }
    }
    /* Combine L=8 (4 blocks): a -> b */
    blk = 0;
    while (blk < 32) {
        b[blk] = a[blk];
        b[blk + 1] = a[blk + 4] + a[blk + 5];
        b[blk + 2] = a[blk + 1];
        b[blk + 3] = a[blk + 5] + a[blk + 6];
        b[blk + 4] = a[blk + 2];
        b[blk + 5] = a[blk + 6] + a[blk + 7];
        b[blk + 6] = a[blk + 3];
        b[blk + 7] = a[blk + 7];
        blk = blk + 8;
    }
    /* Combine L=16 (2 blocks): b -> a */
    blk = 0;
    while (blk < 32) {
        k = 0;
        while (k < 7) {
            a[blk + 2 * k] = b[blk + k];
            a[blk + 2 * k + 1] = b[blk + 8 + k] + b[blk + 9 + k];
            k = k + 1;
        }
        a[blk + 14] = b[blk + 7];
        a[blk + 15] = b[blk + 15];
        blk = blk + 16;
    }
    /* Combine L=32 -> C[0..31] in b[0..31] */
    k = 0;
    while (k < 15) {
        b[2 * k] = a[k];
        b[2 * k + 1] = a[16 + k] + a[17 + k];
        k = k + 1;
    }
    b[30] = a[15];
    b[31] = a[31];
    /* V[0..63] 展開とミラー書き込み (ISO/IEC 11172-3 §2.4.3.4.10) */
    k = 0;
    while (k < 16) {
        float val = b[16 + k];
        v0[k] = val;
        v1[k] = val;
        v0[32 - k] = -val;
        v1[32 - k] = -val;
        k = k + 1;
    }
    v0[16] = 0.0f;
    v1[16] = 0.0f;
    v0[48] = -b[0];
    v1[48] = -b[0];
    k = 1;
    while (k < 16) {
        float nv = -b[k];
        v0[48 - k] = nv;
        v1[48 - k] = nv;
        v0[48 + k] = nv;
        v1[48 + k] = nv;
        k = k + 1;
    }
}

/* 16 タップ窓掛け + PCM16 丸め飽和 (32 サンプル分、ISO/IEC 11172-3 §2.4.3.4.10)。
 * synth_granule から分離して全ポインタ・ループ変数を callee-saved レジスタに
 * 収め、0.5f / 0.0f もループ外で FP レジスタへ保持する (自前判断)。 */
static void synth_win32(float *vp0, float *vp1, float *dp,
                        int16 *pcm_p, int32 nch)
{
    float half = 0.5f;
    float zero = 0.0f;
    int32 m = 0;
    while (m < 32) {
        float acc = vp0[0] * dp[0];
        int32 iv;
        acc = acc + vp0[96] * dp[1];
        acc = acc + vp0[128] * dp[2];
        acc = acc + vp0[224] * dp[3];
        acc = acc + vp0[256] * dp[4];
        acc = acc + vp0[352] * dp[5];
        acc = acc + vp0[384] * dp[6];
        acc = acc + vp0[480] * dp[7];
        acc = acc + vp1[0] * dp[8];
        acc = acc + vp1[96] * dp[9];
        acc = acc + vp1[128] * dp[10];
        acc = acc + vp1[224] * dp[11];
        acc = acc + vp1[256] * dp[12];
        acc = acc + vp1[352] * dp[13];
        acc = acc + vp1[384] * dp[14];
        acc = acc + vp1[480] * dp[15];
        if (acc >= zero) {
            iv = (int32)(acc + half);
            if (iv > 32767) {
                iv = 32767;
            }
        } else {
            iv = (int32)(acc - half);
            if (iv < -32768) {
                iv = -32768;
            }
        }
        *pcm_p = (int16)iv;
        pcm_p = pcm_p + nch;
        vp0 = vp0 + 1;
        vp1 = vp1 + 1;
        dp = dp + 16;
        m = m + 1;
    }
}

void synth_granule(struct Mp3Dec *d, int32 gr)
{
    int32 nch = d->frame.channels;
    int32 t = 0;
    int32 slot = d->v_head;
    while (t < 18) {
        int32 ch = 0;
        while (ch < nch) {
            float sb[32];
            float *xp = d->xr + (gr * 2 + ch) * 576 + t;
            float *v_ch = d->v_hist + ch * 2048;
            float *v0 = v_ch + slot * 64;
            float *v1 = v0 + 1024;
            int32 i = 0;
            while (i < 32) {
                sb[i] = *xp;
                xp = xp + 18;
                i = i + 1;
            }
            dct32_to_v(sb, v0, v1);
            synth_win32(v0, v0 + 512, synth_d_f,
                        d->pcm + (gr * 576 + t * 32) * nch + ch, nch);
            ch = ch + 1;
        }
        slot = (slot - 1) & 15;
        t = t + 1;
    }
    d->v_head = slot;
}
